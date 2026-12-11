# 主动会话端到端证据链审计（只读）

> 类型：**只读源码/日志审计**（未改代码、未改配置、未改库、未提交）
> 基线 commit：`a005b14`
> 证据等级：**A**=源码+日志共同确证；**B**=源码可证；**C**=仅日志现象；**D**=证据不足
> 前置：P0-B.3 / B.4 / B.5 / B.6（已提交于 `a005b14`）

---

## 1. 审计范围

| 项 | 内容 |
|---|---|
| 链路 | 主动联系提案 → 证据装配 → 表达 → claim 校验 → 权限 → 发送/暂缓/拒绝 |
| 源码 | `app/privatereview.cpp`、`cognition/llmservice.cpp`、`cognition/actionpolicy.cpp`、`cognition/contactintentvalidation.h`、`cognition/cognitivecontext.cpp`、`cognition/cognitiveprojection.cpp`、`memory/memorymanager.cpp`（投递与限额） |
| 日志 | **初始审计收集 83 份**；统计复核窗口因日志轮转现为 **81 份**（见 §11.3）；重点 `logs_20261209_131720`、`logs_20261210_210957`、`logs_20261211_163444` |
| 数据库 | 只读（`chat_history` / `cognitive_source` / `delivery_ledger` / `reflection_contact`） |

---

## 2. 端到端调用链（含源码位置）

```
① 提案产生
   open_wake：privatereview 领取 → LLMService::requestOpenWakeContact（llmservice.cpp:4849-4935）
   reflection/concern：llmservice.cpp:4100-4200
   ↓
② 表达入口（权限 L1）
   LLMService::startProactiveExpression（:1826）
     忙碌/无 key/target 未授权/盲区 → 直接 failed（:1829-1875）
   ↓
③ 证据装配（关键分歧点）
   proactiveExpressionMessages（:1980-2264）
   ├─ 认知快照        cognitiveSnapshotMessage(..., &evidence)        :2023-2033
   ├─ 活动成果        registerActionEvidence(artifact_ref)           :2036-2044
   ├─ CURRENT_UNDERSTANDING  registerActionEvidence(evidence_ref=source/<id>)  :2046-2058
   ├─ 未解决关注      matchedConcerns（不登记为证据）                 :2059-2063
   ├─ 回执            conversationReceipts（不登记）                  :2064+
   ├─ 统一投影        CognitiveContextBuilder + projectModelInput（purpose=proactive_expression）  :2100-2228
   ├─ 可见活动        evidence[activity/<id>] = {state_ref}          :2234-2242
   └─ 意图内证据      registerActionEvidence(activity_ref)           :2243
   ↓
④ 模型输出 → claim 校验（权限 L2-L3 的前半）
   normalizedProactiveClaims（:274-327）
     evidence.contains(ref)                      → expression_ref_unregistered  :297-302
     purpose 与 state_ref 不符                   → purpose_mismatch             :305-308
     assistant_expression 且 speaker_role≠assistant → authority_mismatch      :314-318
   ↓
⑤ 构计划与核验
   ActionOrigin::forWake/toJson → plan.origin（:4903-4922）
   verifyActionProposal → ActionPolicy 确定性校验（actionpolicy.cpp:323-560）
        ├ chat/<turn>     → EvidenceReader::chatRef（可见性/敏感性/时序）
        ├ source/<id>     → cognitive_source 直读
        ├ raw_event/<id>  → raw_events
        ├ reflection/ wake/ matter/ revision/ delivery/ activity/
        └ 失败码：invalid_ref / invisible_ref / sensitive_ref / stale_ref / not_owner_statement
   → LLM verifier（deepseek-chat）：entailment + coverage
   ↓
⑥ 落库与投递
   [Proposal] persisted → verified(CAS) → committed
   → Outbox claimed（kind=OpenWakeContact / SpontaneousContact）
   → QQ 发送 → settled=protocol_accepted → raw_events 写入 → Receipt / Proactive history
   ↓
⑦ 消费端组装（提交阶段）
   privatereview.cpp:1658-1683 校验 plan.origin 与 attempt.origin
```

