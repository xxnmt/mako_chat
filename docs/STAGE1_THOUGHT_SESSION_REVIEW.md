# 阶段 1 评审稿｜让一次自主思考能被下一次接续

2026-12-13。状态为方案待审。源码行号以 3abfa7f7307e1f72bb805ee63ca50c061ac1f48d 为准。本文没有授权迁移、部署、回填或变更模型协议。

## 1. 先看一个可验证的变化

第一次唤醒，她对“为什么我喜欢雨声”产生了兴趣，暂时没有结论，也不想发消息。又经过几次无关回顾并重启后，即使最初的备注已离开最近两条，她仍可以看见这个未决问题和当时的依据。她可以补充、纠正、搁置、放下，也可以什么都不做。若后来一句用户原话纠正了她的猜测，后续输入要保留更正的优先级。整个过程不要求发送消息、创建活动或写成正式认识。

**交付单位**是一个可跨唤醒接续、可撤销、能验证来源的私人思考会话。只保存模型有意留下的短记录，禁止保存隐藏推理、供应商 reasoning_content、完整请求、原始工具响应和观测 JSONL。首版只让 OpenWake 写，主人私域的下一次 OpenWake 读。其他入口沿用原有权限与资料，不直接获得新增私人正文。

## 2. 本地观测与局限

只统计双日志的 diagnostic 目录和独立观测 JSONL。截点为北京时间 12 月 13 日 22:03:35，记录仍在增长。两份运行指纹均为 41beb28，前一份 clean，后一份 dirty，不能据此评价 3abfa7f 或断定 dirty 的具体差异。没有查询生产库。下表只记聚合，不包含私人内容或可重放身份。

| 时间窗口 | 可复核结果 | 限制 |
|---|---|---|
| 12 日 19:52 至 13 日 14:28 | 21,922 行，116 条 Review result（Reflection 88、Concern 19、OpenWake 9），3 条 WARN。3 个不同联系行动获 protocol_accepted | 结果行不等同于提交成功。一次 Reflection 提交及失败登记报 db_error，另两条 Concern 警告信息不足，不能认定锁冲突或持续故障。协议接受不表示用户已读 |
| 13 日 14:29 至 22:03 | 14,279 行，17 条 Review result 均到 commit 阶段（Concern 12、Reflection 2、OpenWake 2、Activity 1），无 WARN/ERROR。7 条联系提议中 private 5、next_chat 2、now 0。4 条 saved/retained。一次创建内部活动，随后一次活动回顾仍 active，成果版本为 0 | 其余 3 条对应 revise/resolve，无保存证据。无即时出站可数，不能推断模型不愿交流或核验误拒。活动回顾结束不代表活动完成 |

两个窗口合计 11 组 OpenWake 请求、返回、终态按唤醒身份和响应 ID 对齐，均 committed。原始选择 reflect 5、rest 4、contact 1、start_activity 1。一次 contact 因声明覆盖不足被拦截，最终 reflect。4 次 rest 的 note 均为非空字符串，不满足 rest_explicit，也不能据长度判断思考质量。11 组输入覆盖均 partial，逐组有 26–28 个 unresolved_refs。曝光明细 471 行中 363 行身份未知，行数不是独立证据数。没有足够依据判断模型实际上使用了哪些材料，禁止据此给历史备注补来源。

复核口径：按会话和日志序号截取，按模块、event、kind 分组；投递按行动键去重；观测按 wake_id、wake_version、response_id 联结，原始选择与持久终态分别计数。两个窗口长度、版本及输入量不同，不做因果比较。

增量复核至 22:11:51，另有 4 条 Reflection 到 commit，3 条 private 提议中 2 条 retained，1 条 withheld。脱敏记录未给出可还原的具体拒绝原因。合计 21 条回顾结果、10 条提议（8 private、2 next_chat、0 now）、6 条明确保留、1 条被拒、3 条无单独保存证据。没有证据说明即时联系被大量拦截。程序仍在运行，本次统计在此截点冻结。

## 3. 现有调用链与缺口

