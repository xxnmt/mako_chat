# 配置参考：setting.json / identity.json

> 记忆库结构版本为 v17。
> 关联：[README](../README.md)、[ARCHITECTURE](ARCHITECTURE.md)、[STATUS](STATUS.md)

> 2026-11-08 补充：当前请求串行化、跨渠道候选和空闲回顾已接入，仍存在真实对话更正丢失。实现与限制见 [连续性现状](ARCHITECTURE.md)，下一阶段见 [开发任务](ROADMAP.md)。下文 R3 授权描述适用于既有披露工具路径，不能覆盖新增内部证据路径。

---

## 0. 先读这几条

1. `setting.json` 和 `identity.json` 都是**标准 JSON**，不支持 `//`、`/* */` 注释，也不支持尾随逗号。
2. 普通设置保存会更新程序管理的字段，并保留其他配置扩展。
3. 在设置中心的对应页面点击「保存并应用」后，应用更新运行时设置。
4. 不要把 `deepseek_api_key`、QQ `access_token`、真实 QQ 号提交到 git。
5. 本文只描述当前代码实际读取的字段；未列出的字段不会生效。

路径：

```text
app_data/config/setting.json
app_data/config/identity.json
```

---

## 1. setting.json

### 1.1 最小结构

```json
{
    "api": {
        "deepseek_api_key": "sk-placeholder",
        "gpt_sovits_url": "http://127.0.0.1:9880"
    },
    "memory": {
        "short_term_length": 15,
        "summary_length": 15,
        "short_context_enabled": true,
        "long_term_memory_enabled": true,
        "debug_full_logs": false,
        "agent_enabled": true,
        "agent_protocol": "native",
        "owner_cross_channel_private": false
    },
    "time": {
        "night_start": "22:00",
        "night_end": "07:00",
        "blush_lasting": 30,
        "emotion_lasting": 15,
        "distance_lasting": 15
    },
    "qq": {
        "enabled": false,
        "ws_url": "ws://127.0.0.1:3001",
        "access_token": "",
        "reply": {
            "private": "master",
            "private_allow": [],
            "group": "none",
            "group_allow": [],
            "master_any_group": false
        }
    },
    "tts": {
        "mode": "api"
    }
}
```

### 1.2 api

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `deepseek_api_key` | `sk-placeholder-key` | DeepSeek API Key；也可以在设置界面填写 |
| `gpt_sovits_url` | `http://127.0.0.1:9880` | GPT-SoVITS HTTP API 地址 |

### 1.3 memory：短期上下文与长期记忆

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `short_term_length` | `15` | 每次对话携带的最近轮数 |
| `summary_length` | `15` | 未摘要对话达到该轮数时触发长期记忆提取；小于 1 时回退 15 |
| `short_context_enabled` | `true` | 是否读写 `chat_history`；关闭后允许回复时走 ephemeral，不落短期上下文 |
| `long_term_memory_enabled` | `true` | 是否写 `raw_events` / interactions / claims，是否触发蒸馏 |
| `debug_full_logs` | `false` | 是否输出完整消息、prompt、回复、提取正文；默认关闭，排查后请改回 |

> 短期上下文与长期记忆是两套独立开关。关闭长期记忆不等于不写 `chat_history`；关闭短期上下文也不等于不能回复。

### 1.4 memory：interaction 分段

| 字段 | 默认值 | 范围 | 说明 |
|------|--------|------|------|
| `qq_group_idle_minutes` | `15` | 1–1440 | 群聊空闲多久后触发批次处理 |
| `qq_group_batch_size` | `50` | 1–500 | 单批最多处理事件数 |
| `interaction_gap_seconds` | `90` | 10–3600 | 相邻消息并入同一 interaction 的最大间隔 |
| `interaction_max_events` | `20` | 1–100 | 单 interaction 最大事件数 |
| `interaction_max_minutes` | `10` | 1–120 | 单 interaction 最大时间跨度 |

### 1.5 memory：recent_group_context

```json
"recent_group_context": {
    "enabled": true,
    "max_age_minutes": 30,
    "candidate_limit_per_group": 50,
    "max_owner_groups": 2,
    "targeted_item_limit": 10,
    "targeted_char_budget": 1200,
    "overview_item_limit": 50,
    "overview_char_budget": 2200,
    "hot_window_items": 10,
    "warm_line_max_chars": 24
}
```

