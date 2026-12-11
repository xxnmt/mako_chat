# P0-B 源码审计：Matter 提交一致性与历史事实演化

> 类型：**只读源码/数据库审计**（未改代码、未改库、未回填、未提交）
> 审计 commit：`ceeb53a`（`fix(cognition): P0-A 时间语义投影修复`）
> 工作区：干净，仅 `?? docs/P0A_HISTORICAL_TIME_AUDIT.md` 未跟踪
> 数据库：`QianDaoMoZi_memory.db`，`user_version=33`，只读连接（`mode=ro`）
> 证据等级：**A**=源码+测试共同证明；**B**=源码调用链可证、缺测试；**C**=仅日志/库现象；**D**=证据不足

---

## 1. 审计范围与基线

| 项 | 内容 |
|---|---|
| 源码范围 | `src/memory/matterstore.cpp`、`mattersemantics.h`、`src/memory/memorymanager.cpp`（清理路径）、`src/cognition/llmservice.cpp`（`proposeObservation` / `ingestUnderstanding` 调用侧）、`src/cognition/cognitivecontext.cpp`、`src/cognition/cognitiveprojection.cpp` |
| 测试范围 | `tests/tst_memorymanager.cpp`、`tests/tst_memoryagent.cpp`、`tests/tst_cognitivesnapshot.cpp` |
| 数据范围 | `matter_revision` 875 行 / 290 个 matter；`cognitive_source` 仅读统计 |
| 已知前置结论 | P0-A 时间投影契约已生效（运行期 38 行、0 泄漏）；历史库暂不需迁移 |

---

## 2. 完整调用链（含文件位置）

```
① 输入入队
   MemoryManager::recordInput / enqueueObservation（matterstore.cpp:43-66）
   → cognitive_source(run, subject, input, reported, channel, session, outcome=NULL, due, attempts)

② 领取任务
   MemoryManager::pendingObservation(source=0)（matterstore.cpp:68-85）
   条件：outcome IS NULL AND due<=now AND 同 subject 无更早未完成 source
   → 串行化：同一 subject 一次只有一条在办

③ 抽取（模型）
   LLMService::proposeObservation(job, history, searchTerms)（llmservice.cpp:4991-5105）
   4991-5006  取 matterHeads(subject, terms) → candidates 仅用于日志
   5007-5028  instruction（事件时间/语义字段规则）
   5029-5033  user data = {input, reported_at, matters(=matterHeads 最新头), [history], [previous_error]}
   5034-5038  body：max_tokens=4096，reasoning_effort=low（截断后 recovery 用 thinking=disabled）
   5046       POST（m_extractManager，独立于前台连接）
   5049-5105  响应处理：finish_reason / 空内容 / JSON 解析 → protocolError；proposal["semantics_version"]=1

④ 提交
   MemoryManager::commitObservation(source, proposal, &reason, history, &conflict)（matterstore.cpp:245-377）
   252-255  形状校验（outcome ∈ updated/no_change/needs_evidence；updated 与 changes 非空一一对应；changes ≤ 8）
   257-265  BEGIN；abort() 统一 rollback
   267-273  读取 source 的 input/subject/reported（并要求 outcome IS NULL）
   275-299  逐 change 校验
   302-326  已有 matter：取最新 revision 做「基础校验」
   327-349  semantics + time_anchor 计算
   350-356  INSERT matter_revision
   358-368  observation_history（历史证据落库，失败即 rollback）
   369-374  UPDATE cognitive_source SET outcome=…（要求 numRowsAffected==1）+ COMMIT
   375      emit understandingChanged()

⑤ 读取与消费
   matterHeads()（matterstore.cpp:87-110）   最新头（pos=1），LIMIT 48，附 initial_quote/initial_reported
   internalMatters()（matterstore.cpp:112-174） 按入口投影，depth=1（无 historyOf）/8（有），LIMIT 32，叠盲区与敏感过滤
   ingestUnderstanding()（cognitivecontext.cpp:1041-1062） 读 reported_at，eventTimeUnknown 恒 true
   CognitiveProjection（P0-A 后）             统一时间契约投影
```

---

## 3. Matter / Revision 的实际数据流

### 3.1 关键事实：`version` 等于 `source`，不是模型给的值

