# P0-B.5 设计评审：主动表达的证据引用契约

> 类型：**只读审查 + 设计建议**（未改代码、未改库、未提交）
> 基线 commit：`354adbe`
> 取证：源码全量检索、只读 SQL、`app_data/logs`
> 证据等级：**A**=源码+数据确证；**B**=源码可证；**C**=仅日志；**D**=证据不足
>
> **重要更正**：本报告推翻了 P0-B.4 §3.2 的一个假设——`source/633` 与 `chat/633` **不是同一条消息**（见 §2）。因此"把 source 映射成 chat"这种修法不仅不彻底，**会映射到错误的证据**。

---

## 一、当前 ref 的全量清单（谁生产、谁消费、活多久）

| 前缀 | 生产者（示例） | 消费者 | 作用域 / 生命周期 | 是否稳定 |
|---|---|---|---|---|
| `chat/<turn>` | `cognitivecontext.cpp:1256/1267/1513`…（近期历史、检索） | 表达 claim 校验、投影、前台 | **持久**（chat_history.id） | 稳定 |
| `reply/<turn>` | `llmservice.cpp:6095`（仅 tool 检索的 assistant 项） | 表达 claim 校验 | 持久 | 稳定，但只在检索路径生成 |
| `source/<id>` | `memorymanager.cpp:2024`（understanding 的 `evidence_ref`）、`matterstore.cpp:190` | 表达 claim 校验（经 `registerActionEvidence`） | 持久（cognitive_source.id） | 稳定 |
| `ref:<n>` | `llmservice.cpp:1402`（CURRENT_UNDERSTANDING 目录序号） | 模型引用、前台 `consult` | **单次请求内有效** | **不稳定**（每次重排） |
| `activity/<id>` | `activityref.h:44`、`memorymanager.cpp:8178` 等 | 投影、活动动作 | 持久 | 稳定 |
| `artifact_ref`（值形态） | `activityref.h`、活动产物 | 表达 claim（ArtifactResult） | 持久 | 稳定 |
| `wake/<id>` | `cognitiveorigin.h:55`、`projection:900` | 主动表达来源、投影 | 持久（open_wake.id） | 稳定 |
| `reflection/<turn>` / `concern/<turn>` | `cognitiveorigin.h:52-53`、`privatereflection.cpp:130` | 回顾/关注来源 | 持久 | 稳定 |
| `reminder/<id>` | `cognitivecontext.cpp:1218`、`projection:810` | 投影 | 持久 | 稳定 |
| `thought/<id>` | `actionorigin.h:95`、`activityref.h:45` | 活动动作 | 持久 | 稳定 |
| `raw/<event-id>` | `cognitivecontext.cpp:1410`、`promptassembler.cpp:276` | 投影/证据 | 持久（raw_events） | 稳定 |
| `episodic/` `summary/` `interaction_summary/` `claim/` `profile/` `relationship/` `chunk/` `recent_group/` `tool/` | `promptassembler.cpp:105-182`、`cognitivecontext.cpp:1521-1531`、`memoryevidence.cpp:130` | 检索证据块 | 多为持久，`tool/` 随结果 | 混合 |

**结构性问题**：13+ 种前缀各自定义，**没有一张集中登记表**；校验侧只做"字符串是否在台账里"，不区分种类。

---

## 二、同号不同物：`source/633` vs `chat/633`（A 级，推翻 P0-B.4 假设）

只读 SQL：

| 引用 | 实际指向 |
|---|---|
| `cognitive_source.id=633` | `event=bac36b6d…` → `chat_history.id=**991**`，内容"吃了哦 中午吃的蒸蛋，米饭和麻婆豆腐"（reported 2026-12-11T08:38:59Z） |
| `chat_history.id=633` | `event=65f299f6…`，内容"茉子的小舌头和口水也是甜甜的呢…"（另一天的旧消息） |

**结论**：

1. `source/633` 与 `chat/633` 指向**两条完全不同的消息**；
2. 真正的别名关系是 `source.id → event → chat_history.cognitive_event → chat_history.id`，**不是同号相等**；
3. 模型在 18:55 那次写的 `chat/633`，落在了一条**真实存在、但既不在近期历史、也不在表达台账**的旧消息上；
4. 因此"把 source/<id> 自动映射成 chat/<id>"会**静默指向错误证据**——这比拒绝更危险。