| 字段 | 默认值 | 范围 | 说明 |
|------|--------|------|------|
| `enabled` | `true` | bool | 是否启用近期群聊检索 |
| `max_age_minutes` | `30` | 1–1440 | 只检索最近多少分钟的原始消息 |
| `candidate_limit_per_group` | `50` | 1–500 | 每群候选上限 |
| `max_owner_groups` | `2` | 1–20 | Owner 私聊/pet 最多读取几个最近活跃群 |
| `targeted_item_limit` | `10` | 1–100 | 定向检索注入条数 |
| `targeted_char_budget` | `1200` | 100–8000 | 定向检索字符预算 |
| `overview_item_limit` | `50` | 1–500 | 泛问候选条数 |
| `overview_char_budget` | `2200` | 100–12000 | 泛问字符预算 |
| `hot_window_items` | `10` | 1–100 | 泛问热窗口条数 |
| `warm_line_max_chars` | `24` | 8–200 | 温窗口单行截断长度 |

### 1.6 memory：Memory Recall Tool

| 字段 | 默认值 | 范围 | 说明 |
|------|--------|------|------|
| `agent_enabled` | `true` | bool | 是否允许 QQ 记忆检索；pet 永不进入 |
| `agent_mode` | `"tool"` | `tool` / `legacy` | C2 已退役，原始键兼容保留；旧模式通过主模型工具补查 |
| `agent_protocol` | `"native"` | `native` / `json_envelope` | 原生 DeepSeek tools，或 JSON 动作协议兜底 |
| `owner_cross_channel_private` | `false` | bool | 主人在 Pet、QQ 私聊或群聊中补查本人私聊历史的工具开关。自动检索与当前认识按全局长期记忆、身份、敏感及盲区规则读取 |
| `agent_plan_v2` | `true` | bool | C2 已退役，原始键兼容保留；旧模式通过主模型工具补查 |
| `agent_trigger` | `"memory_question"` | `memory_question` / `always` | C2 已退役，原始键兼容保留；旧模式通过主模型工具补查 |
| `agent_timeout_ms` | `6000` | 1000–15000 | 单次工具检索预算 |
| `agent_max_rounds` | `2` | 1–4 | 主模型最多工具轮数 |
| `agent_max_results` | `8` | 1–20 | 单个 need 的结果上限；执行器当前硬上限为 8 |

> `tool` 模式下，主模型收到 `memory_recall` 与 `memory_read`。`memory_recall` 支持 `mode=lookup|overview`；`memory_read` 只展开本次 overview 的 `bucket:*` 句柄。
>
> `kinds`：`group_recent / interaction_summary / claim / episodic / long_term_summary / chat_history`。旧 `recent/summary` 作为兼容别名。
>
> Inline：稳定档案/关系/RecentContext 自动注入。Spill：episodic、interaction summary、claim、长期 summary、chat_history 由工具按需检索。
>
> 每个 need 独立 `success/empty/unresolved/unsupported/denied/error/fallback`；整体 `complete/partial/empty/failed`。`need-1=empty`、`need-2=success` 整体为 `complete`，但会返回 `has_empty=true`。
>
> `mode=overview` 扫描完整时间段并返回 `coverage`、`buckets`、`handles`；默认 3 小时桶、最多 8 桶，服务端限幅。
>
> 时间：`time.expression + target + frame`。tool 路径只要带 `time` 就必须提供 `frame`，否则返回 `time_frame_required`。frame 支持 relative_day/week/month、absolute_date、festival、recent_window；公共节日在 `calendar/festivals.json`，不写 Resolver 关键词。`episodic.event_time` 不能冒充 message_time；long summary 的 `created_at` 不能冒充 message_time。`event_time` 无独立索引时保持 fallback；`fact_validity` 返回 `unsupported`。最大 31 天。

### 1.7 memory：隐私规则

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `privacy_policy_version` | `"r3"` | 写入 `raw_events.policy_version` 的策略版本 |
| `privacy_rules` | `[]` | 规则数组；无效规则会被忽略并打印日志 |

单条规则：

```json
{
    "id": "phone",
    "type": "pattern",
    "value": "\\b1\\d{10}\\b",
    "action": "redact"
}
```

