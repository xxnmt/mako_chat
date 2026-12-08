#pragma once

#include <QJsonArray>

#include "cognitiveorigin.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <optional>

class MemoryManager;
struct OpenWakeConfig;

// R12-0：一次唤醒的类型化结果。调用方可以忽略返回值（C++ 允许忽略返回值），
// 但协调器/测试/日志用 reason 区分"没有候选"与"被预算/冷却/数据库挡住"：
//   started       真正领到一次回顾
//   no_candidate  没有到期活动/关注/新来源/内部唤醒
//   busy          已有在途回顾
//   disabled / no_provider / no_idle 由协调器在调用前填写
//   daily_limit / cooldown / cas_conflict / db_error / storage_error 由记忆层领取结果填写
//   budget / suspended / not_due 由记忆层 OpenWake 领取结果填写（R12-1a）
struct WakeResult {
    bool started = false;
    QString kind;                 // activity | concern | reflection | open_wake | none
    QString reason;               // 见上
    QString sourceRef;            // thought/<id> | reflection/<turn> | concern/<turn> | wake/<id>；未知为空
    int version = 0;              // 本次领取的回顾版本（领到才有意义）
    QDateTime nextEligibleAt;     // 已知的下次可领取时刻（冷却/每日上限/暂停）；未知时无效
};

// 一次在途的私下回顾。领取优先级（R12-1a）：
//   1) OpenWake 到期且已让出足够的普通回顾（fairness）→ 先领 OpenWake；
//   2) 否则走原有 到期活动 → 到期关注 → 新来源回顾；
//   3) 前三步都没有候选/被预算挡住时，若 OpenWake 到期再尝试领取。
//
// 每次领取都生成一个 CognitiveOrigin 并随 requested context 下发；四类来源（reflection/
// concern/activity/open_wake）的 runId 必填：OpenWake 用 open_wake.run_id，其余来源在领取时
// 生成独立 UUID。模型层原样回显到 proposal["_origin"]，receive 逐字段校验
// kind/ref/id/version/runId/scope/epoch；缺失或不一致的回调一律按 stale_callback 丢弃，
// 不提交、不记失败（不再保留"只校验 id/version"的旧兼容分支）。
class PrivateReview final : public QObject {
    Q_OBJECT
public:
    explicit PrivateReview(MemoryManager &memory, QObject *parent = nullptr);
    // R12-0：返回类型化结果，reason 见 WakeResult；原有调用方可忽略返回值。
    // 两参数重载保持旧行为：默认 OpenWake disabled。
    WakeResult wake(int dailyLimit, int cooldownSeconds);
    // R12-1a：带 OpenWake 配置的调度。仅当 openWake.enabled 且 dailyLimit>0 时才会领取
    // 内部唤醒；allowContact 本片不产生任何联系。
    WakeResult wake(int dailyLimit, int cooldownSeconds, const OpenWakeConfig &openWake);
    bool hasPendingCognition() const { return active.has_value() || !pendingShareExpressions.isEmpty(); }
    void yieldAttention(const QString &reason);
    void receive(qlonglong id, int version, const QJsonObject &proposal, const QString &error);
    // R12-2b：内部活动分享提案的语义核验结果回传（由 CognitiveCoordinator 接线）。
    // 结果已经过 LLMService 的确定性+coverage+一次语义核验/至多一次修复；这里负责
    // persistActionProposal → proposed→verified(CAS) → ActionCommitter::commitInternalActivityShare。
    void receiveShareProposalResult(const QJsonObject &result);
    void receiveProactiveExpressionResult(const QJsonObject &result);
    // R12-2c-3：启动/定时恢复已完成活动的未处理分享意愿（崩溃窗口：finish 保存 share_intent 后
    // 未发信号、verifier 执行中进程退出）。只处理 saved + 成果 ref/版本/哈希仍匹配 + 未撤回 +
    // 无同成果版本提案的意图；同一 artifact_version 幂等，不重复自动分享。返回发起核验条数。
    int recoverPendingShareIntents(bool force = false);

signals:
    void contactProposed(qlonglong turn, int version, const QString &personaRevision);
    void requested(qlonglong id, int version, const QJsonObject &context);
    void cancelled();
    void shareRequested(const QString &ref, int version, const QString &draft, const QString &personaRevision);
    // R12-2b：内部活动（internal activity）完成且 share_intent=requested 时，请求 LLMService
    // 做一次统一提案核验。request 里的 origin/target/payload 全部由服务端组装，模型不可伪造。
    void internalShareProposalReady(const QJsonObject &request);
    void proactiveExpressionRequested(const QJsonObject &intent);

private:
    // Activity=自己的文字活动；Reflection=新来源回顾；Concern=到期关注；OpenWake=内部唤醒。
    struct Attempt {
        CognitiveOrigin origin;      // runId 在领取时生成/来自 open_wake.run_id，必填
        bool contactAllowed = false;
        QJsonArray pausedActivities;
        qint64 activityEpoch = -1;
    };