---

## 3. 三条真实案例对照

### 案例 A：成功发送（A 级）

`logs_20261209_131720:3662-3684`，wake 100：

```
[ProactiveExpression] finish state=expressed action=reply
[Semantic] action verifier … payload_result=entailed coverage_complete=true missing_count=0
[Contact] proposal id=100 requested_timing=now final_timing=now claim_count=0 reason_code=entailed_coverage
[Proposal] persisted → verified → committed key=wake:100:1:contact
[Outbox] claimed/settled protocol_accepted
[Receipt] key=wake:100:1:contact outcome=protocol_accepted history_projected=1
```

**关键特征：`claim_count=0`**——这条成功消息不引用任何事实，只问候。

### 案例 B：成功发送（reflection 来源，A 级）

`logs_20261210_210957:21366-21384`，reflection 977：同样 `claim_count=0`，`[ReflectionContact] committed`，`[Proactive] recorded contact … turn=986`。

### 案例 C：表达阶段被证据台账拦下（A 级）

`logs_20261211_163444:4117-4122`，wake 120：

```
[ProactiveExpression] unresolved claim ordinal=0 ref="chat/633"
[ProactiveExpression] finish state=failed error=expression_ref_unregistered
[Semantic] contact withheld reason="proactive_expression_failed:expression_ref_unregistered"
[Contact] proposal id=120 requested_timing=now final_timing=none claim_count=2
[OpenWake] contact_rejected reason=contact_plan_missing detail=invalid_origin_json
```

`chat/633` 是真实消息（另一天的旧内容），但不在本次台账/近期历史里；`source/633` 才是当时可见的句柄。

### 案例 D：茉子自主暂缓/拒绝（A 级）

`logs_20261206_120953:35866`（wake 70，`action=defer`）、wake 75（`action=close`）：
`[ProactiveExpression] finish state=declined` → `contact withheld reason="expression_declined"`。**这是她的选择，不是故障。**

### 3.1 三条路径的差异对照

| 维度 | A 成功（无 claim） | C 失败（有 claim） | D 自主暂缓 |
|---|---|---|---|
| ref 身份语义 | 不涉及 | 裸字符串（台账） | 不涉及 |
| 元数据 | 不需要 | 需要 speaker_role 等，台账为空 | 不需要 |
| 证据解析 | 未调用 | 仅"存在性"，未走 ActionPolicy | 未调用 |
| 权限判断 | L1 + verifier | L1 + 台账 + verifier | L1 |
| 最终状态 | `now` / protocol_accepted | `none` + 二次误标 `invalid_origin_json` | `none` + `expression_declined` |

### 3.2 量化：成功率与"是否带 claim"关系不大（A/C 级）

| 分组 | 成功 `now` | 被拦 `none` | 成功率 |
|---|---|---|---|
| `claim_count = 0` | 3 | 16 | **16%**（3/19） |
| `claim_count ≥ 1` | 13 | 55 | **19%**（13/68） |

> **统计单位**：本表按 **`[Contact] proposal` 日志行**计数（一行 = 一次提案终态记录），不是 proposal id。
> 同一 id 的重试会产生多行，因此行数 > id 数。去重后的 id 口径见 §11。

**结论：整体成功率不足两成，且与是否引用事实基本无关。** 我原先的猜测（"带事实更容易失败"）**不成立**——两组成功率相近，说明主要拦截不在 ref 台账，而在更上游：`truncated`（14）、`claim_coverage_incomplete`（19）、`repair_failed`（7）、`expression_declined`（10）合计占大头。

`now→none` 71 次的失败原因（按有无 claim）：

