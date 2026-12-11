# P0-B.1 报告：时间语义观测补强与 P0-C 前置调查

> **文档状态（2026-12-11 补注）**：本文是 P0-B.2 的**前期调查与设计准备**。
> - 已实施并被 P0B_2_TIME_OBSERVABILITY_REPORT.md 取代的部分：§2 时间字段组合观测、§3 上下文截断观测、§6 disputed 端到端测试。
> - **仍然有效、尚未实施**的部分：§4 P0-C 时间证据消费链（event_time / 	ime_expression / 	ime_anchor 在哪一层未被消费）、§5 P0-C 最小设计建议。
> 保留本文的目的：记录 P0-C 的调用链证据与设计依据。


> 类型：**调查与设计**（未改代码、未改数据库、未回填、未提交）
> 基线 commit：`ceeb53a`
> 数据库：`QianDaoMoZi_memory.db`（只读 `mode=ro`）
> 证据等级：**A**=源码+测试；**B**=源码可证；**C**=仅日志/库现象；**D**=证据不足

---

## 1. 现有观测能力盘点

### 1.1 `cognitive_audit` 表当前的 kind（只读统计）

| kind | 条数 | 写入方 |
|---|---|---|
| `observation_attempt` | 828 | 抽取尝试（含 proposal 原文快照） |
| `answer_decision` | 607 | 回答决策 |
| `concern_update` | 76 | 关心更新 |
| `recall_time` | 10 | 回忆时间 |
| `expression_plan` | 10 | 表达计划 |
| `legacy_response_failure` | 2 | 旧版失败 |

**关键缺口**：**没有 `commit` 类审计行**。`commitObservation()` 成功/失败后不写 `cognitive_audit`，因此"这次提交的字段组合是什么"从未被记录。

### 1.2 日志里现有的相关信号

| 信号 | 位置 | 频率 |
|---|---|---|
| `[Cognition] finish … outcome= "base_mismatch"` | 抽取收尾 | 全库日志 **46 次**（约 20 天，1–5 次/天） |
| `[Cognition] queued run= … inserted=` | 入队 | 每次记录入队 |
| `review_required` | — | **0 次** |
| `version_mismatch` / `unsupported_time_scope` / `invalid_event_time` 出现在日志中 | — | **0 次**（仅在测试里出现） |
| matterHeads 返回条数 / 是否触及 LIMIT | — | **完全没有记录** |

### 1.3 数据侧现状（只读）

| 指标 | 值 |
|---|---|
| `matter_revision` 行数 / matter 数 | 875 / 290 |
| subject 数 | 1（`user`） |
| `cognitive_source.outcome` | updated 497 / needs_evidence 73 / no_change 63 / **review_required 0** / **NULL 0** |
| `cognitive_source.last_error` 非空 | **0 条**（成功后被清空，历史不可回看） |

---

## 2. 任务 A：时间字段组合观测（设计，未实施）

### 2.1 建议的分类枚举

对每条 change 计算 `time_field_shape`：

| 枚举值 | 含义 |
|---|---|
| `both_equal` | `event_time` 与 `semantics.time_expression` 都有值且字符串相同 |
| `both_differ` | 都有值但不同 |
| `event_only` | 只有 `event_time` |
| `expression_only` | 只有 `semantics.time_expression` |
| `both_empty` | 两者皆空 |

### 2.2 建议的审计行（`cognitive_audit`，`kind='commit_shape'`）

```json
{
  "source": 633, "matter": "m629.3", "version": 633,
  "change_index": 0, "time_field_shape": "both_differ",
  "event_time_len": 4, "expression_len": 4,          // 只记长度，不记原文
  "has_time_anchor": true, "has_semantics": true,
  "certainty": "confirmed", "status": "confirmed",
  "outcome": "updated", "reject_reason": null,
  "heads_returned": 48, "heads_limit_hit": true,      // 与任务 B 合并
  "revisions_in_source": 2
}
```

隐私与体积控制：

