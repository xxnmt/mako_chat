# R13-A 实施报告：运行设施收敛与历史机制退役

基线 `235a47f`。本轮改动仍在工作区，未提交、未部署，未修改生产配置、生产数据库或人格 Prompt，未读取私人原始日志。构建身份为 `235a47f` + 工作区修改（`MAKO_BUILD_WORKTREE=dirty`）。

## A1 双日志体系

- 日志根目录下分为 `diagnostic/`（脱敏 TXT 与 JSONL 追踪）和 `private/`（原始 TXT 可选、私人 JSONL 可选）。同一次启动的两份 TXT、两份 JSONL 同名，通过 `run_log` 关联；JSONL 行之间用 `trace_seq` 排序与配对。历史目录与旧文件保持原状，不迁移、不清理。
- `logging.wake_observation` 控制 JSONL 追踪（脱敏与私人共用事件源头）；`logging.private_trace` 单独控制私人 JSONL（结构追踪与私人副本均默认开启）。私人 TXT 仍由 `memory.debug_full_logs` 控制，两者互不代开。指定 `MAKO_WAKE_OBSERVE_PATH` 的单文件导出仍只用于阶段 0，不生成私人副本或通用运行事件。
- 私人 JSONL 与脱敏行共用 `trace_seq`、`phase`、`run_log`、匿名 ID（`run_id`、`delivery_id` 用 HMAC 别名）。私人内容只写入 `private_data`：模型请求的 messages、公开响应 content/tool_calls、思考短记与问题/理由、视觉描述、实际投递文本。拒绝 `reasoning`/`thinking`/认证头等字段；配置中的密钥与本轮已知凭据在写入前替换。不采集隐藏推理或请求头。
- 私人写盘使用独立队列和独立写盘线程；单事件私人数据上限 256 KiB，超 8192 字节的整行拆成 `part/parts/complete` 分片（Base64 编码 `private_json_b64`），末段 `complete=true` 只证明末段存在，需验证分片齐全。私人写盘失败只计入私人统计，不回退到 diagnostic；目标为符号链接或与 diagnostic 冲突时拒绝写入。正常退出时排空两路队列。概览读取 `WakeObservation::stats()`（主/私人各自 written/dropped/write_failed/serialize_failed/thread_start_failed）。
- 新增/补齐的事件：`model_request`、`model_transport`、`model_response`（按 `call_id` 关联，review 带 `trace_id=reflection/concern/activity/wake:<id>:<version>`）、`delivery`（出站尝试/结果，按匿名 `delivery_id` 关联）、视觉描述、`thought` 的 append 私人载荷；原 `traceEvent` 白名单事件只把原始行写入私人副本。
- 写盘线程改用 QThread 管理 Qt 线程局部状态的析构（修复退出时的访问异常）。

## A2 自主思考记录设置

- 新增 `identity.json` 的 `cognition.thought_sessions.enabled`（默认关闭）。优先级：显式测试覆盖 > `MAKO_THOUGHT_SESSIONS=0/1` 环境变量 > 正式配置 > 安全默认。
- `MemoryManager::thoughtSessionsEnabled()` 改为检查 `ConfigManager::thoughtSessionsRequested()`，保留 v34、长期记忆、OpenWake 开关、额度与桌宠会话授权条件。关闭只停止后续读取与提交，不删除既有思考；普通设置开关不触发数据库迁移；v33 的受控迁移入口仍只由显式环境启用触发（`memorymanager.cpp` 中 `MAKO_THOUGHT_SESSIONS=1` 的分支保留）。
- 设置页新增「保留与接续私人思考」复选框并显示环境变量强制状态。

## A3 设置界面收敛

- 导航改为：运行概览、人格与身份（角色设定 + 身份与盲区）、外观与交互、模型与服务（模型与服务 + 语音合成）、记忆与检索、自主认知、主动交流、QQ 渠道、隐私与权限、日志与诊断、历史会话。
- 「自主认知」与「主动交流」拆分：前者管共享回顾额度、内部唤醒、思考记录、调度与失败退避；后者管联系权限、允许唤醒联系、联系目标、每日联系上限与安静时段。`private_writing` 本轮保留组合开关（消费者耦合，未拆分）。
- 权限表新增只读「已保存策略」列与本地入站策略核对（复用 `QQInboundPolicyEngine`）；不新增可配置能力。
- 日志与诊断页新增私人追踪开关（依赖运行追踪且无单文件覆盖时可用）。检索/向量参数回到「记忆与检索」；移除已无字段的旧帮助与表格类型；若干字段按主开关条件禁用（agent_*、rerank、vision、recent_group_context）。
- 搜索与高级分组适配新导航和页内子标签。