| 原因 | 有 claim | 无 claim |
|---|---|---|
| `truncated` | 12 | 2 |
| `claim_coverage_incomplete` | 11 | 8 |
| `repair_failed` | 7 | 0 |
| `expression_declined` | 6 | 4 |
| `expression_ref_unregistered` | 5 | 0 |
| `verifier_insufficient_noncore` | 4 | 0 |
| `deterministic:stale_ref` | 3 | 0 |
| `invalid_ref` | 3 | 0 |
| `expression_ref_authority_mismatch` | 2 | 2 |
| `stale_ref` | 1 | 0 |
| `verifier_insufficient` | 1 | 0 |

**16 次成功的 `now` 全部为 `entailed` / `entailed_coverage`。** 但成功与失败在"有无 claim"上分布相近（16% vs 19%），因此**不能**用"带事实才失败"解释——真正的瓶颈是生成质量（截断/覆盖/修复）与她的自主选择，ref 台账只是其中一小部分。

---

## 4. 四层现状

### A. 身份层（B 级）

- `EvidenceIdentity::stableKey/displayRef`（`cognitivecontext.cpp:186-204`）只在 **上下文构建 + 投影** 内使用（38 + 12 处）；
- 表达链的台账 `registerActionEvidence` **不调用**它（`llmservice.cpp:373-379`）；
- 结论：**身份在进入表达决策前就退化成字符串**。

### B. 解析层（A/B 级）

| 场景 | 解析器 | 现状 |
|---|---|---|
| claim 校验（带 claim 的表达） | `ActionPolicy::readOwnerSourceRef` 等（`actionpolicy.cpp:323-560`） | 按前缀分派 SQL，**与身份层不共享** |
| 台账存在性 | `evidence.contains(ref)`（`llmservice.cpp:297`） | **不查库**，只查本请求内登记表 |
| `source/` ↔ `chat/` | 无 | 无跨表映射（P0-B.5 已证明需要经 `cognitive_event`） |
| `raw/` vs `raw_event/` | 生产 `raw/`，消费 `raw_event/` | **命名不一致**（`cognitivecontext.cpp:1410` vs `actionpolicy.cpp:389`） |
| `ref:<n>` | 无 | 请求内序号（`llmservice.cpp:1402`） |

### C. 元数据层（A 级）

| 位置 | 元数据 |
|---|---|
| `m_run.evidence`（前台） | `speaker_role` / `scope` / `matter` / `visible_fields`（`llmservice.cpp:1166-1192`、`:1371-1402`） |
| `ConversationLookups::record`（tool） | `speaker_role` / `action_ref`（`:6088-6104`） |
| **表达台账** | **空对象**（`:378`） |
| 投影 evidence | `authority` / `kind` / `usages`（`cognitivecontext`） |

**丢失点唯一且明确**：`registerActionEvidence` 的四个调用点（`:2040/2052/2053/2243`）。

### D. 权限层（B 级）：存在 5 层，且有两处重复

| 层 | 判定 | 位置 |
|---|---|---|
| L1 目标授权 + 盲区 | 目标是否主人私聊/允许的群、是否盲区 | `llmservice.cpp:1862-1870` |
| L2 内容过滤 | `MemoryReadPolicy::allows` 检查 reason/message | `contactintentvalidation.h:20/26` |
| L3 引用可见性 | `visibleSession` / `sensitive` / `stale` / `not_owner_statement` | `actionpolicy.cpp:323-560` |
| L4 语义核验 | entailment + coverage（deepseek-chat） | verifier 调用点 |
| L5 投递限额 | `contact_daily_limit` / `delivery_ledger` | `memorymanager.cpp:11846/12155` |

**重复/绕过**：

- 盲区在两处判（`llmservice:1870` 与 `cognitiveSnapshotMessage` 内部）；
- 可见性在两套实现（`ActionPolicy` 与 `MemoryReadPolicy`）；
- claim 形状在两处校验（`llmservice.cpp:4115` 与 `privatereflection.cpp:1095/1445`）；
- 表达台账的 `evidence.contains` 构成一条**独立于上述 5 层的第 6 道门**，且它不查库。

---

## 5. 与现有模块的关系

