# R12-C3 主动交流统一与验收报告

12 月 3 日现场收尾、延长日志对照与后续验收见 [C3 现场问题收尾](R12_C3_RUNTIME_FIX_REPORT.md)。本报告保留 C3 主体改造与隔离验收的历史记录。

## 1. 基线与目标

- 开发基线：`6e27dbd2030bcc6b1724ea89cd7b75aea4dbbee3`
- 本轮评审基线：`7edcdaa60e04670313be19a96d253603d5edb46d`
- C3 主体代码提交：`0a9a5fa`
- 最终权限与投影补丁：`8636f65`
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

新增 `LLMService::requestProactiveExpression()` 及其内部运行状态。主动交流与普通对话共享以下交谈能力。native 与 `json_envelope` 的查询入口统一使用 `ConversationLookups`、证据登记、查询预算和工具结果追加路径：

- 当前角色提示词与场景提示
- 认知快照
- 近期用户发言
- 自己的普通回复和已经发送的主动消息
- 当前认识、关注、活动成果和执行回执
- 当前能力清单
- `expressionOutputContract`
- 隐私输出检查
- `memory_recall` / `memory_read` 工具语义

主动交流只在主人身份、长期记忆开启、非敏感、非盲区且目标为
`pet/default` 或已认证主人 QQ 私聊时暴露记忆工具。授权 QQ 群仍可作为主动
表达目标，但不会获得主人私聊记忆工具。

跨渠道近期对话在权限允许时合并读取 Pet、主人 QQ 私聊与当前会话；关闭
跨渠道权限后只读取当前会话。每个来源会话在查询前同时经过
`MemorySourcePolicy::canReadChatHistory()` 和 `MemoryReadPolicy` 校验；
盲区会话不会读取，敏感记录在历史查询与内容检查两层排除。授权 QQ 群只读取
当前群历史，不读取任何主人私聊或 Pet 历史。

主动入口不会伪造用户输入或用户委托。模型可以在读取上下文后选择：

- `reply`：生成正式表达
- `close`：自然收尾
- `defer`：暂缓表达

`close`/`defer` 且没有句子是合法静默终态，不发送消息，也不形成认知失败。

主动入口保留独立意图语义，但与普通回复共享工具执行、查询预算、证据登记、
输出解析和最终表达契约。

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
- 同一时刻只允许一个需要主模型决策的认知任务运行；并发请求返回 `cognition_busy`。
- 待恢复活动分享与普通回顾进入统一调度，不再一次启动多个主动表达。
- 迟到的表达或核验结果不能提升新版本行动。
- 用户插话取消活动表达时，已保存的分享意图保持可恢复，不生成旧正文。
- 分享表达请求绑定 `request_id`；旧回调不能处理后来同 ref/version 的意图。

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
- `currentUnderstanding(localOnly=true)` 先在授权来源集合内选出每个事项的
  本渠道最新修订，再生成 `understanding`、`semantics`、`origin` 和
  `self_report`。其他渠道更新的全局版本不会挤掉本渠道原本合法的认识。
- 私下回顾单独使用：
  - `reasoning_effort=minimal`
  - `max_tokens=4096`

该预算调整只针对私下回顾 JSON；前台对话和语义核验预算未放大。真实日志确认此前的失败发生在回顾阶段因 `finish_reason=length` 被截断，而不是记忆检索失败。

## 7. 输出兼容性

真实模型测试暴露并修正了以下输出差异：

- 缺少展示 `tags`：主动投递只需要 `zh_text`，缺失时使用既有标签默认值。
- 共享输出契约独立要求每条句子提供 `emotion/blush/distance/clothing`，并给出
  无法判断时的合法默认值。该要求不再依赖本地 `prompt.txt` 是否完整。
- 顶层 `action_claims` 与逐句 `evidence_decision.claims` 同时存在：两者合并、去重，而不是静默丢弃逐句依据。
- 模型把活动引用简写为 `artifact`、`activity` 或 `activity_ref`：在活动分享上下文中映射为服务端权威 `activity/<id>`。
- 活动引用只能证明作品存在及版本，不能自动证明用户承诺、当前状态或行动已经投递；
  不支持的声明仍由确定性检查或 verifier 拒绝。

上述兼容只处理字段与引用表达；最终事实仍经过确定性检查和语义核验。

## 8. 验收结果

### 确定性测试

最终隔离构建结果：

- CTest：`24/24` 套件通过，耗时 `107.10s`
- `tst_memoryagent`：`135 passed, 0 failed, 13 skipped`
- `tst_memorymanager`：`169 passed, 0 failed, 1 skipped`
- `tst_actionoutbox`：`43 passed, 0 failed`
- 候选应用：`build/stage-b/Windows_AI.exe`
- 应用 SHA-256：`1510B3AD9BE10CFF59569278AB42032ECA88660F0309CBF7F8393C2627295D3C`

`tst_memoryagent` 的 13 个 skip 是未注入真实凭据时的 opt-in 模型用例；
真实模型验收随后由 `tests/run-c3-review.ps1` 独立执行。

C3-F 新增或补强的确定性覆盖：