- **不写** `input`、`quote`、`understanding` 原文，只写 id/枚举/长度/计数；
- 一条 source 一行（一条 source 多 matter 时按 change 追加，最多 8 行）；
- 按现有节奏（≈600 source / 3 周）估算 **≈25 行/天、≈2 KB/天**，可忽略；
- 保留期沿用 `cognitive_audit` 现有清理策略，不新增表。

### 2.3 测试计划（先设计）

| 用例 | 断言 |
|---|---|
| 5 种 shape 各提交一次 | audit 行 `time_field_shape` 与预期一致 |
| 同一 source 多 change | 每 change 一行，`change_index` 连续 |
| 提交被拒绝（base_mismatch） | 记录 `reject_reason`，且无 revision 落库 |
| 敏感内容 | audit 行不含原文（`input`/`quote` 字段不存在） |

---

## 3. 任务 B：Matter heads 截断观测（含实测证据）

### 3.1 实测：截断是**必然发生**的，不是假设

| 事实 | 值 | 证据 |
|---|---|---|
| subject `user` 的 matter 总数 | **290** | 只读 SQL |
| `matterHeads` LIMIT | **48** | `matterstore.cpp:97` |
| `internalMatters` LIMIT（heads 模式） | **32** | `matterstore.cpp:135`，`depth=1` |
| 因此每轮提案上下文最多看到 | **48 / 290 ≈ 16.6%** | A |
| 前台 `CURRENT_UNDERSTANDING` 最多看到 | **32 / 290 ≈ 11%** | A |

排序是 `matches DESC, source DESC, matter`（`95-96`），即"与当前输入词面相关优先，其次最近"。

### 3.2 截断是否已造成真实失败

| 指标 | 值 | 判断 |
|---|---|---|
| `base_mismatch` 日志次数 | **46**（明细见下） | 发生过，但全部在重试后成功 |
| 最终 `review_required` | **0** | 没有任何 source 卡死 |
| 未处理 source（outcome NULL） | **0** | 队列已清空 |

`base_mismatch` 按日：

```
11-23:1  11-24:1  11-25:3  11-26:2  11-27:1  11-29:1  11-30:1
12-01:2  12-02:1  12-03:3  12-04:2  12-05:2  12-06:4  12-07:1
12-08:2  12-10:5  12-11:1   另有 13 次无日期前缀（早期日志格式）
```

**结论**：truncation 与 retry 同时存在，但**没有任何一次更新最终失败**。因此：

- **不能**把"base_mismatch 次数"直接解释成"更正丢失"；
- 也**不能**因为没失败就断定截断无害——`base_mismatch` 的成因分四种（`missing_matter` / `subject_mismatch` / `version_mismatch` / `source_order`，`matterstore.cpp:312-315`），日志只记了笼统的 `base_mismatch`，**未区分是哪一种**。这正是任务 B 要补的第一个字段。

### 3.3 建议新增观测（未实施）

1. `[Cognition] context_shape run=… heads_returned=… heads_limit=48 limit_hit=true/false internal_returned=…`
2. 把 `base_mismatch` 细分为 `base_mismatch:missing_matter` / `:subject_mismatch` / `:version_mismatch` / `:source_order`（`commitObservation` 已把这四种放在 `conflict.reason`，只是没进日志）；
3. 记录"被截断的 matter 是否与当前输入词面相关"（`matches>0` 的 matter 数 > 返回数即强证据）。

---

## 4. 任务 C：P0-C 时间证据消费链（真实调用链）

