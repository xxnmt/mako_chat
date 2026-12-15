# 认知证据契约维护 · 2026-12-15

基线 8066177ad2acae83daf9697ef0ee825f8195f5dd 加本地修改。候选 build/r13a/Windows_AI.exe，SHA-256 3C3BB95742F0E73ABAD6E172C67256C4DE92BD190A3AF18FCE693B2A29C1DA3E。未部署。现场线索来自用户核查摘要，测试只用合成材料、临时库、模拟渠道。未访问生产记忆与私人原始日志。

## 证据与改动

- Wake 150。src/cognition/promptassembler.cpp:442、463 分配同轮 chat/N 和 reply/N。llmservice.cpp:330 明确自身表达必须引用可见的助手正文。normalizedProactiveClaims 保留身份拒绝，不自动转换编号。proactiveClaimAuthority 验证实际请求中两个句柄并存、正确助手引用通过及错引被拒。
- Reflection 1170、1173、1177。privatereflection.cpp:198 起按来源复核所有联系时机，错误声明即使 next_chat 也可被 withheld。前台 relation=reported_fact 与回顾旧 type=reported_fact 语义不同。llmservice.cpp:277、3039、3085、3167 回顾统一给出 historical_fact 与 new_evidence，来源本身归历史。actionpolicy.cpp:926 既有新证据用途兼容旧值，1965 补齐此前遗漏的 new_evidence 核验集合。保留严格晚于来源的检查，runtimelog.cpp:176 允许诊断记录 stale_ref。未回填旧意图。
- Wake 152。llmservice.cpp:3849、3867 将频率、日期及条件作用域内的未知细节与预设事实分开。保留独立事实与无条件经历预设校验。不能从合成样本倒推现场整条消息应获准。未更改角色设定、行动预算、投递和时序策略。

## 隔离验收

build/r13a 下保留本次测试输出，不纳入 Git。evidence-focus.txt 为 contactProtocolFixture、proactiveClaimAuthority、nonImmediateConcernIntent 和 realVerifierRejectsUnsupportedClaim，33 PASS 含初始化清理，21 个选择性实机行跳过。另有 evidencePurposeHistoricalAndNewEvidence 同来源边界与核验集合断言、sharedTrace 拒绝码及正文隐私断言。原有 externalFactAssertions 会直接拒绝部分未声明历史断言，mock-undeclared-history 验证零网络请求；另设混合句通过真实语义核验，未放宽拦截。

### 真实模型，两类实验不可合并成端到端成功率

- evidence-real.txt、evidence-real2.txt。deepseek-chat 经应用 requestActionProposalVerification 走隔离库，首轮 9/10，条件内细节被判漏报历史。调整条件作用域后 12/12，含开放频率、连续问句、一般询问、条件与条件细节、准确历史六个正例，频率断言、混合句、条件外独立事实、隐含经历两例、虚假历史六个反例。无真实发送。后续仅改回顾新证据枚举及筛选，该矩阵中没有 new_evidence，未再次付费重复。
- evidence-role.txt、evidence-role2.txt、evidence-role3.txt。deepseek-v4-flash 单项归类探针，使用主动表达指令或 contactProtocolFixture 捕获的回顾任务指令，合成资料另行要求返回单项 type/text/refs。按类型和完整 refs 判定，不评自由对话及联系意愿。首轮 1024 上限 5/8，两个 JSON 解析失败原因未证实，另有句柄拼接。拆开来源示例并按回顾样本 4096 上限测试，6/8，同轮助手、自述各 1/1，Concern 两项误用旧枚举。两轮预算有差异，不能单因归因。

- 最后一轮只复验两种修改过的回顾指令，6 次均 stop，5/6 类型及引用正确。chat/40 本轮、chat/39 早期、chat/41 后续各测一次。Concern 3/3，Reflection 2/3。后者将 chat/41 的新增报告归为 historical_fact，引用正确但用途不符合测试预期。历史事实可证明说过，不能证明新近变化。未自动升级为新证据，未反复抽样。后续若需要依赖“新增”作为行动条件，必须独立检查来源时序，不能只依赖模型分类。所有探针均为小样。

最终隔离 Debug 编译链接通过。evidence-final3.txt 全量串行 CTest 25/25，141.51 秒。此结果只代表测试目标通过，按需实机与生产库用例不随全量运行。运行实例未切换候选。未进入阶段 2。