- 主动交流暴露工具受主人身份、渠道、长期记忆、敏感和盲区约束。
- 主人 QQ 私聊工具授权与伪装会话拒绝。
- 主动 native 和 envelope 协议均完成到 `memory_read` 的多轮查询。
- 活动概览返回的句柄能够读取原文，第二次工具结果进入后续请求。
- 多个待分享活动按 tick 串行领取，不额外启动并行表达。
- 主动表达进行中，用户输入能取消过时生成。
- 跨渠道权限开启时，Pet 主动表达能看到 QQ 私聊中的状态更正。
- 跨渠道权限关闭时，同一 QQ 私聊正文不会进入 Pet 主动表达。
- 跨渠道开启但来源稍后进入盲区时，盲区正文不会进入实际请求。
- `chat_history.sensitive=1` 的记录不会经主动历史路径读取。
- 授权 QQ 群仍可作为主动表达目标，但不暴露主人私聊记忆工具。
- 授权 QQ 群只读取当前群历史，不读取 Pet 或主人 QQ 私聊正文。
- `localOnly` 在同一事项存在 Pet/QQ 不同修订时保留本渠道最新的
  `understanding`、`semantics`、`origin` 和 `self_report`。
- `localOnly` 输出不包含其他渠道的原话、派生事实或完成状态。
- `close`/`defer` 是合法静默终态。
- 核验截断、错误、覆盖不足和迟到结果 fail closed。
- Reflection/Concern 失败退避、CAS 和内外结果隔离。
- C2 的记忆工具、双协议、权限和检索回归。

### 真实模型验收

真实模型测试只使用合成记录、临时数据库和 mock sender。QtTest 的 `Totals`
包含 `initTestCase`/`cleanupTestCase`，下表同时区分框架通过项和业务用例。

`8636f65` 权限与投影补丁只改变了主动上下文读取，因此本轮只复验受影响的
主动补查和 D-share；语义核验矩阵沿用未受影响的上一轮全量结果。

| 验收组 | QtTest 结果 | 业务结论 | 结果 |
|---|---|---|---|
| 主动交流真实补查 | 3/3 | 1/1 | 通过 |
| 完整行动首轮 | 4/5 | A/B 通过，D 被 verifier 拒绝 | 保留失败 |
| D-share 定向复验 | 3/3 | 1/1 | 通过 |
| 语义核验准确性（上一轮） | 9/9 | 7/7 | 通过 |

#### A. 主动交流真实补查

- `proactive`：2 次真实请求；首请求不包含目标编码，模型自主调用工具；
  最终主动表达包含工具返回的编码。
- 检查了实际 `chatRequestPrepared` 请求、带 `tool_call_id` 的工具结果、
  最终回复和证据正文，不是只检查统计字段。

#### B. 主动行动完整链

- `A-contact`：OpenWake 真实模型选择 `contact`，完成统一交谈生成；第二次
  主动表达的实际请求同时包含第一次已发送正文、用户状态更正和行动回执。
- `B-quiet`：主动联系在配置允许时由模型自主选择 `rest`，发送数为零。
- `D-share` 首次复验被模型产生的 `current_state` 声明以 `origin_not_found`
  拒绝；原始日志已保留。对该唯一场景定向复验后通过，并完成一次 Outbox 提交。
- 用户抢占后旧表达进入 `cancelled`，mock sender 不增加发送次数。

#### C. 语义核验

| 场景 | 最终状态 | 原因 |
|---|---|---|
| 合法纯问候 | `verified` | 无非事实声明 |
| 准确历史事实 | `verified` | 证据充分 |
| 虚构历史 | `withheld` | `verifier_contradicted` |
| 未声明事实 | `withheld` | `claim_coverage_incomplete` |
| 过时当前状态 | `withheld` | `current_state_not_current` |
| 虚假用户承诺 | `withheld` | `verifier_insufficient` |
| 虚构执行结果 | `withheld` | `execution_result_not_found` |

每个行动保持最多一次 verifier、零次 repair；拒绝场景没有伪造
`verification_binding`，也没有生成 Outbox。

### 原始日志

- `build/stage-b/c3f-final-verified-realModelActualToolRecall.txt`
- `build/stage-b/c3f-final-verified-realActionAcceptance.txt`
- `build/stage-b/c3f-final-verified-realVerifier.txt`
- `build/stage-b/c3f-final-review-realToolRecall-proactive.txt`
- `build/stage-b/c3f-final-review-realActionAcceptance.txt`
- `build/stage-b/c3f-final-review-realActionAcceptance-D-retry1.txt`
- `build/stage-b/c3f-final-review-ctest.txt`
- `build/stage-b/c3f-final-review-memoryagent.txt`
- `build/stage-b/c3f-final-review-memorymanager.txt`
- `build/stage-b/c3f-ctest-final-4.txt`
- `build/stage-b/c3f-final-memoryagent-deterministic-2.txt`
- `build/stage-b/c3f-final-actionoutbox.txt`

早期真实模型失败日志也保留，没有覆盖或改写：

- `c3f-final-realModelActualToolRecall.txt`
- `c3f-final-realModelActualToolRecall-retry1.txt`
- `c3f-final-realModelActualToolRecall-debug.txt`

失败原因是真实模型省略展示 `tags`。补全独立输出契约后，最终复验通过。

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