| 证据 | 内容 |
|---|---|
| 源码 | `matterstore.cpp:352` 的绑定顺序为 `{matter, source, source, topic, status, quote, kind, time, understanding}` + semantics，对应列 `(matter, version, source, topic, status, quote, kind, event_time, understanding, semantics)` → **`version` 列写入的是 `source`** |
| 库 | 875/875 行满足 `version == source`；示例 `m635.0 v635 src635`、`m629.3 v633 src633` |
| 结论 | 模型提议的 `change.version` **只用于乐观锁校验**（必须等于当前最新版本），真正写入的版本号来自来源 id（单调递增） |

### 3.2 每个阶段的字段与默认值

| 阶段 | 字段 | 处理 |
|---|---|---|
| 抽取输出 | `event_time` | 模型给出；提交时要求「是 input 的连续子串」（`298-299`），否则 `invalid_event_time` |
| 抽取输出 | `semantics.{lifecycle,certainty,temporal_scope,completion_condition,time_expression}` | `MatterSemantics::valid()` 全字段集合校验（`mattersemantics.h:23-34`），缺字段即 `missing_semantics` |
| 抽取输出 | `time_expression` | 只校验长度≤128 与是否出现于 input/历史表达式（`331-345`） |
| 提交计算 | `time_anchor` | 由服务端四分支填：当前 input 含表达式→`reported`；沿用旧表达式→旧 anchor；表达式等于旧 event_time→旧 reported；否则查历史同表达式的 source.reported，查不到即 `unsupported_time_scope` |
| 提交计算 | `status` | `MatterSemantics::compatibilityStatus()`：lifecycle completed/ended→`ended`，cancelled→`cancelled`，certainty unknown→`unconfirmed`，否则取 certainty（`mattersemantics.h:8-14`） |
| 提交写入 | `recorded` | DB 默认 `CURRENT_TIMESTAMP`；代码不写 |
| 提交写入 | `understanding`、`quote` | 模型原文，长度上限 512，quote 必须是 input 子串（`294-297`） |

---

## 4. 事务与回滚机制（证据等级 A）

| 环节 | 位置 | 行为 |
|---|---|---|
| 事务开启 | `257` | `m_db.transaction()`，失败→`storage_error` |
| 统一回滚 | `261-265` | `abort(reason)` = 置 failure + `rollback()`；所有错误路径都走它 |
| 提交点 | `374` | `UPDATE cognitive_source`（`numRowsAffected==1`）+ `m_db.commit()` 同一条件判断；任一失败→`abort("storage_error")` |
| 副作用 | `375` | 仅在 commit 成功后 `emit understandingChanged()` |
| 证据 | `tst_memorymanager::revisionReplay`、`matterLifecycleAndTimeScopeSurviveRevision` | 覆盖 version_mismatch 冲突与 invalid_event_time 拒绝 |

**结论**：一个 source 的全部 change、历史证据、source 状态更新都在同一事务内；任一步失败整体回滚，不存在"写了半条 revision 却标成已处理"的路径。

---

## 5. 去重与幂等性（证据等级 A）

四层保护：

| 层 | 机制 | 位置 |
|---|---|---|
| 1 | 表约束 `PRIMARY KEY(matter,version)` | 库 schema（`sqlite_master`） |
| 2 | 表约束 `UNIQUE(matter,source)` | 同上；库中 0 条冲突 |
| 3 | `source_order`：已有 matter 的最新 source 必须 **小于** 本次 source，否则 `base_mismatch` | `matterstore.cpp:315` |
| 4 | 租约式领取：`pendingObservation` 要求 `outcome IS NULL`，提交末尾 `WHERE outcome IS NULL` 且要求影响 1 行 | `68-77`、`369-374` |

推论（源码可证）：

- **同一 proposal 内对同一 matter 提交两次**：第二条看到的 prior source 就是本次 source → `>=` 成立 → 整体回滚（`abort("base_mismatch")`）。库中 `(matter,source)` 重复 0 条亦印证。
- **重试**：失败经 `deferObservation()` 记 `attempts/rejections`，`last_error` 回传给下一次抽取（`previous_error`），source 仍是同一行；不会因重试产生第二条 revision。
- **一个 source 写多条 revision 是合法形态**（多个不同 matter，`version` 都等于该 source）。库中单 source 最多 8 条 revision，正对应 `changes ≤ 8`。

---

## 6. 更正与 disputed 的实际行为（证据等级 A/B）

