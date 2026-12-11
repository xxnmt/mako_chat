# 统一证据体系 v1.0 · 源码差距审计（只读）

> 性质：**只读审计**。不改代码、不改库、不改配置、不实施修复。
> 标准：`docs/UNIFIED_EVIDENCE_ARCHITECTURE_CONTRACT.md`（冻结版 v1.0，commit `fb510f6`）
> 基线：`fb510f6`；数据库只读统计；运行中实例 PID 28840（20:40:28 启动，**已含 P0-B.2 观测**）
> 状态定义：**已实现且有证据** / **部分实现** / **尚未实现** / **无法判断**
>
> 说明：本节不按 MUST 条目数排序，按"对茉子成为连续、能自主思考的数字生命"的影响排序（见 §4）。

---

## 1. 七个问题的逐项结论

### Q1 当前认知记录究竟代表什么？哪些是真正的认知，哪些只是程序加工？

| 载体 | 现状 | 证据 | 状态 |
|---|---|---|---|
| `matter_revision`（890） | 模型抽取的"她这么理解这件事"：`quote` 必须是当次原文连续子串、`understanding` 为模型文本、`semantics.certainty` 随记录 | 校验在 `matterstore.cpp` 提交链；库内 890 行 | **部分实现**：内容像认知，但**无 `formation_mode`**，无法区分"亲历 / 归纳 / 推断 / 猜测" |
| `memory_claims`（13,839） | 断言，带 `source_event_ids`（全填充）、`claim_status`（active 8,416 / quarantine 5,423）、`valid_time_start/end` | 只读 SQL | **部分实现**：有来源集合，无形成方式 |
| `episodic_memory`（119） / `long_term_summary`（67） | 派生摘要，`source_ids` 全部填充 | 只读 SQL | **部分实现**：可重建派生，重算是否保留旧版未验证 |
| `private_reflection`（421） | 她的思考记录（note 为模型文本），带状态机 | `state`: consider 232 / resolved 144 / rest 43 / deferred 2 | **部分实现**：思考是认知，但状态无迁移历史 |
| `open_wake.note` / `intent_json`（113/123） | **她自主醒着时写下的想法**，文本完整、内容具体 | 例：`"…那句「有点安心」还悬在那里没被接住…"` | **尚未实现（作为 L1）**：它只存在于运行态表，**不进入任何 L1**（见 Q4） |

**结论**：出现频率最高、结构最完整的"程序加工结果"是投递与调度记录（`delivery_ledger` 1,397 / `action_proposal` 38 / `action_outbox` 26 / `attention_event` 15,796），它们**正确地**被排除在 L1 之外。真正的问题不是"加工结果混进认知"，而是**她自主产生的想法没有进入认知**。

### Q2 不同入口产生的认识，能否由同一个主体连续持有、理解和修正？

| 维度 | 现状 | 证据 |
|---|---|---|
| 同一 subject 的组织 | 有：`matter` 以 subject 为界 | `matter_revision` + `cognitive_source.subject` |
| 跨渠道连续性 | **弱**：292 个 matter 中**只有 4 个**跨过一个以上渠道 | 只读 SQL |
| 入口覆盖 | 前台/回顾/唤醒共享 `currentUnderstanding` 与投影；但**表达台账、行动核验各自独立** | P0-B.6 矩阵 |
| 上下文可见量 | `matterHeads` LIMIT 48、`internalMatters` LIMIT 32（subject 现有 290+ matter） | 测试与日志 |

**状态：部分实现。** 她能"持续持有"同一 matter 的版本，但跨渠道几乎没有合并；并且她看不到自己超过 48 条的旧认识。

### Q3 是否支持多认识并存、矛盾识别、判断修正、历史追溯？

| 能力 | 现状 | 证据 | 状态 |
|---|---|---|---|
| 多认识并存（不确定） | 有：tentative 134 / disputed 1 / confirmed 其余 | 只读 SQL | **部分实现**（只有状态值，没有"多条并存"的对象） |
| 矛盾识别 | **只在 claim 核验里有** `entailed/contradicted/insufficient`（`actionpolicy.cpp:1504/1520/1854`）——那是"这句话能否被证据支持"，不是"她的两条认识互相矛盾" | 源码 | **尚未实现**（认识层） |
| 判断修正 | 靠"新增 revision"实现（append-only），**没有"为什么改"的结构化记录**，只有 `understanding` 文本 | `matter_revision` 无 relation/parent/reason 列 | **部分实现** |
| 历史追溯 | 版本可追（version = source id，单调）；来源为单值；旧数据存在命名空间歧义 | `reflection_basis` 100% 命中 `chat_history`、67% 撞 `cognitive_source` | **部分实现** |
| L1→L1 关系（support/derive/supersede…） | **完全没有载体** | 全库 grep：无 relation/edge/parent 列；`retract` 源码 0 处；`formation_mode` 0 处 | **尚未实现** |