| 模块 | 主动会话是否使用 | 用途 |
|---|---|---|
| `CognitiveContext` / `Projection` | ✅ 用于**构造 prompt**（`purpose=proactive_expression`） | 快照、统一时间块、预算裁剪 |
| `ActionPolicy` | ✅ 用于**claim 核验**（有 claim 时） | 确定性 ref 校验 → verifier |
| `MemoryEvidence` | ❌ | 表达链不读 `chunk/` |
| `PromptAssembler` | ❌ | 表达链自建消息（`proactiveExpressionMessages`） |
| `MemoryOutputGuard` | ❌ | 不涉及 ref |

**结论**：主动会话与普通对话**共享 prompt 构建**，但**不共享证据台账与 claim 校验**。

---

## 6. 已确认问题与潜在风险

### 已确认（有实际运行证据）

| # | 问题 | 证据 | 等级 |
|---|---|---|---|
| 1 | 表达台账为空对象 → `assistant_expression` 必失败 | `expression_ref_authority_mismatch`（口径见 §11） | A |
| 2 | `chat/633` 真实但未登记 → 表达失败 | 1 次（唯一带明细） | A |
| 3 | 表达失败被报成 `contact_plan_missing/invalid_origin_json` | 7 次 | A |
| 4 | `next_chat/private` 缺 reason 即丢弃意图 | 13 次 | A |

**被数据否证的假设（保留记录，防止重复推理）**：曾假设"带事实的表达比纯问候更容易失败"。§3.2 的统计（无 claim 16% vs 有 claim 19%）**不支持**该结论。正确表述是：

> **有无 claim 与主动联系成功率没有明显关联；当前样本不支持把整体失败主要归因于事实引用。**

### 潜在（仅源码可证）

| # | 风险 | 位置 |
|---|---|---|
| 5 | `raw/` 与 `raw_event/` 命名不一致 | `cognitivecontext:1410` vs `actionpolicy:389` |
| 6 | `ref:<n>` 可能被写进持久 claim | `llmservice:1402` |
| 7 | `source/` 无法解析到 `chat/` | `actionpolicy:356` 与身份层均无映射 |
| 8 | 表达台账与 ActionPolicy 两套 ref 语义 | `llmservice:373` vs `actionpolicy:323` |

---

## 7. 对统一证据体系架构的约束

1. **不能再引入第五套 ref 语义**：现有已四套（身份/台账/前台 map/ActionPolicy）。
2. **身份解析必须是数据解析**，不能是字符串替换（`source/633 ≠ chat/633` 已证）。
3. **元数据必须随证据一起进入决策链**，不能只放在 prompt 侧。
4. **权限分层可以保留**，但"存在性/可见性/权威性/充分性"必须能分别回答，不能压成一个 `contains`。
5. **请求内句柄与持久身份必须分离**（`ref:<n>`）。

---

## 8. 八个必答问题

| # | 问题 | 回答 |
|---|---|---|
| 1 | 证据能否追溯到真实原始经历 | **部分能**：prompt 侧能（快照/投影带 identity）；claim 侧只有在走 ActionPolicy 时能；台账存在性判断不能 |
| 2 | 身份是否稳定 | 在 context/projection 内稳定；进入表达台账后退化为字符串 |
| 3 | 谁只认字符串 | 表达台账、`ActionPolicy`、`promptassembler`；真正"理解证据"的只有 context/projection |
| 4 | 元数据在哪丢 | `registerActionEvidence` 四个调用点（空对象），前后台都有元数据、表达链没继承 |
| 5 | 权限是否重复/绕过 | 5 层 + 台账第 6 道门；盲区、可见性、claim 形状各重复一处 |
| 6 | 是否有独立证据体系 | **是**：表达链有独立台账与独立校验 |
| 7 | 图片/语音/桌宠接入障碍 | 数字命名空间撞号、台账无元数据、无跨表解析、`ref:<n>` 生命周期 |
| 8 | 哪些有实证、哪些是潜在 | 见 §6 两张表 |

