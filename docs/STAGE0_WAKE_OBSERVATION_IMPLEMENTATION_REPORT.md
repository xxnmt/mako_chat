# OpenWake 阶段 0 实施与验收记录

## 接管范围

2026-12-12，本地 main，起点 42f294f36d7e1b4dc0306eaf2730993e9d8c6543。候选包含未提交差异。接管时已有 src/cognition/llmservice.cpp、src/memory/memorymanager.cpp 修改和未跟踪的 src/cognition/wakeobservation.h。在原有三份实现上继续修订，保留开关、异步队列、配对标识、三态 note 与原路径。另改 tests/CMakeLists.txt、tests/tst_memoryagent.cpp、docs/STAGE0_WAKE_OBSERVATION_DESIGN.md，新增本报告。未提交或推送。未读取私人日志，未运行候选或操作生产实例、配置和数据库。

对照同目录 STAGE0_WAKE_OBSERVATION_DESIGN、UNIFIED_EVIDENCE_ARCHITECTURE_CONTRACT、CONTRACT_V1_SOURCE_GAP_AUDIT、AUTONOMOUS_COGNITION_DESIGN_RESEARCH_v2。未修改证据契约、时间语义、模型提示词、预算、调度、数据库结构或业务写入。观测只描述传给模型的材料、返回协议与程序状态，不能证明模型内部如何使用材料。

## 实际路径及修正

|项|定位与处理|验证|
|---|---|---|
|P0-1|src/memory/memorymanager.cpp 的 finishOpenWake 6940 改在 commit 后报告 committed。deferOpenWake 6991、cancelOpenWake 7037、recordReviewFailure 6440、claimOpenWake 6845 和 recoverOpenWakeLeases 7089 在对应事务成功后报告延后、取消和中断。失败出口区分 db_error、cas_conflict 和 rejected。|stageZeroObservation 用 SQLite 触发器拒绝调度表更新，检查业务行仍 running、无半成品，另测版本冲突、取消、延后、租约恢复。|
|P0-2|finishOpenWakeWithActivity 7860、7984 独立覆盖创建失败和提交后返回的活动编号。休息、思考、联系走普通唤醒决策路径。commitVerifiedActionProposal 12253 和 recordActionReceipt 12576、12678 在提交后输出独立 action 与 receipt。|stageZeroObservation 创建与回滚，openWakeContactVerifiedAndCommitted 模拟渠道。|
|P0-3|src/cognition/wakeobservation.h 的 decisionCode、validRef、request、outcome、terminal、action 按固定字段构造记录。拒绝未知引用、任意枚举及动态字段名。仅保留输入整体 SHA-256、身份、长度、三态和计数等元数据。|读取临时目录实际 JSONL，注入非法 decision、note、ref、unresolved、扩展列和错误类型，检查合成秘密标记未写入。|
|P1-1|src/cognition/llmservice.cpp 的 observeWakeExposure 2819 逐行遍历最终快照和 user 结构块，使用 cognitiveprojection.cpp 的 evidenceRefMatches 675 与稳定身份交叉核对。实际投影替换和补时间块之后才取证，POST 与 request_hash 使用同一份 payload。|stageZeroObservation 的 HTTP 字节与 SHA-256 对照，stageZeroCallbacks 的历史唤醒正文。|
|P1-2|LLMService::generatePrivateReview 只给 open_wake 分配 UUID。响应在业务归一化前捕获。按 id、version 登记，陈旧回调按 UUID 排除。终态取走登记，取消时 abandon 只清理匹配 token。|交错、同键覆盖、迟到响应、失败、取消及清理。|
|P1-3|wakeobservation.h Recorder::writeLine、run、ensureStarted、push 检查打开、完整写入及 flush。写盘在锁外，统计和关联在锁内。队列上限 128，单行 JSON 上限 8192 字节，退出排空并 join。|stageZeroWriter 用假设备测短写及 flush 返回失败，真实目录代替文件制造打开失败，检查业务仍提交。填满队列与四线程共 80 条写入。|
|P2|Recorder::remember 使用最多 32 个键的插入顺序队列，同键更新移动到队尾。|插入 9 到 41，检查 9 先于 10 淘汰。|

