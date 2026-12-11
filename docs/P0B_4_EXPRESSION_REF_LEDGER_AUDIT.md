# P0-B.4 只读审计：主动表达的 ref 台账（注册 / 引用 / 校验）

> 类型：**只读审计**（未改代码、未改配置、未改日志、未提交）
> 基线 commit：`354adbe`
> 数据：`app_data/logs/`（83 份）、`QianDaoMoZi_memory.db`（只读）
> 证据等级：**A**=源码+数据共同确证；**B**=源码可证；**C**=仅日志现象；**D**=证据不足

---

## 1. 台账的完整链路

```
① 台账建立（llmservice.cpp:2019-2055，startProactiveExpression 内）
   cognitiveSnapshotMessage(..., &evidence, ...)       // 快照域
   registerActionEvidence(evidence, activities,  "artifact_ref",  "draft")     :2040
   registerActionEvidence(evidence, matter,      "evidence_ref",  "quote")     :2052
   registerActionEvidence(evidence, selfReport,  "evidence_ref",  "quote")     :2053
   registerActionEvidence(evidence, intent.evidence, "activity_ref", "draft")  :2243

② 登记实现（llmservice.cpp:373-379）
   const auto ref = row.value(refKey).toString();
   if (!ref.isEmpty() && !row.value(textKey).toString().trimmed().isEmpty())
       evidence.insert(ref, QJsonObject{});       // ← 只登记"名字"，value 是空对象

③ 模型输出（expression 输出契约）
   action_claims[{id,type,text,refs,core}]，refs 要求"引用本轮可见资料编号"

④ 校验（llmservice.cpp:282-327，normalizedProactiveClaims）
   if (!evidence.contains(ref))                     → expression_ref_unregistered        :297-302
   if (origin.contains("state_ref") && purpose!=CurrentState) → purpose_mismatch         :305-308
   stableRef = origin.state_ref ?? origin.action_ref ?? ref                              :309
   if (purpose==AssistantExpression && origin.speaker_role!="assistant") → authority_mismatch  :314-318
```

另一条会写入元数据的路径是 `ConversationLookups::record`（`:6088-6104`），它会给 `reply/<turn>` 补 `speaker_role=assistant`、给 `chat/<turn>` 补 `action_ref`。**但这条只在前台 tool 检索时写，主动表达的台账不走它。**

---

## 2. 缺陷一：登记的是空对象（A 级）

`registerActionEvidence` 把 ref 名登记进去，**value 恒为空 QJsonObject**（`:378`）。

后果链条：

| 校验 | 空对象时的结果 |
|---|---|
| `evidence.contains(ref)` | 能过（只要名字登记了） |
| `origin.contains("state_ref")` | false → 跳过 purpose 检查 |
| `stableRef` | 为空 → 回退成 `ref` 本身 |
| `speaker_role != "assistant"` | **恒成立** → 任何 `assistant_expression` 类 claim 必然被判 `expression_ref_authority_mismatch` |

日志侧对得上：`expression_ref_authority_mismatch` 在日志中出现 **22 次**，横跨 12/07–12/10 多个请求（例：`logs_20261206_120953:35866`、`logs_20261210_110845:6098`、`:7373`、`logs_20261210_120858:13132`）。

**这不是模型的问题**：台账没有登记 authority，模型无论怎么引都会被判不匹配。

---

## 3. 缺陷二：ref 命名空间不一致（A 级）

### 3.1 唯一一条带 ref 明细的失败

全库日志中 `unresolved claim` 只有 **1 行**（其余 21 次 `expression_ref_unregistered` 没有 ref 明细，属 D 级）：

```
2026-12-11T18:55:51.887 [ProactiveExpression] unresolved claim ordinal= 0 ref= "chat/633"
→ state=failed error=expression_ref_unregistered
```

### 3.2 逐项核对（只读 SQL + 同请求日志）

| 检查 | 结果 |
|---|---|
| `chat_history` 是否有 id=633 | **有**（`select count(*) … where id=633` = 1；id 范围 2–994） |
| 该 turn 内容 | 与"中午吃蒸蛋/米饭/麻婆豆腐"相关，是真实消息 |
| 是否在本次"近期历史"里 | **不在**（近期 id ≈ 985–994；633 是约 360 轮之前） |
| 同请求的 CURRENT_UNDERSTANDING 是否含 `source/633` | **含**：`[Cognition] context … source/version=("635/635","633/633",…)`，m629.3 的 `evidence_ref = source/633` |
| 台账登记的是哪个句柄 | `source/633`（来自 `registerActionEvidence(matter, "evidence_ref", …)`） |

**判断**：模型看到的是 `source/633`，写出的却是 `chat/633`。这不是编造——`chat/633` 是真实消息，但它**从未出现在本次可引用台账或近期历史中**，所以被拒。

**根因**：`currentUnderstanding` 给模型的句柄是 `source/<source_id>`，而 claim 的 refs 期望的是"资料编号"（`chat/<turn>` / `reply/<turn>` / `ref:<n>`）。**两套命名空间没有对齐说明**，模型按字面把 `source/` 改写成 `chat/`。

