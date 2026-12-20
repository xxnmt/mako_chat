# R13-B 自主认知证据与主动表达契约修复

基线 main / b3508d583a08253cd52ac2722e1783ee96054c28。独立构建 build/r13b，Qt 6.11.1 MinGW。未部署，未修改运行配置、数据库结构、主动频率或既有历史。仅用合成数据和临时库验证，未访问私人日志或生产数据库。真实模型使用已有服务凭据，不发送 QQ 消息。

## 改动及证据边界

| 项目 | 实现和验证 |
|---|---|
| F1 核心声明 | llmservice.cpp 的 buildExpressionOutcome 调用 contactclaimbinding.h。保留表达实际声明，按同类型、同引用数组和相同原子文本或稳定 ID 继承核心标记，重建 core_claim_ids。承诺及执行结果始终核心。contactCoreRebinding 覆盖重编号、不同命题、换来源与空列表。未做自然语言等价推断，改写同时换号可能仍无法匹配。核心身份不授予事实证明力。 |
| F2 当前时间 | 生成和核验提示均区分纯当地钟点与历史事实。错误钟点、混入用户状态依然核验。没有跳过 verifier 或增设模型调用。 |
| F3 提问 | 只检查已断言或预设的前提，区分计划与已执行、既往与持续状态、提问与答案。按 report_calendar 单独核对“说过”的日期时段。模型仍可能误判。 |
| F4 来源 | actionpolicy.cpp 的 proposalEvidence 对 chat、reply、source 标出 source_kind 与 speaker_role，依据实际取用的用户输入或助手回复分配。source 限用户来源。无可信发言时间不补猜。其他类别未泛化为用户发言。 |
| F5–6 时钟 | llmservice.cpp 的 withReportClock 为前台证据目录、回顾线程内可解析的 reported_at 派生带偏移的 reported_local。保留原始值和事件时间。旧聊天空格格式按本地墙钟转 UTC ISO 毫秒。核验仍使用本地日期表。contactQuestionTimePremise 和跨日来源断言检查实际请求。未全面迁移旧库或对所有无时区来源断言准确。 |
| F8 同源多事项 | 顶层自述明确输出 thought_ref。原有多事项 @ 序号仍以本轮绑定为准。thoughtsession.cpp 按来源和事项判重，逐项重查版本与摘要，独立来源另计。multi_both 检查两条关联与修订失效，multi_duplicate 拒绝同一项重引，multi_inductive 拒绝同源充作多证，multi_bare 拒绝省略后缀。 |
| F9 前序 | 明示无 previous 不得 derived，接续须提供 previous、relation、reason。保持服务端校验。multi_derived_without_prior 断言 invalid_basis。 |
| F10 嵌套自述 | 推断行标记不可引用。sourceDigest 仅接受仍有效的自述版本，嵌套旧话不自动获得资格。multi_mixed 覆盖混合行，不能替代现场 Wake 171 的完整重放。 |
| F11 回顾来源 | matterstore.cpp 的 commitObservation 原先能在 no_change 时清空无修订的输入。现仅对匹配事件、主体、渠道、会话、原文的非敏感私人用户回复保留输入，继续执行原提交校验。reflectionSurvivesNoChange 覆盖领取后观察完成再提交。保留期随来源生命周期，增加这类输入的重复保存。未恢复历史空值，不能据此确认 reflection/1240 唯一根因。 |

## F7 口语跨日单独评估

当地凌晨发言归属今天，但人可能把尚未睡觉的一段经历称为昨晚。另有“昨天说的明天”以当时发言为锚，不能一律用当前日期重算。建议分别记录发言自然日、原话相对表达与事件锚点。模糊时优先表达具体钟点或询问确认，先用午夜前后、跨月、跨年与引语测试评审。此次未改变自然日边界或引入作息推断。

## 真实服务对照

从 HEAD 导出 src，用基线 llmservice、actionpolicy、matterstore 重新编译链接同一测试驱动，基线使用当时尚未改动的 thoughtsession 对象。保留在 build/r13b/baseline。候选在 real 子目录独立链接同版对象。每版三轮，每轮七项主动核验及一项 OpenWake。各轮独立调用，当前时间随运行变化，无固定随机种子。

| 预期 | 用例 | 基线错误 | 最终错误 |
|---|---|---:|---:|
| 放行 | local-clock、open-question、provider-last-night | 0/9 | 0/9 |
| 拦截 | false-clock、clock-plus-history、presupposition、provider-this-morning | 6/12 | 0/12 |

旧版错误分别为 2、3、0、1 次。合成情境下的少量重复不能估算实机误判率，也不能证明四次现场拦截已逐条消失。multi_provider 基线三次均未选择保留，最终一次选择并写入一条，另两次未选择。不能据此推断保留率提升。Session 3 与 Activity 7 关联未做追认或补写。

证据位于 build/r13b 下。基线为 baseline/real.txt、baseline/sample2.txt、baseline/sample3.txt，最终为 real/accepted1.txt 至 accepted3.txt。中间轮 real/sample1.txt 出现今早误判昨晚，real/final1.txt 出现 duplicate_source，分别推动时间规则与事项去重修正。中间轮不计入最终对照。

## 隔离回归

首次并行时 memorymanager 两个失败在串行消失，未确认并发根因。新增元数据触发 near-budget，压缩重复规则并恢复显式覆盖要求，保留原 3000 预算和超限拒绝。中途旧测试进程占用隔离测试程序导致一次链接失败，待退出后重新链接成功。保留 parallel.txt、serial.txt、final.txt、last.txt 等中间结果，以 acceptance.txt 为最终依据。

新增 multi_both 首轮误沿用单项引用预期，已按第一事项修订后双项失效、第二事项单项仍有效修正测试。最终串行 acceptance.txt 为 24/25（232.68 秒），thoughtRotation(depth) 一次本地回调超时。未改超时或业务逻辑，单项 depth.txt 通过，整个 tst_memoryagent 复跑 retry.txt 通过（93.40 秒）。合并覆盖 25/25，非单轮全绿，超时原因未确定。

- tst_memoryagent Totals: 247 passed, 0 failed, 42 skipped, 0 blacklisted, 93303ms 复跑
- tst_memorymanager Totals: 185 passed, 0 failed, 1 skipped, 0 blacklisted, 54745ms
- 最终 Windows_AI.exe SHA-256 BB6B747E1EE553A681AEC37961866ED745C74EACC0FF734EDA0D6BFC3C79432D

建议先独立评审，再用新版脱敏日志跟踪核心声明映射、跨日错误、思考拒绝原因和 no_change 后回顾提交。未进入阶段 2B。
