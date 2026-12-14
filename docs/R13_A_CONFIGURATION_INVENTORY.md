# R13-A 配置清单

本清单对应工作区 R13-A 设置界面（`src/ui/settingspages.cpp` 的 `pages()`）。所有字段仍通过真实控件编辑并回填当前值；未知历史键不会因保存而删除。导航结构与字段路径如下。

## 设置页面与字段

| 导航项（子页） | 文件 | 字段路径 |
|---|---|---|
| 运行概览 | — | 不保存配置；打开/切回/点击刷新时读取运行状态 |
| 人格与身份 · 角色设定 | prompt.txt | `prompt` |
| 人格与身份 · 身份与盲区 | identity.json | `identity.self.qq`、`identity.master.qq`、`memory.blind_zones`、`appearance.follow_external_mood` |
| 外观与交互（时间与状态） | setting.json | `time.night_start`、`time.night_end`、`time.blush_lasting`、`time.emotion_lasting`、`time.distance_lasting`、`time.bubble_lasting` |
| 模型与服务 · 模型与视觉 | setting.json | `api.deepseek_api_key`、`api.dashscope_api_key`、`api.dashscope_base_url`、`api.vision_enabled`、`api.vision_model` |
| 模型与服务 · 语音合成 | setting.json | `tts.mode`、`api.gpt_sovits_url`、`tts.python_path`、`tts.gpt_sovits_root_path`、`tts.reference_audio_dir`、`tts.gpt_weights_path`、`tts.sovits_weights_path` |
| 记忆与检索 | setting.json | `conversation.input_pause_ms`、`memory.short_context_enabled`、`memory.short_term_length`、`memory.long_term_memory_enabled`、`memory.summary_length`、`memory.retrieval.index_enabled`、`memory.retrieval.auto_backfill`、`memory.retrieval.candidate_limit`、`memory.retrieval.rerank_enabled`、`memory.retrieval.rerank_limit`、`memory.agent_enabled`、`memory.agent_protocol`、`memory.agent_timeout_ms`、`memory.agent_max_rounds`、`memory.agent_max_results`、`memory.retrieval.embedding_enabled`、`memory.retrieval.embedding_provider`、`memory.retrieval.embedding_endpoint`、`memory.retrieval.embedding_api_key_env`、`memory.retrieval.embedding_model`、`memory.retrieval.embedding_dimension`、`memory.retrieval.rerank_endpoint`、`memory.retrieval.rerank_model` |
| 自主认知 | identity.json | `proactive.private_writing`、`proactive.concern_default_check_minutes`、`proactive.concern_retention_days`、`proactive.cooldown_seconds`、`proactive.idle_seconds`、`proactive.daily_limit`、`cognition.open_wake.max_per_day`、`cognition.open_wake.enabled`、`cognition.thought_sessions.enabled`、`cognition.open_wake.shared_budget_percent`、`cognition.snapshot_budget_bytes`、`cognition.context_actual_enabled`、`cognition.open_wake.initial_delay_seconds`、`cognition.open_wake.default_interval_seconds`、`cognition.open_wake.min_interval_seconds`、`cognition.open_wake.max_interval_seconds`、`cognition.open_wake.max_non_open_jobs_when_due`、`cognition.review_backoff_seconds`、`cognition.max_review_failures` |
| 主动交流 | identity.json | `proactive.enabled`、`cognition.open_wake.allow_contact`、`proactive.targets`、`proactive.contact_daily_limit`、`proactive.quiet_hours.start`、`proactive.quiet_hours.end` |
| QQ 渠道 | setting.json | `qq.enabled`、`qq.ws_url`、`qq.access_token`、`qq.reply.private`、`qq.reply.group`、`qq.reply.master_any_group`、`qq.reply.restrict_empty_group_list`、`qq.group_permissions`、`qq.private_permissions`、`qq.group_memory_enabled`、`qq.membership_refresh_minutes`、`qq.membership_max_age_minutes`、`qq.group_memory_mode`、`qq.group_sender_allowlist`、`memory.qq_group_idle_minutes`、`memory.qq_group_batch_size`、`memory.interaction_gap_seconds`、`memory.interaction_max_events`、`memory.interaction_max_minutes`、`memory.recent_group_context.enabled`、`memory.recent_group_context.max_age_minutes`、`memory.recent_group_context.candidate_limit_per_group`、`memory.recent_group_context.max_owner_groups`、`memory.recent_group_context.targeted_item_limit`、`memory.recent_group_context.targeted_char_budget`、`memory.recent_group_context.overview_item_limit`、`memory.recent_group_context.overview_char_budget`、`memory.recent_group_context.hot_window_items`、`memory.recent_group_context.warm_line_max_chars` |
| 隐私与权限 | setting.json | `memory.owner_cross_channel_private`、`memory.privacy_rules` |
| 日志与诊断 | setting.json | `logging.directory`、`logging.separate_runs`、`memory.debug_full_logs`、`logging.wake_observation`、`logging.private_trace` |

## 新增与变更的配置项

| 键 | 位置 | 默认 | 说明 |
|---|---|---|---|
| `cognition.thought_sessions.enabled` | identity.json | `false` | 允许主人域自主唤醒读取并追加私人思考。仍需 v34、长期记忆、内部唤醒、可用额度与桌宠会话授权；关闭不删除既有记录，不触发迁移。`MAKO_THOUGHT_SESSIONS=0/1` 优先。 |
| `logging.private_trace` | setting.json | `true` | 需同时开启运行追踪；在未设置 `MAKO_WAKE_OBSERVE_PATH` 时另存私人结构化追踪。未配置时默认生成，显式关闭时不生成。 |

## 已退役的配置字段（旧键保留在用户文件，不再读取/写回/提供界面帮助）

- `qq.group_retention_days`（`QQGroupMemoryConfig::retentionDays` 已删除）
- `tts.gpt_model_dir`、`tts.sovits_model_dir`（对应 getter/setter 与成员已删除）
- `cognition.semantic_verifier.max_repairs`（`SemanticVerifierConfig::maxRepairs` 已删除）
- `proactive.schedule` 仅剩无效界面帮助/表格类型已删除；旧键仍可能存在于文件

完整删除依据见 [R13_A_RETIREMENT_REPORT.md](R13_A_RETIREMENT_REPORT.md)。

## 环境变量与覆盖规则

| 变量 | 作用 |
|---|---|
| `MAKO_WAKE_OBSERVE=0/1` | 覆盖运行追踪开关（优先级高于配置） |
| `MAKO_WAKE_OBSERVE_PATH` | 指定唯一 JSONL 导出路径；设置后不生成通用运行事件与私人副本 |
| `MAKO_THOUGHT_SESSIONS=0/1` | 覆盖思考记录开关；显式 `1` 仍可触发 v33 到 v34 的受控迁移 |
| `MAKO_COGNITIVE_CONTEXT_ACTUAL` | 既有统一认知上下文覆盖开关（保留） |

## 日志相关行为（界面与帮助已同步）

- 目录：`<日志根>/diagnostic/` 与 `<日志根>/private/`；追踪为 `trace_日期_时间_毫秒_运行编号.jsonl`。
- 脱敏 TXT 始终写入；`memory.debug_full_logs` 启用时另写原始 TXT。
- `logging.wake_observation` 启用时写 diagnostic JSONL；`logging.private_trace` 启用时写 private JSONL；两者配对字段为 `run_log`、`trace_seq`，模型请求/响应按 `call_id` 关联。
- 单事件私人数据超 8192 字节时按 `part/parts/complete` 分片保存于 `private_json_b64`；单事件上限 256 KiB，队列 128 行。