| 字段 | 说明 |
|------|------|
| `id` | 规则编号；缺省为 `rule-<index>` |
| `type` | `exact` / `keyword` / `pattern` |
| `value` | 匹配内容；`pattern` 使用正则 |
| `action` | `redact`（替换）或 `block`（整条丢弃，只留审计行） |

> `blocked` 消息默认完全不回复，不写 `chat_history`，不进入蒸馏/摘要/claim/prompt。规则只能识别已配置的 exact/keyword/pattern，不宣称语义级隐私识别。

### 1.8 time

| 字段 | 默认值 | 范围 | 说明 |
|------|--------|------|------|
| `night_start` | `"22:00"` | `HH:mm` | 夜晚开始，支持跨零点 |
| `night_end` | `"07:00"` | `HH:mm` | 夜晚结束 |
| `blush_lasting` | `30` | 1–3600 秒 | 脸红退火时长 |
| `emotion_lasting` | `15` | 1–3600 秒 | 表情退火时长 |
| `distance_lasting` | `15` | 1–3600 秒 | 距离退火时长 |

### 1.9 qq：连接与回复策略

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `enabled` | `false` | 是否启用 QQ 渠道 |
| `ws_url` | `ws://127.0.0.1:3001` | SnowLuma / OneBot v11 WS 地址 |
| `access_token` | 空 | OneBot 鉴权 token；不要提交到仓库 |
| `reply.private` | `"master"` | `none` / `master` / `allowlist` / `all` |
| `reply.private_allow` | `[]` | `allowlist` 模式下的 QQ 号列表；master 始终允许 |
| `reply.group` | `"none"` | `none` / `mention` / `all` |
| `reply.group_allow` | `[]` | 允许回复的群号 |
| `reply.restrict_empty_group_list` | `false` | 开启时，空群名单不授予回复权限。关闭时保留旧配置的空名单兼容行为 |
| `reply.private_memory_allow` | 未设置 | 私聊可记录的账号。未设置时沿用私聊回复名单；明确空数组时，名单不授予记录权限。主人仍按全局记忆设置处理 |
| `reply.master_any_group` | `false` | 是否允许 master 在非白名单群触发回复 |

> 回复资格与记录资格独立。`group: mention` 下未 @ 机器人的群消息只记录（若记录资格允许），不进入大脑。

### 1.10 qq：群记忆与成员关系

| 字段 | 默认值 | 范围 | 说明 |
|------|--------|------|------|
| `group_memory_enabled` | `false` | bool | 群级长期记忆总开关 |
| `group_memory_allow` | `[]` | 群号数组 | 允许进入群记忆的群 |
| `group_memory_mode` | `{}` | map | 群号 → `strict_whitelist` / `group_authorized`；缺省 strict |
| `group_sender_allowlist` | `{}` | map | 群号 → 允许“记录+回复”的成员 QQ 列表 |
| `membership_refresh_minutes` | `30` | 0–1440 | 成员快照刷新间隔；`0` 关闭定时刷新 |
| `membership_max_age_minutes` | `1440` | 1–10080 | 快照超过该时长视为过期；跨群检索 fail closed |

群模式语义：

- `strict_whitelist`：只有 owner 与 `group_sender_allowlist` 成员有记录资格。
- `group_authorized`：群级 opt-in 后，非白名单成员的消息可进入群记忆，但**不获得回复资格**，不写 `chat_history`。
- `group_sender_allowlist` 决定哪些成员具备记录/回复资格；`group_authorized` 下非名单成员仍可被记录，但不回复。

示例：

```json
"group_memory_enabled": true,
"group_memory_allow": [123456789],
"group_memory_mode": {
    "123456789": "group_authorized"
},
"group_sender_allowlist": {
    "123456789": [20001]
},
"membership_refresh_minutes": 30,
"membership_max_age_minutes": 1440
```

### 1.11 tts

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `mode` | `"api"` | `api`（GPT-SoVITS）或 `mock`（模拟，不请求网络） |
| `gpt_sovits_root_path` | 空 | GPT-SoVITS 根目录 |
| `python_path` | 空 | 启动 API 服务使用的 python |
| `gpt_weights_path` | 空 | GPT 模型 `.ckpt` |
| `sovits_weights_path` | 空 | SoVITS 模型 `.pth` |
| `reference_audio_dir` | 空（使用 `app_data/reference_audio`） | 参考音频文件夹。通过设置页选择或恢复默认，保存后在下次合成时生效 |

