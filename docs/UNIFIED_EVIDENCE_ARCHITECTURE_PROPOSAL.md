# 统一证据体系 · 完整架构研究与提案（只读）

> 性质：**架构研究 + 提案**。只读调查；不含类名、函数签名、SQL 实现方案，不决定服务数量；不实施迁移。
> 依据：`P0B_3`–`P0B_6`、`PROACTIVE_EVIDENCE_CHAIN_AUDIT`（已提交）、`UNIFIED_EVIDENCE_ARCHITECTURE_REVIEW`（已提交，评审输入稿）
> 基线：`c33a545`；数据库只读统计（`user_version=33`）
> 标注：**【已证】**=源码或只读数据确证；**【提案】**=本轮架构主张；**【待验】**=证据不足，需专项验证

---

## 0. 这份研究要回答什么

不是"怎么统一几张记忆表"，而是：

> **一个具有持续认知能力的角色，如何从经历中形成认识、关联不同认识、修正自己的理解、保留过去的认知过程，并按当前情境决定能使用与表达什么？**

证据统一是实现它的基础条件，不是目标本身。

---

## 1. 阶段 A：L0 / L1 边界——什么才算茉子的认知内容

### 1.1 现有载体的实际规模（只读）

| 表 | 行数 | 语义归类 |
|---|---|---|
| `raw_events` | 29,352 | 原始经历（平台消息/事件） |
| `chat_history` | 958 | 原始经历（用户发言 + 助手回复，一轮） |
| `person_identities` / `persons` | 548 / 77 | 主体身份（不是"她知道的事"） |
| `matter_revision` | 890 | 事项的版本化认识 |
| `memory_claims` | 13,839 | 关于人/事的断言（active 8,416 / quarantine 5,423） |
| `episodic_memory` | 119 | 情节摘要 |
| `long_term_summary` | 67 | 长期摘要 |
| `private_reflection` | 421 | 反思（含状态机） |
| `reflection_change` | 134 | 反思修订链（resolve 75 / revise 59） |
| `reflection_contact` | 269 | 主动联系的意图与结果 |
| `concern_resolution` / `concern_revision` | 82 / 163 | 关注的了结与修订快照 |
| `internal_activity` | 3 | 活动（念头/产物） |
| `action_proposal` / `action_outbox` | 38 / 26 | 行动提案与投递状态 |
| `open_wake` / `attention_event` | 122 / 15,796 | 调度与注意力运行状态 |
| `delivery_ledger` | 1,397 | 投递结果 |

### 1.2 判据【提案】

> **一条记录是否属于 L1，取决于它能否被陈述为"茉子知道 / 她这么理解 X"。**

- 能：`matter_revision`（她这么理解这件事）、`private_reflection`（她的思考）、`reflection_contact`（她想做什么/做了什么判断）、`concern_resolution`（她决定了结这条关注）、`memory_claims`（她持有的断言）、`episodic_memory` / `long_term_summary`（她记得的概括）；
- **不能**：`open_wake`（何时再醒）、`action_proposal` / `action_outbox` / `delivery_ledger`（行动与投递状态）、`attention_event`（运行日志）。

### 1.3 结论【提案】

L1 内部再分两类，**不引入第三层**：

| 子类 | 定义 | 载体 |
|---|---|---|
| **L1-内容** | 可被引用、可被修正的认知陈述 | matter_revision、memory_claims、episodic_memory、long_term_summary |
| **L1-过程** | 形成认知的过程记录（思考、关注、了结） | private_reflection、reflection_contact、concern_resolution/concern_revision |

行动与运行状态（wake/proposal/outbox/delivery/attention）**不属于证据体系**，只作为"访问凭据"引用的外部对象。

---

## 2. 阶段 B：record / relation / stance

### 2.1 现状（已证）

| 概念 | 现有支撑 | 缺口 |
|---|---|---|
| **record**（某时刻的结论） | `matter_revision`：append-only、PK(matter,version)、每行单 `source`、`semantics.certainty` | 无 parent/reason 列（已核：不存在任何关系列） |
| **relation**（这结论改变了哪条、为什么） | 仅反思/关注有：`reflection_change(turn,prior_turn,action)` 134 行（resolve/revise）、`concern_resolution(turn,prior_turn,action,kind)` 82 行、`concern_revision(...,note_before,note_after)` 163 行 | **matter 完全没有关系链**；关系类型只有 resolve/revise 两种 |
| **stance**（她现在怎么看） | 隐含 = 每个 matter 的最新 revision（`matterHeads` 取 pos=1） | 无独立对象；无法表达"她对同一件事在不同情境下的不同认识"；无"最近复核时间" |

