# 阶段 0 设计：OpenWake 证据使用观测（v2，只读设计）

> 性质：**观测设计 v2**，不实施。不改提示词、不改决策结构、不改模型输出 schema、不改唤醒频率。
> 修订依据：本轮评审六项意见（引用提及命名、rest 判定、逐条标记、五项决策、写入隔离、四项验收）。
> 依据：v2 研究、契约 v1.0（`fb510f6`）；基线 `d48c96e`
> 标注：**【已证】** / **【设计】** / **【待验】**

---

## 0. 目标与硬边界

**目标**：在不改变她思考方式的前提下，回答"她醒来时接触了什么信息"。

**硬边界**【设计】：

| 禁止 | 原因 |
|---|---|
| 改提示词 / 加输出字段 | 一改即非观测 |
| 改决策结构、终态语义、唤醒频率 | 污染对照基线 |
| 写数据库 / 改 schema | 阶段 0 只观测 |
| 记录正文或任何文本派生量 | 隐私；且会把观测变成思想分析系统 |
| 由观测代码替模型补来源 | 违反契约 I6 |

---

## 1. Q1：最终模型输入在哪里形成

### 1.1 装配点（【已证】）

| 步骤 | 位置 |
|---|---|
| messages 初装配 | `llmservice.cpp:3155-3168` |
| 快照消息替换为投影 JSON（actual 模式） | `:3319-3327` |
| 缺 `time_context` 时补统一时间块 | `:3330-3334` |
| **最终请求体序列化并 POST** | **`:3397`** `m_extractManager->post(req, QJsonDocument(body).toJson(Compact))` |

### 1.2 两条路径（【已证】）

- `actualEnabled` 真 → 投影替换（actual 路径）；
- 假 → legacy 装配。

**两条都观测，但分开统计**（见 §7 Q3）。

---

## 2. Q2：证据曝光集合

### 2.1 来源（【已证】）

| 来源 | 提供 |
|---|---|
| `projection.projection_refs`（`:3340`） | 最终输入中出现的引用清单 |
| `shadowContext.evidence` | 每条引用的身份（kind/version/facet） |
| `measureProjection` 的 `stats` | **全局**去重/裁剪计数 |
| `unresolved refs`（`:3304-3310`） | 最终输入里解析不到的引用 |

### 2.2 记录字段【设计】

```
wake_id, kind, mode(actual|legacy), request_hash, messages_hash
exposure[]: { ref, kind, version, facet, order }
exposure_coverage: full | partial | unknown
global_counts: { exposure_total, unique_refs, dedup_rows, budget_omitted }
unresolved_refs[]
```

### 2.3 逐条标记的严格规则（评审修正）

- **只有当现有产物提供逐条标记时**，才记录该条目的 `duplicated` / `truncated`；
- 若只有全局统计，**只记全局计数**，不得把全局数字摊派到具体条目；
- 无法对应到具体证据 → 记 `unknown`，**不补猜**。

> 理由：观测系统不能重新引入"身份与来源不准确"——那正是统一证据体系要消灭的问题。

---

## 3. Q3：如何识别"显式引用提及"

### 3.1 命名修正（评审通过）

| 旧称 | 新称 | 含义 |
|---|---|---|
| Cognitive Reference | **Explicit Reference Mention** | 输出中**明确出现**的引用句柄 |
| `referenced_exposed` | `mention_matches_exposure` | 句柄在曝光集合内 |
| `referenced_unexposed` | `mention_not_in_exposure` | 句柄不在曝光集合内 |
| `unknown` | `reference_unknown` | 无可识别句柄 |

**认知边界（必须写清）**：

> 阶段 0 只能观测"她**说出了**哪些引用"，**不能证明**她内部实际使用了哪些证据。句柄匹配不等于认知使用。

### 3.2 方法【设计】

- 不要求模型输出 `refs`；
- 只解析现有输出文本中的句柄形态（`chat/N`、`source/N`、`ref:N`、`wake/N`、`reflection/N`、`activity/N`…）；
- 无句柄 → `reference_unknown`，**不得**推断"未使用证据"。

### 3.3 度量而非目标【设计】

提及命中率是诊断指标，不是优化目标。

---

## 4. Q4：结果分类（含归一化前的判定）

### 4.1 六类运行态【设计】

| 运行态 | 判据 |
|---|---|
| `rest_explicit` | **归一化前**模型明确返回 `rest` |
| `thought_valid` | note 非空且结构可解析 |
| `output_invalid` | 响应已返回但无效（`empty_completed` / `invalid_json` / `missing_content`） |
| `technical_failure` | 网络/超时/`response_truncated` |
| `deferred` | 未完成或被推迟（`state=deferred`、`eligible_at` 后移） |
| **`rest_unverified`** | 最终结果被归一为 rest，但**无法确认**原始选择 |

### 4.2 必须记录归一化前的值（评审修正）

`llmservice.cpp:3969` 存在"空 note → rest"的归一。因此：

- **捕获点**：在 `emitPrivateReviewResult` **变更 proposal 之前**记录 `decision_raw`；
- 记录 `decision_raw` 与 `decision_final` 两个字段；
- 若捕获不到 `decision_raw` → 记 `rest_unverified`，**不得**默认判为主动休息。

