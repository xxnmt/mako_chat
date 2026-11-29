# R12-C3 主动交流统一与验收报告

## 1. 基线与目标

- 开发基线：`6e27dbd2030bcc6b1724ea89cd7b75aea4dbbee3`
- 阶段目标：退役旧生产联系正文契约，将 Reflection、Concern、OpenWake 和活动分享收归统一认知与交谈生成路径。
- 保持约束：单一主模型人格、共享记忆、串行认知、确定性权限、证据核验、CAS、Outbox 和 at-most-once 投递。

本阶段不进入 C4，不修改生产配置、生产数据库或角色人设，不发送真实 QQ 消息。

## 2. 改造前问题

1. Reflection、Concern 和 OpenWake 在后台回顾响应中直接生成 `contact.message`，随后把该正文送入核验和发送。
2. 主动正文没有经过普通对话的共享人格、近期历史、当前状态、输出契约和记忆工具。
3. 活动分享把保存的 `draft` 直接作为投递正文，没有经过交谈生成，也容易把“完成但未分享”误当成已经告诉主人。
4. 最近自身表达在认知快照预算紧张时优先级偏低，可能在下一次主动交流中消失。
5. OpenWake 在允许联系时仍包含“没有 contact 能力”的无条件提示，与授权事实冲突。
6. 旧 `contact.basis` 仍可能被新生产提案使用。
7. 实际语义核验使用默认思考模型时，长输入可能把输出预算全部耗在 reasoning 中，最终没有可用 JSON。

## 3. 当前统一路径

### 3.1 后台只产生交流意图

Reflection、Concern 和 OpenWake 不再直接产生最终正文。后台联系对象至少包含：

```json
{
  "timing": "private|next_chat|now",
  "topic": "想交流的主题",
  "reason": "简短的交流理由",
  "motivation": {
    "type": "self_desire|concern_followup|activity_share",
    "ref": "可选来源",
    "summary": "动机摘要"
  },
  "claims": [],
  "core_claim_ids": []
}
```

`topic` 是意图，不是最终消息。`now` 联系必须经过主动交谈入口生成正文。

统一意图对象由服务端补齐以下字段：

- `source_kind`
- `request_id`
- `origin`
- `target`
- `motivation`
- `topic`
- `evidence_claims`
- `action_context_epoch`
- `expires_at`

### 3.2 共享主动交谈入口

新增 `LLMService::requestProactiveExpression()` 及其内部运行状态。主动交流与普通对话共享：

- 当前角色提示词与场景提示
- 认知快照
- 近期用户发言
- 自己的普通回复和已经发送的主动消息
- 当前认识、关注、活动成果和执行回执
- 当前能力清单
- `expressionOutputContract`
- 隐私输出检查
- `memory_recall` / `memory_read` 工具语义

主动入口不会伪造用户输入或用户委托。模型可以在读取上下文后选择：

- `reply`：生成正式表达
- `close`：自然收尾
- `defer`：暂缓表达

`close`/`defer` 且没有句子是合法静默终态，不发送消息，也不形成认知失败。

主动入口暂时只用于生成交流正文；普通前台回复仍沿用其既有工具循环和事务边界。

### 3.3 生成后的核验与执行

主动表达生成后仍经过：

1. ActionPolicy 确定性策略复核
2. 单次语义 coverage/entailment 核验
3. Persist Action Proposal
4. verified 内容绑定
5. CAS 提交
6. Action Outbox
7. 渠道回执与后续历史投影

语义核验使用独立的非推理请求配置：

- 模型：`deepseek-chat`
- `thinking.type=disabled`
- `temperature=0`
- 输出预算仍为 2048
- 每个动作最多一次 verifier
- repair 仍为 0

该配置已通过真实接口探测。关闭 thinking 是为了避免 reasoning 吞掉全部输出预算，不是关闭语义核验。

### 3.4 Active Context 与抢话

- 主动意图启动时固定 `action_context_epoch`。
- 用户新输入会推进行动语境 epoch。
- 新建模会取代旧的主动表达请求。
- 迟到的表达或核验结果不能提升新版本行动。
- 用户插话取消活动表达时，已保存的分享意图保持可恢复，不生成旧正文。

## 4. 活动分享

活动分享现在分为两个阶段：

1. 活动回顾只保存成果和分享意愿。
2. 分享交谈入口读取已保存的成果，生成对主人实际说出的话。

最终分享提案同时绑定：

- `activity_ref`
- `artifact_version`
- `artifact_hash`
- 完整 `draft`
- 生成的 `message`
- 对外事实的 `claims`