| 问题 | 事实 | 证据 |
|---|---|---|
| 用户更正旧事实如何保存 | 新增一条 revision（新 source），旧 revision 原样保留 | 只存在 `INSERT INTO matter_revision`（`350`）；全仓无对 `matter_revision` 的字段级 UPDATE |
| disputed 是否改变旧内容 | 否。`certainty=disputed` 只体现为新 revision 的 `status=disputed` | `compatibilityStatus` + `status` 列存于该行 |
| 读取侧如何呈现 | `matterHeads` 取 `pos=1`（最新），并附 `initial_quote/initial_reported`（首版原话与首版报告时间） | `matterstore.cpp:87-97` |
| certainty 是否影响事件时间 | **否**。`ingestUnderstanding` 恒定 `eventTimeUnknown=true`，不读 certainty / event_time / time_anchor | `cognitivecontext.cpp:1054-1061` |
| 后续确认能否恢复此前 uncertain 内容 | 能"追加"新 revision 表达确认，但**不会**改写旧 revision 的 `status`；旧行的 uncertain 永久保留在历史里 | 同上，无 UPDATE 路径 |

测试覆盖：`tst_memoryagent::actualCrossChannelCorrectionContinuity`、`observationRecoveryDoesNotOverwriteCorrection`（重试不覆盖更正，`base_mismatch`）。

---

## 7. 40 / 65 / 5 三类历史记录的成因

### 7.1 源码层面可确定的部分（证据等级 B）

| 事实 | 说明 |
|---|---|
| `event_time` 与 `semantics.time_expression` 是**两列**，由**同一条 INSERT** 写入 | `350-355`：`time` 直接绑 `event_time` 列；`semantics` 是整段 JSON |
| 两者之间**不存在任何一致性校验** | 校验只要求 `event_time` 是 input 子串、`time_expression` 出现在 input 或历史中；允许二者不同、允许一侧为空 |
| 提交后**没有**任何路径单独更新其中一侧 | 全仓 `matter_revision` 只有 INSERT + 两类 DELETE（见 7.2），无 UPDATE |

因此：**同一 revision 出现「一个有值一个为空」或「两者不相等」，其来源只能在模型提案里**——保存环节不会丢字段，也不会改写其中一个。

### 7.2 会对 `matter_revision` 做删除的路径（不影响上述判断）

| 位置 | 行为 |
|---|---|
| `memorymanager.cpp:5206` | 清理 `cognitive_source.outcome IS NULL` 对应的残留 revision（未提交来源） |
| `memorymanager.cpp:5189` | 重复 revision 去重删除（防御性） |
| `benchmarksnapshot.cpp:67` | 基准回放时按时间点删除后续 revision（仅基准库） |

### 7.3 数据库现象（证据等级 C）

| 类型 | 条数 |
|---|---|
| `event_time` 有、`time_expression` 无 | 40 |
| `time_expression` 有、`event_time` 无 | 65 |
| 两者都有但不相等 | 5 |

具体到"哪一条是模型哪次输出造成的"，**无法判定（D）**：抽取原始响应与 `commitObservation` 入参均未落盘。

---

## 8. 已有测试与覆盖缺口

### 8.1 已有覆盖

| 行为 | 测试 | 证据等级 |
|---|---|---|
| 首次创建 matter / 正常更新 / 多轮更新 | `tst_memoryagent::conversationDecision`（内含"更新N"循环） | A |
| 同 matter 基础校验与冲突 | `tst_memorymanager::revisionReplay`（`version_mismatch`） | A |
| `invalid_event_time` 拒绝 + lifecycle/time_scope 存活 | `tst_memorymanager::matterLifecycleAndTimeScopeSurviveRevision` | A |
| 重试不覆盖更正 | `tst_memoryagent::observationRecoveryDoesNotOverwriteCorrection`（`base_mismatch`） | A |
| 跨渠道更正连续性 | `tst_memoryagent::actualCrossChannelCorrectionContinuity` | A |
| 提交后快照读取一致性 | `tst_cognitivesnapshot`（`commitObservation` → snapshot） | A |

### 8.2 缺口（无测试，仅源码可证）

| 缺口 | 说明 | 等级 |
|---|---|---|
| 同 proposal 内同 matter 两条 change | 代码会整体回滚（`source_order`），但无专门断言 | B |
| 事务中途失败后的库状态 | 仅依赖 `abort()` 语义，无"注入失败后校验零残留"的测试 | B |
| `disputed` 端到端（提交→heads→投影） | 只有投影枚举断言，无"disputed 事项在 heads 中仍是 disputed 且旧版本不变"的测试 | B |
| 两时间字段单侧缺失/不等的提交行为 | 无任何测试；提交层不拒绝、不告警 | B |
| heads 截断（LIMIT 48 / LIMIT 32 / depth 8） | 无"matter 数量超限时模型看不到旧版本"的测试 | B |
| 一个 source 写 8 条 revision 的上限 | 形状校验有 `changes ≤ 8`，无边界测试 | B |

