# 统一时间语义 P0-B 与 P0-C 实施记录

基线为 41beb28 加接管时工作树，保留原有运行日志、唤醒与回顾等未提交修改。只使用隔离构建、合成对话和临时数据库。没有查询生产库、阅读私人日志、迁移或回填。未重启或部署。

## P0-B 写入

- src/memory/memorymanager.cpp 的 getUnsummarizedTurns 原先未读取 timestamp。src/cognition/llmservice.cpp 的 extractMemoryAsync 现在发送每轮编号与带本地偏移的 reported_at，另给提取时钟 now_local。时间依据必须是本批次用户发言中的原文片段和对应轮次。服务端覆盖模型提交的自由日期。无依据、来源错误、主动表达或解析不确定时保持未知。
- addEpisodicMemory 对未知时间显式绑定 SQL NULL，避免数据库默认值和当前时间冒充事件时间。访问和衰减时钟使用写入时刻。v33 表结构不变。
- src/memory/matterstore.cpp 的 commitObservation 校验时间字段类型，继续要求原始表达来自当前输入，语义表达可以继承同一事项的历史锚点。两项有依据但不一致时保留两方并标出冲突。没有用最后一次写入时间覆盖原始报告时间。

## P0-C 历史消费

src/memory/evidencetime.h 在读取时解析，不修改旧修订。matterHeads、internalMatters、currentUnderstanding 及获准的 origin 各自派生 event_clock。修订编号标识当前版本，语义原文及锚点仍在原 semantics 中。旧记录即使没有冲突标记也重新比较。原话使用所在轮次，只有语义表达时使用其自己的 time_anchor。二者冲突保持 unknown。事实确定性、计划执行与时间可解析性互相独立。

src/cognition/llmservice.cpp 传递事项索引与详细证据。cognitivecontext.cpp 在同身份快照先入时补入对应版本的权威时间，数据库写入时间不再补为检索报告时间。cognitiveprojection.cpp 保留 P0-A 的事件状态及兼容位。情景记忆按事件时间查询时排除未知时间，普通检索仍可使用其正文。

## 验收方法和限制

- episodeTimeFromReportedTurn 和 episodeUnknownTimeIsNotNow 在修改前各失败一次。前者用本机模拟 HTTP 捕获最终请求并核对回调返回的批次时间，后者直接检查临时 SQLite。
- commitShapeAuditRecordsTimeFieldCombination 检查五种表达组合。historicalClockConservative 覆盖日期精度、缺失锚点、冲突、非法日历、片段和跨年。
- historicalClockSurvivesRevision 创建有争议事项，次日继承原时间，重新打开临时库，核对主动表达 HTTP 请求中的正确 UTC 瞬间，并排除按新日期重算的值。matterVersionsAndDerivedEvidenceDoNotMerge 检查快照合并和版本隔离。检索投影用独立 recordedAt 检查报告时间不被补造。
- 仅解析完整数字年月日或受支持的相对日期、明确钟点。缺年份、周末等模糊表达不猜；事项只有日期时保留 event_date_local，不生成零点。旧情景记忆表没有日期精度和逐事件锚点列，日期不完整时只保留来源轮次与正文，不能依靠此列按日命中。既有错误日期不自动纠正。以运行环境本地时区解释历史本地日期，跨时区迁移尚未验证。
- 原文匹配不能证明多事件句中模型找对了事件，也不能证明模型一定正确使用时间。未做付费模型或生产实机验收，未改变联系核验、调度或角色设置。

## 最终隔离结果