投递正文是生成的 `message`；`draft` 只作为成果证据，不再直接作为发送正文。

恢复路径仍使用原活动和成果版本幂等键，不重复分享同一成果版本。

## 5. 旧契约退役

- 新生产 `now` 联系已拒绝旧 `contact.basis`，失败原因记为 `legacy_contact_contract_retired`。
- 旧历史数据仍可读取，避免破坏已有记忆。
- MemoryManager 中旧依据路径仅作为历史兼容和测试辅助保留；正常 LLM 生产入口无法再进入。
- 时间委托提醒继续由提醒链独立执行，不与主动交流重复投递。

## 6. 上下文与预算校准

- 最近自身表达在快照裁剪顺序中提升，优先于内部调度和推断等派生信息。
- 主动表达会从近期历史和认知快照读取已发送主动消息正文，而不是只依赖外发时间。
- 私下回顾单独使用：
  - `reasoning_effort=minimal`
  - `max_tokens=4096`

该预算调整只针对私下回顾 JSON；前台对话和语义核验预算未放大。真实日志确认此前的失败发生在回顾阶段因 `finish_reason=length` 被截断，而不是记忆检索失败。

## 7. 输出兼容性

真实模型测试暴露并修正了以下输出差异：

- 缺少展示 `tags`：主动投递只需要 `zh_text`，缺失时使用既有标签默认值。
- 顶层 `action_claims` 与逐句 `evidence_decision.claims` 同时存在：两者合并、去重，而不是静默丢弃逐句依据。
- 模型把活动引用简写为 `artifact`、`activity` 或 `activity_ref`：在活动分享上下文中映射为服务端权威 `activity/<id>`。
- 活动证据即使被标成普通事实关系，也按 `artifact_result` 使用确定性成果绑定。

上述兼容只处理字段与引用表达；最终事实仍经过确定性检查和语义核验。

## 8. 验收结果

### 确定性测试

覆盖并通过：

- 主动正文使用近期用户发言、普通回复和已发送主动正文
- 下一次主动交流能看到上一次主动消息原文
- `close`/`defer` 是合法静默终态
- 旧 `contact.basis` 不进入新生产联系
- 活动分享经过共享表达入口
- 活动消息、成果版本、哈希和证据声明绑定一致
- 用户抢占和 epoch 变化使旧表达失效
- 核验截断、错误、覆盖不足和迟到结果 fail closed
- Reflection/Concern 失败退避、CAS 和内外结果隔离
- C2 的记忆工具、双协议、权限和检索回归

隔离构建结果：

- CTest：`24/24` 套件通过
- `tst_memoryagent`：`127 passed, 0 failed, 6 skipped`
- `tst_actionoutbox`：`43 passed, 0 failed`
- 候选应用：`build/stage-b/Windows_AI.exe`
- 应用 SHA-256：`ff5c36c41e9ffbecc1ee993587ce50f36d2fd1002ebcfc785ead3179956cc0e0`

新增真实模型测试日志：

- `build/stage-b/c3-real-action-current.txt`
- 结果：`5 passed, 0 failed, 0 skipped`

真实模型场景：

- A：主动联系成立，经 verifier、Outbox 提交
- B：模型选择安静，发送数为零
- D：活动成果生成自然分享正文，经成果绑定和 verifier 后提交

### 真实模型基础信息

- 主生成：`deepseek-v4-flash`
- 语义核验：`deepseek-chat`，关闭 thinking
- 所有场景使用隔离数据库和 mock sender
- 未发送真实 QQ 消息

### 自动化入口

真实模型验收由 `tests/run-c3-review.ps1` 自动读取本地 LLM 配置、短暂注入进程环境并在结束后清理。脚本不输出密钥。

## 9. 剩余问题

以下事项留给 C4：

- 全量上下文去重和投影迁移
- 旧 `context/N` 历史兼容路径评估
- 旧提醒、活动和联系领域之间更彻底的契约收敛
- 前台、主动交流和工具调用的进一步共享生成核心
- 真实 Pet/QQ 私聊/QQ 群渠道现场验收
- 800 题或更大规模评测，不在本阶段重跑

## 10. 数据与生产保护

- 未修改生产 `setting.json` 或 `identity.json`
- 未迁移生产数据库
- 未启动、替换或重启生产应用
- 未发送真实 QQ 消息
- 所有付费验收均使用合成历史和临时数据库
- API 密钥未写入日志、报告或 Git
