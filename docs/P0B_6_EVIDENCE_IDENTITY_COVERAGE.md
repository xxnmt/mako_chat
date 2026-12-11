# P0-B.6 只读审计：`EvidenceIdentity` 的覆盖矩阵

> 类型：**只读审计**（未改代码、未改库、未提交）
> 基线 commit：`354adbe`
> 取证：全量源码检索 + 只读 SQL
> 证据等级：**A**=源码+数据确证；**B**=源码可证；**C**=仅日志；**D**=证据不足
>
> 目的：不是重建身份体系，而是回答——**已有的 `EvidenceIdentity` 到底覆盖了什么，谁在用，谁在绕。**

---

## 1. `EvidenceIdentity` 目前支持哪些证据类型（B 级）

入口：`cognitivecontext.cpp:205-287 evidenceIdentityForRef()`。

| 输入 ref | 规范化结果 | 说明 |
|---|---|---|
| `current_input` | `current_input` + facet `user_statement` | 特例 |
| `reply/<turn>` | `chat/<turn>` + facet `assistant_expression` | **别名折叠**（同一行的 assistant 面） |
| `chat/<turn>:assistant` / `:user` | `chat/<turn>` + 对应 facet | 面区分 |
| `revision/<matter>/<version>` | `matter/<matter>@<version>` | 版本化事项 |
| `matter/<matter>` | 原样 | |
| `episode/` → `episodic/`；`interaction/` → `interaction_summary/`；`long_summary/` → `summary/` | 前缀重写 | 旧名兼容 |
| `source/` `reflection/` `concern/` `thought/` `activity/` `wake/` `reminder/` `claim/` `profile/` `raw/` `relationship/` `delivery/` `receipt/` | **原样保留**（在排除列表里） | 只做字符串规范化 |
| 其它未知前缀 + 有 `sourceKindHint` | 采用 hint | 兜底 |

**关键结论**：`evidenceIdentityForRef` 是**纯字符串正规化**，**没有任何数据库解析**。它能把 `reply/N` 折叠成 `chat/N#assistant`，但**不能**把 `source/633` 解析到 `chat/991`。

`stableKey()` = `sourceKind|ref[@version][#facet]`（`cognitivecontext.cpp:186-191`），因此 `source/633` 与 `chat/991` 的 stableKey **不同**——它们是"两条身份"，尽管底层是同一事件。

---

## 2. 接入矩阵

| 模块 | 是否用 `EvidenceIdentity` | 实际情况 | 证据 |
|---|---|---|---|
| `cognitivecontext`（上下文构建/摄取） | ✅ 完整 | 38 处构造身份，统一写入 `CognitiveEvidence.identity` | `cognitivecontext.cpp:661-1130` |
| `cognitiveprojection`（投影/去重/预算） | ✅ 完整 | 12 处构造，全部去重与引用走 `stableKey()` | `cognitiveprojection.cpp:775-…` |
| `llmservice` 前台证据（`m_run.evidence`） | ⚠️ 部分 | 自建 `ref → metadata` map（含 `speaker_role`），identity 只用于**诊断报告** | `llmservice.cpp:1166-1192`、`:1606-1614`（仅报告） |
| `llmservice` 前台 tool 结果（`ConversationLookups`） | ⚠️ 部分 | 自建 `reply/`／`chat/` 映射与 `speaker_role` | `llmservice.cpp:6088-6104` |
| **`llmservice` 主动表达台账**（`registerActionEvidence`） | ❌ **完全绕过** | `evidence.insert(ref, QJsonObject{})`，无身份、无元数据 | `llmservice.cpp:373-379`、`:2040/2052/2053/2243` |
| **`ActionPolicy::EvidenceReader`**（claim 核验） | ❌ **独立一套** | 按前缀自建 DB 读取器，自己做可见性/敏感性/时序判断 | `actionpolicy.cpp:323-560` |
| `promptassembler`（检索证据块） | ❌ 独立 | 自行拼 `raw/`、`chat/`、`reply/`、`claim/`、`summary/`、`episodic/`、`profile/`、`relationship/` | `promptassembler.cpp:105-462` |
| `memoryevidence`（片段的证据行） | ❌ 独立 | `chunk/<id>` | `memoryevidence.cpp:130` |
| `MemoryOutputGuard` | — 不涉及 | 50 行，只处理输出文本与隐私，不碰 ref | `memoryoutputguard.cpp` 全文 |
| `privatereflection`（contact 落库） | 间接 | 通过 `ActionPolicy` 判定，自己不解析 ref | `privatereflection.cpp:1095/1445` |

**矩阵结论**：`EvidenceIdentity` 只覆盖 **构建 + 投影** 两段；**决策/核验/表达**三段各自维护 ref 语义。这正是"身份体系存在但未贯通"的具体形态。

---

## 3. 绕过清单：系统里同时存在 4 套 ref 语义

| # | 语义层 | 位置 | 依据 | 是否查库 |
|---|---|---|---|---|
| 1 | `EvidenceIdentity` | `cognitivecontext.cpp:205` | 前缀/facet/version 规范化 | ❌ |
| 2 | `ActionPolicy::EvidenceReader` | `actionpolicy.cpp:323-560` | 前缀分派 → 各自 SQL | ✅ |
| 3 | 前台 `m_run.evidence` | `llmservice.cpp:1166-1192` | 注册时写 metadata | 部分 |
| 4 | 表达台账 `registerActionEvidence` | `llmservice.cpp:373-379` | 只登记名字 | ❌ |

四套之间没有共同的键：`stableKey` 只在 1 内部使用；2 用裸 ref 字符串；3 用 `ref:N`／`chat/N`；4 用裸 ref。

---