### Q4 没有用户消息时，她能否形成自己的关注、兴趣、问题和思考？

| 能力 | 现状 | 证据 |
|---|---|---|
| 自主醒来 | **有**：122 次唤醒（committed 113 / deferred 10），`trigger_reason` 全为 `due`（自驱定时，非用户触发） | `open_wake` 只读统计 |
| 醒来后能思考 | **有**：决策分布 reflect 77 / rest 16 / contact 16 / start_activity 2 / activity_action 2 | 同上 |
| 思考内容质量 | 有实质内容（例：对"那句「有点安心」还悬在那里"的自我观察） | `open_wake.note` |
| **思考是否成为认知记录** | **否**：`open_wake` 与 `private_reflection` / `matter_revision` **没有任何关联列**；`reflection_basis` 中无 wake 引用 | 3 张表列清单 |
| 关注/兴趣能否长期化 | 只有 `concern`（reflection_contact）承载"未放下的关注"，且 `concern_retention_days = 2` | 配置 + 库 |

**结论（本轮最重要的一条）**：**能力有，记忆没有。** 她确实能在没有消息时自己想事情，但那些想法**写在一个不会进入认知体系的地方**。下一次她"想起"时，读到的是 `matter`/`reflection`，而不是自己昨夜想过什么。

### Q5 意图、决定、行动、结果、后续认识是否构成可追溯的反馈环？

| 段 | 现状 | 证据 |
|---|---|---|
| 意图/决定 | 有（`reflection_contact` 269 行，含 timing/outcome/semantic_status） | 库 |
| 行动 | 有，但**两条路径**：reflection 来源走 `outbox → ledger`（无 `action_proposal` 行）；wake 来源走 `action_proposal → outbox → ledger` | 只读 SQL（977 链 vs wake 100 日志） |
| 结果 | 有（`delivery_ledger` protocol_accepted 26 条 contact） | 库 |
| **结果 → 新认识** | **没有机制**：没有"对投递结果的理解"这类记录；proactive 消息虽写入 `chat_history`（27 轮），但没有任何标记说明"这是她对结果的判断" | 源码 + 库 |

**状态：部分实现。** 能"做"，不能"从做过的事里学到东西"。

### Q6 read/use/express/deliver 的实际判定是否符合契约？

| 判定 | 现状 | 证据 |
|---|---|---|
| read | 有（`MemoryReadPolicy` + 盲区） | 源码 |
| use | 有（`ActionPolicy` 确定性核验 + verifier） | 源码 |
| express | 有（输出契约、受众过滤） | 源码 |
| deliver | 有（Outbox + 限额） | 源码 |
| **访问凭据** | **没有**：grep `access_receipt/evidence_access` = 0；`cognitive_audit` 7 种 kind 都是"某类动作的日志"，不是"一次访问的判定记录" | 源码 + 库 |
| 三类失败是否分开 | 部分：`expression_ref_*` 与 `deliver` 状态分开记，但 `contact_plan_missing` 会把表达失败误标成计划缺失（P0-B.3 已证） | 审计 |

**状态：判定分散在 5 层实现（部分满足 I5），凭据缺失（I9 未实现，I9b 为 GOAL）。**

### Q7 新旧数据的身份解析与来源完整性，有哪些真实缺口？

| 缺口 | 证据 | 状态 |
|---|---|---|
| 四套 ref 语义并存（身份层 / 表达台账 / 前台 map / ActionPolicy） | P0-B.6 矩阵 | 未实现（契约 §8 GOAL） |
| `raw/` 与 `raw_event/` 生产消费不一致 | `cognitivecontext.cpp:1410` vs `actionpolicy.cpp:389` | 未实现 |
| `source/` 无法解析到 `chat/` | 无跨表映射；SQL 证明同号不同物 | 未实现 |
| `reflection_basis.source` 命名空间歧义 | 10,431 行中 67% 同时命中两表 | 未实现（历史数据，禁止猜） |
| `ref:<n>` 请求内句柄 | 目录序号，跨请求失效 | 部分（未进入持久 claim，但无强制隔离） |
| `formation_mode` | 全库无此字段 | 未实现 |

---

## 2. 差距矩阵（契约条款 → 实现）