这也说明 P0-B.4 的"命名空间改写"说法只对了一半：模型确实从 `source/633` 取了数字，但它落到的是**另一条证据**。

---

## 三、三层模型与现状的对应

### 第一层：Evidence Identity（是谁）

现状已有雏形但**没有统一使用**：

- `EvidenceIdentity::stableKey()` / `displayRef()`（`cognitivecontext.cpp:186-204`）把 `(ref, sourceKind, version, facet)` 正规化；
- `evidenceIdentityForRef()`（`:205`）是唯一的正规化入口；
- **但表达台账（`registerActionEvidence`）绕过了它**，直接 `evidence.insert(ref, {})`（`llmservice.cpp:378`）。

结果：同一个底层消息，在投影里是 `EvidenceIdentity`，在表达台账里是一个裸字符串。**身份层存在，只是没被接进表达链。**

### 第二层：Evidence Metadata（是什么）

现状：**表达台账为空对象**（`llmservice.cpp:373-379`）。

已有的元数据只在别处：`m_run.evidence`（前台，`llmservice.cpp:1166-1192` 带 `speaker_role`/`scope`）、`ConversationLookups::record`（`:6088-6104` 带 `speaker_role`/`action_ref`）。
表达链一个都没继承。

### 第三层：Evidence Authority（能不能说）

现状：把三件事压进一个字符串存在性检查 + 一个 `speaker_role` 判断：

```
evidence.contains(ref)                          → 存在性
origin.value("speaker_role") != "assistant"     → 权威性（且台账里恒为空 → 恒失败）
```

`ActionPolicy::purposeForClaimType` 另有一张"claim 类型 → EvidencePurpose"的映射，但它只用于**类型合法性**，不判断"这条证据能否支撑这句话"。

**结论**：三层现在是混在一起的：身份用裸字符串，元数据缺失，权威性靠一个字段兜底。

---

## 四、表达台账所需的最小元数据（建议，不是实现）

只列**当前消费者真实需要**的字段，避免过度设计：

| 字段 | 谁需要 | 为什么 |
|---|---|---|
| `ref_kind` | 校验、诊断 | 区分 `chat` / `reply` / `source` / `ref` / `activity`…，禁止跨类相等 |
| `stable_key` | 去重、跨路径关联 | 复用现成 `EvidenceIdentity::stableKey()`，避免另造一套 |
| `speaker_role` | `AssistantExpression` 校验 | 现在恒空导致 22 次误拒 |
| `source_kind` | claim 类型映射 | 与 `ActionPolicy::purposeForClaimType` 对齐 |
| `facet` | 同一底层证据的多视图（quote / summary / self_report） | 现在靠调用点隐式区分 |
| `scope`（可见性） | 群聊/私聊、盲区 | 表达侧现在无法自查可见性 |
| `request_handle`（如 `ref:21`） | 仅单次请求内引用 | 明确标注"不稳定"，不得持久化 |

**不建议**存：原始正文、完整消息、时间戳原文。台账只需要"能判断身份/来源/权限"的最小信息。

---

## 五、对未来证据类型的兼容性

未来会加入：图片、语音、主动观察、桌宠感知。当前设计能否承载？

| 要求 | 现状 | 缺口 |
|---|---|---|
| 新类型有稳定身份 | 需要新前缀 + 新数字空间 | 没有集中登记表，容易与既有数字空间撞号（`source/633` vs `chat/633` 已是实例） |
| 身份能映射到统一证据 | `EvidenceIdentity` 做了，但表达链没用 | 需要把表达链接进 `stableKey()` |
| 元数据可扩展 | 台账 value 是空对象 | 加上字段即可，结构上不冲突 |
| 权限/权威可分类型判定 | 只有一个 `speaker_role` 判断 | 需要按 claim 类型 + 证据类型两维判定 |
| 请求内句柄与持久身份分离 | `ref:<n>` 混在持久 ref 里 | 必须显式区分（建议 `<n>` 只在当次有效，且不得出现在 claim 的持久记录里） |

**设计建议（供评审，不是实现）**：