运行行为（2026-11-19）：mock 使用模拟提供者，不启动 GPT-SoVITS，也不请求语音接口。api 尝试启动配置的 Python/API；启动失败或合成失败仍交付文字。保存设置会检查模式、Python 路径和根目录是否变化，变化时切换提供者，作废旧合成回调；普通设置保存不会重启服务。程序只停止自己创建的进程，9880 端口被外部服务占用时报告启动失败并保留外部服务。本轮未增加“接管已有外部 API”模式。

参考音频、对应台词和参考语言由 `TTSReferenceManager` 从所选文件夹内的 `tts_map.json` 按情绪读取。自选文件夹需要可读取的映射以及 `happyIdle` 对应的音频。旧固定参考字段已停止使用，本机初始化的默认文件夹继续沿用。具体资源要求见 [参考文档](GPT_SOVITS_REFERENCE.md)。

---

## 2. identity.json

不存在时使用默认配置，桌宠行为不变；建议手动创建。

```json
{
  "identity": {
    "self": { "qq": ["10001"] },
    "master": { "qq": ["20001"] }
  },
  "memory": {
    "blind_zones": [
      { "channel": "qq_group", "session_id": "123456789" }
    ]
  },
  "appearance": {
    "follow_external_mood": true
  },
  "proactive": {
    "enabled": false,
    "private_writing": false,
    "daily_limit": 3,
    "cooldown_seconds": 900,
    "idle_seconds": 1800,
    "quiet_hours": { "start": "23:00", "end": "08:00" },
    "targets": [
      { "channel": "pet", "session_id": "default" }
    ]
  }
}
```

| 字段 | 默认值 | 说明 |
|------|--------|------|
| `identity.self.qq` | `[]` | 机器人自己的 QQ；用于丢弃自触发/回声消息 |
| `identity.master.qq` | `[]` | 主人 QQ 列表；全部归一为 `subject='user'` / `person_id='owner'` |
| `memory.blind_zones` | `[]` | 不入长期记忆的渠道/会话；元素为 `{channel, session_id}` |
| `memory.retrieval.index_enabled` | `true` | 启用 raw/chat 检索块。结构化来源直接读取原表 |
| `memory.retrieval.auto_backfill` | `false` | 控制启动或应用配置时是否从原始记录回填空的片段索引。已有片段的自动向量化由 `index_enabled` 和 `embedding_enabled` 控制。 |
| `memory.retrieval.legacy_fallback` | 已撤销 | 不消费，旧键按原文件保留 |
| `memory.retrieval.candidate_limit` | `40` | 每路候选上限 |
| `memory.retrieval.rerank_limit` | `10` | 重排后上限，最终还受请求条数限制 |
| `memory.retrieval.embedding_enabled` | `false` | 与 `index_enabled` 同时开启时，应用启动会补当前模型缺失的向量，日常新增 raw/chat 正文也会触发后台补算。使用 DashScope 时，符合读取规则的正文会发给所配置的服务。 |
| `api.deepseek_api_key` | 空 | DeepSeek API Key，明文保存在 `setting.json` |
| `api.dashscope_api_key` | 空 | Qwen/百炼 API Key，直接保存在 `setting.json`；无需环境变量 |
| `api.dashscope_base_url` | 空 | 百炼业务空间 Host，如 `https://{WorkspaceId}.cn-beijing.maas.aliyuncs.com` |
| `memory.retrieval.embedding_provider` | 空 | `local_hash_test` 测试；`dashscope` 用于真实百炼 Embedding |
| `memory.retrieval.embedding_endpoint` | 空 | 百炼 OpenAI 兼容 Embedding 完整 URL；留空时由 `api.dashscope_base_url` 自动拼 |
| `memory.retrieval.embedding_api_key_env` | `DASHSCOPE_API_KEY` | 环境变量名；`api.dashscope_api_key` 为空时的后备 |
| `memory.retrieval.embedding_model` | 空 | 如 `text-embedding-v4` |
| `memory.retrieval.embedding_dimension` | `0` | 如 `1024`；必须与库内向量一致 |
| `memory.retrieval.rerank_endpoint` | 空 | `qwen3-rerank` 接口 URL；留空时由 base URL 自动拼 |
| `memory.retrieval.rerank_enabled` | `true` | 配置 DashScope 后允许远程重排候选正文。显式 false 使用本地排序 |
| `memory.retrieval.rerank_model` | `qwen3-rerank` | 重排模型 |
| `appearance.follow_external_mood` | `true` | D1：QQ 等外部渠道情绪是否驱动桌宠立绘 |
| `proactive.enabled` | `false` | 启用主动联系与草稿分享，默认关闭 |
| `proactive.private_writing` | `false` | 允许空闲时回顾普通私下交流或继续写作，二者共享每日上限与冷却。主动联系另行授权，关闭回顾时保留已有记录 |
| `proactive.daily_limit` | `3` | 每日后台回顾/写作尝试上限；尝试额度持久化 |
| `proactive.cooldown_seconds` | `900` | 后台回顾/写作尝试最小间隔，服务端至少 60 秒 |
| `proactive.idle_seconds` | `1800` | 开始回顾/写作所需的前台输入空闲时长 |
| `proactive.quiet_hours` | `23:00`–`08:00` | 暂停主动联系与分享的时段；不阻止私下写作 |
| `proactive.targets` | `[]` | 明确配置的草稿分享目标；仅 Pet/default 或主人 QQ 私聊，最多选择一个可用目标 |