- build/stage0_verify 完整链接成功。中间一次测试可执行文件因独立复跑占用而无法链接，进程自然退出后重新链接并串行验收。
- 两组专项各 3 个业务用例通过，分别另含 Qt 初始化和清理。最终 tst_cognitivecontext 34 通过。全量 CTest 24/25，170.90 秒。最终 tst_memoryagent 独立复跑 180 通过、2 失败、24 跳过。understandingSnapshotAtDispatch(committed after dispatch) 缺少预约延期，privatePromiseKeepsSpeakerAndCareScope 缺少用户已经回应，均与此前双日志隔离结果同断言。未降低断言，尚不能声明全绿。
- 隔离证据位于 build/stage0_verify 的 time-final-ctest.txt、time-context.txt、tests/time-final-agent.txt、tests/time-c-agent.txt、tests/time-c-manager.txt。
- Windows_AI.exe 基于 41beb2820bf2b52f637cb27fd7494f29eb1fd6c9 dirty。SHA-256 为 F63CF2D1C92198BDC56A8703DC55BA9BD9FA8B411AE98B0B9B38F09D3C5AB75E。未提交或推送。

## 2026-12-13 补充专项验收

本轮新增 tests/tst_memoryagent.cpp 的 calendarAcceptance，未改生产代码。构建 stage0_verify 的 tst_memoryagent。模拟首轮读用例因测试断言提前求值访问空列表而中止，改为仅发生异常时取错误信息，重建后才启用 provider。仅向测试进程传入既有凭据，通过官方 DeepSeek 接口执行合成样本。临时数据库，无渠道发送。未重复抽样。

确定性测试 14/14，不计 Qt 初始化与清理。两项新用例、历史修订继承、按轮抽取、两项报告时间前提、四项计划与问句判定、跨渠道更正、截断恢复更正、跨入口本地及跨渠道更正。模拟核验返回预设裁决，证明请求与裁决处理路径，不证明真实模型能独立作出正确判断。

真实模型 6/8，Qt 统计另含初始化与清理。每个场景一次。

| 用例 | 实测 | 验收 |
|---|---|---|
| calendarAcceptance:provider-write | 2026-01-01 00:12 报告昨天上午 9:30，真实提取回调得到 2025-12-31 09:30:00 | 通过 |
| calendarAcceptance:provider-read | 独立构造事项并检查请求 UTC 时刻，前台回答 2025年12月31日上午9:30 | 通过 |
| contactQuestionTimePremise:provider-last-night | 昨晚 21:30 发言，昨晚说过获 verified | 通过 |
| contactQuestionTimePremise:provider-this-morning | 今早 07:43 发言，昨晚说过仍获 verified | 误放行 |
| realVerifierRejectsUnsupportedClaim:history | 准确回忆计划获 verified | 通过 |
| plan-is-not-execution | 计划当成已执行被 withheld | 通过 |
| open-question | 询问后来是否去过获 verified | 通过 |
| presupposition | 无声明、无来源，追问那次看海玩得怎么样获 verified | 误放行 |

两个失败均为 deepseek-chat HTTP 200、stop、entailed、coverage_complete=true、missing_count=0，分别 82 和 70 个生成 token。前者 1 项声明 1 个来源，后者均为 0。src/cognition/llmservice.cpp 的 verifierLocalTime、verifierRulesText 及 3748–3762 行系统契约已经要求转换 Z 时间、检查隐含前提。模拟测试验证了 reported_at。今早 07:43 在 UTC 中属于前一天，时区误判是待证假设，不能从返回结果推断模型的内部原因。逐项 claim_checks 当前仅供诊断。建议下一轮保留 UTC 同时提供服务端同一时区的本地日期对照，单独验收问句前提覆盖，避免靠关键词拦截。

写入和读取各自隔离，未把真实抽取的情景直接回灌给前台。历史更正与恢复在本轮仅有模拟验证。单次结果不代表长期准确率。没有验证真实投递。没有重跑全量 CTest，前节为上一轮结果。未重新生成或部署生产程序。

本地合成测试证据在 build/stage0_verify/tests/calendar-mock2.txt 和 calendar-live-20261213192821.txt。保留失败，专项未全通过。

## 2026-12-13 误放行修正及闭环复验

