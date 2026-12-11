# P0-B.3 只读审计：主动联系链路的 ActionOrigin 契约与失败反馈

> 类型：**只读审计**（未改代码、未改配置、未改运行行为、未提交）
> 基线 commit：`354adbe`
> 数据：`app_data/logs/`（83 份，2026-10-31 → 2026-12-11）、`QianDaoMoZi_memory.db`（只读）
> 证据等级：**A**=日志与源码共同确证；**B**=源码可证；**C**=仅日志现象；**D**=证据不足

---

## 1. ActionOrigin 完整调用链

```
① 唤醒领取（app/privatereview.cpp:760-800）
   open_wake 行 → CognitiveOrigin::forOpenWake(id, version, runId, scope, epoch)
   → 作为 thread.origin 进入回顾线程（键：id / version / run_id / scope / epoch）

② 表达阶段（cognition/llmservice.cpp:3990-4098）
   thread.kind == "open_wake" 且 decision=="contact" 且 allow_contact 且新契约
   → startProactiveExpression(intent, true, cb)
   intent.origin = thread.origin（原样传递，llmservice.cpp:4073）

③ 表达成功 → 构建 ActionOrigin（llmservice.cpp:4886-4935）
   wakeId/wakeVersion/wakeRunId/wakeScope/wakeEpoch ← thread.origin
   若 `wakeId<=0 || version<=0 || runId 为空` → emitWithPlan(actionWithheldOutcome({}, "contact_plan_missing"))   // :4892-4894
   ActionOrigin::forWake(...) → toJson() 写入 plan.origin（:4903-4909）
   verifyActionProposal(request, emitWithPlan)

④ 表达失败/拒绝 → buildExpressionOutcome 的失败分支（llmservice.cpp:4014-4027）
   contact 被 withhold，`_action` 只写 {state, semantic_status, withhold_reason}
   **不写 origin**；且回调里 `if (outcome.first)` 才继续，失败分支不再进入 ③

⑤ 消费端校验（app/privatereview.cpp:1658-1683）
   plan = proposal._action
   ActionOrigin::fromJson(plan.origin) → 空对象直接返回 `invalid_origin_json`（actionorigin.h:162）
   任一字段不匹配 → contact_rejected reason=contact_plan_missing detail=<planError>
```

`ActionOrigin` 序列化字段（`actionorigin.h:137-148`）：`kind / ref / id / version / run_id / scope / context_epoch / target_channel / target_session`。
解析校验（`:155-210`）：未知 kind、id≤0、version≤0、ref 与 kind+id 不自洽、wake 缺 run_id/scope、scope≠owner、target 冲突 —— 全部拒绝，**不回退默认值**。

---

## 2. `invalid_origin_json` 根因判断

### 2.1 事实（A 级）

日志中 `[OpenWake] contact_rejected reason=contact_plan_missing` 共 **7 次**，全部 `detail=invalid_origin_json`：

| wake | 时间 | 同号 `[Contact] proposal` 的真实 reason_code |
|---|---|---|
| 49 | 12-05 08:06 | `proactive_expression_failed:expression_ref_unregistered` |
| 69 | 12-06 17:01 | `proactive_expression_failed:expression_ref_unregistered` |
| 70 | 12-06 18:37 | `expression_declined`（模型选 defer） |
| 75 | 12-07 09:42 | `expression_declined`（模型选 close） |
| 90 | 12-08 15:59 | `proactive_expression_failed:expression_ref_unregistered` |
| 108 | 12-10 11:58 | `proactive_expression_failed:expression_ref_authority_mismatch` |
| 120 | 12-11 18:55 | `proactive_expression_failed:expression_ref_unregistered`（`unresolved claim ordinal=0 ref="chat/633"`） |

**7/7 都是表达阶段先失败**，随后 `_action` 没有 origin，被消费端报成 `contact_plan_missing / invalid_origin_json`。

### 2.2 判断

| 假设 | 判定 |
|---|---|
| 生产端没生成 origin | **否**（成功路径 `:4903` 一定构造并写入 origin） |
| 序列化失败 | **否**（`toJson` 纯字段拼装，日志中无相关异常） |
| 传递中丢失 | **否**（`_action` 由同一回调写入，未跨序列化边界） |
| 消费端契约与生产端不一致 | **否**（成功路径字段名与 `fromJson` 读写一致） |
| origin 过期/版本不匹配 | **否**（该类会报 `invalid_origin_version`/`mismatch`，日志中 0 次） |
| **失败分支不写 origin，消费端把它当成"计划缺失"** | **是（B 级）**：`llmservice.cpp:4021-4025` 的 withheld plan 无 origin；`privatereview.cpp:1662-1683` 一律按 plan 契约校验 |