后台合并约 250 毫秒内的新增片段，每批最多发送 10 条不同正文。可检索的片段先进入词面索引，向量写回后加入语义召回。失败时从 1 秒开始退避，最长间隔 60 秒。重启会继续检查当前模型的缺口。日志中的 `[MemoryIndex] embedding scan` 给出本次检查与准许向量化的片段数。盲区及命中屏蔽、脱敏规则的片段会跳过，因此活跃片段数可以大于向量数。

> 私下写作与主动联系分开：`private_writing` 控制回顾/写作，`enabled` 控制主动联系/分享。`targets` 缺省为空时不会主动投递草稿；`schedule` 不参与调度，旧键保留。

---

## 3. 常见配置组合

### 3.1 只让主人私聊、群聊 @ 才回复

```json
"reply": {
    "private": "master",
    "group": "mention",
    "group_allow": [123456789]
}
```

### 3.2 群授权记录，但只有指定成员可回复

```json
"group_memory_enabled": true,
"group_memory_allow": [123456789],
"group_memory_mode": { "123456789": "group_authorized" },
"group_sender_allowlist": { "123456789": [20001] }
```

非 `20001` 的群成员：可进入群记忆（若合规），但不回复、不写 `chat_history`。

### 3.3 关闭长期记忆，保留短期上下文

```json
"memory": {
    "short_context_enabled": true,
    "long_term_memory_enabled": false
}
```

`chat_history` 仍可写；`raw_events` / interactions / claims 不写，不触发蒸馏。

---

## 4. 排查

- 配置解析失败：日志 `[ConfigManager]配置文件 JSON 损坏，保留原文件，不自动覆盖`。检查注释、尾随逗号、引号。
- 身份未生效：检查 `identity.json` 的 `self/master` QQ 是否为字符串；启动日志应出现 `identity.json 加载完成: self N 个 / master N 个`。
- 群成员快照不更新：检查 `qq.enabled`、`ws_url`、`membership_refresh_minutes`，以及日志中的 `[Membership]` 快照成功/失败。
- 群记忆不生效：检查 `group_memory_enabled`、`group_memory_allow`、群模式与 sender allowlist；注意 `group_authorized` 只放宽记录，不放宽回复。
## 设置中心热更新

设置中心提供分类导航和搜索。配置通过开关、选择框、数字与时间控件、文件选择器和可增删的规则表编辑。角色设定使用专用文本区。每页保存时以磁盘最新内容为基准，仅应用本页修改的字段，并使用原子替换保留其他扩展项。同一个字段若已被外部修改，重新打开设置后可继续编辑。

复杂设置旁的「?」可打开说明，显示选项或数值范围。百炼向量与重排端点留空时，输入框会以提示文字显示当前自动推导的地址。保存同页其他设置会保留端点的自动模式。

QQ 群与私聊账号分别使用权限表。群的「允许记录」指长期群聊记忆，仍受群聊记忆开关和发送者规则约束。群的「允许回复」还需满足群聊触发条件，选择「仅被 @ 时」会检查 QQ 的真实 @ 消息段。编辑群权限后如果没有任何群勾选回复，设置页会限制空名单，避免意外扩大回复范围。

