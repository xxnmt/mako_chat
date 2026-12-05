# R12-C4-P 基线审计

基线为 `13e9a2d0b8bb0aff1adbd9fcfa11e9c12435d175`。

| 调用链 | 基线发现 | 处理依据 |
| --- | --- | --- |
| `LLMService::prepareReply` 与 `proactiveExpressionMessages` → `PromptAssembler::buildSystemPrompt` | 全局自由文本自身档案进入 system，且两入口权限条件不同 | `makoProfiles` 仅用于该拼接，可退役 |
| `generatePrivateReview` 与 Reflection 补查 | 分别读取提示词；旧标题缺失时保留全文，混合协议可能进入回顾 | 固定本轮快照，保留明确分隔和兼容诊断 |
| `AppController` → `extractMemoryAsync` → `memoryExtractionReady` | 提取包含全局自身档案，主体检查允许 `mako` | 上下行分别治理，情景记忆继续使用原有主体规则 |
| `benchmarkrunner::saveExtraction` → `upsertCharacterProfile` | Benchmark 另有读写路径 | 对齐生产提取行为，并在数据库写入口拒绝自身自由文本 |
| `ActionOutboxDispatcher` → `validateOutboxActionBeforeSend` | 既有语境版本能跨重启复验，提示词变化未纳入该版本 | 在已有 `attention_state` 持久化版本指纹并更新现有语境版本 |

旧表缺少资料来源字段，无法恢复自由文本的原始可见范围。原行保留，实际认知请求停止自动读取它们。可靠历史继续经现有记忆读取权限供模型按需使用。