| 源码位置 | 实际职责 | 对设计的影响 |
|---|---|---|
| src/app/privatereview.cpp:559–576、761，src/memory/memorymanager.cpp:6729、6826–6861 | 非开放任务与 OpenWake 调度和领取，保存 run、版本、上下文 epoch | 复用当前调度，不开第二个模型或定时器 |
| src/cognition/llmservice.cpp:230–243、2977–2999、3561 | 输出已有 decision、note、next_wake 及可选行动，note 上限 240 | note 有多种用途，不能把每条非空备注自动当作值得保留的思想 |
| 同文件 4093–4109、4155–4169、5030，src/app/privatereview.cpp:1445、1492–1517、1820–1857 | 人设变化、权限和核验会改变结果；contact 可能转 reflect。最终 intent 包含调度信息 | 在第一次合法解析后捕获原始枚举，不能从最终 decision 或调度 JSON 逆推联系意愿 |
| src/memory/memorymanager.cpp:6865–6945、7857–7989 | 普通提交及活动创建各有独立事务和 CAS；活动创建与 wake 同事务 | 两个事务都需要同一个追加函数，不能只挂普通成功回调 |
| src/app/privatereview.cpp:1720–1821 | 联系可能已经提交或处于待提交，随后才完成 wake | 不假设联系与 wake 共用事务。历史投递只从行动与回执读取 |
| src/memory/memorymanager.cpp:7104–7132，src/cognition/cognitivesnapshot.cpp:231–247、299、342、428–447 | 主人私域取最近两条已提交 rest/reflect 非空备注，映射到内部推断与动机，正文截取 200 字；internal_wakes 另有其自己的数据 | 已有短程接续。超过两条、其他决定、截断以及同源重复都要单独处理 |
| src/memory/privatereflection.cpp:1006、1165、1414、1430、1440 | Concern 仅在相应 action 下保存联系。Reflection 更新同一行 note，consider 才可能保存意图 | 解释提议数大于保留数；不能用工作流行承载追加历史 |
| src/memory/memorymanager.cpp:5195、5270、5386、5539、5693、5748、5844 | 领取日志、审计、反思、关注修订、open_wake、v33 迁移 | 现有表可复用来源与事务，缺独立的思考身份、接续和撤销关系 |

### 七个工作区文件（不属于干净提交）

| 文件及工作区位置 | 结论与处置建议 |
|---|---|
| src/app/runtimelog.cpp:114、157–170、210 | 扩展脱敏事件、枚举和数值白名单；by 限 Concern。建议与日志测试一起保留，新增操作码需检查未命中时仍匿名 |
| src/memory/memorymanager.cpp:5953–6035、6210–6458 | 回顾来源读取及退避事务按操作输出数字错误码。仍走原 db_error；不能据日志改善宣称旧故障已修 |
| src/memory/privatereflection.cpp:1328–1518 | 区分事务、来源、依据、CAS 更新 SQL、联系插入及提交失败，不记录数据库错误正文。建议与上一项合并评审 |
| src/cognition/llmservice.cpp:144–156、281–287、319、2373、3098、3993、4279 | 原生工具历史兼容、主动表达来源限制、reason/topic 要求、拒绝诊断。会改变请求，不能当成纯日志改动。通用历史补空字段对非 DeepSeek 兼容端仍需单测，保留真实工具轮原值 |
| tests/tst_memoryagent.cpp:120、4502、8486、8620、8712–8856 | 模拟工具轮、原生请求、无权引用与联系协议回归。建议随请求变动提交，另有 opt-in 真实用例 |
| tests/tst_memorymanager.cpp:896、7051 | 两处预期 SQL 故障的警告匹配，随数据库诊断提交，不能只合入测试 |
| tests/tst_runtimelog.cpp:40–42、60–62 | 验证故障和未覆盖声明的脱敏字段。建议补恶意枚举及非 Concern 的 by 反例 |

建议按诊断、请求兼容与契约两组评审，分组时注意 llmservice.cpp 中的混合差异。保留现状，不自动暂存、删除或并入阶段 1。

## 4. 建议的最小实现

遵守 UNIFIED_EVIDENCE_ARCHITECTURE_CONTRACT.md §2–9、I1–I10 和 UNIFIED_EVIDENCE_DECISIONS.md。保留既有调度、调用次数、时间字段、快照预算、核验与发送策略。阶段 1 只验证“一条记录能跨次延续”，不开发兴趣评分、候选认识升格、完整问题调度、多模态、自动联系或新 Agent。

### 4.1 写入判据