```
matter_revision（event_time, semantics{time_expression,time_anchor,...}, status, version=source）
   │
   ├─① matterHeads()            matterstore.cpp:87-110   → 提案上下文（LIMIT 48，pos=1）
   │     └─ proposeObservation  llmservice.cpp:4991-5105 → 模型看到 event_time/semantics/status
   │
   ├─② internalMatters()        matterstore.cpp:112-174  → 认知快照域（LIMIT 32，depth 1/8）
   │     └─ 字段：event_time_expression(=event_time 列)、semantics(含 time_anchor)、reported_at
   │
   └─③ understanding()          memorymanager.cpp:1990-2065 → CURRENT_UNDERSTANDING 目录
         record["event_time_expression"] = 列 11（= event_time）      :2025
         record["semantics"]             = 列 25（含 time_anchor）     :2028-2030
         record["effective_at"]          = QJsonValue::Null  ← 硬编码   :2027
         record["origin"]                = {quote, reported_at, event_time_expression} :2039-2040
         record["recorded_at"]           = 不存在
   │
   ├─④ llmservice.cpp:1362-1403 把 record 装进 CURRENT_UNDERSTANDING（entry 只暴露
   │     ref/label/status/reported_at/understanding/semantics/origin/event_time_expression）
   │
   └─⑤ ingestUnderstanding()    cognitivecontext.cpp:1041-1062
         reportedAtUtc = 行 reported_at；eventTimeUnknown 恒 true；不读 event_time/time_anchor/certainty
```

### 4.1 哪些字段在哪一层丢失/未被消费

| 字段 | 提案上下文 | 快照/目录 | 认知证据 | 投影 |
|---|---|---|---|---|
| `event_time` | ✅ 可见 | ✅ 可见（名为 `event_time_expression`） | ❌ 未读 | ❌ 未参与 |
| `semantics.time_expression` | ✅ 可见 | ✅ 在 `semantics` 内 | ❌ 未读 | ❌ 未参与 |
| `semantics.time_anchor` | ✅ 可见 | ✅ 在 `semantics` 内（无顶层字段） | ❌ 未读 | ❌ 未参与 |
| `reported_at` | ✅ | ✅ | ✅ 唯一被消费的时间 | ✅ 作为 `reported_at` |
| `effective_at` | — | **恒 null（硬编码）** | ❌ | ❌ |
| `recorded_at` | — | ❌ 不存在 | ❌ | ✅（来自证据侧） |
| `certainty` / `status` | ✅ | ✅ | ❌ | ❌（不进入 `event_time_status`） |

**这就是 P0-C 的起点**：历史时间证据保存在库里，也已经贴到模型眼前（③④），但**认知层从未把它转成结构化时间状态**（⑤）。所以 P0-A 修复后，`event_time_status` 对历史事实一律是 `unknown`。

---

## 5. P0-C 最小设计建议（不指定实现结构）

### 5.1 消费哪些字段

| 字段 | 建议用途 | 注意 |
|---|---|---|
| `event_time`（原表达） | 作为 `time_expression` 的**原始表达**保留 | 不解析成日期则不写入 `eventAtUtc` |
| `semantics.time_expression` | 语义层表达（可理解为同一事实的解释侧） | 与 `event_time` 不同时可并存 |
| `semantics.time_anchor` | **仅用于解释相对表达** | 绝不可作为 `eventAtUtc` |
| `reported_at` | 报告时间 | 已消费 |
| `status` / `certainty` | 事实确定性 | **不得**写入 `event_time_status` |

### 5.2 四个必须回答的问题的建议

1. **如何进入认知上下文**：新增"历史时间证据"字段组（表达 + 锚点 + 来源 revision + 是否可解析），而不是把 `event_time` 直接塞进 `eventAtUtc`。
2. **两个表达不一致时**：保留两者并把差异标为 `expression_conflict`（可观测），**不静默选一**；模型看到"两种表达 + 它们各自的来源"，由她判断。
3. **disputed 与时间状态独立**：`certainty` 属于"事情是否确定"，`event_time_status` 属于"发生时间是否已知"。两轴独立：可以"事情确定 + 时间未知"，也可以"时间明确 + 事情有争议"。建议 P0-C 明确写出这条不变式并加测试。
4. **解析失败保留原表达**：表达式无法解析时，`event_time_status=unknown` + 原样保留 `time_expression`，**不生成近似日期**（现状 P0-A 已能表达 unknown，P0-C 只需把表达带进去）。

---

## 6. 任务 D：disputed 端到端测试方案（只设计）

复用 `tst_memorymanager` 现有的 `recordInput → pendingObservation → commitObservation` 手法：