**结论**：`invalid_origin_json` 是**二次错误码**，掩盖了真实原因（表达失败/被拒）。它不是独立的 origin 契约缺陷，而是"失败路径的诊断文案与成功路径共用同一套错误码"造成的误标。

### 2.3 真正值得追的上游（D 级，需下一轮）

`expression_ref_unregistered` 出现 **5 个 id**：表达阶段声称引用了某个 ref，但该 ref 不在本次请求的证据台账里（例：今天 18:55 的 `chat/633`）。
它可能是"模型编了 ref"，也可能是"台账登记遗漏"。**本次证据不足以定性**，需要单独审计表达阶段的 ref 台账登记逻辑。

---

## 3. `contact_reason_missing` 根因判断

### 3.1 契约（B 级）

`cognition/contactintentvalidation.h:7-27`：

- `reason` 必须是字符串、非空、≤240、且通过内容过滤；
- **对 `next_chat` / `private` 同样强制要求 reason**（第 21 行 `if (timing != "now") return {}` 之前就校验）；
- `now` 额外要求 message 非空、≤300、通过过滤。

调用点：`llmservice.cpp:4115`、`privatereflection.cpp:1095`、`:1445`。

### 3.2 现象（A 级）

13 次 `contact_reason_missing` 的上下文全部呈现同一形态：

```
[Semantic] contact withheld reason= "contact_reason_missing"
[Contact] proposal id=702 requested_timing=next_chat final_timing=none motivation_type=self_desire claim_count=0 reason_code=contact_reason_missing
[Reflection] contact_rejected 702 1 "contact_reason_missing"
[Reflection] committed 702 1 "consider" "next_chat"
```

即：她提出的是 **`next_chat` / `private`**（"留到下次聊 / 自己留着"），不是 `now`；因为没写 reason，**整条 contact 意图被丢弃**，只保留 `consider` 记录。

### 3.3 判断

| 假设 | 判定 |
|---|---|
| 提示词没要求 reason | **有待确认（D）**：schema 文本（`llmservice.cpp:201/209`）列出 `contact{timing,reason,...}`，但未逐字强调"next_chat/private 也必须有 reason" |
| 模型没生成 | **C 级**：13 次 claim_count=0 且 reason 为空，符合"没生成" |
| 解析后丢失 | **未发现证据（D）**：`contact["reason"]` 直接从提案取，中间无裁剪逻辑 |
| 校验要求未传达 | **偏向成立（C）**：模型把 reason 当成"now 才需要"的字段 |
| 失败后有反馈机制 | **仅对 `now` 有 repair 链**（`repair_failed` 日志存在）；next_chat/private 的 shape 失败**只记 reject、不回传**（`privatereflection.cpp:1095-1105`） |

**结论**：`contact_reason_missing` 不是"消息丢失"，而是**校验契约与模型理解之间的口径差**，且失败后没有反馈、直接丢弃意图。

---

## 4. proposal ID 级别统计核对（修正上一轮汇总口径）

上一轮我用的是"行数"，与"提案数"不可直接相减。按 ID 关联后：

| 口径 | 数值 |
|---|---|
| `[Contact] proposal` 行数 | 343 |
| 不同 proposal id 数 | **288** |
| 其中出现 `requested_timing=now` 的 id | **75** |
| `requested_timing=next_chat / private` 的 id | 其余 213 |
| 最终成功拿到 `final_timing=now` 的 id | **16** |
| 请求过 now、但全部结果为 none 的 id | **57** |
| 同一 id 出现多条提案（重试/多版本） | 36 个 id |
| `contact_rejected`（wake 路径） | 7 次 / 7 个 wake |

**被拦的 57 个 id 的最后一条原因分布：**

| 原因 | id 数 |
|---|---|
| `claim_coverage_incomplete` | 17 |
| `expression_declined` | 9 |
| `truncated` | 9 |
| `repair_failed` | 6 |
| `proactive_expression_failed:expression_ref_unregistered` | 5 |
| `verifier_insufficient_noncore` | 4 |
| `invalid_ref` | 3 |
| `proactive_expression_failed:expression_ref_authority_mismatch` | 3 |
| `stale_ref` | 1 |

