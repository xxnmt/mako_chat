# R12-C4 认知上下文收敛记录

本次从 `47dd820` 的干净工作区开始。验证使用 `build/stage-b` 隔离目标。本记录区分已修改的投影规则与仍需验证的入口。

## 现场基线

12 月 3 日 13:16 启动的日志中，三次前台请求报告助手历史引用正文不可见。18:19 主动消息经 QQ 协议接受并投影到历史，19:55 前台输入包含该主动消息。这条已工作的链路属于回归基线。日志只给出若干失败引用，无法还原每条触发原因。

## 第一批改动

- `PromptAssembler::buildHistoryMessages`、`CognitiveContextBuilder::ingestHistory` 和 `foregroundProjectionOptions` 共享历史正文与角色判定。过去助手证据截取原始回复 JSON，短期历史却只包含中文表达。现在三处对有表达、空表达、主动轮次和感知轮次的判断一致。
- 历史身份相同且已渲染正文包含证据片段时才允许通过历史去重。检索块实际截短后不能替代其他位置的完整证据。移除仅写未读的去重集合。
- `LLMService` 将前台与回顾对最终消息的重复度量收敛到 `measureProjection`。它是请求诊断，不能作为回答事实正确性的证明。
- Actual 单独开启时，事项、关注、活动、提醒也会传给投影。过去这些输入的复制仅受 Shadow 诊断开关控制。
- `recentPrivateReflection` 和关注路径共享 `buildConcernRecord`，沿用各自原有的可见性查询和事务状态。保留联系动机、未执行意图与目标会话可见的实际投递正文的区别。

## 已完成阶段验收

| 范围 | 下一项独立证据 |
| --- | --- |
| 各入口权限 | 已按前台、主动表达、Reflection、Concern、OpenWake、Activity 检查最终请求；事项、检索和回执共享本地/跨渠道及盲区口径。 |
| 上下文预算 | 前台与回顾共用最终请求去重指标；主动表达已接入 Actual；正文可见性是引用替代的前提。 |
| 意图接续 | retained 意图可与匹配关注同时进入前台，重启后仍可重新考虑；不会自动发送。 |
| 历史路径退役 | 工具可用时旧历史自动检索停用；无工具兼容路径保留。Actual 继续作为显式开关，Shadow 保留诊断。 |

## 隔离回归

100% tests passed, 0 tests failed out of 24

Total Test time (real) = 128.28 sec

本次使用串行全量 CTest。真实 DeepSeek 定向验收另通过：

- `realModelUnifiedContextIntegration`
- `realModelActualToolRecall:foreground`
- `realModelActualToolRecall:proactive`

完整交付、权限边界与未覆盖项见 [R12-C4 完成报告](R12_C4_REPORT.md)。