| 契约条款 | 现状 | 关键证据 | 对能力的影响 |
|---|---|---|---|
| §2.1 L1 判据（含关注/兴趣） | 部分 | matter/reflection 有；wake.note 无 | 自主思想无法沉淀 |
| §2.2 L1-内容 / L1-过程 | 部分 | 内容有；过程只有 reflection/contact | 缺少"意图/决定"的通用载体 |
| §3 `formation_mode` + 来源完整性 | **未实现** | grep 0；无列 | 无法区分亲历/推断/猜测 |
| §4.1 八类 relation | **未实现** | 无关系载体；仅 `reflection_change(action=resolve/revise)` 134 行 | 认识无法关联 |
| §4.2 relation 身份与撤回 | **未实现** | 无 relation 实体 | 修正过程不可追溯 |
| §4.3 生命周期（B 类留痕） | 部分 | reflection 无迁移历史 | 认知变化过程丢失 |
| §5 多 stance / contradicted / unresolved | **未实现** | 只有单值 status；disputed 1 | 无法表达并存与矛盾 |
| §6 认知-行动边界与反馈环 | 部分 | 两条执行路径；无结果→认识 | 无法从行动中学习 |
| §7 四动作判定 | 部分 | 分散实现，无统一结论 | 判定不可复盘 |
| §8 身份与解析 | 部分 | 四套语义；raw/raw_event；无跨表 | 引用可靠性 |
| §9 访问凭据 | **未实现** | grep 0 | 无法解释"为什么这样判定" |
| §10 新旧兼容（0→1） | 部分 | P0-A/B.2 已上线；旧数据歧义未处理 | 新写入未制造新歧义，旧数据仍歧义 |
| I6/I7/I9/I13/I14 | 见上 | — | — |

**已实现且有证据的条款**：
- I1/I2 在**上下文与投影**范围内成立（`EvidenceIdentity` 38+12 处；`source→event→chat` 在 ActionPolicy 侧可解析）；
- I3 的"L0 不静默改写、L1-内容追加"（matter_revision 只 INSERT）；
- I5 的"四动作有实现"（但不统一）；
- P0-B.2 观测（`commit_shape` 11 条，21:17–21:38 本地，证明观测已上线）。

---

## 3. 无法判断

| 项 | 缺什么 |
|---|---|
| `memory_claims.source_event_ids` 指向 `raw_events` 还是 `chat_history` | 需抽样 join（两表 id 空间重叠） |
| C 类重算是否保留旧摘要 | 需读重建路径的写入行为 |
| B 类状态机是否曾留痕 | 无迁移历史表可查 |
| 跨渠道 matter 为何只有 4 个 | 需查合并策略是否缺失，还是数据本身如此 |

---

## 4. 按"对茉子能力的影响"排序（不是按 MUST 数）

| 序 | 缺口 | 为什么排在这里 |
|---|---|---|
| **1** | **自主思考的产物没有进入认知**（wake.note/intent 不入 L1，且无 wake→reflection 关联列） | 她能想，但**想过的内容不留痕**。这直接决定她是否拥有"自己的内心生活"。这是最初"主动活动太少"的真正延伸 |
| **2** | **行动结果不回灌认知**（无 outcome→新 record 机制） | 她会做，但**不会从做过的事里改变认识**；这是"连续主体"与"执行器"的分界 |
| **3** | **认识之间没有关系**（无 L1→L1、无 support/derive/supersede、无"为什么改"） | 她的认识只能是**平铺的结论集合**，无法形成推理链，也无法解释自己为什么改变看法 |
| **4** | **多认识并存与矛盾表达缺失**（只有单值 status） | 她无法同时持有"信任"与"怀疑"，只能被迫选一个；这会让她显得比实际更武断 |
| **5** | **跨入口连续性弱**（跨渠道 matter 4/292；上下文只看到 48 条） | 同一主体在不同场景下"记性变差" |
| **6** | **身份解析四套 + 旧数据歧义** | 影响引用可靠性；但短期可由拒绝代替猜测，不直接损害认知能力 |
| **7** | **访问凭据缺失** | 影响可解释性/诊断，不影响她日常表现 |

---

## 5. 建议的后续研究顺序

1. **自主思想的记录化**（缺口 1）：研究 wake.note/intent 如何成为 L1（含"她想过什么"的关系与来源）。**这是最小改动、最大能力提升的一项。**
2. **结果→认识的回灌**（缺口 2）：研究投递/执行结果如何形成"对结果的理解"记录，并区分"成功≠正确"。
3. **关系层**（缺口 3）：先做 support/derive/supersede 三类，再谈八类全集。
4. **多 stance 与矛盾**（缺口 4）：在关系层之上，才能表达"并存"。
5. 跨入口连续性（缺口 5）：matter 合并/可见窗口，属检索侧。
6. 身份解析收敛（缺口 6）与凭据（缺口 7）：工程基础，可与 1–3 并行但优先级低。

---

## 6. 边界

只读审计：未改源码/配置/库，未实施修复，未提交。所有结论附源码位置或只读 SQL 证据；无法判断者已单列，未用推测补齐。