## 使用和解释

进程启动前设置 MAKO_WAKE_OBSERVE=1。默认写入应用目录下 app_data/observability/wake_observation.jsonl，MAKO_WAKE_OBSERVE_PATH 可指定完整文件路径。此次修订设计文档中的旧文件名。测试通过 QTemporaryDir 及路径覆盖写入临时目录，退出清理。生产开关缓存，关闭时跳过观测用投影遍历、序列化、哈希、UUID、线程和文件操作，仍有开关判断、空局部变量与恢复查询附带列。未声称绝对零 CPU 开销。

- request 的 exposure_total 是所查结构块中通过句柄校验的出现次数，unique_refs 是不同拼写数，均不等于独立证据身份总数。order 表示遍历次序。body_visible 需要身份和对应正文匹配，reference_only 描述该去重行，别处可能仍有正文。not_exposed 限于可对照的快照候选，不能据此推断语义从未在其他段落出现。未解析版本、多义引用、不能证明内容可见的行保留 unknown。legacy 覆盖未知。全局 dedup_rows、budget_omitted 沿用投影统计，逐行 duplicated、truncated 不作分摊。
- 句柄提及仅作显式匹配。模型文本、摘要、情绪和首句指纹不落盘。discarded_fields 计被拒绝的观测字段和模型顶层未知键，未递归统计未采集的业务子树。stats() 提供 enqueued、written、dropped、serialize_failed、write_failed、thread_start_failed、evicted 和最近入队、写入毫秒数。统计仅在进程内，flush 成功不承诺断电持久性，短写可能留下残行。
- outcome 的 decision_raw 保留协议合法值，缺失、非法字符串、非字符串分别映射为 missing、invalid_enum、invalid_type。rest_explicit 需原始 rest 且 note 是裁去空白后为空的有效字符串。缺失或类型错误不得算作主动休息。技术错误优先检查 network_error、truncated，解析错误看 json_parse。思考有效还要核对实际提交，证据不足归 rest_unverified。没有新增业务分类器。
- final 的 persisted 表示对应转换已提交，deferred、cancelled、interrupted 同样可以持久化，不代表行动成功。失败后业务可能再提交延后，第二条可能 association=missing，应按唤醒及版本核对，不可累计为两次唤醒。action 表示已提交出站，receipt 表示已处理回执，允许对账重放，不能据此统计用户阅读次数。仅有 contact 决策不足以判断是否交付，未见回执也不能断言失败。
- consult 重开仅存在于 Reflection，OpenWake 没有该协议。无 POST 的提前返回没有 request，未取得身份时不补猜。未收到终态且没有回调的登记最终依靠容量上限淘汰。线程创建失败在 ensureStarted 的 catch 中计数返回，不让异常到达业务。真实系统线程耗尽不可自动化测试，只检查代码和正常计数。

## 配对设计与实际发现

隔离构建目录 build/stage0_verify，Qt 6.11.1、MinGW 13.1.0、Ninja、Debug。测试只使用本机回环 HTTP、临时 SQLite 和模拟发送器。下面的文件名相对于隔离构建目录，原始测试输出不加入 Git。

1. tests/tst_memoryagent.cpp 的 stageZeroObservation 对 legacy、actual 分别运行 rest、reflect、start_activity，共六对。每对使用相同合成配置、调度内容、run_id 和快照构建时间，分别从新库开始。直接比较回环服务收到的 HTTP body，不删除字段或归一化差异。每次恰好一个请求，按实收字节复算 SHA-256 与 JSONL 核对。检查解析 decision、数据库 state 和 decision、活动行数、出站及行动均为零。该组直接将解析结果交给 MemoryManager，未将它当成完整调度器覆盖。
2. openWakeContactVerifiedAndCommitted 的 accepted、rejected、corrected-before-send 各跑关闭和开启两组。走 PrivateReview、统一主动表达、单次模拟核验、提案、Outbox。每次恰有一条行动和一条出站。接受组轮询两次仍只发送一次，成功历史一条且下一次前台请求看得到。拒绝组调用发送器一次但没有成功历史。更正组在投递前取消，不能再次领取，没有成功历史。此组逐项核对业务结果，动态核验 UUID 未固定，不宣称不同运行的核验 HTTP 字节相同。
3. stageZeroCallbacks 从先前的已提交思考开始。通过非法响应、关闭回环监听端口和在途取消验证 json_parse、network_error、superseded。检查业务延后、关联清空及 JSONL 不含正文。unifiedContextActualReviewKinds 在观测开启下分别跑 Reflection、Concern、Activity 和 OpenWake，仅 OpenWake 生成文件。
4. 补测曾出现 HTTP 明明有上次思考，观测却无法证明正文可见。根因是 memorymanager.cpp:7120 附近输出 wake/id:version，cognitivesnapshot.cpp:236、342 将同一引用分为推断和动机。cognitivecontext.cpp:729 的事实身份 version 为 0，动机则带版本。现在按实际快照栏目限定身份候选，只在原始句柄完全一致时接受合法的显式唤醒版本。无法区分的普通 thread 引用仍为 unknown。补测保留了失败时使用的正文可见断言。