### 2.2 提案【提案】

1. **record 保持追加**：一条 record 一旦写入，其"结论 + 来源 + 当时的 certainty"不可改；
2. **relation 显式化**：至少支持 `support / derive / refine / supersede / correct / contradict / confirm / retract` 八类，带被指向记录与理由；
3. **stance 不是 latest 指针**：stance 是"按（主题 × 情境）聚合出的当前结论集合"，可有多条（例如对主人 vs 对群友、对"最近"vs 对"长期"），每条带：当前 certainty、最近复核时间、支撑它的 record 集合。

> 这条直接回应评审问题：`latest` 只是"某主题下最新的一条 record"，不等于"她现在完整的认识"。

### 2.3 待验【待验】

- stance 的"情境"维度用什么界定（受众？渠道？时间窗？）；
- 八类 relation 是否足够（是否需要"合并"、"拆分"）；
- 同一 record 是否可能同时支撑多条 stance。

---

## 3. 阶段 C：来源关系——她怎么从经历形成认识

### 3.1 现状：系统里同时存在**四种来源写法**（已证）

| # | 写法 | 载体 | 实例 |
|---|---|---|---|
| 1 | **显式类型化列** | `action_proposal`：`origin_kind` + `origin_ref` + `origin_version` + `run_id` + `scope` + `context_epoch` | 38 行 |
| 2 | **单值外键** | `matter_revision.source` → `cognitive_source.id` | 890 行 |
| 3 | **无命名空间的裸数字（会撞号）** | `reflection_basis.source`、`episodic_memory.source_ids` | 10,431 / 119 行 |
| 4 | **文本 ref 字符串** | `reflection_contact.claims_json`（含 `refs`） | 207 行 |
| 5 | **声明了但从未填充** | `reflection_contact.basis_type` / `basis_refs` | 269 行全为 NULL |

### 3.2 关键数据缺陷：裸数字的真实后果（已证）

对 `reflection_basis.source` 做双向验证：

| 校验 | 结果 |
|---|---|
| 命中 `chat_history.id` | **10,431 / 10,431（100%）** |
| 命中 `cognitive_source.id` | 6,976 / 10,431（67%） |
| 两张表都不命中 | 0 |

两个 id 空间都是自增整数且高度重叠，因此**该列 67% 的值"看起来也像" cognitive_source id**。也就是说：**数据库内部本身就没有命名空间纪律**，这不只是代码里 ref 字符串的问题。

### 3.3 提案【提案】

1. 每个来源引用必须带 **kind + id（+ version / facet）**，裸数字不得作为来源；
2. 来源是**集合**而非单值：`reflection_basis` 平均 26.6 条/反思（10,431 / 392）说明多来源是常态，单来源是例外；
3. 允许 L1 → L1 的来源（认知记录派生认知记录），并允许"无直接来源"的推断，但必须记录产生依据与 certainty。

### 3.4 待验【待验】

- `memory_claims.source_event_ids`（13,839 行全填充）指向 `raw_events` 还是 `chat_history`？两者 id 空间同样重叠；
- `episodic_memory.source_ids` 抽样 id 同时命中两张表（已验证），需要明确语义；
- L1→L1 的派生关系目前完全没有载体（`matter_revision` 无关系列）。

---

## 4. 阶段 D：认知生命周期

### 4.1 现状（已证）

| 载体 | 生命周期形态 |
|---|---|
| `matter_revision` | append-only；旧版本不删（清理仅针对未提交 source） |
| `private_reflection` | **状态机**：consider 233 / resolved 143 / rest 43 / deferred 2；`resolved_kind`：answer 139 / dropped 4 |
| `concern_resolution` / `concern_revision` | 了结 + 修订快照（before/after） |
| `memory_claims` | 状态：active 8,416 / quarantine 5,423；另有 `valid_time_start/end` |
| `episodic_memory` | 有 `status`、`last_accessed`、`last_decay_at`（衰减） |
| `long_term_summary` | `is_dirty` 重建标记 |
| `open_wake` / `action_proposal` / `delivery_ledger` | 运行状态机（与证据无关） |
| 保留期 | `concern_retention_days = 2`（配置）；matter 无保留期 |

### 4.2 提案【提案】

每一种 L1 类型必须在契约里声明其**生命周期类别**：