## 4. 可解析 vs 仅展示（B 级）

| ref 家族 | 有 DB 解析器吗 | 谁在解析 | 备注 |
|---|---|---|---|
| `chat/<turn>` | ✅ | ActionPolicy `chatRef` | |
| `reply/<turn>` | ✅（折叠后等价 chat assistant 面） | Identity + ActionPolicy | |
| `source/<id>` | ✅ | ActionPolicy `readOwnerSourceRef` | 与 chat 无映射 |
| `raw_event/<id>` | ✅ | ActionPolicy `:389/735/1217` | **前缀名与上游不一致，见 §5.1** |
| `reflection/<turn>` / `wake/<id>` / `matter|revision/` | ✅ | ActionPolicy `readInternalStateRef` | |
| `delivery/<key>` | ✅ | ActionPolicy `readExecutionRef` | |
| `activity/` `thought/` | ✅ | `ActivityRef::parse` | |
| `ref:<n>` | ❌ | 仅目录序号 | **请求内临时句柄** |
| `claim/` `summary/` `episodic/` `interaction_summary/` `profile/` `relationship/` `tool/` `chunk/` `artifact_ref` | ❌（无统一解析器） | 各自模块 | 仅作为展示/检索名称 |

---

## 5. 逐项缺口

### 5.1 `raw/` vs `raw_event/`：同一张表，两个名字（A/B 级）

| 生产 | 消费 |
|---|---|
| `cognitivecontext.cpp:1410`、`promptassembler.cpp:276`、`memorymanager.cpp:1280` → **`raw/<id>`** | `actionpolicy.cpp:389/735/1217` 只认 **`raw_event/<id>`** |

模型在 prompt 里看到的是 `raw/<id>`，若把它写进 claim，`ActionPolicy` 会判 `invalid_ref`。**这是与 `source`/`chat` 同类的命名空间错配，且尚未被任何日志证实发生过**（C 级：潜在）。

### 5.2 `source/633` ↔ `chat/991` 无法互相解析（A 级，已在 P0-B.5 证明）

身份层的 stableKey 不同；ActionPolicy 也分别读，不做跨表映射。

### 5.3 `ref:<n>` 生命周期未隔离（B 级）

`llmservice.cpp:1402` 每次请求重新编号；若写进持久 claim，下次请求会指到别处。

### 5.4 新前缀未纳入身份（B 级）

`tool/`、`chunk/`、`artifact/`、`delivery/`、`receipt/` 在 `evidenceIdentityForRef` 里既无特判也未在排除列表——会原样保留，`kindPrefixOf()` 取其前缀作为 `sourceKind`。**能生成 key，但没有对应的解析语义**。

### 5.5 表达台账不继承任何元数据（A 级，已在 P0-B.4 证明）

---

## 6. 五个审查问题的回答

**Q1：`EvidenceIdentity` 支持哪些证据类型？**
支持"字符串层面"的全部前缀（见 §1），但只对 `reply↔chat`、`revision↔matter`、三个旧名做了**语义折叠**；其余只是保留原文。

**Q2：哪些认知入口已经使用它？**
仅 `cognitivecontext`（构建/摄取）与 `cognitiveprojection`（投影）。见 §2 矩阵。

**Q3：哪些入口仍使用独立 ref 台账？**
`ActionPolicy::EvidenceReader`、前台 `m_run.evidence`、`ConversationLookups`、`promptassembler`、`memoryevidence`、以及**主动表达台账**。

**Q4：哪些引用可解析、哪些只能作展示名？**
见 §4：可解析的只有 `chat/reply/source/raw_event/reflection/wake/matter/revision/delivery/activity/thought`；`ref:<n>` 与 `claim/summary/episodic/interaction_summary/profile/relationship/tool/chunk/artifact` 只有展示语义。

**Q5：是否存在其他模块也在绕过？**
是。§2 矩阵中标记 ❌ 的 6 个模块均绕过；其中 `ActionPolicy` 与表达台账是**两套完全独立的判定**，最需要收敛。

---

## 7. 建议的收敛顺序（只建议，不实现）

| 顺序 | 动作 | 为什么先做 |
|---|---|---|
| 1 | 让表达台账复用 `evidenceIdentityForRef` + `stableKey`（不新建体系） | 成本最低、直接消掉 22 次误拒的一半根因 |
| 2 | 统一 `raw/` 与 `raw_event/` 命名（择一并兼容旧名） | 与 §5.1 同类缺陷，改动面小 |
| 3 | 明确 `ref:<n>` 只活在请求内（不进持久 claim） | 防止跨请求误指 |
| 4 | 给 `source/` 增加"经 `cognitive_event` 解析到 chat turn"的能力 | 需要设计，但这是"同一经历两种句柄"的唯一正解 |
| 5 | 逐步把 `ActionPolicy::EvidenceReader` 的 ref 解析迁到同一解析器 | 影响面最大，放最后 |

**明确不做**：新建全局证据库、迁移历史 claim、改写历史 ref、按数字自动跨命名空间映射、因缺元数据跳过权限、放宽表达校验、接入新证据类型。

---

## 8. 未知项（D）

1. `raw/<id>` 是否真的被模型写进 claim（日志无样本）。
2. `tool/`、`chunk/` 的 `sourceKind` 在去重时是否会与其它前缀混淆。
3. `evidenceIdentityForMatter` 与 `revision/` 的版本语义是否完全一致（未逐用例验证）。
4. 前台 `m_run.evidence` 的 metadata 与 ActionPolicy 判定之间的字段是否一致（未逐字段比对）。

---

## 9. 边界

只读审计：未改代码/配置/库，未提交。所有结论基于 `354adbe` 的源码与只读查询。
