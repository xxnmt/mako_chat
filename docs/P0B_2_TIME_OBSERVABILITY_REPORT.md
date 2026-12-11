# P0-B.2 报告：观测补强与 disputed 端到端测试（v2，收尾复核后）

> 类型：**实施 + 测试**（未改数据库、未回填、未迁移、未改变检索与校验行为；未提交）
> 基线 commit：`ceeb53a`（+ `123deda` 两份审计文档）
> 证据等级：**A**=源码+测试；**B**=源码可证；**C**=仅日志/库现象；**D**=待调查
> v2 修订：按提交前复核意见，修正 4 处口径与 1 处越界表述（见 §10）

---

## 1. 实际修改文件

| 文件 | 改动 |
|---|---|
| `src/memory/matterstore.cpp` | ① `commitObservation()` 内新增 `auditTimeShape`（事务外写 `commit_shape` 审计）；② `matterHeads()` / `internalMatters()` 末尾记录上下文形状；③ 文件末尾新增 `noteContextShape()` / `contextShape()` |
| `src/memory/memorymanager.h` | `contextShape(path)` 接口、`m_contextShape` / `m_contextShapeLock` / `m_contextShapeSeq` 成员、`noteContextShape()` 声明、`#include <QHash>`+`<QMutex>` |
| `src/memory/memorymanager.cpp` | `currentUnderstanding()` 末尾记录路径 3 的上下文形状（未知态显式 null） |
| `tests/tst_memorymanager.cpp` | 新增 4 个测试函数 |

**未改动**：抽取提示词、提交校验规则、检索排序与 LIMIT、`ingestUnderstanding()`、投影、任何历史数据。

---

## 2. 任务 0：现有 `base_conflict` 审计核实（只读）

### 2.1 结论：**已有审计完整，不重复记录，不改日志前缀**

| 检查项 | 结果 |
|---|---|
| `observation_attempt` 总数 | 828 |
| 含 `base_conflict` 键 | 823 |
| `base_conflict` 非空（含 reason） | **46** |
| 字段完整性 | 全部含 `reason` / `change_index` / `matter` / `expected_version` / `actual_version` |
| 与日志 `base_mismatch` 对应 | 日志 46 次 ↔ 审计 46 行 |

### 2.2 成因：已证实的事实与仍是假设的部分

**已证实（A/B 级）**

| reason | 条数 |
|---|---|
| `version_mismatch` | 45 |
| `missing_matter` | 1 |

`expected − actual` 分布：**+1 共 44 条**，**−179 共 1 条**；46 行分布在 39 个 source。

更关键的是，`observation_attempt` 里同时存了当时下发的候选列表 `base_matters`（每项形如 `m5.0/5`）。抽样核对：

| source | matter | 候选里该 matter 的版本 | 模型提交 | 差值 |
|---|---|---|---|---|
| 21 | m5.0 | `m5.0/5` | 6 | +1 |
| 47 | m26.1 | `m26.1/26` | 27 | +1 |
| 68 | m67.0 | `m67.0/67` | 68 | +1 |
| 85 | m82.0 | `m82.0/83` | 84 | +1 |

即：**模型拿到的就是最新头版本（= `actual_version`），它在此基础上 +1**。这排除了"上下文构造把版本改错"的可能。

**仍是假设（D 级）**

- 模型**为什么** +1：提示词写的是 `version（已有版本，新建为0）`（`llmservice.cpp:5013`），"已有版本"既可理解为"当前版本号"，也可被读成"接着往下递增"。**没有提案原文日志**，无法确认模型是在按"下一版"理解，还是别的推理。
- 1 条 `missing_matter` 是否与 heads 截断有关：无直接证据。
- 1 条 −179 的成因：**完全未知**。它既可能是模型引用了别处的陈旧编号，也可能是别的原因；本报告**不**把它归因于截断。

**结论**：保留"版本约定不一致"这一发现（B 级：模型看到的是 correct head，提交的是 +1），但**不修改版本校验、不修改提示词**（本次边界）。

---

## 3. 任务 A：时间字段组合观测（已实施）

### 3.1 审计粒度（v2 更正）

实际结构是：**一次提交（一个 source）写一行 `cognitive_audit(kind='commit_shape')`，行内 `changes` 数组按 change 展开**。

```json
{"changes":[
  {"source_id":18,"matter":"m18.0","matter_new":true,"change_index":0,
   "time_field_shape":"both_equal","event_time_len":2,"expression_len":2,
   "has_time_anchor":false,"has_semantics":true,
   "lifecycle":"active","certainty":"confirmed",
   "outcome":"updated","reject_reason":null},
  {... "change_index":1 ...}]}
```