### 3.3 命名空间清单（源码枚举）

| 句柄 | 生产者 | 是否进表达台账 |
|---|---|---|
| `source/<id>` | `memorymanager.cpp:2024`（understanding 的 evidence_ref） | 是（:2052） |
| `chat/<turn>` | 近期历史 / 检索 | 仅当历史被登记时；本次未登记 |
| `reply/<turn>` | 只在前台 tool 检索（:6095） | 否 |
| `ref:<n>` | CURRENT_UNDERSTANDING 目录序号（:1402） | 否（表达入口未登记） |
| `artifact_ref` / `activity_ref` | 活动/成果 | 是（:2040/:2243） |

---

## 4. 缺陷三：观测缺口（C/D 级）

| 缺口 | 影响 |
|---|---|
| 主动表达的完整请求体**不落盘**（`[LLM][debug] messages:` 只对前台） | 无法确证模型当时看到了哪些 ref |
| `unresolved claim` 只有 1 行，其余 21 次无 ref 明细 | 其余失败的具体引用无法追溯（D） |
| 台账内容本身不落盘 | 无法复现"这次到底登记了哪些 ref" |
| `authority_mismatch` 无 ref 明细 | 无法区分"引用错"与"台账缺 authority"（本次靠源码定性） |

---

## 5. 统计数据

| 指标 | 次数 |
|---|---|
| `expression_ref_unregistered`（日志出现） | **22** |
| ├ 带 ref 明细（`unresolved claim`） | **1**（`chat/633`） |
| └ 无明细 | 21（D） |
| `expression_ref_authority_mismatch` | **22** |
| `expression_ref_purpose_mismatch` / `not_action_evidence` / `invalid_action_claims` / `missing_refs` | **0** |

---

## 6. 与 P0-B.3 的关系

P0-B.3 的 7 次 `contact_plan_missing / invalid_origin_json` 全部以表达失败为前置；本次审计把那个"表达失败"的具体成因推进了一层：

| wake | 表达失败原因 | 本次能否定性 |
|---|---|---|
| 49 / 69 / 90 / 120 | `expression_ref_unregistered` | 120 已定性为 `source/633 → chat/633` 命名空间错配；其余 3 次无明细（D） |
| 70 / 75 | `expression_declined`（模型选 defer/close） | 属自主选择，不是缺陷 |
| 108 | `expression_ref_authority_mismatch` | **已定性为台账缺 authority**（§2） |

---

## 7. 最小修复建议（未实施）

| 优先级 | 建议 | 说明 | 风险 |
|---|---|---|---|
| P1 | `registerActionEvidence` 登记真实元数据，而不是空对象 | 至少要能回答"这个 ref 的 speaker_role / state_ref / action_ref 是什么" | 低。纯台账补全，不改发送行为 |
| P1 | 明确 refs 的命名空间：要么让台账同时登记 `source/<id>` 与它对应的 `chat/<turn>`，要么在契约里禁止跨命名空间书写 | 本次 1/1 可复现的失败即此原因 | 中。涉及提示词或映射层 |
| P2 | 表达失败时把 `ref` 明细写进日志（现在 22 次里只有 1 次有） | 纯观测 | 低 |
| P2 | `authority_mismatch` 的判定改为"台账有 authority 才校验" | 否则永远判失败 | 低；但会放宽一条校验，需评审 |
| P3 | 主动表达请求体落盘（可脱敏、可限流） | 否则永远无法复现 | 体积与隐私需评估 |

**不建议**：放宽 claim coverage、改发送预算、动 quiet_hours。

---

## 8. 需要新增的测试

| 用例 | 断言 |
|---|---|
| 台账登记后 `evidence[ref]` 含 `speaker_role`/`action_ref` | 不再是空对象 |
| `assistant_expression` claim 引用台账 ref | 通过，而非 authority_mismatch |
| 引用 `source/<id>` 与 `chat/<turn>` 两种写法 | 明确各自被接受或被拒（锁定契约） |
| 引用真实但未登记的 `chat/<turn>` | 报 `expression_ref_unregistered` 并带 ref 明细 |
| 引用不存在的 `chat/999999` | 同样被拒，日志带明细 |
| 同一 ref 两种命名空间并存 | 不产生"同一事实两种句柄"的歧义 |

---

## 9. 未知项（不做推测）

1. 另外 21 次 `expression_ref_unregistered` 具体引用了什么 —— 无明细（D）。
2. 模型是否会稳定地把 `source/<id>` 写成 `chat/<id>`，还是这一次的偶然 —— 样本只有 1 条（D）。
3. 表达台账是否应该包含近期历史（`chat/<turn>`）—— 当前实现不含，是否为设计意图未知（D）。
4. `ref:<n>` 目录句柄为何不进表达台账 —— 需读 `currentUnderstanding` 的 keys 传递路径（本次未展开）。

---

## 10. 边界声明

本次只读：未改代码/配置/日志，未重跑主动链路，未提交。所有 ref 与 ID 均来自日志与只读 SQL。
