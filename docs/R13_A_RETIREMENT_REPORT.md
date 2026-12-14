# R13-A 历史机制退役报告

基线 `235a47f`。本轮仅退役已无消费者或已失效的配置/界面残留，不新增数据库版本、不改人格 Prompt、不触碰生产数据。退役项均保留用户文件中的旧键（保存改为保留未知键，不格式化清理）。

## 删除了什么、为什么可以删除

| 删除项 | 位置（文件/符号） | 为什么可删除 | 替代/保留 |
|---|---|---|---|
| `qq.group_retention_days` | `QQGroupMemoryConfig::retentionDays`（`memorypolicy.h`）；`ConfigManager` 的读取与 `effectiveSettings` 写回；`settingspages.cpp` 帮助文本；README/CONFIG_REFERENCE 对应行 | 全仓核查后只有读写与帮助，没有到期清理消费者；删除后不再保存该键 | 用户文件中的旧键原样保留（`tst_configmanager` 断言保存后仍为 7） |
| `tts.gpt_model_dir`、`tts.sovits_model_dir` | `ConfigManager::getGPTModelDir/setGPTModelDir/getSoVITSModelDir/setSoVITSModelDir`、`m_gptModelDir`/`m_sovitsModelDir`、加载与 `effectiveSettings` 写回；文档 | 无调用方；实际 TTS 使用 `gpt_weights_path`、`sovits_weights_path`、`gpt_sovits_root_path`、`python_path` 与 API 地址（保留） | 旧键保留在文件中，不再读回；`wakeObservationRoundTrip` 断言写入后仍保留旧键 |
| `cognition.semantic_verifier.max_repairs` | `SemanticVerifierConfig::maxRepairs`、`ConfigManager` 解析、结构注释；文档说明 | 无运行时消费者；当前生产调用每个 action 最多一次核验，不自动重写；`enabled`/`max_verifier_calls` 仍保留并生效 | 核验链本身未改 |
| `proactive.schedule` 的界面残留 | `settingspages.cpp` 中的帮助行、`schedule` 表格类型、时间校验与表格分支；CONFIG_REFERENCE | 界面从未暴露该字段（无 `field(...)`），配置层也无消费者；属死代码 | 旧键不消费、不写回，按原文件保留 |
| `cognition.open_wake.max_model_steps_per_wake` 的界面残留 | `settingspages.cpp` 的帮助行与 `effectiveIdentityValue` 分支 | 设置页已无该字段；仅残留帮助与取值分支 | **配置解析与使用保留**：`privatereview.cpp` 仍将该值写入 OpenWake attempt 诊断（`steps_limit`），因此不从 ConfigManager 删除 |
| 过时文档说明 | README 示例/说明中的 `agent_mode`、`agent_plan_v2`、`agent_trigger`；CONFIG_REFERENCE 中 `legacy_fallback` 与旧日志/设置路径说明 | 对应机制已退役或仅为兼容读取；`agent_mode=legacy` 仅记录一条兼容日志并按主模型工具路径执行 | 旧配置键不清理；读取逻辑不变 |

未删除任何数据表、历史记录、观测文件或旧日志目录；未改生产配置。

## 保留了什么（仍承担实际职责）

按方案 6.3 全部保留，且本轮改动不触及行为：Native / JSON Envelope 双协议记忆工具、自动证据准备、`MemoryExecutor` 与 needs、BM25/向量/重排、Reflection、Concern、OpenWake、Activity、Thought Session、Matter Revision、VerificationBinding、ActionCommitter、Outbox 与 Receipt、独立时间委托提醒、统一时间语义、GPT-SoVITS 情绪参考音频。`private_writing` 保留组合开关，未拆成两个权限（消费者耦合，按方案 4.3 保留原语义）。`main.cpp` 命令行工具本轮未拆分（方案中的允许项）。

## 哪些暂未退役及原因

| 项目 | 状态 | 原因/依赖 |
|---|---|---|
| Actual / Legacy 上下文双路径、`cognition.context_actual_enabled`、统一上下文切换 | 保留 | 审计确认 Actual、Shadow 与旧行动恢复路径仍有现存依赖；按方案要求保留实现并记录，不强行删除 |
| Shadow 投影诊断 | 保留 | 同上，仍提供当前诊断信息；未迁往测试程序 |
| 旧联系协议 `contact.basis`、旧 Reflection/Activity 提交、历史恢复行动路径 | 保留 | 历史数据读取、待恢复行动与共享执行能力仍有依赖；保留旧代码以避免重发旧消息 |
| `agent_mode` 兼容读取 | 保留 | 仅用于打印兼容日志，不影响业务路径 |
| `max_model_steps_per_wake` 配置 | 保留 | 仍被 OpenWake attempt 诊断使用（仅删除界面死分支） |

## 是否改变业务行为

- 未改变：数据库版本（仍 v34，无新迁移）、人格 Prompt、主动联系核验/授权/安静时段/投递保护、默认配置值、调度与额度、记忆检索与模型调用路径。
- 确定性测试依据：全量 CTest 25/25 通过（161.84 s）；新增/更新的 `tst_configmanager`、`tst_settingspages`、`tst_memorymanager::concernWriterContention`、`tst_memoryagent::pairedModelTrace`、`tst_runtimelog` 覆盖：旧键保留、退役字段不再进入 `effectiveSettings`、设置值回填与无副作用保存、思考开关生命周期（v33 不静默升级、v34 无环境变量可启用、环境覆盖优先）、Concern 锁竞争、本地模拟模型请求到双份 JSONL 的配对。`pairedModelTrace` 只做合成请求与本地模拟 HTTP，不触达真实模型或渠道。
- 旧键保留由测试直接断言（`tst_configmanager` 保存含旧键的文件后检查原文仍在）。

## 是否减少重复机制（实际变更结果）

- 设置界面：自主认知与主动交流拆分为两页；人格与身份、模型与服务各合并为页内子标签；删除 4 处失效帮助/表格分支。每日回顾上限、每日联系上限、每日唤醒上限各自只有唯一编辑入口（`tst_settingspages` 断言数量为 1）。
- 配置层：删除 4 个无消费者配置字段的解析/写回（`group_retention_days`、`gpt_model_dir`、`sovits_model_dir`、`max_repairs`）及其帮助与文档残留；旧键仍留在文件中。
- 编译层：`tst_sessionrouter`、`tst_cognitivesnapshot`、`tst_actionpolicy` 共用 `mako_test_memory` 对象库，消除 `PHASE0_CORE_SOURCES` 的重复编译；其余带测试宏或网络依赖的目标保持独立。
- 观测声明：`observeWakeExposure` 前后置声明统一到 `src/cognition/wakeexposure.h`。

## 仍未覆盖/后续

- 私人 JSONL 只过滤已知凭据与常见认证格式，未知密钥或自由文本敏感内容仍可能落盘；应作为敏感文件管理。
- 持续数据库竞争下提交与退避记录仍可能失败（本轮只为复现的 Concern 路径复用写锁保护）。
- Actual/Shadow/Legacy 的完整退役需后续轮次给出替代完整性与跨入口证明；本轮不做。