---

## 9. 总体结论（一句话）

> 主动会话**共享了"怎么把证据讲给模型听"**（context/projection），但**没有共享"这条证据是谁、能不能说"**（台账/ActionPolicy）。因此主动表达比普通对话多出一道**不查库的字符串门**；不过从数据看，这道门只占失败的一部分（unregistered 5 + authority_mismatch 4 + invalid_ref 3 + stale_ref 4 ≈ 16 次 / 71 次），更大头是生成侧（截断 14、覆盖 19、修复失败 7）与她自己的选择（declined 10）。

---

## 10. 证据缺口（D）

1. 主动表达的完整请求体不落盘 → 无法确证模型看到了哪些 ref（仅能从台账代码推断）。
2. `expression_ref_unregistered` 只有 **1 次**带 ref 明细（口径见 §11.3；其余样本无 ref 记录）。
3. **本报告选取的两条成功案例（A/B）恰好都是 `claim_count=0`，但不代表全部成功案例都没有 claim**：全局 16 次成功 `now` 中，`claim_count=0` 3 次、`claim_count≥1` 13 次。缺口在于：**这 13 条带 claim 的成功记录没有保留其 ref**，因此无法用来验证台账/解析路径在成功链路上是否正常工作。
4. `[Semantic] … evidence=<hash>` 只是摘要，无法还原比对内容。

---

## 11. 统计口径与核对

本节的目的是让所有数字可复核、可复算。**任何一处数字在使用前，都应先确认它属于下面哪一种口径。**

### 11.1 三种统计单位

| 单位 | 含义 | 本报告中的用途 |
|---|---|---|
| **日志行** | 一行 `[Contact] proposal …` | §3.2、§6 的主口径（一行 = 一次提案终态） |
| **proposal id** | 提案标识（去重后） | §11.2 的 id 口径 |
| **字符串出现次数** | 某个错误码在全部日志文本中出现几次 | P0-B.4 用的口径，**不等于事件数** |

### 11.2 `87` 与 `75` 是同一件事的两种口径

| 口径 | 数值 | 说明 |
|---|---|---|
| `requested_timing=now` 的**日志行** | **87** | 同一 id 重试会重复计入 |
| 按**纯数字去重**得到的数值 id | **75** | 未区分命名空间 |

**注意 id 命名空间**：`proposal id` 在 reflection/concern 路径是 `turn_id`，在 open_wake 路径是 `wake_id`，**两者数字空间不同**。若 `turn_id=100` 与 `wake_id=100` 同时存在，按数字去重会把两个**不同事件**合并成一个。

因此方向要反过来：

- **75 是下界，不是上界**（纯数字去重只会少算，不会多算）；
- 真实的命名空间复合 id 数量落在 **75 ～ 87** 之间；
- 当前无法得出准确的真实 id 数——需要按 `source_kind` 分区重算（本轮未做）。

### 11.3 为什么前面写 22 次、这里只有 4 次（不矛盾，口径不同）

| 口径 | `authority_mismatch` | 说明 |
|---|---|---|
| P0-B.4：**字符串出现次数**（当次 83 份日志） | 22 | 一次失败会同时出现在 `finish … error=`、`[Semantic] withheld reason=`、`[Contact] proposal reason_code=` 三类行 |
| 本次：`requested_timing=now` 且 `final_timing=none` 的**提案行**（现 81 份日志） | 4 | 每个失败事件只算一次 |

**并且日志集合本身变了**：本次运行时日志为 **81 份**，P0-B.4 时为 **83 份**（日志轮转）。

历史数字按 P0-B.4 原文核实如下（不是本次重算）：

| 指标 | P0-B.4 记录 | 口径 |
|---|---|---|
| `expression_ref_authority_mismatch` | **22** | 字符串出现次数（83 份日志） |
| `expression_ref_unregistered` | **22** | 同上；其中 **1 条**带 ref 明细（`chat/633`），另 21 条无明细 |

这里其实是**两组不同的比较**，必须分开读：