## 仍需独立处理

- 配对时发现 cognitivecontext.cpp:782、808、832、859、881 部分材料把快照构造时刻用作 reportedAtUtc 或缺失时间的兜底。它会让两次请求出现毫秒级差异，不能直接解释为事件发生时间。仅 tst_memoryagent 定义 MAKO_WAKE_TEST_SWITCH 固定快照构造时间，生产没有这个入口。其它秒级时间仍取现实时间，配对在同一秒内执行，极慢环境跨秒可能造成严格比较失败。未变更 P0-A，P0-B 交叉核对及 P0-C 的历史时间消费留在原工程线。
- 当前业务 claimOpenWake 每次插入新行且初始 version=1，不能从请求版本推断重试次数。关联以进程内单一活动业务库为前提，不保证多个同编号数据库在同一进程并行时的隔离。无可识别字段的自由文本、未列入白名单的复杂事项引用不参与全文覆盖推断。观测未包含全部模型耗时和原始 finish_reason，截断通过业务错误码识别。
- 思考会话追加、候选认识、历史演化和持续关注留给认知记录化。JSONL 不回写为正式记忆。没有使用历史样本替代配对，没有调用付费模型，没有真实投递。

## 最终构建和测试证据

|项目|实测结果|本地证据|
|---|---|---|
|接管时四目标基线|memorymanager、cognitivesnapshot、cognitivecontext 通过，memoryagent 单跑 165 通过、2 失败、21 跳过|tests/baseline.txt|
|完整构建|cmake --build build/stage0_verify -j 8 成功，包含 Windows_AI.exe 链接|final-build.txt|
|最终专项|stageZeroObservation、stageZeroCallbacks、stageZeroWriter 各一项，unifiedContextActualReviewKinds 四行，openWakeContactVerifiedAndCommitted 六行，13/13。含 Qt 初始化和清理为 15 通过、0 失败、0 跳过，13.333 秒|tests/special.txt|
|全量串行 ctest -j 1|24/25，127.69 秒。tst_memorymanager、tst_cognitivesnapshot、tst_cognitivecontext、tst_actionoutbox、tst_actionpolicy 均通过，tst_memoryagent 失败|final-ctest.txt|
|最终单跑 memoryagent|171 通过、2 失败、21 跳过，48.471 秒|tests/final-agent.txt|

两次单跑失败断言一致。understandingSnapshotAtDispatch(committed after dispatch) 首请求缺“预约延期”，privatePromiseKeepsSpeakerAndCareScope 最终请求缺“用户已经回应”。此前报告的 contactQuestionTimePremise(mock-last-night) 在本地基线和最终复跑均通过。没有改动这三项断言。接管前已有 DSH 修改，基线不能代替纯 HEAD 的测试结果。阶段 0 专项通过，未观察到新增失败，全仓仍有两条未解决断言。

候选 D:/QtProject/Windows_AI/build/stage0_verify/Windows_AI.exe，SHA-256 为 5C15D04C71A538806D89970BE514A704FFDEE40BDFB1BA94FEAB6F81D067870C。git diff --check 通过。最终检查隔离构建目录残留 JSONL 数量为 0。候选未部署，等待评审。
