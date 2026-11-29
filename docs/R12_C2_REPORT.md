# R12-C2 主模型记忆补查

评审基线为 64715b876da57a73a12442ad250e9b945fd2e3e6。

## 退役边界

|基线入口与职责|本轮处理|
|---|---|
|LLMService::prepareReply 的 legacy 分支，MemoryAgentPlanner::shouldRun / isMemoryQuestion|删除独立规划调度和回忆关键词门控。MemoryAgentTools::canExposeTools 只检查开关、渠道、轮次类型，调用方检查长期记忆权限。|
|MemoryAgent::start / sendPlanner / handlePlannerReply，V1 工具循环和 V2 计划响应|删除专属网络客户端、规划提示词、响应处理、超时和审计对象，以及 LLMService 接收规划结果再恢复请求的回调。|
|MemoryAgentTools 内部检索、MemoryRecallPlan、MemoryExecutor、时间解析|保留。主模型通过 MemoryRecallTool 查询或读取证据，服务端构造身份、授权范围、时间和预算。|
|LLMService 自动证据准备、当轮认识、群近期上下文、后台观察|保留原有入口。前台在工具选择前仍可见当前资料，允许直接答复。|
|memory.agent_mode / agent_plan_v2 / agent_trigger|设置页和默认序列化退役。加载 legacy 时记录兼容诊断，按用户的 agent_enabled、agent_protocol、长期记忆和渠道权限启用工具。保存时原始旧键由已有合并逻辑保留。|
|memory.agent_timeout_ms|保留为定向检索执行预算，概览仍使用自身查询。|

## 协议与回归

前台原生请求使用 tool_choice=auto。主模型返回调用后，LLMService::handleNativeToolCalls 执行检索，并以同一个调用 ID 返回工具结果。JSON 信封由 handleEnvelopeRecall 解析，共享 needs 执行器；每次返回结果后均可继续补查，受轮数、共享查询额度和重复查询限制。版本冲突、回顾退避和主动联系执行路径沿用 C1。

foregroundRecallContinuations 使用隔离数据库、本地 HTTP 服务和原始 legacy 设置。对于“那次碰面约在哪里，下雨又去哪里”，模拟模型先后选择“集合点”和“备用地点”。两个协议都实际执行两次检索。测试逐条检查后继请求中的工具结果数量、历史正文及最终表达。该试验验证模型作出选择后的程序链路。另有跨渠道更正、不同听众、无工具合法回复、OpenWake 到前台的连续性、活动成果及回执用例。

realModelActualToolRecall 的验收依据改为带真实调用 ID 的 memory_recall 工具响应。仅在提示里找到工具名不能证明发生补查。隔离测例只使用合成的出游记录。隔离进程缺少验收环境变量，该用例跳过。用户随后授权只读复用生产凭据。执行环境的自动审批再次以 blocked by policy 拒绝了读取并向子进程注入凭据的命令，实际模型请求没有发出。真实 provider 的选择仍待验证。

用户提供的约 10 小时 27 分钟日志属于改动前基线。14 轮均暴露工具、零次实际调用，属于自然使用观测。主动联系核验、上下文重复、重复提醒和活动主题单一继续保留为使用观察项。

最终隔离构建 build/stage-b/Windows_AI.exe 的 SHA-256 为 F4C9DF6B2640DB8CE88818D30AAED7C0FD6CFDD15FB3B5385816CEAC1B70AB19。全量 CTest 24/24 通过，日志位于 build/stage-b/c2-complete-ctest.log。生产配置两份文件的 SHA-256 与 C1 校验值一致。

## 最终评审补验

真实验收使用独立临时库，将每次随机产生的八位编号存入合成的长期摘要。用例限制自动证据准备为聊天记录，同时保留真实工具访问摘要的权限。它检查实际构建的首个模型请求采用 auto 且不含编号，核对模型发起的 memory_recall 调用 ID 和返回摘要正文，并要求最终中文答复准确给出编号。任何 replyAbnormal 都使验收失败。

双协议验收分别保存昨天的集合点和今天的备用地点。模拟模型分两轮指定对应时间范围。测试从后继 HTTP 请求的工具结果对象读取 items[].text，确认第一轮只有第一条目标事实，最后的请求同时携带先前结果和新增证据。

### 本机 PowerShell 实机验收

打开新的本地 PowerShell，执行下列命令。在安全输入框里输入 DeepSeek API Key。地址使用应用的完整聊天端点。密钥仅在当前进程及实机用例子进程的环境中使用。

```powershell
Set-Location D:/QtProject/Windows_AI
$secret = Read-Host 'DeepSeek API Key' -AsSecureString
try {
    $env:MAKO_R12_ACCEPTANCE_KEY = [System.Net.NetworkCredential]::new('', $secret).Password
    $env:MAKO_R12_ACCEPTANCE_URL = 'https://api.deepseek.com/chat/completions'
    & ./tests/run-c2-review.ps1
} finally {
    Remove-Item Env:MAKO_R12_ACCEPTANCE_KEY,Env:MAKO_R12_ACCEPTANCE_URL -ErrorAction SilentlyContinue
    $secret.Dispose()
}
```

脚本复制 build/stage-b/tests/memory-agent/tst_memoryagent.exe 到新的 build/stage-b/c2-acceptance/<运行标识>/，以该目录为工作目录执行 realModelActualToolRecall -o real.log,txt。结束后清理环境变量，再执行隔离构建的全量 CTest。real.log 和 ctest.log 保存在该次运行目录。只有实机用例明确 PASS 且全量回归通过，脚本才成功。请仅提供运行目录或 PASS/FAIL 结果，无需提供密钥。

补验版隔离全量回归于 2026-11-29 重新执行，24/24 通过，用时 134.88 秒。日志为 build/stage-b/c2-resumed-ctest.log。手动实机验收仍待运行。

实机运行 3e9f61dfe9d94587bf506f2d5c0c9735 已发起原生补查，返回 complete 和一条记录。两次最终表达均因 zh_text 缺失或不含中文被拒，实机未通过，同次隔离回归 24/24。原用例要求仅输出八位十六进制字符串，与中文表达校验冲突。修订用例使用含中文前缀的随机编号，仍逐字比对。脚本使用仓库默认角色提示词初始化隔离目录。

第二次实机 a96dde3b342c4df4841978900b46613e 同样取得一条结果。应用解析出一句回复，两次均因 ja_text 缺失或不含假名而拒绝表达。CTest 24/24，用时 101.63 秒。只答编号的夹具仍与桌宠双语句子契约不协调。本次改为请模型复述完整历史中文句子，严格比对整句原文（含随机编号），日文仍走原应用校验。此变更需新实机结果。

第三次实机 a34c40a74adb42b39c4308a2c07ca7b4：自动调用、关联工具结果的来源正文、首次请求无编号、最终正常表达均通过断言。唯一失败为整段答复与历史句子的全等比较。QtTest 输出虽截去尾部，但完整展示了引号内的原句及随机编号。验收要求原文准确进入回答，允许称呼和引语，因此测试现逐字匹配整条历史句子在答复中的出现。原实机记录保持 FAIL，同次 CTest 24/24（105.07 秒）。修订断言的真实 provider 用例尚无新的 PASS 日志。
从上述实机日志解码 QtTest 的 Actual 与 Expected，对已保存的答复前缀执行完整原句匹配，结果为 true。修订后重新构建的隔离全量 CTest 24/24，用时 102.32 秒，见 build/stage-b/c2-quote-ctest.log。
