# 运行追踪使用说明

在设置里打开“记录运行追踪与 OpenWake 观测”。沿用 logging.wake_observation，旧配置开启后会增加脱敏事件覆盖面。MAKO_WAKE_OBSERVE=0/1 的优先级更高。与 MAKO_THOUGHT_SESSIONS 和 memory.debug_full_logs 分别控制，不打开私人日志也能追踪。没有增加数据库表或模型请求。

## 文件

- diagnostic/*.txt 保留人可读的脱敏行。private/*.txt 的独立开关和凭据保护不变。共享 run_log 和 seq。
- 正常启动使用日志根目录下 diagnostic/trace_日期_时间_毫秒_运行编号.jsonl。即便文本日志按天合并，追踪仍按启动分开。切换目录后，已入队的记录留在旧目录，新事件进入新目录。MAKO_WAKE_OBSERVE_PATH 覆盖为指定文件时可能跨启动追加。
- 原有 observability/wake_observation.jsonl 无须移动、合并或删除。旧版及未初始化 RuntimeLog 的独立调用仍可能使用原路径。不要把历史文件内的全部样本归属本次启动。
- 使用原有异步队列，最多 128 条、单行 8192 字节，逐条 flush，正常退出排空。异常退出、超限、队列满、写失败均可能丢记录。trace_seq 间断提示需复核，进程内计数见 WakeObservation::stats()。切换开关时可能只记录一部分阶段。

## 关联方式

按 run_log 分组，trace_seq 为入队顺序，ts 为 UTC。diagnostic 事件的 seq 可以对应双日志中的原行。其他事件由业务直接写入，不伪造文本行号。trace_id 在来源明确时使用类型、编号、版本，例如 wake:149:1。同号不同类型或不同版本要分开。OpenWake 的 response_id 区分同一次唤醒的请求轮次。缺少来源的事件可能仅有匿名 run_id 或模块字段，不按时间邻近猜测关联。不同数据库间不可仅凭编号合并。

- diagnostic 复用脱敏白名单，记录可识别的调度、回顾、关注、活动、认知、工具、联系、核验和投递等模块字段。没有把所有文本复制进 JSONL，也没有为每个任务新建日志文件。未结构化的事件可能缺字段，模块输出格式变化仍会影响提取。
- request、outcome、final、action、receipt 沿用 OpenWake 原语义。曝光不能证明模型理解，渠道接受不能证明用户已读。
- thought / request_bound 表示前序短记通过请求绑定检查，带 session_id 和 response_id。只证明进入了待发送请求。
- thought / append 在普通唤醒或活动事务提交后发出，包含新 session_id、disposition。存在 previous_session_id 与 relation 时，证明发生明确的前序关联，如 correct 或 close。没有隐式推断模型使用了其他资料。
- thought / rejected 表示唤醒已提交但短记未被接受，reason 是程序固定原因码。事务失败只认失败终态，不发送成功追加事件。未提交草稿、主动不保留、观测关闭或数据缺失不能从没有 append 单独判定。

脱敏流不记录短记、问题、修正理由、对话或模型正文。结构化事件仍包含时间、行为类别和本地编号，应保存在受控目录。业务数据库中的审计、历史和回执保持原有职责，不依赖追踪文件恢复。

## 历史现场基线

旧版 05e0b53 的脱敏日志 2026-12-14 22:01:56 至 22:53:11，626 行。51 次检查中 46 次无候选，2 次未空闲，2 次关注 keep，1 次唤醒 rest。没有出现联系提议、WARN、ERROR、CRITICAL 或 SQLite 5。仅对齐本次 wake/149 的三条观测，提交成功，note_len=68，42 条曝光中 5 条确认正文、1 条未曝光、36 条未知。无法确认是否保留私人思考。该样本不用于断言主动意愿、观测改进幅度或数据库竞争已经消失。

## R13-A 配对追踪

设置 → 日志与诊断。脱敏 TXT 始终写入。原始 TXT 使用 memory.debug_full_logs，保留程序实际输出及受开关控制的调试详情，配置凭据和常见认证串会被遮盖。两类 JSONL 都需要有效的 logging.wake_observation。logging.private_trace 仅决定是否另存私人 JSONL。结构追踪与私人 JSONL 默认开启，私人 TXT 默认关闭。旧配置缺少字段时采用新默认值，显式关闭仍有效。单文件路径覆盖专供阶段 0 隔离观测，不输出私人结构化副本或通用运行事件。

| 子目录 | TXT | JSONL |
|---|---|---|
| diagnostic | 白名单诊断与不透明事件占位 | 脱敏事件、计数和关联号 |
| private | 原始调试文本 | 对应事件和可用的 private_data 正文 |

1. 先按 run_log 和 trace_seq 联结两份 JSONL。diagnostic 类事件另有 seq 可与 TXT 对齐。文本行和模型事件不保证一一对应。停用、故障、队列满和中途切换都可能造成单边缺失。
2. model_request、model_transport、model_response 按 call_id 关联。分别代表发起 POST、网络结束、业务路径读取响应。取消、不可读、网络错误和旧回调不保证有第三条。response_id 对应 OpenWake。跨轮可用 run_id 匿名码或明确的 trace_id。缺少共同键时不能按时间近邻猜测。
3. 私人流保留已组装的 messages、公开 content 与 tool_calls，覆盖前台、主动表达、回顾、核验、认识更新与抽取。投影、历史、工具结果、活动成果仅在实际进入消息等采集点时可见。视觉记录通过隐私检查的描述，不保存图片。思考 append 在事务提交后附带短记、问题和关联理由，模型输出中的草稿不能作为提交证据。不采集网络请求头或模型隐藏推理字段。
4. delivery 使用同一安装的匿名 delivery_id 关联出站尝试与结果。Pet 本地尝试没有 QQ 回执。outbox_settled 描述渠道结算，不证明用户已读或所有后续写入成功。重启仍需依赖业务账本，不能用追踪恢复业务。
5. 普通私人行增加 private_data。超长时按同一个 run_log 和 trace_seq 收集 part 从 1 到 parts 的全部片段，逐段 Base64 解码 private_json_b64 并按序连接 UTF-8 字节，最后解析 JSON。末段 complete=true 仅表示末段存在，必须验证所有分片齐全。Base64 不提供保密性。单事件私人数据上限 256 KiB，每个写盘队列 128 行，单行 8192 字节。过大或容量不足时整组拒绝入队，写盘途中仍可能缺片。概览计数中写入、写失败按行，入队丢弃和序列化失败按事件。
6. 不要分享 private 目录或 .diagnostic-salt。私人数据即使过滤了已知凭据也应按明文管理。未知密钥、自由文本里的敏感内容、私人路径均不保证识别。不要用目录链接把两路指向同一位置。追踪开启后只写新事件，旧 trace 目录与独立导出均不移动。