1. 一次已提交 OpenWake 最多追加一条 L1 过程记录。一次会话代表一次有意留下的思考，不等同于长期话题。跨次接续形成多条有关系的记录。没有内容时为零条。首版不把历史 note 批量转正。
2. 建议沿用现有 note 作为唯一短正文，增设可省略的 thought 对象，包含保留意愿、过程类型（意图或决定）、未解决问题（可空）、formation_mode、依据引用、可选前序引用、关系及理由。前序引用仅可从实际输入中选。允许未定、继续、搁置、结束，均不派生联系动作。未给 thought 走原流程，不能仅凭 note 长度、rest 或 contact 生成记录。
3. 只保留模型明确选择且通过权限、格式与敏感性校验的内容。空 note、非法字段、来源失效、未知句柄、越权、跨作用域时拒绝新增记录并报分类原因；不把非法依据自动改成 unknown。不得因此丢失原本合法的内部决定，亦不得让拒绝内容通过旧 note 入口复现。既有 note 也要在回读时检查来源和权限。如果不能安全区分，整条不注入。模型拒绝表达、程序拒绝联系、活动未完成，均不否决独立有效的内部想法。
4. 在最终有效模型回调、归一化前由服务端捕获合法枚举，绑定 run、wake、version、epoch、persona_revision 和本次可见证据清单；consult 重开只接受最后有效回调。不得依赖可关闭、可丢失的阶段 0 观测。模型不提供身份、权限、提交结果或时间。
5. 按契约使用 direct（L0 可追溯）、inductive（全部参与来源）、derived（显式 L1 关系）、hypothesis（声明不确定及依据，可明确为空）、unknown（明确未知）。自发兴趣可保留为不确定的内部想法，不能作为外部事实、用户承诺或已执行结果。没有资格的派生资料不应仅凭自称来自自身就绕过访问控制。

### 4.2 数据存储建议，需审批

建议 v33 → v34，新增两张业务表，沿用现有审计设施。原因是工作流 note 可变，JSONL 无正文且允许丢失，现有 matter_revision 是关于事项的正式认识。将独立会话塞入任一现有字段都会混合身份或破坏原语义。若不批准迁移，只做临时数据库原型，不能承诺持久化功能。

| 表 | 最小字段与不变量 |
|---|---|
| thought_session | id、固定 revision=1、owner_scope、wake_id、wake_version、run_id、context_epoch、persona_revision、process_kind、note、open_question、formation_mode、uncertainty、raw_choice、final_choice、disposition、reason_code、action_key 可空、formed_at_utc、recorded_at_utc。唯一键 (wake_id,wake_version)，run_id 从权威领取行取值。按 scope、形成时间、id 索引。正文与当时判断不可原地更新 |
| thought_link | 独立 id、目标 session_id、来源完整身份 (level,kind,id,version,facet)、关系类型、理由。L0 使用来源引用；L1 采用契约方向，前序 A → 新记录 B。关系支持明确身份，唯一约束防重复；拒绝自引、未来引用、循环与跨 scope。业务对象如活动、行动只作追溯，不冒充 L1 |

形成时间取有效回调，记录时间取实际写入，两者均不替代事件时间。当前是否继续由记录与关系推导，不覆盖旧结论。继续细化可用 refine，修正用 correct，暂时搁置或结束不等于否定原内容；没有语义关系不造边。撤回 record 与撤回 relation 要分开标识，撤回理由另追加记录。无权、已撤回或无法验证来源链时禁止回读。若现有身份不能表达上述区别，先回到契约评审。

服务端通过当轮映射解析 L2，禁止存入 ref:N、工具临时 id 或凭数字拼接的身份。读写不依赖观测 exposure。用现有 cognitive_audit 增加结构化审计事件，分开记录实际发生的 read、use、express 判定与原因、对象、来源、规则版本，不记录私人正文。未做过的判定保持缺失。deliver 由行动系统负责。检索命中、进入请求、显式引用、实际表达、协议接受不能互换。

### 4.3 事务与故障

- 给 PrivateReview 传递可选、已校验的记录草稿。为 MemoryManager 两个 finishOpenWake* 入口共用 appendThoughtSessionInTransaction。事务内重读运行行、检查作用域和版本、原始权限及来源有效性，CAS 成功后、最终 commit 前追加。普通和活动事务都不嵌套新事务，不在事务中调模型。相同身份相同内容幂等，不同内容报冲突。失败不能虚报已保存。
- 原始输出可选字段错误按 4.1 单独处理。真正 SQL 故障必须回滚同事务内的 wake、追加行和活动，走已有有界退避。旧回调、被抢占、过期、取消、无有效输出不写。回滚后不得为补一条记录而再发起联系或重新运行核验。
- **先验收联系在先的故障窗口**。私聊行动可能已独立提交。按已有 action_key、原始 run 和 origin 对账，检查已提交、待确认、未知和已有回执，禁止对已处理来源重新派发。无法确认时保留待对账，禁发，不能把新 version 当作新的授权。若现有恢复路径不能保证此项，则首版暂不让这类联系进入新增写入路径，向评审报告缺口，不承诺跨事务原子性。