**比较 A：同口径、不同窗口（可以对比，差异只来自日志轮转）**

| 指标 | P0-B.4（83 份） | 本次重算（81 份） | 口径 |
|---|---|---|---|
| `expression_ref_authority_mismatch` | 22 | **18** | 字符串出现次数 |
| `expression_ref_unregistered` | 22 | **17** | 字符串出现次数 |

→ 两者都是"字符串出现次数"，差异只来自**日志集合从 83 份变成 81 份**。**18/17 不是提案行数。**

**比较 B：不同口径、不同窗口（不可对比）**

| 指标 | 数值 | 口径 |
|---|---|---|
| P0-B.4 `authority_mismatch` | 22 | 字符串出现次数（83 份） |
| 本次 `now→none` 的 `authority_mismatch` | 4 | 提案行（81 份） |

→ 这组**同时**换了口径（字符串次数 → 提案行）和窗口（83 → 81），**不能相减、不能相互校验**，只能各自在自身语境里使用。

> **结论**：这两个数字**不能相互校验**，只能各自在自身口径内使用。P0-B.4 的 22 次应理解为"83 份日志下的字符串次数"，本次的 4 次应理解为"81 份日志下 now→none 提案行数"。**两轮审计的统计口径尚未统一，不作为同一指标比较。**

另外，§6 中两条来自 P0-B.3 的数字同样是**日志出现次数**口径，不是提案行数：

| §6 条目 | 数字 | 口径 |
|---|---|---|
| 第 3 条 `contact_plan_missing / invalid_origin_json` | 7 次 | `[OpenWake] contact_rejected` 日志行（= 7 个 wake） |
| 第 4 条 `next_chat/private` 缺 reason | 13 次 | `contact_reason_missing` 日志行（含 `[Semantic]`/`[Contact]`/`[Reflection]` 多类行，事件数 < 13） |

### 11.4 `16 次引用相关失败`的组成与互斥性

| 组成项 | 行数 |
|---|---|
| `proactive_expression_failed:expression_ref_unregistered` | 5 |
| `proactive_expression_failed:expression_ref_authority_mismatch` | 4 |
| `invalid_ref` | 3 |
| `deterministic:stale_ref` | 3 |
| `stale_ref` | 1 |
| **合计** | **16 行 / 14 个 id** |

- **行级互斥**：每条提案行只有一个 `reason_code`，因此 16 项相加不会重复计数；
- **id 级不重叠**：14 个 id 中没有任何一个同时出现两类 ref 原因（已核）；
- **窗口一致**：全部取自同一批 81 份日志、同一筛选（`requested=now AND final=none`）。

### 11.5 全部失败原因的行级分布（now→none，71 行）

| 原因 | 行数 |
|---|---|
| `claim_coverage_incomplete` | 19 |
| `truncated` | 14 |
| `expression_declined` | 10 |
| `repair_failed` | 7 |
| ref 相关（上表 5 项合计） | 16 |
| `verifier_insufficient_noncore` | 4 |
| `verifier_insufficient` | 1 |
| **合计** | **71** |

### 11.6 自检结果

- §3.2、§6、§9、§10 的数字已逐项与本表核对，**无残留矛盾**；
- §6 已删除被否证的结论，并以"被数据否证的假设"单独记录；
- §10 已删去"全部成功案例都无 claim"的错误表述，改为"本报告选取的两条案例 A/B 均为 claim=0"；
- 所有比率均标注分母（如 3/19、13/68）；
- **已修正上下界方向**：纯数字去重的 75 是**下界**，真实命名空间复合 id 落在 75～87，本轮未分区重算；
- **历史数字已按 P0-B.4 原文核实**：两个错误码各记录 22 次（字符串出现次数口径），其中 unregistered 有 1 条带 ref 明细；当前 81 份日志重算为 18/17。

## 12. 边界

只读审计：未改源码/配置/库，未提交。所有结论附源码行号或日志行号；无法确证者已标注 D。