> `note` 为空 ≠ 她没有思考。

### 4.3 字段【设计】

```
decision_raw, decision_final, run_state
detail: { finish_reason, protocol_error, network_error, elapsed_ms, note_len }
```

---

## 5. Q5：记录载体与隐私（含五项决策）

### 5.1 载体【设计】

- 本地 JSONL：`app_data/observability/wake_observation.jsonl`；**不进数据库**；
- 按 request / outcome / final 及可选 action / receipt 分行，单行上限 8192 字节，以实际写入字节数统计空间；
- **不采样，完整记录**（规模允许；采样会漏掉异常与特殊组合）。

### 5.2 白名单（评审决策 Q1、Q5）

**允许**：id、kind、version、facet、order、布尔、计数、长度、哈希、固定枚举。
**禁止**：note / message / 证据正文；**亦禁止任何文本派生量**（首句哈希、摘要、关键词、情绪标签）。

**工程约束**：

1. 只有预定义字段可写入；
2. 字符串字段必须来自固定枚举或经格式校验的身份标识；
3. 序列化失败或出现未知字段 → **丢弃该条并计数**，不得退化为输出原始对象；
4. 敏感词过滤只作额外防线，**不作主防线**。

### 5.3 保留与访问【待验】

建议 14 天；仅本机；文件系统权限控制。

---

## 6. Q6：行为不变性验证（含运行期隔离）

### 6.1 两个不同问题必须分开（评审修正）

| 问题 | 验证方式 |
|---|---|
| **A：观测是否改变模型输入** | 相同 fixture / 上下文下，比较**最终请求体哈希**（配对实验） |
| **B：观测是否改变整个运行过程** | 运行期资源与副作用监控（见 6.3） |

### 6.2 哈希粒度（评审决策 Q2）

```
request_hash        // :3397 处最终 body 的规范化字节 SHA-256（主）
messages_hash       // 最终 messages 数组的规范化 JSON SHA-256（辅）
message_hashes[]    // 可选诊断，仅调试时启用
```

- **request_hash 必须在 `:3397` 的最终 body 上计算**，因为之后可能还带模型参数等字段；
- 若只对比 `messages_hash`，必须明确写"messages 一致，完整请求体未验证"；
- 哈希只用于一致性比较，**不是内容安全机制**。

### 6.3 运行期隔离与监控（新增）

| 约束 | 要求 |
|---|---|
| 观测关闭 | **零开销**：不序列化、不开文件、不计算哈希 |
| 观测开启 | 不新增模型调用、数据库写入、网络请求 |
| 写入方式 | 非阻塞：不占用 OpenWake 主执行路径（异步/追加写，不得等待） |
| 监控字段 | `observe_write_ms`、`observe_failures`（写入耗时与失败次数） |
| 失败隔离 | 观测失败不得改变决策、提交、投递结果；失败仅计数 |

### 6.4 对照方法与基线（评审修正）

- **613 条历史日志只作历史参考**，不是严格对照组；
- 请求体一致性必须用**相同 fixture、相同配置、相同上下文**，在观测开关两态下**配对**比较；
- 决策分布（`[Review] result`）只作**运行期辅助观察**，不要求随机模型短期完全一致。

---

## 7. 五项决策记录（正式写入）

| 编号 | 决策 | 结论 |
|---|---|---|
| Q1 | 是否记录 note_len 以外的文本派生量 | **不允许** |
| Q2 | request_hash 粒度 | **request_hash（最终 body）为主**；messages_hash 为辅；message_hashes 仅调试 |
| Q3 | legacy 路径是否纳入 | **纳入但独立统计**；身份不全则记 `exposure_coverage=partial/unknown` |
| Q4 | 是否采样 | **不采样**，完整记录 |
| Q5 | 敏感词过滤位置 | **不依赖过滤**，采严格字段白名单 + 失败丢弃计数 |

---

## 8. 阶段 0 验收标准（评审新增）

| # | 验收项 | 成功标准 |
|---|---|---|
| 1 | 输入观测 | 能识别并区分 actual / legacy 的最终输入路径 |
| 2 | 证据曝光 | 能准确记录**可解析**的证据身份；不虚构缺失信息；覆盖率如实标注 |
| 3 | 结果分类 | 能区分 `rest_explicit` / `thought_valid` / `output_invalid` / `technical_failure` / `deferred` / `rest_unverified` |
| 4 | 行为隔离 | 不改变请求内容、决策路径、数据库状态与行动结果；观测失败不影响业务 |

**研究目标**：运行一段时间后，能回答"茉子每次自主醒来时，究竟接触了什么信息？"

---

## 9. 未决问题（剩余）

| # | 问题 |
|---|---|
| 1 | `decision_raw` 的捕获点是否一定早于归一化（需实现时确认） |
| 2 | legacy 路径下证据身份的可解析程度（决定 `exposure_coverage` 取值） |
| 3 | 异步写入的实现方式（独立线程 / 队列）对调度时序的影响需实测 |

---

## 10. 边界

只读设计：未改源码/库/配置，未实施，未提交。所有【已证】附源码位置；【设计】与【待验】已分别标注。