> v1 报告 §3.1 曾写"每条 change 一行"，与实现和测试不符；以本节为准。
> 行数上限：一次提交最多 8 个 change；`change_index` 在数组内从 0 连续递增。

分类：`both_equal` / `both_differ` / `event_only` / `expression_only` / `both_empty`。
`both_differ` **仅表示字符串不同**，不做任何语义判断。

### 3.2 关于 `version` 的口径

`matter_revision.version` 实际存的是 source id（P0-B 已证）。因此本审计**不叫 `version`**，只给 `source_id`，避免两个概念混淆。

### 3.3 写入时机与事务

- 成功：`m_db.commit()` 之后写；失败：`rollback()` 之后写（`abort()` 内）。
- 写入失败只 `qWarning("[Memory] commit_shape_audit_failed")`，不影响提交结果。
- 测试用触发器阻断审计写入，验证提交仍成功（§5.2）。

### 3.4 测试（`commitShapeAuditRecordsTimeFieldCombination`，PASS）

- 五种组合各提交一次 → 审计行内 `changes[0].time_field_shape` 依次为
  `both_equal / both_differ / event_only / expression_only / both_empty`；
- 同一 source 两个 change → **一行审计、`changes` 长度 2、`change_index` 0/1**，组合分别为 `event_only` 与 `both_empty`；
- 每行 `source_id > 0`、`outcome="updated"`、`reject_reason` 为 null、`matter` 以 `m` 开头；
- **隐私断言**：审计 JSON 不含 `看展` / `周六` / `明天` 任何原文。

---

## 4. 任务 B：三条上下文路径的观测（已实施）

### 4.1 字段与"未知"语义（v2 补充）

| 字段 | 语义 |
|---|---|
| `query_path` | `matter_heads` / `internal_matters` / `current_understanding` |
| `scope` | `subject` / `heads` / `history` / `audience` |
| `candidate_count` | LIMIT 前候选总数；不可得为 **null** |
| `matched_count` | 词面命中数；不可得为 **null** |
| `selected_count` / `visible_count` | 实际返回条数 |
| `limit` | 该路径 LIMIT（48 / 32 / 32） |
| `candidates_known` | 候选数是否可知 |
| `truncated_known` | 截断判断是否可信 |
| `truncated` | 候选可知时为 `true/false`；**不可知时为 null** |
| `relevant_truncated` | 同上；**不可知时为 null** |
| `sequence` | 该路径的写入序号（进程内单调递增） |
| `observed_at_utc` | 本次统计的观测时间（UTC） |

**明确规则**：未知 ≠ 未截断。候选数不可知时，`truncated` 与 `relevant_truncated` 一律为 `null`，并置 `truncated_known=false`；不提供 `false`。

### 4.2 生命周期与并发语义（v2 补充）

- 每条路径只保留**最近一次调用**的记录，下一次调用覆盖（last-writer-wins）；
- 写入加 `QMutex`，避免撕裂；但读到的不保证是本线程刚写的那一次——**它与 run/认知轮次无关**，不能用于回溯历史轮次；
- 需要"这一轮的统计"时必须带 run 标识另行设计；本次不引入；
- 查询失败时**仍会写入一条**记录，但 `candidates_known=false` 且计数为 null，不会残留上一次的数值。

### 4.3 未改变的行为

未改任何 WHERE / ORDER BY / LIMIT，未新增检索路径。候选计数用同条件的独立 `COUNT`（只读）。

### 4.4 测试（`contextShapeStatsPerPath`，PASS）

| 场景 | 断言 |
|---|---|
| 未达 LIMIT（3） | `candidate_count=3`、`selected=3`、`truncated=false`、`candidates_known=true` |
| 恰好 48 | `candidate_count=48`、`selected=48`、`truncated=false` |
| 超过 50 且有关键词命中 | `candidate_count=50`、`selected=48`、`truncated=true`、`relevant_truncated=true` |
| 路径 2 | `limit=32`、`truncated=true`、`selected<=32`、`query_path` 独立 |
| 路径 3 | `candidates_known=false`、`candidate_count`/`truncated`/`relevant_truncated` **均为 null**、`truncated_known=false` |
| 生命周期 | 重复调用后 `sequence` 递增、`observed_at_utc` 非空 |

### 4.5 真实库现状（只读）

subject `user` 有 **290** 个 matter；`matter_heads` LIMIT 48 → 每轮 `truncated=true`。

---

## 5. 任务 C：disputed 端到端（`disputedRevisionHistoryIsAppendOnly`，PASS）