    static QString kindTag(CognitiveOrigin::Kind kind);
    static QString kindName(CognitiveOrigin::Kind kind);
    static QString sourceRef(const Attempt &attempt);
    static QString reviewStage(const QJsonObject &proposal, const QString &error, bool committed);
    // R12-1a：错误分类决定是否计入持久失败。网络/截断/解析/schema/提交失败/DB 错误计入；
    // 策略/权限拦截与"来源已变/CAS 冲突"不计入认知失败（但仍按旧语义 defer）。
    static bool errorCountsAsFailure(const QString &error);

    // 统一调度入口：openWake 为空=旧行为（不碰 OpenWake）；nonOpenAllowed=false 时
    // 跳过活动/关注/新来源（OpenWake 在 privateWriting=false 时也能单独运行）。
    WakeResult wakeInternal(int dailyLimit, int cooldownSeconds,
                            const OpenWakeConfig *openWake, bool nonOpenAllowed);
    // 原有 Activity→Concern→Reflection 三步。没有候选时返回 kind=none/no_candidate。
    WakeResult wakeNonOpen(int dailyLimit, int cooldownSeconds);
    // 领取一次 OpenWake；失败时返回 reason（budget/suspended/not_due/busy/db_error）。
    WakeResult wakeOpenWake(const OpenWakeConfig &openWake, int dailyLimit, int cooldownSeconds);
    // OpenWake 的 rest/reflect 回调处理（schema 校验 + 提交/失败接线）。
    void receiveOpenWake(const Attempt &attempt, const QJsonObject &proposal, const QString &error);
    // proposal["_origin"] 必须存在且与 active origin 逐字段一致（kind/ref/id/version/runId/
    // scope/epoch）。缺失/解析失败/不匹配都返回 false；不再有"非 OpenWake 只校验 id/version"
    // 或"失败回调可缺 origin"的兼容分支。epoch 目前只做占位比对（OpenWake 用 claim 返回的
    // current_context_epoch，其它来源为 0），不宣称完整的 epoch fence。
    bool originMatches(const Attempt &attempt, const QJsonObject &proposal,
                       const QString &error) const;
    // R12-1a 持久失败：写 review_failure 并记录 [Review] backoff/suspended；
    // countsAsFailure=false 时按原语义立即 defer（用户让出/策略拦截不计失败）。
    void recordFailure(const Attempt &attempt, const QString &reason,
                       const QString &stage, bool countsAsFailure);
    bool requestShareExpression(const QString &ref, int artifactVersion,
                                const QJsonObject &intent, const QString &draft,
                                const QJsonObject &target,
                                bool recoveryAlreadyReserved = false);

    MemoryManager &store;
    std::optional<Attempt> active;
    struct PendingShareExpression
    {
        QString ref;
        int artifactVersion = 0;
        QJsonObject intent;
        QString draft;
        QJsonObject target;
        bool recoveryAlreadyReserved = false;
    };
    QHash<QString, PendingShareExpression> pendingShareExpressions;
};