---

## 9. 已确认问题（按严重度）

| # | 问题 | 影响 | 等级 |
|---|---|---|---|
| P1 | `event_time` 与 `semantics.time_expression` 互不校验，允许单侧缺失或互相矛盾 | 模型提案的笔误可直接成为"权威时间表达"；P0-C 若消费该字段会放大 | B |
| P2 | `matterHeads` LIMIT 48 / `internalMatters` LIMIT 32 + depth 8，老 matter 可能不在提案上下文里 | 模型给出的 version 过旧 → `base_mismatch` → 该 source 反复重试直至 `review_required` | B |
| P3 | `time_anchor` 四分支中，`reported` 与 `priorReported` 直接当作锚点 | 设计内，但锚点若被误读为事件时间会重演 P0-A 类问题（当前投影已隔离，属潜在） | B |
| P4 | 抽取原始响应、提交入参无日志 | 40/65/5 只能定性归因，不能逐条复盘 | C |

**未发现问题**：revision 覆盖、事务泄漏、重复 revision、旧事实被静默改写。

---

## 10. 尚无法判断的问题（D）

1. 40/65/5 中每一条究竟是"模型只给了一侧"还是"两次抽取结果被合并"——缺抽取日志。
2. 是否存在模型给出 `event_time` 与 `time_expression` 语义不同（如"昨天晚上" vs "昨晚"）却被当作同一表达继承 anchor 的样本——需要逐条比对 input 原文。
3. `review_required` 的 source 在实际库里是否真的存在未消费的纠正信息——需统计 `cognitive_source.outcome='review_required'` 与对应 input。

---

## 11. 建议的最小修复顺序（仅建议，未实施）

| 顺序 | 动作 | 理由 |
|---|---|---|
| 1 | **观测先行**：在 `commitObservation` 中记录（不改数据）字段组合审计行：`event_time` 与 `time_expression` 的单侧缺失/不等 | 零语义风险，能让 P0-C 有真实样本 |
| 2 | **heads 截断可观测**：记录每次提案实际下发的 matter 数量与是否被 LIMIT 截断 | 解释 `base_mismatch` 重试的真实占比 |
| 3 | 再决定是否对 P1 做硬校验（拒绝 or 标记 `expression_conflict`） | 会改变抽取行为，需评审 |
| 4 | 若要做 disputed 端到端测试 | 补 B 级缺口，不改行为 |

---

## 12. 对九个必答问题的结论

| # | 问题 | 结论 |
|---|---|---|
| 1 | Matter 更新是否有可靠事务边界 | **有**（A）。单事务覆盖 change + 历史证据 + source 状态，任一步失败整体回滚 |
| 2 | 同一来源重复提交是否真正幂等 | **是**（A）。PK(matter,version) + UNIQUE(matter,source) + `source_order` + 租约式领取四层，库中 0 冲突 |
| 3 | Revision 能否完整保留演化历史 | **能**（A）。只 INSERT、无字段 UPDATE；旧版本保留，`initial_quote/initial_reported` 可取到首版 |
| 4 | 是否因部分字段更新导致语义不一致 | **不存在字段级部分更新**；但存在**两字段互不校验**（B），后果是单条 revision 内可能自相矛盾 |
| 5 | disputed 与用户更正是否有清晰独立路径 | **有路径但不独立成状态机**（B）：都是"新增 revision + 状态标记"，旧 revision 不变；certainty 不传播到时间字段 |
| 6 | 40/65/5 能否由当前源码解释 | **能解释成因类型**（模型提案单侧缺失/不等，保存层不会丢）；**不能逐条判定**（D） |
| 7 | 是否存在必须优先修复的问题 | **无阻断性问题**。P1（两字段互不校验）建议先做观测 |
| 8 | P0-B 是否需要数据库结构调整 | **不需要**。约束已足够，缺的是观测与校验策略 |
| 9 | 是否可以进入 P0-C | **可以**，但需接受"历史时间表达不可全量追溯"，并先做 §11 第 1 步观测，避免 P0-C 在不可解释的数据上开工 |

---

## 13. 边界声明

- 未修改源码、数据库、日志；未回填；未提交。
- 所有"文件:行号"均基于 `ceeb53a` 的本地工作副本。
- 涉及"实际有多少条受某问题影响"的结论，仅来自只读 SQL 统计；无法逐条回溯到抽取原文的部分已标注 D 级。