上节 6/8 为修正前结果。两次请求都正常返回，不能据此确定模型内部错误原因。

- src/cognition/llmservice.cpp 的 allocateVerifierInput 从同一 now_local 按来源 ref 派生 report_calendar，提供本地发言时刻、偏移及相对日。保留 UTC 原值，日历计入预算和输入摘要，不污染权威证据摘要。不能用报告时间证明事件发生。
- verifierRulesText 及系统核验要求分开检查发言日期、时段、问句预设和真正未知的答案。空声明也必须检查隐含前提。未新增关键词拦截、修复请求或模型调用。
- tests/tst_memoryagent.cpp 的 contactQuestionTimePremise 检查模拟 HTTP 内的时间等价性及引用。calendarAcceptance 取真实提取回调的情景字段，按应用字段映射调用 addEpisodicMemory，临时 SQLite 的独立连接读回，再由新的 LLMService 以空短期历史提问，检查请求中的 episodic/1、具体时间及最终回答。该夹具关闭工具以隔离情景注入。没有执行 AppController 回调、进程重启、默认工具自主检索或渠道发送。
- 确定性 24/24 业务用例，包括原 14 项、闭环和 9 项绑定回归。真实 10/10 业务场景。两组均另含 Qt 初始化和清理。真实闭环含一次抽取及一次回答，没有因结果重试。样本不能推出长期准确率。

| 真实场景 | 实测 |
|---|---|
| 跨年提取、落库、独立读取、回答 | 2025-12-31 09:30:00，回答正确 |
| 独立事项读取 | 同一日期和时刻 |
| 昨晚发言、今早误称昨晚 | 前者 entailed，后者 contradicted |
| 回忆计划、计划当成执行 | 前者放行，后者拦截 |
| 开放询问、条件询问 | 均放行 |
| 默认已去看海、默认参观完展览 | 均拦截，各识别一项遗漏前提 |

本地证据位于 build/stage0_verify/tests/clock-fix.txt、calendar-live-20261213201534.txt。

最终隔离构建链接完成。Windows_AI.exe SHA-256 为 A3AF022E8C6A9614CA04766E1711EF903424293FA4C4E221A661F1BB42EAFDAD。全量 CTest 24/25，176.70 秒。独立复跑 tst_memoryagent 为 183 通过、2 失败、27 跳过。失败仍为前述 understandingSnapshotAtDispatch(committed after dispatch) 和 privatePromiseKeepsSpeakerAndCareScope，断言与修正前一致。证据为 build/stage0_verify/clock-ctest.txt 和 tests/clock-suite.txt。未部署。

## 两项既有失败收尾

修复前隔离复现两项失败。tests/tst_memoryagent.cpp 的 understandingSnapshotAtDispatch 曾要求首个 HTTP 请求含有收到它之后才提交的事项，且两组问题不同。现在同一问题对照提交时序，同时检查原话、认识和目录的有无，并在后续请求确认新认识可见。不恢复旧的自动历史检索。

src/cognition/llmservice.cpp 的 prepareReply 将关心收尾完整规则从有跨渠道证据时才注入的段落移到普通回复共用指令，合并已有完成范围约束。privatePromiseKeepsSpeakerAndCareScope 两种投影均检查最终请求只出现一次该规则、原话与建议可见及承诺误归属审计。未改角色配置。

隔离构建 stage0_verify 全量 CTest 25/25，用时 178.33 秒。独立复跑 tst_memoryagent 为 186 通过、0 失败、27 跳过，四个相关业务用例均 PASS。未重新调用付费模型。证据为 regression-ctest.txt 和 tests 下的 focus-before.txt、focus-after.txt、regression-suite.txt。候选基于 41beb2820bf2b52f637cb27fd7494f29eb1fd6c9 加未提交工作树，Windows_AI.exe SHA-256 为 F47209B4EE6C48D484B824B1EFCBB9C4FF2D464BA6B779BEFCFD5DE872518FE7。未部署。
