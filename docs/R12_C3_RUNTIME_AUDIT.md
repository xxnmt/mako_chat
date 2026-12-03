# R12-C3 真实运行审计与 C4 前置评估

审计日期 2026-12-02。源码基线 `61ded474c5f4112d6decff3ff1070e5773453733`，分支 `main`，审计开始时工作区干净。本轮交付审计和实施建议。

## 结论与评审决策

C3 已让 Concern、OpenWake 和 Reflection 在实际运行中进入主动交谈，三条表达都接住了真实近期话题。三条都停在投递前。其中两条出现事实覆盖不足，一条是历史发言被映射到内部状态用途后遭到确定性拒绝。正常的拒绝必须保留。需要修正的是生成与核验间的引用解析、用途转换、非立即意图提交契约，以及同轮兼容回退的可诊断性。

C3 收尾应先让单次主动交流在同一套事实、权限和提交契约下完成，再让 C4 统一各入口的有效认知输入及工作连续性。生产样本已展示语境相关性，尚不能验收发送后是否自然接续。三次都尝试同一主题表明串行调度仍缺少足够的结果承接证据，联系次数不作为通过标准。

## 1. 版本与现场证据

- Windows 进程的程序路径是 `build/Desktop_Qt_6_11_1_MinGW_64_bit_Debug/Windows_AI.exe`，启动于 12 月 2 日 08:12:29。该路径上的文件修改时间为 11 月 30 日 23:00:41，审计时磁盘文件 SHA-256 为 `F3000A6049901BD131B12F1C31B4069612A187A3C35464A1217A181D039E3A76`。隔离候选 `build/stage-b/Windows_AI.exe` 的散列为 `1510B3AD9BE10CFF59569278AB42032ECA88660F0309CBF7F8393C2627295D3C`。这两个产物不同。启动日志提供 app 0.3、Qt 6.11.1、Debug、配置哈希 `c22f634d6de0`，数据库日志提供 v33；启动记录没有 Git SHA 或文件散列。文件时间、C3 日志标记和工作区源码都无法为现场程序建立精确的 Git 构建归属。结论注明现场观察或基线源码推断。后续启动记录应附构建 SHA、是否有本地补丁及可执行文件标识。见 [runtimelog.cpp 的启动记录](../src/app/runtimelog.cpp#L126)。
- 改造前基线 `logs_20261128_122448_537_7dfdfca69a2e.txt` 覆盖 11 月 28 日 12:24 至 29 日 20:01（约 31 小时 37 分）。核对到 59 次 Review attempt、16 次 OpenWake、29 次前台投影。日志有 7 条 `now` 提议结束日志和 4 个成功的 OpenWake 联系键（L16103、L33580、L37313、L41794）。按两种结果合起来可复核参考的 11 次，不能当作 11 条同口径事件记录。4 次均有 QQ 协议接受回执，每个键有两行相邻结算日志。29 日三次联系在表达上均强调无需回复或等待，语用重复明显。
- 改造后、12 月 2 日之前的对照取 `logs_20261130_230041_855_68ff7569d773.txt` 和 `logs_20261201_153642_015_1ee5f93be7d5.txt`，合计约 3 小时 24 分。29+7 次后台 Review attempt、2 次 OpenWake 均落为 reflect、0 次 ProactiveExpression、18+5 次前台投影、30+6 条无效去重警告。前台输入平均约 53,977 字符，后台约 7,728 字符。12 月 1 日另有约 3 分半的启动日志，未计入两段口径。前台未见 memory_recall 调用，这些日志可用于评估历史装配和延迟，未提供实际主动交谈样本。
- 主日志 `logs_20261202_081229_767_63ac194328ab.txt`，本文的 L 行号均指这份文件，时间为 UTC+8。固定现场窗口为 08:12 至 10:20。该日志仍在追加，审计还观察到 10:22 以后新的前台和回顾记录，固定窗口的 6 次前台请求统计未包含它们。三个主动表达都在 08:16–08:20。08:26 用户开始新一轮谈话并随后确认行程状态，后续确认不能反向证明生成时已知，也不能证明计划时间等于实际发车时间。

## 2. 实际生产调用图

```text
CognitiveCoordinator::reviewIfDue → PrivateReview 领取并保存运行身份
  → LLMService::generatePrivateReview → finalizePrivateReview
      Reflection / Concern：按来源构造 now 意图 → ProactiveExpression
        → 确定性检查 → verifyPrivateReviewContact
        → PrivateReview::receive → finishPrivateReflection / finishConcernReview
        → reflection_contact 的 proposed now → contactProposed
        → AppController → ActionCommitter::commitReflectionContact → Outbox
      OpenWake：选择目标 → ProactiveExpression → verifyOpenWakeContactProposal
        → ActionPolicy::validateActionProposal → 单次 verifier
        → PrivateReview::receiveOpenWake → 持久化提案 → VerificationBinding CAS
        → ActionCommitter::commitOpenWakeContact → Outbox
      Activity：运行结果先提交，符合条件的分享意图进入调度
        → ProactiveExpression → 通用行动核验 / 行动提交 → Outbox
  立即表达的公共部分：
      主体与事项目标 → 权限过滤后的近期历史、快照、认识、回执、能力
      → 按需补查 → conversation_action + evidence_decision + sentences
      → normalizedProactiveClaims → 入口各自的行动候选
  已提交 Outbox → 渠道送出 → 回执结算 → 合格的主动消息投影进历史

前台：askDeepSeek → 自动证据准备（符合开关与场景时）→ 认识与短期历史
  → 正常交谈请求及按需补查 → 前台表达与依据审计
```

源码锚点见 [CognitiveCoordinator 的调度](../src/app/cognitivecoordinator.cpp#L167)、[PrivateReview 的兼容提交路径](../src/app/privatereview.cpp#L924)、[Activity 的分享提交](../src/app/privatereview.cpp#L1042)、[活动恢复](../src/app/privatereview.cpp#L1400)、[OpenWake 的绑定与提交](../src/app/privatereview.cpp#L1685)、[前台入口](../src/cognition/llmservice.cpp#L474)、[回顾转主动表达](../src/cognition/llmservice.cpp#L3818)、[Reflection 联系提交入口](../src/app/appcontroller.cpp#L456)及 [Outbox 结算](../src/app/actionoutboxdispatcher.cpp#L143)。

合并已发生在交谈契约和工具执行层。主动生成后的三种回顾入口仍分成两套落库契约。Reflection/Concern verifier 会构建绑定并放入结果，但这两支生产消费路径只将 contact 等字段传给存储层，旧提交读取 `reflection_contact.semantic_status` 并重查引用，没有消费该 `_verification_binding`，而且提交时会重新选择目标。OpenWake 和内部活动明确执行绑定校验及提案 CAS。这是源码确认的完整性差异，现场三次均未走到发送，无法由这三次证明已发生目标切换或证据竞态。见 [旧核验回调](../src/cognition/llmservice.cpp#L4190)、[Reflection/Concern 回调](../src/app/privatereview.cpp#L924)、[旧落库后的重新选址](../src/memory/memorymanager.cpp#L10267)、[旧提交的证据检查](../src/memory/memorymanager.cpp#L10290)、[新绑定事务](../src/memory/memorymanager.cpp#L11271)。

前台与主动共用输出格式，但前台侧的逐句依据审计和跨渠道主动发送前的行动核验承担不同职责；前台普通回复行为不需要套入主动行动提交管线。

## 3. 三次主动表达的证据流转

| 现场 | 生成层及转换 | 核验与最终状态 |
| --- | --- | --- |
| Concern/655，08:16，L145–248 | 模型表达包含过去的出行时间和若干问题，自报 `used_evidence=[source/336, chat/674]`、`insufficient`，逐句 `claims=[]`。`used_evidence` 是审计摘要，不是事实声明。两个声明入口均无可用事实项，所以本轮声明与 verifier 来源都是 0。 | HTTP 200、`stop`，核验耗时 1080 ms，返回 coverage incomplete（缺项计数 5），内部关注提交为 `contact_rejected`，无投递。日志不记录 missing_claims 正文，无法确认五项中各自的边界或判定是否过严。 |
| OpenWake/26，08:18，L270–379 | 第 0 项 `reported_fact` 的 `chat/674`、`source/336` 保留，转换为 `historical_fact`。第 1 项把 `wake/25:1` 标为 `assistant_expression`，转换器的前缀列表不接受 wake，整项被丢弃。第 2 项把 `chat/674` 标为 `assistant_expression`，被转成 `inference`，再归为 `internal_state`。 | 内部用途读取器只接受反思、事项修订及唤醒类引用；`chat/674` 在该分支落入 `invalid_ref`。提案最终两项。确定性拒绝先于模型核验；日志列出的另外一个 rejected ref 是候选引用集合，不能证明 `source/336` 也因记录不存在被拒。提案持久化为 withheld，OpenWake 内部提交 reflect，下一次安排 12:18:44。 |
| Reflection/674，08:19，L380–514 | 第 0 项 `chat/674` 的 `reported_fact` 成为一条 `historical_fact`。第 1、2 项标为 `conversational`，转换器正常跳过，不会把 `wake/26:1` 变成外部事实。计数 `claims=1/0 sources=1/0` 表示选入/省略，实际送了一项声明和一个来源。 | HTTP 200、`stop`，904 ms，coverage incomplete（3 项）。三项遗漏可能涉及复合句中的预设、句级声明未覆盖的细节、或 reason 里的事实；现场无核验逐项正文，不能直接认定后两句一定被误判。核验拒绝码为 `claim_coverage_incomplete`，Reflection 提交又将其记录为 `unverified_claims`，内部考量仍成功落库。 |

三个现场样本的主动请求有工具可用标志，但无工具执行记录。样本支持「生成能接住近期语境」，不能证明它从哪一个具体提示块取得每项事实。未记录完整主动出站请求，也未读取生产数据库，`used_evidence` 无法反证某个编号已随真实正文进入生成请求。对 B 可从关系、类型及读取器路径确定失败原因，无需假定 `chat/674` 不存在或扩大引用许可。

对照 [转换细则](../src/cognition/llmservice.cpp#L298)、[交谈输出组装](../src/cognition/llmservice.cpp#L2393)、[确定性历史来源读取](../src/cognition/actionpolicy.cpp#L331)、[内部来源读取](../src/cognition/actionpolicy.cpp#L484)、[类型映射](../src/cognition/actionpolicy.cpp#L853)、[旧核验输入](../src/cognition/llmservice.cpp#L4036)、[独立覆盖检查](../src/cognition/llmservice.cpp#L4170)、[Reflection 的拒绝分类顺序](../src/memory/privatereflection.cpp#L209)。

### 3.1 证据注册与执行层对应关系

| 生成所见 | 当前生产落点 | 修正边界 |
| --- | --- | --- |
| 短期历史 `chat/N` 与 `reply/N` | 历史构造器在模型可见名称写编号。前台传入证据表，主动调用传 `nullptr`。行动层另行查库，支持主人发言与显式执行用途；`reply/N` 不在主动派生前缀表，不能当主人自述。 | 登记最终发送的正文及作者面。自身表达只证明说过，协议回执才证明发送结果。 |
| 当前认识 `source/N`、目录 `ref:N` 与 `matter/`、`revision/` | 主动把认识 JSON 附入请求，未把这些投影注册为行动可信来源。前台 `ref:N` 是本轮目录；`source/N` 指原始陈述。事项派生认识和原话之间存在不同的来源、可见范围和版本，不能互换。 | 局部编号必须经实际投影绑定。承诺回到授权的本人自述，当前状态重新检查修订和时间。 |
| recall/read 的 `chat:N:user`、`reply:N`、`recent:N`、`claim:N` 等 | 两协议共用工具执行和 `ConversationLookups::record`，登记的是工具句柄和粗粒度元数据。主动声明转换没有读取该登记，按前缀筛选；模型按契约使用工具 ID 仍可能被丢弃。直接解析显式 `action_claims` 也没有补齐句柄映射。 | 以服务端授权的工具返回项映射到稳定来源、作者面及版本，保留来源敏感性和作用域。不可盲换冒号、斜杠，派生摘要及概览桶也不能自动升级成原话。 |
| `reflection/`、`concern/`、`wake/` | 自身笔记、关注与唤醒只能支撑相应内部记录，当前转换列表和内部读取器并不对齐。内部读 `wake/N:V` 只查询数字 id 是否存在，未绑定指定版本。旧反思核验 excerpt 对唤醒无通用正文读取。 | 有动机可承认有动机。涉及真实用户事实时另外使用合资格的事实来源。沿记录版本读取和复验。 |
| `thought/`、`activity/` 和成果；`delivery/`、主动消息历史 | 活动证据校验实际完成、版本和内容；回执读取和助手历史有各自语义。活动意图、作品可读、分享被核验、QQ 接受与历史投影是不同状态。旧核验取摘要策略与通用行动证据组装不同。 | 保留现有成果与回执边界。按用途绑定实际版本，不能用一条内部活动引用证明外发发生。 |

对应 [历史消息及证据登记](../src/cognition/promptassembler.cpp#L429)、[主动装配](../src/cognition/llmservice.cpp#L2001)、[前台目录登记](../src/cognition/llmservice.cpp#L1331)、[工具 ID](../src/memory/memoryagent.cpp#L748)、[工具登记实现](../src/cognition/llmservice.cpp#L5882)、[局部事项修订排序](../src/memory/memorymanager.cpp#L1901)、[回执及执行用途读取](../src/cognition/actionpolicy.cpp#L423)、[内部活动成果验证](../src/cognition/actionpolicy.cpp#L534)。

现有主动历史读取经过目标、逐来源和正文权限检查。行动侧若继续调用固定以 Pet 为查看方的 `channelVisibleFromOwnerPrivate`，会出现跨渠道关闭时，当前目标确为主人 QQ 私聊且读取被允许，但核验却以 Pet 视角拒绝该来源的情况。旧 `claimSources` 不使用 channel/session 参数，依据以 ref 再摘录，最多四个来源、每段最多 512 字符；外层预算分配视已提供内容为必选，不能发现更早的截断。一般来源预检、摘录与送出必须使用同一目标和用途，并区分数据库错误、未暴露、无权限、类型不符、版本变化和证据不足。现场没有证明这两个风险命中。见 [目标视角权限](../src/cognition/actionpolicy.cpp#L95)、[旧 excerpt 与证据组装](../src/cognition/actionpolicy.cpp#L1101)、[旧来源上限](../src/cognition/actionpolicy.cpp#L1219)、[通用行动证据绑定](../src/cognition/llmservice.cpp#L4498)。

### 3.2 声明契约的最小修正

共享输出要求双语、表情标签、交谈动作、总结依据与逐句声明。主动提示又给出顶层 `action_claims`，并允许额外 `intent_reason`；转换器实际合并两套声明，最后 verifier 又同时检查消息正文和 reason。逐句关系只有四个基础枚举，无法清楚表达承诺、执行结果、事实时间等行动用途。兼容转换以整句中文填 claim，不能原样保留中文复合句里的不同事实边界。见 [交谈输出契约](../src/cognition/expressioncontract.h#L5)、[主动提示](../src/cognition/llmservice.cpp#L229)、[核验覆盖对象](../src/cognition/llmservice.cpp#L3454)。

C3 定义一份规范声明输入，兼容读取旧形状，然后以同一类型、证据和正文交付行动层。保留结构化证据核验，句内有多个断言时允许分项。问句无外部预设时合法；问句若默认已乘车或已抵达，仍需核验预设。计划时间、实际发生时间、当前状态分开。自身情绪与交流意愿可以无外部来源，引用过去助手的表达则绑定作者及实际状态。私有动机作为决策元数据，若不计为外发表达，禁止用于证明正文；若保留在核验对象中，就必须提供清晰且可验证的覆盖规则。中文与用户实际可收到的另一语言应语义一致。

在首次 verifier 之前用确定性方式解决已登记句柄和规范格式问题；未登记引用、缺失必要证据或用途不符，记录具体拒绝。不能据 `used_evidence` 自动补声明、删事实后沿用原核验、自动改成泛问候或重新生成直到通过。保留单次 verifier、零 repair，合法静默及未发送应作为正常结果进入后续认知。

## 4. 非立即联系契约

现场 Concern/671（L265–269）、Reflection/677（L1569–1572）、Reflection/678（L1955–1958）均先显示 `retained`，再收到 `invalid_contact`。源码根因是两个阶段验证不同：`finalizePrivateReview` 遇到非 `now` 只标 retained 并返回；提交时才要求 timing 合法、reason 非空且最多 240 字并通过隐私策略。message 的必填及 300 字约束只在 `now` 起作用，旧 basis 也只在 now 投递分支使用。三个现场请求均有合法 timing，未记录拒绝发生时的 reason 形状、长度、policy 命中信息，因此无法区分缺失、长度超限和内容被过滤。可确认的是当前代码的这三个分支，不能把生产根因写成「缺少旧 message/basis」。

最终行为也依入口而异。Concern 的 contact 分支会写入或拒绝联系；对其他 concern 动作，`retained` 和组件的 `committed … next_chat` 可能只是请求形状日志，不能用来证明联系意图已成功持久化。Reflection 只在 `choice=consider` 等条件满足时保存，且可能追加动机或声明确定性拒绝。现场 L6137–6140 还出现 `retained → stale_ref`，与前述形状失败有别。已保留的 `private/next_chat` 可出现在授权的关注或回顾投影，见 L1709 的既有样本。发送查询只接受 `now`，没有独立的「下次交谈必须执行」任务。

建议 C3 将 `private`、`next_chat`、`none`（无有效联系意图）、`now` 收敛为一次规范化、一次明确提交结果。空意图由选择或缺省表示，勿把它当作老表支持的第四个 timing。非立即意图只保持主题、动机及有来源的事实，不构造出站正文。后续遇到相关话题，在许可范围内把 `next_chat` 作为可重新考虑的意愿，`private` 作为内部记录；更新、撤销、失效时能够退出。分别记录 `reason_missing`、`reason_too_long`、`reason_filtered` 和依据错误，已知拒绝原因不要被下层 `unverified_claims` 覆盖。先复用已存在的记录与时间信息，不为此提前改表。

见 [回顾的 timing 提示](../src/cognition/llmservice.cpp#L2688)、[retained 的标记点](../src/cognition/llmservice.cpp#L3940)、[Concern 形状检查](../src/memory/privatereflection.cpp#L1074)、[Reflection 形状检查](../src/memory/privatereflection.cpp#L1424)、[关注投影](../src/memory/privatereflection.cpp#L410)、[已有回顾的认知读取](../src/memory/privatereflection.cpp#L1723)、[待发送查询](../src/memory/memorymanager.cpp#L10253)。

## 5. 多入口连续性与请求计数

### 5.1 已发生的决定需要可见

12 月 2 日三次启动间隔约 2 分 3 秒和 1 分 3 秒，前一轮各已进入终态。每次都接近同一行程主题；关注 671 又插在两轮之间。在源码中，调度先通过空闲和在途检查，再单次恢复待分享或领取当前认知。三个样本没有并行证据。三轮快照都将自身表达、动机、推断、内部唤醒各序列化 1 项并遗漏 7 项（L163–170、L288–295、L414–421）。短期历史、关注和回执另有载体，故这不是完整模型请求的可见总量。第三轮实际自报了 `wake/26:1`，这是存在内部引用的线索，仍不能证明它看到了上一轮的具体拒绝原因或未投递稿。

快照与历史读取可提供已经发生的交谈、旧想法、关注、活动以及真实回执。Concern/Reflection 外发拒绝使用 legacy 联系记录与关注修订，OpenWake 可留下 withheld 提案及最终内部笔记，已发送历史及行动回执的查询不会自然覆盖这些不同的拒绝路径。没有统一的、注入后一轮的「近期同一关注已尝试、未投递及原因」视图。Concern 的某些拒绝分支把 `next_check_at=0`，定时领取只接受正的到期值；此处三次是三种入口持有重叠语境，不能诊断成同一 Concern 每分钟失败重领。08:26 前台可见 `reflection/674` 的引用（L561），也不能说明 08:18 的主动请求已知道全部尝试历史。

C3 最小补验应让后一轮能获得上一轮的稳定身份、主题或事项关联、结果与具体原因（静默、暂缓、拒绝、投递、结果未知），提供最小授权摘要。待表达与未投递正文不能进入已发生会话；后续主模型仍可根据新证据决定重考虑。C4 再统一长期表达、回顾、活动及未完成关注的状态投影，复用真实来源和运行状态，避免主题硬去重及人为冷却。

见 [调度单飞检查](../src/app/cognitivecoordinator.cpp#L239)、[快照内的唤醒读取](../src/cognition/cognitivesnapshot.cpp#L202)、[快照域裁剪](../src/cognition/cognitivesnapshot.cpp#L486)、[回执的主查询](../src/memory/memorymanager.cpp#L12251)、[Concern 的时钟条件](../src/memory/privatereflection.cpp#L630)、[外发拒绝留痕](../src/memory/privatereflection.cpp#L1198)。

### 5.2 六条 request 日志对应什么

现场 L177–178、L302–303、L428–429 的 request ID 在每对内相同，round 都是 0，`tools=1`。基线的该日志点在 `m_extractManager->post` 和请求计数之后，每调用一次这里只打一行。初始请求开始后，能在 round 仍为 0、逻辑 tools 仍开启时重新进该函数的正常分支是 native HTTP 400/422 → 一次 JSON envelope 回退，`fallbackUsed` 避免重复；native 工具正常执行会增加 round，envelope 请求的 `tools=1` 仍可表示逻辑可用，其 HTTP payload 已无 native `tools` 字段。

由此可确认基线代码是两次应用 HTTP 提交，符合协议兼容回退的形状。现场最符合该分支，因构建无 SHA 且原日志只打印逻辑工具开关，无法事后证明首次状态码是 400 还是 422、响应细节、是否计费或服务端是否完成过生成。也不能从两条日志得出「两个成功生成请求」的结论。后续结构化记录 attempt、protocol、是否发送 native tools、回退 HTTP/错误类别、provider 请求标识、usage 和单终态计数，不记录正文和凭据。只有具备可验证的 provider 能力信息才提前选择协议；保持回退和工具预算边界，避免每次盲试或宽泛跨错误重试。见 [post 及日志](../src/cognition/llmservice.cpp#L2143)、[回退分支](../src/cognition/llmservice.cpp#L2189)、[正常工具轮次](../src/cognition/llmservice.cpp#L2425)。

## 6. C4 的前置问题

| 问题 | 证据及触发条件 | C4 实施建议 |
| --- | --- | --- |
| 自动准备与主动补查职责混合 | `askDeepSeek` 对合资格场景仍默认发自动检索（输入加近轮词项，limit=12），随后才组装请求。C2 移除了独立 Planner；自动检索、当前认识更新和模型工具三者仍分别运行。08:26 仅为晨间问候，自动检索 5882 ms，Actual 53,702 字符（L549、L576），请求含旧历史问候，无工具调用。至 10:20 前六轮 53,064–55,476 字符，检索 5718–6249 ms。 | 先划分本轮即时输入、必要近期因果信息和当前认识，以及可按需检索的旧历史。无新增必要任务时，减少阻塞式的旧历史准备；不给语义词典决定资格。保留明确更正、待处理承诺、相关活动等随时间变化的认知，以及主模型按需多轮工具能力。用含隐含指代和跨渠道状态更新的回放防止退化。见 [自动检索入口](../src/cognition/llmservice.cpp#L474)、[异步执行](../src/cognition/llmservice.cpp#L538)、[认识注入](../src/cognition/llmservice.cpp#L1204)。 |
| Actual 叠加多个证据载体，去重验证时机过晚 | 样本的 Actual 输入比 baseline 长 4992 字符，14 个去重项有 7 个正文可见性检查失败。前台证据对象将 `rawReply`（可能为 JSON）截取当正文，短期历史渲染的是提取后的自然语言，按原始子串检查会误报；按原始轮次预登记也可能覆盖没有可渲染正文的行。读到警告时投影已变成引用，诊断不会恢复正文。回顾的 `chat/674` 是另一类重复载体，不能一概归因于助手 JSON；需记录两处实际被序列化的权威文本后复现差异。 | 以最终载体写入成功为准，比较稳定 ID、作者面、版本及规范正文。正文已经可见后才用引用，确保机器与模型都能定位句柄。能力清单和资料各有一个权威出口。缩减要用证据覆盖、权限和真实回答能力约束。见 [短期历史标注](../src/cognition/cognitivecontext.cpp#L2790)、[内部证据正文](../src/cognition/cognitivecontext.cpp#L1269)、[回顾登记](../src/cognition/cognitivecontext.cpp#L2862)、[前台最终检查](../src/cognition/llmservice.cpp#L1680)、[回顾最终检查](../src/cognition/llmservice.cpp#L3184)。 |
| 自身经历与状态在入口间稀疏且不一致 | 三次主动快照都裁剪自身表达。主动跨渠道关闭时不加载完整快照，另取本地活动、事项、关注及历史；前台有检索、短期历史与不同的投影路径。低条数说明当前选择不均，无法单凭字符数判断模型缺了全部正文。跨渠道状态失效、重复提醒、复述、旧助手建议变成承诺、活动主题单一均是现场提出的长期现象；本批证据没有建立各自的单一根因。 | 基于来源、最新有效时间、权限和角色状态选择必要信息，通过同一主体的授权投影供各入口复用。将建议、用户承诺、实际提醒执行、活动意图/进度/成果/分享回执、过时与当前事实分别评估。需求不同可使用不同提示和证据分量。保留自由休息和继续活动的合法性，不用预算或模板替代任务连续性。见 [主动上下文入口差异](../src/cognition/llmservice.cpp#L2027)、[前台关注及事项](../src/cognition/llmservice.cpp#L1204)、[快照裁剪域](../src/cognition/cognitivesnapshot.cpp#L551)。 |

建议 C4 顺序：先固定各入口实际最终请求的诊断和对照夹具，再统一授权来源及最终正文承载，接着把自动历史准备改为围绕必要认知的有限路径，最后整理过渡投影及过时入口。先复用既有权限、时间、版本、调度和检索实现；只有等行为和权限对照通过才退役旧投影。全过程无需先提高 Token 上限，不修改系统人格或新增规划模型。

## 7. 变更建议与验收矩阵

| 归属 | 最小改动及影响面 | 确定性验收 |
| --- | --- | --- |
| C3 首要：引用、用途与统一核验 | 改 `llmservice` 的主动请求证据登记及声明规范化、`actionpolicy` 的目标和用途读取、`privatereview`/行动提交的绑定消费。对齐现有 `VerificationBinding`，提交沿用核验时的目标和版本。旧反思联系和数据保留可读，先验证旧记录处理与幂等，禁止同一意图经两条路径投递。 | A 原例保留事实、问题与空声明，应拒且无 Outbox，内部提交成功。B 固定同类三项声明，旧类型错误要精确拒绝，合法的历史事实在适当分类及实际来源支持时才能继续。C 分别测试纯问题、带事实预设的问题和额外 reason 事实，逐项断言 verifier 实际送入的声明/来源和结果。覆盖缺省/跨域/已撤回句柄、工具 ID 两协议、超过来源/文本预算、当前 QQ 私聊本地读取与跨渠道关闭、群及盲区、来源修改、同 key 冲突、前台抢占、短暂技术故障和发送前复验。 |
| C3：非立即意图及结果记录 | 对齐 finalize 与两种存储的 timing、reason、topic、拒绝码，保留合法内部结果和既有 v33。优先复用现有 withheld、反思联系、关注修订和行动提案资料；若无可靠现有字段，单独评审持久化需求。 | 同一 fixture 经 Concern 和 Reflection 真正提交，覆盖 `private/next_chat/now/无意图`，缺 reason、非空白超长、隐私拒绝、旧 basis 有无、依据过时、合法 next_chat 在下一次授权请求中可重新考虑且无外发。检查细分拒绝随状态透出，数据库故障不虚报成功。 |
| C3：重复请求与近期尝试结果 | 给实际 POST 添加脱敏的尝试次数、HTTP 状态及协议诊断，规范输出合法静默、暂缓、拒绝及真实回执，先验证能跨三个入口投影近期关联事件。用户改正或撤回仍经现有栅栏；用户委托提醒保持独立。 | mock HTTP 分别返回 400/422 与网络错误，检验第 1 个原生、第 2 个 envelope 的实际 payload、最多一次回退、单终态计数，覆盖工具正常 round，费用只按返回或账单数据。受控时钟重建三入口交接，第二/第三个 `chatRequestPrepared` 必须带授权的前次状态；识别未投递、已投递、用户更新、主动放下、重启恢复。未发送稿仍不可冒充主动历史。 |
| C4：完整认知投影与自动检索定位 | 影响前台、主动、回顾、关注和活动输入，先验证对照再切换。以最终 HTTP 请求验证，保留 C2 双协议和 C3 发送边界。 | 跨渠道更新后的状态、无需旧历史的日常交流、无词面命中的回忆、授权 QQ 群、重复呈现或错误引用、关注自然了结、活动重启、连续主动消息真实回执、合法静默。验证真正呈现的作者/时间/版本/正文、隐私及后续决策；同时量化自动检索调用次数、耗时和输入规模。 |

复用 [既有主动连续性夹具](../tests/tst_memoryagent.cpp#L4134)、[覆盖拒绝夹具](../tests/tst_memoryagent.cpp#L3107)、[主动工具句柄夹具](../tests/tst_memoryagent.cpp#L7389)、[跨渠道历史权限夹具](../tests/tst_memoryagent.cpp#L7552)、[Outbox 权限与生命周期夹具](../tests/tst_actionoutbox.cpp#L1370)。先保存脱敏的原始关系、说话者、时序与引用结构，用合成事实复刻三个失败合同，再执行隔离全量测试。后续现场使用验收从自然事件开始，如计划尚未确认、用户后来纠正、多个入口交接或可分享的真实活动结果；观察模型使用了哪些证据、能否合理静默、拒绝是否有具体原因、发送与回执能否进入后续认知。现场成功率、联系频率及字符数都不能单独代替验收。

本轮只读核对运行日志、可执行文件标识和源码，并新增本报告。没有执行构建、CTest、付费模型请求、生产数据库读写、应用重启或真实发送。此前隔离及真实模型结果仍见 [C3 实施报告](R12_C3_REPORT.md)。本次停止在方案评审，C3 修正与 C4 实施均待授权。