### 4.4 回读与权限

先复用 CognitiveSnapshotBuilder、CognitiveContextBuilder 和实际 HTTP 投影。仅在主人私域、相应记忆及自主权限允许时，按作用域、来源全链权限、最新更正及生命周期筛选。在原有两条近期备注的额度里，最多给一条较早仍开放的会话；另一位置保留最近经历。没有合格会话则保持原路径。按同一原始来源及版本去重，仅在正文确实可见时去重；片段不能声称完整可见。截断导致否定、时间或来源不全时跳过该条。不覆盖最新用户更正、回执或近期必要证据。

只在下一次 OpenWake 的私有投影提供这份增量，不能直接扩散到共用快照所有入口。阶段 1 不新增群聊、非主人、前台检索或自动表达权限。撤销隐私许可、来源变盲区、角色变更、删除或遗忘必须在读时重查并失效相关缓存。关闭新功能后停止新读写；不得借兼容 note 恢复被撤销的内容。新会话能作为内部状态依据，不能单靠它证明外部事实。未选中的记录不等于放弃。

### 4.5 迁移与回退

在合成 v33 库先跑空库、已有历史、迁移中断、重复启动、只读和磁盘故障。事务建表和索引，全部检查通过才提升 user_version。校验 integrity_check、foreign_key_check 与旧表行数和内容摘要。默认不改历史，不自动回填。权限撤销、用户删除与保留政策需先定案，禁止将不可变追加解释为拒绝用户遗忘。

部署另行批准。先用 SQLite 一致性备份验证可恢复，不能单拷在线主文件忽略 WAL。优先用兼容版本停用新增读写，保留增量；不直接降 user_version 或删表。确需恢复旧备份时，先另存最新库并核对迁移后新增经历，未经确认不覆盖。当前不操作生产库。

## 5. 评审通过后的实施与验收顺序

1. 在 tests/tst_memorymanager.cpp 先写迁移、两条事务、重复回调、CAS、权限撤销及活动失败回滚反例。验证有记录和零记录均合法；同一来源重试不重复，旧版回调不污染新任务。
2. 在 tests/tst_memoryagent.cpp 扩展 openWakeReflectRecordReadableNextRound、openWakeRestCompletesWithoutUserInput、openWakeStartActivityCreatesInternalOnly。覆盖空休息、带备注休息、明确保留、无结论、联系被拒、无效引用、consult 重开。原始调用次数与业务预算保持；不为增加记录强制输出。
3. 连续至少三次无关唤醒后销毁并重建数据库连接和服务，检查实际 HTTP 请求与 SQLite：可延续问题仍可见，已放下不强推，错误认识被更正，同数字不同 kind 不能串用。检查开启/关闭观测结果一致。用 tst_cognitivesnapshot、tst_cognitivecontext 验证预算、重复及盲区、群聊、非主人均不泄漏。
4. 结合 tst_actionoutbox、openWakeContactVerifiedAndCommitted 注入“联系先提交、会话写入失败、重启”故障，确认不会重复行动、不会虚构成功。保留休息、暂缓和放弃。最后做隔离全量回归，再用少量合成实模观察；不以思考条数、是否立即联系或固定台词评分。

**请评审的四项决定**：① 首版限 OpenWake 自写自读，其他入口不扩大权限；② 一次成功唤醒零或一条显式保留记录，不回填旧备注；③ 同意 v34 两表的隔离实现与迁移演练，生产上线另审；④ 同意在既有两条额度中尝试一条历史未决会话。候选认识升格、兴趣排序、跨入口长期共享留待后续。

## 6. 基线复核与实施前置条件

独立副本通过本地 Git 克隆已提交内容，保留内嵌 Git 身份。Qt 6.11.1 MinGW 64 位 Debug，CMake/Ninja，BUILD_TESTING=ON，三路编译，串行 CTest，不运行付费模型。所有路径以仓库根为基准。

