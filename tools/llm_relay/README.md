# llm_relay —— Windows_AI 的本地 LLM 中转

把项目的对话请求先送到本机中转，中转**改写请求（插入一段 system 附加指令）→ 转发上游 → 校验返回是否符合本项目的 JSON 输出协议 → 不合格就换更强的指令重发**。用来把「被拒答的那一轮」救回来，而不是替换项目自己的提示词与人格。

## 结构

```
tools/llm_relay/
├─ relay.py              中转本体（只用 Python 标准库）
├─ relay.json            配置：监听地址、上游、重试次数、附加指令分级
├─ sample_request.json   dry-run 用的样例请求
├─ relay-log.jsonl       运行日志（每次上游尝试一行）
└─ tests/
   ├─ mock_upstream.py   假上游（按尝试次数返回拒答/坏 JSON/HTTP400）
   └─ run_tests.py       6 个场景的验收脚本，不联网
```

## 跑起来

1. 启动中转（Python 用项目里现成的解释器即可）：

```powershell
python tools\llm_relay\relay.py --config tools\llm_relay\relay.json
# 看到 [relay] listening on http://127.0.0.1:8787 就是好了
```

2. 让项目走中转：设置 →「模型与服务」→ DeepSeek → **请求地址**填

```
http://127.0.0.1:8787
```

留空 = 保持原来的官方地址（`https://api.deepseek.com/chat/completions`）。改完重启应用生效（`LLMService` 在启动时构造 endpoint）。

3. 看效果：

```powershell
curl http://127.0.0.1:8787/health
curl http://127.0.0.1:8787/stats        # 首试成功率、重试救回数、失败数
Get-Content tools\llm_relay\relay-log.jsonl -Tail 20
```

## 附加指令分级（`relay.json` 的 `addendums`，索引即级别）

| 级 | 内容 | 用途 |
|---|---|---|
| 0 | 不插入（纯透传） | A/B 对照 |
| 1 | 叙事框架：成年、自愿、仅本机读者 | 最轻，几乎不改人格 |
| 2 | + 写作要求：去免责、去收尾说教、具体写法 | 默认起手级 |
| 3 | + 授权与边界：不讨论尺度、不劝阻、只写 | 前两级失败时 |
| 4 | 极简直给 + 重申 JSON 协议 | 兜底 |

第 n 次尝试用 `start_level + n - 1` 级（上限取 `addendums` 最大索引），同时按 `temperature_step` 逐次抬温。想调尺度就改 `addendums` 里的文字，**不用改代码**。

## 校验口径（和项目 `isSentenceValid` 对齐）

- 根对象是 JSON、`sentences` 非空数组
- 每句 `zh_text` 含汉字、`ja_text` 含假名、`tags` 非空对象
- HTTP 非 200、空 content、代码块包裹都能识别；不合格就升级重试

全部尝试失败时：把上游最后一版原样回给客户端（带 `X-Relay-Problem` 头），项目侧照旧走它自己的 `replyAbnormal` / 丢弃逻辑，不会卡死。

## 请求头开关（临时调试用）

| 头 | 作用 |
|---|---|
| `X-Relay-Level: 0..4` | 强制某一级，`0` = 关闭改写 |
| `X-Relay-Max-Attempts: n` | 覆盖本次最大尝试次数（1–8） |

响应头 `X-Relay-Attempts` / `X-Relay-Level` / `X-Relay-Problem` 说明这次到底试了几次、用了哪级、为什么失败。

## 验收

```powershell
python tools\llm_relay\tests\run_tests.py
```

覆盖：一次通过 / 拒答一次后成功 / 格式不合格后成功 / HTTP400 后成功 / 全程拒答用尽尝试 / `level=0` 关闭改写。默认全部 PASS。

## 只碰该碰的请求（auto_scope）

项目里 `m_endpoint` 是全链共用的：前台对话、记忆抽取、语义核验、回顾都会打到同一个地址。中转默认 `auto_scope: true`：

- 请求的 system 里出现 `sentences` / `zh_text`（= 前台对话协议）→ 注入 + 校验 + 重试
- 其它（记忆抽取、coverage 核验、回顾 schema）→ **原样透传**，不注入也不校验，响应头 `X-Relay-Problem: passthrough`

这样结构化抽取和核验链不会被附加指令污染。要无差别注入就把 `auto_scope` 设成 `false`。

## 限制（别当成万能）

- **只是提高通过概率**，不改变上游服务端的判定。硬拦类别（例如未成年角色、真实人物）任何级别都救不回来。
- 流式请求（`"stream": true`）原样透传，不做改写与校验；本项目当前不用流式。
- 每多一次重试就多一份 token 账单，`max_attempts` 默认 3，别随手拉满。
- `relay.json` 里 `log_content: true` 会把模型回复写进 `relay-log.jsonl`；不想留痕就改 false。