## A4 运行概览

- 新增「运行概览」页：首次打开、切回该页或点击「刷新状态」时才读取，无定时扫描、无模型调用。
- 内容来自 `RuntimeLog::overview()`、`MemoryManager::runtimeCounters()`、QQ 连接状态与 TTS 就绪/失败状态：版本、构建、Qt 版本、文本/追踪/私人追踪开关与写入统计、数据库 schema、向量/片段数、今日回顾/唤醒/联系额度、下次唤醒计划（注明仍受空闲与调度限制）、私人思考可用性条件，以及现有的 OpenWake 容量摘要。
- 只区分已配置/已连接/就绪/失败/受限，不将配置等同于服务可用。

## A5 历史机制退休

已退役与暂未退役的项目、依据和测试见 [R13_A_RETIREMENT_REPORT.md](R13_A_RETIREMENT_REPORT.md)。要点：删除 4 个无消费者的配置字段读写/帮助（保留用户文件中的旧键），删除若干失效的 UI 帮助和表格类型；Actual/Legacy 上下文、Shadow、旧行动恢复路径经核查仍有现存依赖，本轮保留并说明。

## A6 开发与测试设施

- 三个测试目标（`tst_sessionrouter`、`tst_cognitivesnapshot`、`tst_actionpolicy`）共用 `mako_test_memory` 对象库，避免重复编译 `PHASE0_CORE_SOURCES`；有测试宏的消费者各自保留编译。
- 新增 `tests/CheckQtTest.cmake`：CTest 以包装脚本运行 QtTest，要求进程成功、存在 `Totals: N passed, 0 failed` 与 `Finished testing of`，避免写盘异常导致的假通过。
- `observeWakeExposure` 的共享声明挪到 `src/cognition/wakeexposure.h`，清理测试中的手写前置声明。
- `main.cpp` 命令行工具本轮未拆分（方案中的允许项）。

## 8 已知技术债务

- SQLite：双连接复现 Concern 提交（`finishConcernReview`）在读后写时于另一连接持锁期间立即失败，已复用 `beginReviewWrite`（临时 200 ms 等待 + 恢复原 `busy_timeout`）并加入 `concernWriterContention` 用例。其余列出的路径本轮未复现也未改。
- 观测身份：版本与身份解析缺陷已在基线提交修复；本轮仅做共享声明头文件化。历史 JSONL 无法还原证据目录，实际 unknown 比例需新版样本验证。

## A7 构建与回归

- 隔离目录 `build/r13a`（Qt 6.11.1 MinGW Debug）完整构建通过。
- 全量 CTest 串行：**25/25 通过，161.84 s**；结果见 `build/r13a/regression-final.txt`。
- 新增端到端用例 `pairedModelTrace`（`tst_memoryagent`）：本地模拟 HTTP 完成一次与模型无关的合成 Reflection 请求，验证 diagnostic/private 两份 JSONL 同名、同 `trace_seq` 配对、`model_request` 的消息数与私人 messages 一致、`model_response` 的私人 content 与模拟响应一致、diagnostic 不含私人正文/密钥、私人分片可重组。`tst_memoryagent` 目标因此加入 `src/app/runtimelog.cpp`。
- 候选程序 `build/r13a/Windows_AI.exe`，SHA-256 `8E7B09488DDB7C4DBF038646E1531734883E59A8FAF9771BF78127F81A9C979F`。
- 测试证据：`tst_runtimelog` 新增配对/脱敏/分片/私人写盘隔离用例；`tst_memorymanager` 新增 `concernWriterContention`；`tst_configmanager`/`tst_settingspages`/`tst_memoryagent` 覆盖旧键保留、无未知副作用与设置生命周期。

## 限制与未做

- 不新增数据库版本，不改人格 Prompt，不改主动交流频率/核验/投递保护。
- 私人追踪仍可能漏掉未识别凭据或自由文本敏感内容；已知凭据与常见认证格式已过滤。
- 持续数据库竞争下提交与退避记录仍可能失败。
- 未做真实模型调用或真实渠道投递；未部署。