**干净版**：build/review-3abfa7f/src，内嵌 3abfa7f / clean。372 步构建链接完成。out/Windows_AI.exe 的 SHA-256 为 CEF10AAA12986B92AA9F6AFCEBE0823C2D5219BCFADEA6A8529B393388EAA821。CTest 24/25，170.95 秒，失败套件 tst_memoryagent。该目录下 configure.txt、compile.txt、ctest.txt、agent.txt、focused.txt 分别保存配置、构建、全量、套件与专项结果。首次 CTest 只能定位套件；独立复跑 180 通过、2 失败、26 跳过。不能断言复跑和首次失败项完全相同。

1. contactQuestionTimePremise(mock-last-night) 在构造 turn 时失败，专项再现。tests/tst_memoryagent.cpp:325–350、6157–6163 先用固定昨晚 21:30 或今早 07:43 建来源，再按当前时间领取。src/memory/privatereflection.cpp:260–269 限定新来源在最近 24 小时内。22:16 已超过 24 小时，尚未调用核验器。独立内存 SQLite 复算同一 BETWEEN 条件，06:30 两组资格为真/假，12:00 为真/真，22:16 为假/真。建议在合成库先建立合法领取，再独立设定被核验来源时刻与核验时钟，覆盖跨日边界。不要改生产窗口或靠指定时段跑绿。
2. openWakeContactVerifiedAndCommitted(rejected-observed) 的 config.write 返回 false。专项重跑六个 OpenWake 分支均通过。tests/tst_memoryagent.cpp:392 起将两个 writeConfigDocument 的错误信息忽略，src/config/configmanager.cpp:530–595 包含字段验证与 QSaveFile 保存。未证明失败发生于哪一次写入或哪个系统操作。建议让夹具返回配置名与脱敏错误类，隔离并检查跨用例配置恢复。不能据此归因于渠道拒绝、数据库或文件锁。

**含原有七文件改动的工作区**在独立目录 build/stage0_verify 完成链接，回归 24/25（176.49 秒）。单跑 tst_memoryagent 为 185 通过、1 失败、27 跳过，仍为 mock-last-night。原始结果保存在 review-local-ctest.txt 和 tests/review-local-suite.txt。两版均在进入核验器前失败，不能归因于工作区的联系协议调整。

## 7. 12 月 14 日补查

- 仅在 tests/tst_memoryagent.cpp 修改测试。先按当前时刻领取，再在临时库中独立指定被核验来源的 reported 时间。今早样本取本地 07:43 与当前整分钟中较早者，避免凌晨构造未来事实。仍核对最终请求中的来源、报告时间、相对日期、正文与核验绑定。没有更改业务时间窗。专项两条日期用例和六条 OpenWake 用例全部通过（另有初始化、清理各一条）。此次实际执行在下午，未实际等待至深夜或凌晨重跑。
- OpenWakeConfigGuard 对设置与身份文件的准备及恢复增加失败诊断，只输出文件名、阶段、错误类别和错误指纹。保持一次写入，不重试。若再次出现 validation_or_save，仍需细分验证与系统保存错误。
- 11 组观测的 471 条明细中，45 条 body_visible、11 条 not_exposed、415 条 unknown。后者包含 363 条 kind 未知和 52 条类型已知但可见性未定。src/cognition/llmservice.cpp:2864–2939 要求身份、版本、用途及正文匹配，src/cognition/wakeobservation.h:346–354 在身份不完整时保守降级。脱敏数据无法还原每条未匹配原因，不能证明丢失了 415 条正文。
- src/memory/privatereflection.cpp 的 Concern 提交在 action 为 contact 且通过契约条件时写 reflection_contact。revise/resolve 带提议字段不等于已接受联系。旧运行的 db_error 没有操作码，七文件中的新增诊断不可能追溯补全旧失败。未查询生产库，也没有依据更改调度或退避。

**最终工作区回归**（包含原七文件和本轮夹具调整，未提交）。build/stage0_verify/fixture-ctest.txt 为串行 25/25，177.12 秒。tests/fixture-suite.txt 为 tst_memoryagent 186 通过、0 失败、27 跳过（23 个真实模型、3 个 provider、1 个合成 provider 显式选用项），没有付费调用。tests/fixture-focused.txt 为专项结果。tests/repeat-1.txt 至 repeat-5.txt 分轮保留，每轮 6 条联系业务用例和 2 条生命周期检查通过，30 次业务执行未复现配置故障。不能据此宣称该偶发故障已根治。git diff --check 通过。工作区 Windows_AI.exe SHA-256 为 E76A40265A9EA577DBBF37508AEAA6DB9E109BD95B9BAEFA45F972F294141A54，和本轮测试夹具调整前一致。干净提交的结果仍单列，不以工作区结果覆盖。