| 步骤 | 结果 |
|---|---|
| ① 首版 confirmed | heads 出现该 matter，status=confirmed |
| ② disputed 更新 | heads status=disputed，version 递增 |
| ③ 历史读取 | 首版 quote/status/event_time 原样保留 |
| ④ 再次 confirmed | heads status 回到 confirmed |
| ⑤ 再读历史 | 第 ② 步的 `disputed` 行**仍是 disputed** |
| ⑥ 时间轴独立 | 三版 `event_time` 全为「周六」，未受 certainty 影响 |
| ⑦ 初始来源 | `initial_quote` 始终等于首版原话 |

结论：追加式历史、历史不被覆盖、disputed 不被抹掉、certainty 不传播到时间字段——四点成立。

---

## 6. 回归结果

| 测试 | 通过 | 失败 | 跳过 |
|---|---|---|---|
| `tst_memorymanager` | **174** | 0 | 1 |
| `tst_cognitivecontext` | 34 | 0 | 0 |
| `tst_cognitivesnapshot` | Passed | — | — |
| `tst_memoryagent` | 165 | **2** | 21 |
| 全量 ctest | 24/25 二进制 | 1 | — |

P0-A 指标未变：`saved_chars -798` / `time_contract_chars 760` / `body_delta 1724`。

> **证据边界**：两项 `tst_memoryagent` 失败与本报告对照的"改动前基线一致"，是 DSH 在同一环境下的改动前后对照结论；**本次未附完整基线原始日志**，不构成独立环境下的复现证明。

## 7. 隐私与事务安全

| 检查 | 结果 |
|---|---|
| 是否写原文 | 否，只写 id / 枚举 / 长度 / 布尔 / 计数（测试断言） |
| 是否在事务内 | 否，commit 之后 / rollback 之后 |
| 审计失败是否影响提交 | 否（触发器阻断测试证明） |
| 是否新增表/改清理策略 | 否 |
| 是否改查询结果/排序/LIMIT | 否 |

## 8. 与本次无关但需记录的事项

1. **运行中的实例仍是旧二进制**（`Windows_AI.exe` 被占用，PID 27252，16:34 启动）；观测需重启后生效。
2. `pendingObservation()` 的 `truncated_before` 子查询引用 `cognitive_audit`；该表不可用时任务领取会失败。
3. `build/.../tests/tst_memoryagent.exe`（11/21 旧产物，53 用例）与 ctest 实际用的 `tests/memory-agent/tst_memoryagent.exe`（165 用例）并存，易误读。

## 9. 边界声明

未改历史数据、未迁移、未回填、未改检索与校验、未实现 P0-C、未修复两项既有失败、未提交。

---

## 10. 收尾复核记录（v2）

| # | 复核意见 | 处理 | 依据 |
|---|---|---|---|
| 1 | `+1` 是否足以证明"模型按 latest+1 提交" | **降级为机制假设**，并补 `base_matters` 证据：模型看到的头版本 = `actual_version`，提交值 = +1（4 例抽样） | `cognitive_audit.observation_attempt.data.base_matters` + `base_conflict`（只读 SQL） |
| 2 | `commit_shape` 粒度自相矛盾 | **以源码为准**：一次提交一行、行内 `changes` 数组；报告 §3.1 与测试描述已统一 | `matterstore.cpp` `auditTimeShape`（每 source 一次 INSERT，数组内展开 change） |
| 3 | `contextShape()` 生命周期/并发/覆盖 | 补 `sequence` + `observed_at_utc`；`QMutex` 保护；文档明确 last-writer-wins、与 run 无关、失败时写 null 不残留旧值 | `noteContextShape()`；测试断言序号递增 |
| 4 | 未知态是否被当成 false | **已修**：候选不可知时 `truncated`/`relevant_truncated` 为 `null`，并加 `truncated_known=false`；测试显式断言 `isNull()` | `currentUnderstanding()` + `contextShapeStatsPerPath` |
| 5 | "截断最多解释 missing_matter 与 −179" | **已删**。现在只写：`missing_matter` 与 −179 **成因待查**，无证据归因于截断 | §2.2 |

**仍无法确定的事项（D）**：模型 +1 的动机；−179 的具体成因；`missing_matter` 是否与 heads 截断相关。

---

## 11. 源码差异复核（v2 → v3）

按"锁完整性 / COUNT 一致性 / 审计隔离 / 测试是否真覆盖"四项逐条核对，发现并修正 2 处，其余确认无问题。

### 11.1 锁完整性：原读路径未加锁 → 已修（A）

- 写入：`matterstore.cpp:496-510` `noteContextShape()`，`QMutexLocker` 覆盖 **序号递增 + 时间戳 + insert** 三步（`503-506`），锁外只做日志输出。
- 读取：原 `contextShape()` 直接 `m_contextShape.value(path)`，**与并发 insert 构成数据竞争**（QHash 非线程安全）。
- 已修：`matterstore.cpp:515-520` 读路径同样 `QMutexLocker locker(&m_contextShapeLock);`。
- 语义未变：仍是 last-writer-wins、与 run 无关；锁只保证不撕裂，不保证"读到本线程写的那次"。