**口径说明（重要）**：

1. `proposal id` 在两条来源里**不是同一命名空间**：reflection/concern 用 `turn_id`，open_wake 用 `wake_id`。同一个数字可能同时是某个 turn 和某个 wake（本次统计未做命名空间区分，因此"同 id 多提案"里含少量跨来源噪声）。
2. 16 个成功 now 中，只有部分能在 `reflection_contact` 里对上（wake 来源的成功走 `delivery_ledger`，不写 `reflection_contact`）。
3. 因此**不能**用 `75 − 57 = 18` 直接推导"挽救后的发送量"；能确认的只是：75 个提出 now 的意图里，16 个真正发出。

---

## 5. 两个问题是否独立、是否有共同上游

| 维度 | `invalid_origin_json` | `contact_reason_missing` |
|---|---|---|
| 发生阶段 | 提交/消费阶段（plan 契约校验） | 提案形状校验（`contactIntentShapeError`） |
| 触发条件 | 表达失败后的 withheld plan 无 origin | 提案缺 reason |
| 影响面 | 7 次，全部是 wake 路径，**且都已因表达失败被 withhold**（不额外损失） | 13 次，丢的是 next_chat/private 意图（不打扰任何人，却被丢弃） |
| 是否独立 | **是**，两者代码路径不重叠 | **是** |
| 共同上游 | **是**：两处都在"提案产物不完整"时选择了"丢弃 + 记一个笼统错误码"，而不是"回传原因让人/模型修正" | 同左 |

一句话：**它们不是同一个 bug，但共享同一种设计缺陷——失败原因不回流。**

---

## 6. 最小修复建议（未实施）

| 优先级 | 建议 | 影响面 | 备注 |
|---|---|---|---|
| P1 | 失败分支的 withheld plan 带上 `origin`（或让消费端在 `withhold_reason` 已存在时跳过 plan 契约校验） | 只改诊断与校验分支，不改发送行为 | 可让 7 次误标变成真实原因 |
| P1 | `contact_reason_missing` 对 `next_chat/private` 放宽为"可空"，或给它一个默认 reason（如"留到下次"） | 会让被丢弃的意图重新落库，可能改变她的"想提未提"记录 | 属于**行为变更**，需评审 |
| P2 | 把 shape 错误回传给下一轮（复用 `previous_error` 机制） | 需要新提示词槽位 | 只对 now 有 repair 链，next_chat/private 无 |
| P3 | `expression_ref_unregistered` 单独审计（ref 台账登记逻辑） | 未知 | 本次证据不足 |

**不建议**：放宽 claim coverage、提高预算、改 quiet_hours —— 与本审计发现无关。

---

## 7. 需要新增的测试

| 用例 | 断言 |
|---|---|
| withheld plan 不含 origin 时，消费端报出的原因 | 应为真实 `withhold_reason`，而非 `contact_plan_missing` |
| `expression_declined` 场景 | 不应产生 `contact_plan_missing` 日志 |
| `next_chat` 缺 reason | 现状：意图被丢弃（锁定行为）；修复后：保留意图并记 `reason_missing` |
| `contactIntentShapeError` 对三种 timing 的 reason 要求 | 明确 next_chat/private 是否强制 |
| 同一 wake 两次 attempt | 不产生两条相互矛盾的 contact_rejected |
| `invalid_origin_json` 与 `invalid_origin_version` 区分 | 两种错误码不被混用 |

---

## 8. 未知项（不做推测）

1. `expression_ref_unregistered` 里 `chat/633` 这类 ref 是模型编造，还是台账漏登记 —— **D**。
2. 13 次 `contact_reason_missing` 中，有多少原本会变成 `now` —— 无法判断（这些提案 requested_timing 全是 next_chat/private）。
3. `proposal id` 跨命名空间的重合程度 —— 需要按 `source_kind` 分区重算，本次未做。
4. 表达阶段的 ref 台账具体登记范围 —— 需要读 `ProactiveExpression` 实现，本次未展开。

---

## 9. 边界声明

本次只读：未改代码、未改配置、未改日志、未重跑主动链路、未提交。所有数字来自上述日志与只读 SQL。
