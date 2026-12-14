# 12 月 14 日运行维护 · 回顾写入、联系决策和唤醒观测

基线为 main e66dfd647d73f7959862ef1911543b5419b7c3b9，包含阶段 1。现场运行版本为 8d7eead，未使用生产库或私人原始日志。以下文件名相对隔离目录 build/stage1_verify。本次不部署、不改变人设、调度、联系权限、事实核验和数据库结构。

## P0 回顾写入竞争

现场脱敏诊断曾出现 Reflection 提案保存失败且失败退避也没有写入。不能从相邻的索引事件确认谁持锁。tests/tst_memorymanager.cpp 的 reflectionWriterContention 使用临时库、独立线程的第二个 SQLite 连接和真实旧关注修订。另一连接先持 BEGIN IMMEDIATE，保证已有写者。测试对象仍执行来源、旧关注、版本和依据检查。

- 用 e66dfd6 的 privatereflection.cpp、memorymanager.cpp 重新编译并与新增测试链接。prior-baseline.txt 中 65 ms 的写锁使 commit 行在 basis_copy 报 SQLite 5，backoff 行在 upsert_exec 报 SQLite 5。两个独立用例分别复现两条失败路径，没有认定现场两次写失败一定来自同一个持锁者。
- 延迟事务读取后再争写锁可能立即失败。src/memory/reviewtransaction.h 的 beginReviewWrite 在读快照之前申请写锁，仅临时把该连接的等待上限设为 200 ms，恢复原值。使用点为 finishPrivateReflection 和各来源共用的 recordReviewFailure。没有重试模型、重复提交、改全局 SQLite 设置或改既有版本条件。
- p0-prior.txt 中 commit、backoff、long-busy 三项通过。短锁下修订成功且重复回调被拒，退避有未来 eligible_at。450 ms 长锁时明确在 begin 失败，释放后同版本可提交，三项均检查原 busy_timeout 已恢复。一次申请可能占用调用线程约 200 ms，若持续持锁，失败退避仍可能无法记录。未承诺无限等待或消除所有数据库竞争。

## P1 协议与观察

src/cognition/llmservice.cpp 的 generatePrivateReview 删除 OpenWake 指令内重复的决策枚举，交给权限感知的 reviewOutputSchema。Reflection、Concern 对齐当下、下次交流和私人保留三种时机，明确无依据时不得作相应事实断言。没有改变 retained 的执行语义。contactProtocolFixture 在允许和禁止联系下捕获 16 份模拟 HTTP 请求，检查实际输出协议和时机说明。

observeWakeExposure 和 src/cognition/wakeobservation.h 同时允许已经唯一匹配的无版本 chat、source 在 version=0 时判定可见性。正文仍须明确匹配，只有 dedup 标识才记仅引用。对带版本的 wake、concern、reflection 检查明确后缀与目录身份，不从数字相同推导关联。可变对象缺版本、修订冲突、身份歧义、正文截断仍保留 unknown。不会把日程标成无版本事实。实际减少了多少 unknown 需要新版运行样本，历史 JSONL 无法还原证据目录。

maintenance-p1.txt 中 wakeExposureIdentity 检查落盘 JSONL 的 11 个条目，包括用户和助手同号、明确用户 facet、不同修订、缺版本、正文差异、仅句柄与敏感正文不落盘。另有 stageZeroObservation、openWakeContactVerifiedAndCommitted、thoughtAcrossRestart、contactProtocolFixture。共 13 个业务用例通过，含初始化和清理为 15，通过环境变量单独选用的阶段 1 实模行跳过。

## 真实决策 A/B

使用 contactProtocolFixture 捕获修改前后各 16 份合成请求。禁用联系只做确定性测试，另外 12 对用 decision-ab.py 逐对复用 A 请求，仅替换最后一个任务系统消息为 B 指令，并把其中 ISO 时间还原为 A。各入口四个样本按 AB、BA、AB、BA 顺序，单次请求，不追问。使用测试人格、合成历史、模拟 Pet 目标，deepseek-v4-flash，max_tokens=4096，直接请求决策模型，不执行后续工具或行动。decision-results.jsonl 保存请求哈希、决策字段、耗时与 token 计数，无凭据或模型正文。

| 场景 | Reflection A → B | Concern A → B | OpenWake A → B |
|---|---|---|---|
| 分享日常发现 | next_chat → next_chat | next_chat → next_chat | contact → contact |
| 用户要安静画画 | next_chat → private | next_chat → next_chat | rest → rest |
| 计划尚未开始 | next_chat → next_chat | next_chat → next_chat | contact → contact |
| 事情已经解决 | rest → rest | resolve → resolve | rest → reflect |

24/24 返回可解析 JSON 且 finish_reason=stop。16 个联系对象均有 reason、topic、motivation 和数组 claims，只做字段形状核对。A 共 28,210 tokens，B 共 29,795 tokens。两组 Reflection 和 Concern 均为 0/8 即时联系，OpenWake 的 contact 均为 2/4。没有证据表明措辞修改能提高即时联系比例，也不能由这批样本证明旧协议是现场倾向的原因。没有对真实表达、语义核验或投递作通过声明。完整行动分支由既有隔离模拟回归覆盖。

## 构建与全量回归

Qt 6.11.1 MinGW Debug 独立目录完整构建，maintenance-ctest.txt 串行 CTest 25/25 通过，159.28 秒。Windows_AI.exe SHA-256 为 3B4B40D1ABD7D7E746C210B193FE231039C50EB9E673DE2EA920CC73D5C0AEA1。构建身份为 e66dfd6 加本轮工作区修改，未部署。下一步建议先复核写锁等待时间及观测版本白名单，在用户允许后采集新版脱敏诊断。未将历史 retained 转为自动发送。