密钥、令牌、账号、白名单和本机安装路径由使用者配置。参考音频映射来自默认或自选参考音频文件夹。向量模型、维度和接口地址的自动取值取决于已选服务。主动交流的每日上限与间隔用于后台创作回顾，定时计划字段目前仅保存设置。

- API、记忆与身份策略用于后续请求，提示词在下次组装模型请求时读取。
- QQ 地址、令牌或启用状态变化触发连接重配，成员刷新计时器同步更新。
- 索引后台任务在下一批使用新的配置。空库回填按索引和回填开关决定。
- 身份变更更新后续身份解析。已有历史记录的身份补录仍在启动流程中处理。
- TTS、桌宠情绪跟随和时间设置通过运行时服务应用。模型端点及凭据需由使用者配置为可用值。

### 连续输入等待

「设置 → 记忆与检索 → 对话记忆」中的 `conversation.input_pause_ms` 控制启动前台回复前等待下一条输入的时间，默认 1600 毫秒，范围 0–6000，设为 0 即逐条处理。同一渠道、会话、发送者、引用和记忆策略的相邻输入可以共同触发一次回答。连续输入最多从首条起收集 6 秒；其他回复仍在生成时，已收集的输入按队列顺序等待。已启动的生成继续完成，之后收到的补充进入下一轮。设置保存后应用于新输入。

### 实时日志

「设置 → 日志与诊断」可选日志根目录。`logging.directory` 留空使用程序旁的 `app_data/logs`，相对路径从 `app_data` 解析。保存后切换，不搬移旧文件。旧版直接保存在根目录的日志可能含私人内容。

- `diagnostic/` 默认写入。仅输出允许的模块、事件、枚举、数量、时长、引用与匿名关联号。未识别的自由文本保留级别、序号、长度或调用位置，部分未知原因以匿名码表示。Qt 控制台使用同一脱敏消息。匿名代号依赖本地 `app_data/.diagnostic-salt`，不要分享该文件。时间与活动轨迹仍可能涉及隐私，外发前请检查。
- `private/` 中的文本由 `memory.debug_full_logs` 控制，默认关闭。开启后另存 Qt 原始事件并打开正文调试输出。过滤配置中的凭据和常见认证格式，文件仍属敏感资料。关闭不会删除已有文件。仅记录程序实际输出的内容，不录制全部网络流量。
- `logging.separate_runs` 默认开启，每次运行新建带毫秒和随机后缀的文件。关闭则按本地日追加。两份文件同名，用 `run_log` 和 `seq` 配对，时间戳一致。原始事件可能跨多行。每条写入后立即 flush，不承诺断电持久性。
- `logging.wake_observation` 默认开启，保存后热更新，不改变唤醒计划、预算或联系权限。建议没有进行中的回顾时切换。进程环境变量 `MAKO_WAKE_OBSERVE=0/1` 优先。运行追踪写入日志目录下的 `diagnostic/trace_<启动时间>_<运行编号>.jsonl`，每次启动独立建档，可用 `MAKO_WAKE_OBSERVE_PATH` 指定文件。旧 `app_data/observability/wake_observation.jsonl` 不搬迁、不续写。通过 run_log 和 seq 关联诊断日志，通过 trace_id 关联带明确来源与版本的事件。详见 [运行追踪说明](RUNTIME_TRACE.md)。关闭后已排队事件仍可能完成写入，进程中的写盘线程可保持待命。

## R13-A 设置补充

- identity.json 的 cognition.thought_sessions.enabled 在自主认知页，默认关闭。MAKO_THOUGHT_SESSIONS 取 0 或 1 时覆盖配置。旧的显式环境启用仍可触发 v33 到 v34 初始化，普通界面开关不会升级数据库。关闭后不再授权读取、绑定或追加，已经发送的请求无法撤回。
- setting.json 的 logging.private_trace 默认开启。只在运行追踪有效且未指定单文件路径时，另存私人结构化追踪。私人 TXT 与私人 JSONL 独立授权。两者都可能含敏感信息。
- qq.group_retention_days、tts.gpt_model_dir、tts.sovits_model_dir、cognition.semantic_verifier.max_repairs 退役。旧键保留，不清理历史。具体见 [清单](R13_A_CONFIGURATION_INVENTORY.md) 和 [退役依据](R13_A_RETIREMENT_REPORT.md)。