1. **一个身份键**：`<kind>/<id>`（+ 可选 `#facet`），所有子系统共用；数字空间按 kind 隔离，**跨 kind 永不相等**；
2. **一个解析器**：`resolve(ref) → EvidenceIdentity`，负责 `source.id → chat.turn` 这类**跨表映射**（通过 `cognitive_event`），而不是字符串替换；
3. **一个元数据载体**：台账 value 从 `{}` 升级为最小字段集（§四）；
4. **一个权限入口**：按 `(claim_type, ref_kind, speaker_role, scope)` 判定，而不是单字段。

---

## 六、逐项回应 P0-B.4 的修复建议

| P0-B.4 建议 | 本次评审结论 | 理由 |
|---|---|---|
| 补全 `registerActionEvidence` 元数据 | **可做，但先定字段语义** | 否则只是为通过校验而填 |
| `source` ↔ `chat` 映射 | **必须先设计契约** | §2 证明同号不同物，简单映射会指错证据 |
| 失败时记录 ref 明细 | **应优先做** | 纯观测，不改行为（22 次里只有 1 次有明细） |
| authority 缺失时跳过校验 | **明确反对** | 会把真正缺权限的证据放行 |
| 表达请求体落盘 | **暂不做** | 隐私与存储成本需单独评估 |

补充一条 P0-B.4 未提到的：**`ref:<n>` 不应进入持久 claim**。它是请求内序号，跨请求会指向别的条目。

---

## 七、四个审查问题的回答

**Q1：所有 ref 的生产者、消费者、生命周期？**
见 §一表格：13+ 前缀，生产者分散在 `cognitivecontext` / `memorymanager` / `llmservice` / `activityref` / `cognitiveorigin`；消费者只有两类——表达 claim 校验与投影/检索。生命周期分两种：持久（绑定库 id）与请求内（`ref:<n>`），**当前没有区分标注**。

**Q2：哪些 ref 实际指向同一条底层证据？**
- `source.id` 与 `chat.turn` **可能同源但不同号**，映射必须经 `cognitive_event`（§二，A 级）；
- `reply/<turn>` 与 `chat/<turn>` 同号但指向**同一 turn 的不同侧**（assistant 回复 vs 用户输入）；
- `ref:<n>` 与任何持久 ref 都**不是**同一物，只是当次目录的指针；
- 其余前缀（wake/reflection/concern/activity/reminder/thought/raw）各自独立，未见跨前缀同源证据。

**Q3：表达台账最小元数据？**
§四的 7 个字段；核心是 `ref_kind` + `stable_key` + `speaker_role`，其余按需。

**Q4：如何兼容未来图片/语音/主动观察？**
靠"统一身份 + 解析器 + 元数据载体 + 权限入口"四件套（§五）。**关键是数字空间按 kind 隔离**，否则新类型加入时会继续撞号。

---

## 八、哪些是局部缺陷、哪些是基础契约

| 类别 | 项 | 性质 |
|---|---|---|
| 局部缺陷 | 台账 value 空对象 → `authority_mismatch` 22 次 | 可单独修，不影响架构 |
| 局部缺陷 | 失败日志缺 ref 明细 | 纯观测 |
| 基础契约 | ref 身份与数字空间隔离（跨 kind 不相等） | 需要评审后落地 |
| 基础契约 | `source ↔ chat` 的解析规则（经 `cognitive_event`） | 需要评审后落地 |
| 基础契约 | `ref:<n>` 的请求内语义标注 | 需要评审后落地 |
| 基础契约 | 权限判定入口从单字段升级为多维 | 需要评审后落地 |

---

## 九、未知项（不推测）

1. 模型为何选中 `/633` 这个数字：是取了 `source/633` 的号，还是别处见过 `chat/633`——请求体不落盘，无法确证（D）。
2. 其余 21 次 `unregistered` 引用了哪些 ref——无明细（D）。
3. `stableKey()` 是否覆盖所有前缀（`tool/`、`chunk/` 等新类型未验证）（D）。
4. 图片/语音证据若以后进入表达链，`EvidencePurpose` 枚举是否需要扩展——需另一轮（D）。

---

## 十、边界

只读：未改代码、未改库、未提交。所有映射关系均以只读 SQL 与源码为准。
