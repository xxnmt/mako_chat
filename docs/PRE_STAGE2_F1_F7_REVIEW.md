# 阶段 2 前维护复验 · 2026-12-17

main e81427f20c47beaefe8107fd29bc9f52ff3313dc + 工作区修改。依据为用户转交的核查摘要、源码和合成实验。未读取生产库或私人原始日志，未改配置、迁移或回填。运行实例未切换版本。

## 修复与证据

|项|定位与处理|验证|
|---|---|---|
|F1|src/cognition/llmservice.cpp generatePrivateReview 及 src/memory/thoughtsession.cpp sourceDigest、bindWakeThought。原 source + version 会匹配多事项，原绑定还剔除同名引用。现在同源多行时为自述提供本轮 thought_ref，按同序 matterKeys 绑定，写入与回读复核原话、最新修订、授权和摘要。v34 thought_link.facet 存 matter: 加事项身份，兼容旧 user_statement。|thoughtTransaction 的 multi、multi_mixed、multi_bare、multi_duplicate。精确引用可存，推断不获得别名，歧义裸引用与重复来源被拒。其他事项更新仍可读，目标依据改变后不可读。旧程序回退后可能无法显示新多事项短记。|
|F2|src/cognition/llmservice.cpp proactiveExpressionMessages、normalizedProactiveClaims。能力目录无 draft，旧注册要求正文。现按完成目录绑定版本与哈希，与状态分开。src/cognition/actionpolicy.cpp readArtifactRef 复核访问和内部正文哈希。src/memory/memorymanager.cpp recentActivityResultsForModel 收紧跨渠道关闭时的来源。|activityReviewProtocolSeparatedFromForeground 模拟完成活动后普通 OpenWake 表达，验证正确绑定和伪造版本拒绝。真实 D-share 单独走正式分享入口。无法证明现场正文一定通过核验。|
|F3|proactiveExpressionMessages 交接时只传已注册引用提示。最终声明独立校验。|proactiveClaimAuthority 捕获 HTTP 消息验证混合引用，time-is-not-a-source 验证最终声明引用时间块仍失败。|
|F4|generatePrivateReview 同一时钟派生本地偏移和 elapsed_seconds。verifierSystemPrompt、allocateVerifierInput 增加报告日和当前本地日独立核对。|multi 组检查最终 HTTP 时间、本地显示及 19035 秒间隔。无法确定现场模型内部误读过程。reviewInteractionTimes 仍沿用交流记录时刻，普通回复关联报告时间可能早于实际发出，不能当作收件时间。|
|F5|src/app/appcontroller.cpp 提醒计时器及 src/memory/privatereflection.cpp expirePendingReminders。主路径原只过滤过期项，结算只在兼容领取里。现以同一秒事务结算过期 pending，保留已有流水。|idleNotificationAndExpiry 注入 SQL 失败验证回滚、幂等、未来提醒不变和无出站。|
|F6|src/memory/memorymanager.cpp reconcileAttentionNotifications 启动时对旧分钟未领取的 idle 空闲检查补 abandoned。deferOpenWake 已记录结束时间、清租约并另行更新调度，保留旧 deferred。|idleNotificationAndExpiry、attentionEventLifecycle、attentionRecoveryEvents。非 idle 编号不受影响。|

## F7 独立分析

src/memory/evidencetime.h 39–43 按报告时刻的本地日历日加天。src/cognition/llmservice.cpp 要求保留事项时间原文，以 reported_at 为锚点。凌晨的“明天”按日历指次日，也可能指睡醒后。缺少语境无法判定。未改解析器或引入凌晨分界。建议后续分别核验明确日期、跨午夜、睡醒后、后续更正及委托执行。保留原话与锚点，存在歧义时不擅自决定执行日。F4 对历史发言日的核验不能证明口语时间已消歧。

## 隔离验收

build/f16，Qt 6.11.1 MinGW 13.1 Debug，完整链接 Windows_AI.exe，SHA-256 84592CB1E6B1F7D7B7ECE73D6D18430E574C8675DD32BF3A1454DA30393796B2。

- db.txt 和 agent.txt 合计 38 个业务用例通过，另有两组初始化及清理。ctest.txt 串行 25/25，162.54 秒。tst_memoryagent 全量 QtTest 为 232 passed / 35 skipped。
- provider.txt 首轮 6 项业务场景中 5 通过。thoughtTransaction:multi_provider 自主保留并写入 1 条，thoughtAcrossRestart:real、calendarAcceptance:provider-loop、realActionAcceptance:D-share 通过。contactQuestionTimePremise 昨晚正例通过，今日凌晨反例误判 entailed，HTTP 200。
- 补充日期字段与核验约束后，provider-calendar-final.txt 仅复验上述正反例各一次，分别 entailed、contradicted。其余四项为首轮结果。样本不能估计长期误判率。仅使用合成历史与隔离渠道。

停在人工评审，未进入阶段 2。