| 类别 | 允许的操作 | 例子 |
|---|---|---|
| **A 追加式内容** | 只追加，不修改；当前认识由 stance 派生 | matter_revision、memory_claims（断言本身） |
| **B 状态机过程** | 状态可迁移，但**每次迁移必须留痕**（时间 + 迁移前后 + 理由） | private_reflection、concern、claim_status（active↔quarantine） |
| **C 可重建派生** | 允许重算覆盖，但必须记录"由哪些来源重算" | episodic_memory、long_term_summary |

### 4.3 待验【待验】

- B 类里"每次迁移是否真的留痕"：`private_reflection` 只有当前 state，**没有迁移历史表**；`concern_revision` 有 before/after，属例外；
- C 类重算时是否保留旧摘要（`is_dirty` 只表明需重建，未表明保留旧版本）。

---

## 5. 阶段 E：权限与表达

### 5.1 现状（已证，来自 P0-B.6 与主动会话审计）

| 判定 | 实现位置 |
|---|---|
| 目标授权 + 盲区 | 表达入口（`llmservice`）与快照构造器（两处） |
| 内容过滤 | `MemoryReadPolicy::allows` |
| 引用可见性 / 敏感性 / 时效 | `ActionPolicy` 各前缀读取器 |
| 语义充分性 | verifier（entailment + coverage） |
| 投递限额 / 目标 | `delivery_ledger` + 目标选择 |
| 「存在性」门 | 表达台账 `evidence.contains(ref)`（**不查库**） |

→ **5 层判定 + 1 道与它们无关的字符串门。**

### 5.2 提案【提案】：四种动作，四个问题

| 动作 | 判定目标 | 必要输入 | 输出 |
|---|---|---|---|
| read | 能否读取 | 入口、渠道会话、visibility、sensitivity、盲区 | 允许/拒绝 + 原因 |
| use | 能否作为判断依据 | authority、certainty、claim 类型、支撑关系、时效 | 允许/拒绝 + 原因 |
| express | 能否对**当前受众**表达 | 受众、说话人身份、隐私域、转述规则 | 允许/拒绝 + 原因 |
| deliver | 能否实际发送 | 行动计划、目标、渠道策略、限额、冷却 | 允许/拒绝 + 原因 |

不变式：**存在 ≠ 可见 ≠ 有权使用 ≠ 可以表达 ≠ 可以投递。**

### 5.3 边界【提案】

`deliver` 不归证据体系所有：它接收行动计划与投递策略作为输入，证据体系只提供授权依据与结论。

---

## 6. 阶段 F：证据身份与解析

### 6.1 现状（已证）

- 身份正规化只覆盖 `cognitivecontext` + `cognitiveprojection`（38 + 12 处）；
- 另有 **4 套 ref 语义**：身份层（字符串）、表达台账（裸名）、前台 map（部分元数据）、`ActionPolicy`（前缀 → SQL）；
- `source/633` ≠ `chat/633`（不同经历，已用 SQL 证明）；`raw/` 与 `raw_event/` 生产消费命名不一致；
- `ref:<n>` 是请求内序号。

### 6.2 提案【提案】

1. 身份 = `(level, kind, id, version, facet)`；**数字跨 kind 永不比较**；
2. 解析器负责跨表映射（`source → event → chat_history`），禁止字符串替换；
3. 解析失败必须区分三种：**不存在** / **存在但不可见** / **可见但无权使用**；
4. 请求内句柄（`ref:<n>`）不得进入持久记录。

---

## 7. 阶段 G：访问凭据

### 7.1 现有可用素材（已证）

| 素材 | 已含信息 |
|---|---|
| `action_proposal` | origin_kind/ref/version/run_id/scope/context_epoch + payload + claims + 三方 hash + verified_at |
| `reflection_contact` | claims_json / motivation_json / semantic_status / basis_*（空） |
| `cognitive_audit` | observation_attempt / answer_decision / commit_shape 等 |
| `delivery_ledger` / `action_outbox` | 投递状态与尝试次数 |

### 7.2 提案【提案】：一次证据访问的可审计记录

**决策部分（8 项）**：请求主体与入口；原始请求（具体引用 or 语义需求）；解析结果身份；来源映射链；使用的元数据；四种动作判定；各层拒绝原因（不合并）；规则版本。

**环境部分（6 项，本轮新增）**：入口与会话；受众；可见窗口（范围与来源）；策略版本；时间锚点；当时的 stance 快照。

### 7.3 三种失败必须分开

证据访问失败 / 表达失败 / 投递失败。`contact_plan_missing` 与 `expression_ref_unregistered` 相关但不可合并。