### 11.2 COUNT 一致性：`matterHeads` 的命中键与原排序键不一致 → 已修（A）

| 查询 | 原查询过滤/排序 | COUNT 查询 | 判定 |
|---|---|---|---|
| `matterHeads` | `WHERE s.subject=?`；`pos=1`；`ORDER BY count(json_each(?) 命中 topic/understanding/**initial_quote**)` | 过滤条件一致；但命中键原为 `quote` | **不一致，已修**为 `first_value(quote) OVER(PARTITION BY matter ORDER BY version) AS initial_quote`（`matterstore.cpp:113-120`），与原 ORDER BY 完全同义 |
| `internalMatters` | `WHERE s.subject=? AND (:cross OR channel/session) AND (:heads OR matter IN json_each)`；`pos<=:depth`；`ORDER BY 命中 topic/quote/understanding` | 逐项一致，命中键同为 `quote` | 一致 |

补充说明（须写进使用约定）：

- `candidate_count` 是 **SQL 层**候选数；`selected_count` 是返回行数。二者之间还可能夹着 **盲区过滤**（`config.isBlindZone`）与 **敏感内容过滤**（`Sanitize`），因此 `visible_count < selected_count` 属于正常，**不代表截断**。
- `truncated` 只回答"SQL 候选是否超过 LIMIT"，不回答"是否有相关事项被丢"；后者看 `relevant_truncated`。
- 性能：COUNT 在同一 JOIN 上多跑一次，当前库 875 行、窗口函数一次扫描；每条路径每次调用 1 次，可忽略。若未来 matter 数量级上升，需要重新评估（记为风险）。

### 11.3 审计隔离：确认严格在事务之外，且不产生假成功记录（A）

| 位置 | 行为 |
|---|---|
| `matterstore.cpp:375-380` | `abort()`：先 `m_db.rollback()`，再 `auditTimeShape(false, reason)` |
| `matterstore.cpp:489-493` | 成功后：`if (!q.exec() || numRowsAffected!=1 || !m_db.commit()) return abort(...);` 然后 `auditTimeShape(true, QString());` |
| `matterstore.cpp:370-373` | INSERT 失败只 `qWarning("[Memory] commit_shape_audit_failed")` |

- 审计写入发生在 `commit()` 返回成功之后，**不可能回滚已提交事务**；
- 失败时写的是 `outcome=reject_reason`，成功时写的是 `proposal.outcome`——**不存在把失败记成成功的路径**；
- 反之：若审计写成功而进程随后崩溃，revision 已提交、审计也已在，仍一致。

### 11.4 测试是否真正覆盖（而非只验字段存在）

| 行为 | 覆盖方式 | 结论 |
|---|---|---|
| 五种字段组合 | 5 次提交后**按顺序比对** `changes[0].time_field_shape` 的取值序列 | 真覆盖 |
| 同 source 多 change | 断言一行审计、`changes` 长度 2、`change_index` 0/1 | 真覆盖 |
| 审计失败不影响提交 | 触发器 `RAISE(ABORT)` 阻断写入，断言提交返回 true、revision 落库、审计 0 行 | 真覆盖 |
| 隐私 | 断言审计 JSON 不含输入原文 | 真覆盖 |
| 未达/恰好/超过 LIMIT、相关候选被截断 | 3 / 48 / 50 三个规模 + 关键词命中 | 真覆盖 |
| 三路径互不混淆 | 分别读 `contextShape(path)` 并比对 `query_path`、`limit` | 真覆盖 |
| 未知态不得为 false | `truncated`/`relevant_truncated` 断言 `isNull()` | 真覆盖 |
| 覆盖语义 | 重复调用后 `sequence` 递增、`observed_at_utc` 非空 | 部分覆盖（并发行为未做压力测试） |

**未覆盖**：真实多线程并发下读写的竞争行为（无法在单元测试中稳定复现），只能靠锁的使用来保证。

### 11.5 复核后测试结果

```
tst_memorymanager：174 passed / 0 failed / 1 skipped（含 4 个新用例）
ctest：24/25 二进制通过，仅 tst_memoryagent（两项既有失败）
```

### 11.6 结论

四项复核中 **3 项确认无问题，2 处实现问题已修正**（读路径加锁、COUNT 命中键对齐）。修正后测试全绿、行为不变。**P0-B.2 可以提交**（仍等人工最终确认后再执行）。

遗留风险（不在本次范围）：`pendingObservation()` 依赖 `cognitive_audit` 表存在；matter 数量级上升后 COUNT 需重估。