| 步骤 | 动作 | 断言 |
|---|---|---|
| 1 | 提交 `certainty=confirmed` 的新 matter | `matterHeads` 出现该 matter，status=confirmed |
| 2 | 提交 `certainty=disputed` 的更新（同 matter，version=上一步） | heads 的 status=disputed；`version` 递增 |
| 3 | 读旧版本（`internalMatters(historyOf)` depth=8） | 第 1 步的 revision 行**原样保留**（quote/status/event_time 未变） |
| 4 | 再提交 `certainty=confirmed` 的确认 | heads status=confirmed |
| 5 | 再读历史 | 第 2 步的 `disputed` 行**仍为 disputed** |
| 6 | 校验时间轴独立 | 三步的 `event_time` 相同；`event_time_status` 不因 certainty 改变 |
| 7 | 校验 `initial_quote/initial_reported` | 始终指向第 1 步原文 |

当前这些断言**均无现成测试**（`tst_memoryagent` 仅在投影层断言 disputed 枚举合法）。

---

## 7. 风险与回归范围

| 风险 | 说明 | 回归范围 |
|---|---|---|
| 观测写入影响提交事务 | 审计行若并入同一事务，失败会拖垮提交 | 建议**事务外**写审计（或失败仅 warn） |
| 日志体积 | 每条 change 一行，约 25 行/天 | 可忽略 |
| 细分 `base_mismatch` 改日志文本 | 现有 grep/脚本可能依赖旧字符串 | 保留前缀 `base_mismatch:` |
| P0-C 消费历史字段 | `ingestUnderstanding` 一旦读取 `event_time`，历史 40/65/5 会立刻显形 | 必须先有 `expression_conflict` 观测，再打开消费 |

---

## 8. 对七个必答问题的结论

| # | 问题 | 结论 |
|---|---|---|
| 1 | P1 是否已影响真实记忆 | **正在影响可解释性，未影响事实**：库中 40/65/5 三类已存在，且运行期 `CURRENT_UNDERSTANDING` 有 8 条两表达不一致；但没有任何证据表明事实内容被篡改 |
| 2 | P2 是否已造成真实更正失败 | **没有**：`review_required=0`、未处理 source=0；`base_mismatch` 46 次全部重试成功。但截断是必然的（48/290），失败原因未细分 |
| 3 | 是否有必要改变 Matter 检索策略 | **暂不**。应先补 §3.3 三项观测，用数据判断"截断是否导致相关 matter 缺席" |
| 4 | P0-C 应消费哪些字段 | `event_time`（原表达）、`semantics.time_expression`、`semantics.time_anchor`（仅解释）、`reported_at`、`status/certainty`（独立轴） |
| 5 | 两表达不一致如何处理 | 保留双方 + 标 `expression_conflict` + 保留来源 revision，不静默选取 |
| 6 | 是否仍不需要数据库迁移 | **仍不需要**。现有列已足够；缺的是消费逻辑与观测 |
| 7 | P0-C 最小实现边界 | 只做"历史时间证据 → 认知证据字段"的映射与状态推导；不改抽取提示词、不改提交校验、不改检索策略、不做历史回填 |

---

## 9. 是否具备开始 P0-C 的条件

**具备，但建议先落 §2.2 与 §3.3 的观测**（半天量级、零语义风险）。理由：

- P0-C 的核心输入（`event_time` / `time_expression` / `time_anchor`）已确认在库中且已到达模型上下文；
- 但"历史表达不一致"的规模与分布目前只有 40/65/5 三个总数，缺"哪些是不一致、哪些是等价表达、哪些是 renew"的样本；
- 观测落地后再做 P0-C，可以用真实样本验证"不静默选一"的设计是否成立。

---

## 10. 边界声明

- 本报告仅为调查与设计，未修改任何源码/数据库/日志，未提交。
- 所有数字来自只读 SQL 与日志统计；`base_mismatch` 46 次为日志出现次数（含早期无日期前缀的 13 次），**不等于** 46 个不同 source。