---

## 8. 阶段 H：历史兼容与迁移

### 8.1 现存的历史包袱（已证）

| 类型 | 规模 | 风险 |
|---|---|---|
| 裸数字来源（无 namespace） | `reflection_basis` 10,431；`episodic_memory` 119；`long_term_summary` 67 | **无法离线判定指向哪张表**（67% 撞号） |
| 文本 ref（`claims_json`） | 207 行 | 依赖前缀语义，跨 kind 同号会误指 |
| 空置的 provenance 列 | `reflection_contact.basis_*` 269 | 结构在位、数据缺失 |
| `source` 单值 | `matter_revision` 890 | 多来源只能靠"多行"间接表达 |

### 8.2 迁移路线【提案，不实施】

| 阶段 | 动作 | 原则 |
|---|---|---|
| 0 | **只加不改**：新写入带 namespace；旧行保持原样 | 不迁移、不回填 |
| 1 | 提供**只读解析适配层**：新代码通过解析器读旧数据，遇到歧义即标记 `ambiguous_legacy`，不猜 | 宁可显式报歧义，不静默选一 |
| 2 | 对"可离线判定"的旧行做**一次性标注**（不改原值，另存映射） | 需专项审计确认可判定比例 |
| 3 | 仅在确认无歧义后，才考虑收敛旧值 | 逐类型推进，不做整体迁移 |

---

## 9. 决策分歧：哪些已定、哪些需要你选、哪些证据不足

### 9.1 已有充分依据的结论（可直接进入契约）

| # | 结论 | 依据 |
|---|---|---|
| 1 | 同号不同物：`source/633 ≠ chat/633` | SQL |
| 2 | 跨表映射必须经数据解析（`source → event → turn`） | SQL + 源码 |
| 3 | L2 不承载事实，只是引用机制 | 设计一致性 + 现状 |
| 4 | 元数据必须随身份传递（台账空对象已造成实际失败） | 源码 + 日志 |
| 5 | 权限必须分动作判定（现有 5 层 + 1 道字符串门） | 源码审计 |
| 6 | `ref:<n>` 只活在请求内 | 源码 |
| 7 | 裸数字来源在库内已产生歧义 | SQL（`reflection_basis`） |

### 9.2 需要你决定的设计方向

| # | 议题 | 选项 |
|---|---|---|
| 1 | L1 是否分"内容/过程"两类 | 分（本提案倾向） / 不分，靠字段区分 |
| 2 | stance 是"派生视图"还是"持久对象" | 派生（简单） / 持久（可表达多情境、可复核） |
| 3 | relation 的八类是否足够 | 够 / 需增删（如 merge/split） |
| 4 | 来源是"单值 + 多行"还是"集合字段" | 保持现状 / 引入集合 |
| 5 | 生命周期三类（A/B/C）是否作为硬约束 | 硬约束 / 仅文档约定 |
| 6 | 历史迁移做到第几步（0/1/2/3） | 建议 0→1，暂不 2/3 |

### 9.3 证据不足（不得据此设计）

| # | 问题 | 缺什么 |
|---|---|---|
| 1 | `memory_claims.source_event_ids` 指向哪张表 | 需抽样验证 id 空间 |
| 2 | `episodic_memory.source_ids` 的语义 | 同上（已见 id 同时命中两张表） |
| 3 | B 类状态机是否留痕 | `private_reflection` 无迁移历史表 |
| 4 | C 类重算是否保留旧版本 | `is_dirty` 只表达需重建 |
| 5 | 多来源 L1 的真实需要 | 只有 `reflection_basis` 一项证据（26.6/条） |

---

## 10. 演进路线（提案，未实施）

| 步 | 目标 | 前置 |
|---|---|---|
| 1 | 定义身份元组与 namespace 纪律（文档级契约） | 本文经评审 |
| 2 | 新增写入遵守契约；旧数据只读适配 | 步 1 |
| 3 | 访问凭据落地（先记录，不改判定） | 步 2 |
| 4 | 权限四动作显式化（保留现有 5 层作为实现细节） | 步 2 |
| 5 | relation / stance 落地（先 matter，后 reflection/concern） | 步 2 + 9.2 决定 |
| 6 | 旧数据标注（仅在可判定后） | 步 2 + 专项审计 |

---

## 11. 边界

只读研究：未改源码/配置/库，未迁移，未实施。所有数字来自只读 SQL 与已提交审计文档；【待验】项不得当作结论使用。
