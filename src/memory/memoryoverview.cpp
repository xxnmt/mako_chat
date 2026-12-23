#include "memoryoverview.h"

#include <QDateTime>
#include <QTimeZone>
#include <QJsonValue>

#include "memorymanager.h"
#include "replyprojection.h"
#include "memorysourcepolicy.h"
#include "timeframeresolver.h"

#include "memoryreadpolicy.h"
#include <QSqlQuery>
#include <QSqlError>

QList<HistoryTurn> MemoryManager::privateConversation(const MemoryAgentScope &scope,
        const QString &channel, const QString &session, QDateTime from, QDateTime until,
        int limit, bool &partial) const
{
    partial = true;
    const MemoryReadPolicy policy;
    if (!MemorySourcePolicy::isOwnerPrivate(scope)
        || !MemorySourcePolicy::canReadChatHistory(scope, channel, session)
        || !ConfigManager::instance().getMemoryPolicyConfig().longTermMemoryEnabled
        || !policy.allowsSession(scope.channel, scope.sessionId) || !policy.allowsSession(channel, session)
        || !from.isValid() || !until.isValid() || from >= until || limit <= 0) return {};
    QSqlQuery q(m_db);
    q.prepare(R"(
        SELECT id,timestamp,turn_kind,user_input,raw_reply FROM chat_history
        WHERE subject='user' AND sensitive=0 AND channel=? AND session_id=?
          AND turn_kind IN ('reply','proactive') AND timestamp>=? AND timestamp<?
        ORDER BY timestamp,id LIMIT ?
    )");
    q.addBindValue(channel);
    q.addBindValue(session);
    q.addBindValue(from.toLocalTime().toString("yyyy-MM-dd HH:mm:ss"));
    q.addBindValue(until.toLocalTime().toString("yyyy-MM-dd HH:mm:ss"));
    q.addBindValue(limit+1);
    if (!q.exec()) return {};
    QList<HistoryTurn> turns;
    int scanned = 0;
    partial = false;
    while (q.next()) {
        if (++scanned > limit) { partial = true; break; }
        HistoryTurn turn;
        turn.id = q.value(0).toLongLong();
        turn.timestamp = q.value(1).toDateTime();
        turn.turnKind = q.value(2).toString();
        turn.userInput = q.value(3).toString();
        if (!policy.allows(channel,session,turn.userInput)) { partial = true; continue; }
        turn.rawReply = confirmedReply(m_db,turn.id,q.value(4).toString());
        if (!policy.allows(channel,session,expressionText(turn.rawReply))) {
            turn.rawReply.clear();
            partial = true;
        }
        if (!turn.userInput.isEmpty() || !expressionText(turn.rawReply).isEmpty()) turns.append(turn);
    }
    if (q.lastError().isValid()) partial = true;
    return turns;
}

namespace {

int boundedInt(const QJsonValue &value, int fallback, int minimum, int maximum)
{
    if (!value.isDouble()) {
        return fallback;
    }
    return qBound(minimum, value.toInt(fallback), maximum);
}

QJsonObject errorPayload(const QString &error, const QString &message)
{
    return QJsonObject{
        {QStringLiteral("status"), QStringLiteral("failed")},
            {QStringLiteral("execution_status"), QStringLiteral("failed")},
            {QStringLiteral("coverage_status"), QStringLiteral("unknown")},
            {QStringLiteral("truncated_by_limit"), false},
        {QStringLiteral("mode"), QStringLiteral("overview")},
        {QStringLiteral("error"), error},
        {QStringLiteral("message"), message}};
}

} // namespace

MemoryOverviewResult buildMemoryOverview(MemoryManager *manager,
                                         const MemoryAgentScope &scope,
                                         const MemoryRecallPlan &plan,
                                         QString *error)
{
    if (error) {
        error->clear();
    }
    MemoryOverviewResult result;
    if (!manager || plan.needs.size() != 1) {
        if (error) {
            *error = QStringLiteral("invalid_overview_plan");
        }
        result.payload = errorPayload(QStringLiteral("invalid_overview_plan"),
                                      QStringLiteral("overview requires exactly one need"));
        return result;
    }

    const MemoryRecallNeed &need = plan.needs.first();
    if (need.hasTime && !need.hasTimeFrame && scope.requireTimeFrame) {
        if (error) {
            *error = QStringLiteral("time_frame_required");
        }
        result.payload = errorPayload(
            QStringLiteral("time_frame_required"),
            QStringLiteral("overview requires a structured time frame"));
        return result;
    }
    MemoryResolvedTime time;
    if (need.hasTime) {
        time = need.hasTimeFrame
            ? TimeFrameResolver::resolve(
                  need.timeExpression, need.timeTarget, need.timeFrame,
                  scope.now(), scope.timezone)
            : MemoryTimeResolver::resolve(
                  need.timeExpression, need.timeTarget,
                  scope.now(), scope.timezone);
    }
    if (!need.hasTime || !time.valid) {
        if (error) {
            *error = time.error.isEmpty()
                         ? QStringLiteral("unresolved_time")
                         : time.error;
        }
        result.payload = errorPayload(
            QStringLiteral("unresolved_time"),
            QStringLiteral("overview requires a resolvable time range"));
        return result;
    }

    const int bucketMinutes = boundedInt(
        plan.overview.value(QStringLiteral("bucket_minutes")), 180, 30, 360);
    const int maxBuckets = boundedInt(
        plan.overview.value(QStringLiteral("max_buckets")), 8, 2, 12);

    if (need.kinds == QStringList{"chat_history"} && MemorySourcePolicy::isOwnerPrivate(scope)) {
        if (need.timeTarget != MemoryTimeTarget::MessageTime) {
            if (error) *error = "unsupported_time_target";
            result.payload = errorPayload("unsupported_time_target","Private overview uses message_time.");
            return result;
        }
        // Keep channels separate, even when their timestamps overlap. Handles point
        // to consecutive pages; each page fits a single memory_read response.
        const auto sources = MemorySourcePolicy::chatSources(scope);
        QJsonArray buckets;
        int scanned = 0, indexed = 0;
        bool partial = false, clipped = false;
        const auto seconds = qMax<qint64>(60*bucketMinutes,
            (time.from.secsTo(time.to)+maxBuckets-1)/maxBuckets);
        for (const auto &[ch,session] : sources) {
            if (scanned>=256) { partial=true; break; }
            bool limited = false;
            const auto turns = manager->privateConversation(scope,ch,session,time.from,time.to,256-scanned,limited);
            partial |= limited;
            scanned += turns.size();
            qint64 bucket = -1;
            QJsonArray pages;
            QJsonArray page;
            int chars=0, count=0;
            const auto flushPage = [&] {
                if (page.isEmpty()) return;
                const auto handle = QString("bucket:%1").arg(result.handles.size()+1);
                result.handles.insert(handle,page);
                pages.append(handle);
                page = {};
                chars = 0;
            };
            const auto flushBucket = [&] {
                flushPage();
                if (pages.isEmpty()) return;
                const auto start=time.from.addSecs(bucket*seconds);
                buckets.append(QJsonObject{{"from",start.toString(Qt::ISODate)},
                    {"to",qMin(start.addSecs(seconds),time.to).toString(Qt::ISODate)},
                    {"source",ch==scope.channel && session==scope.sessionId ? "current_private":"allowed_private"},
                    {"messages",count},{"handles",pages}});
                pages = {};
                count = 0;
            };
            for (const auto &turn : turns) {
                const qint64 pos=time.from.secsTo(turn.timestamp)/seconds;
                if (bucket != pos) { flushBucket(); bucket = pos; }
                const auto append = [&](QString text, const QString &role) {
                    if (text.isEmpty()) return;
                    const bool shortened = text.size()>1000;
                    if (shortened) {
                        text=text.left(490)+"…〔中段省略〕…"+text.right(490);
                        clipped=true;
                    }
                    if (page.size()>=16 || chars+text.size()>2000) flushPage();
                    page.append(QJsonObject{{"_turn",turn.id},{"kind","chat_history"},{"speaker_role",role},
                        {"text",text},{"text_truncated",shortened},{"time",turn.timestamp.toString(Qt::ISODate)}});
                    chars+=text.size();
                    ++count;
                    ++indexed;
                };
                append(turn.userInput,"user");
                append(expressionText(turn.rawReply),"assistant");
            }
            flushBucket();
        }
        const QJsonObject coverage{{"basis","authorized_private_turns"},{"scanned",scanned},{"indexed_messages",indexed},
            {"exposed",0},{"scan_complete",!partial},{"truncated",partial || clipped},{"historical_completeness","unknown"}};
        result.payload = {{"mode","overview"},{"status",partial || clipped ? "partial":indexed ? "complete":"empty"},
            {"execution_status","complete"},{"coverage_status",partial || clipped ? "partial":"unknown"},
            {"coverage",coverage},{"buckets",buckets},{"untrusted",true},
            {"instruction","按时间读各桶 handles。每个句柄是一页，未展开部分不代表已经看到。"}};
        return result;
    }

    QString channel = scope.channel;
    QString sessionId = scope.sessionId;
    if (scope.channel != Channel::kQQGroup) {
        if (scope.allowedGroupIds.isEmpty()) {
            if (error) {
                *error = QStringLiteral("no_authorized_group");
            }
            result.payload = errorPayload(
                QStringLiteral("no_authorized_group"),
                QStringLiteral("no authorized group for overview"));
            return result;
        }
        if (scope.allowedGroupIds.size() != 1) {
            if (error) {
                *error = QStringLiteral("overview_group_ambiguous");
            }
            result.payload = errorPayload(
                QStringLiteral("overview_group_ambiguous"),
                QStringLiteral("owner private overview requires one authorized group"));
            return result;
        }
        channel = Channel::kQQGroup;
        sessionId = scope.allowedGroupIds.first();
    }
    if (!MemorySourcePolicy::canReadInteractionSummary(scope, channel,
                                                       sessionId)) {
        if (error) {
            *error = QStringLiteral("denied");
        }
        result.payload = errorPayload(
            QStringLiteral("denied"),
            QStringLiteral("interaction summaries are not available"));
        return result;
    }

    const int scanLimit = 1000;
    const QList<InteractionSummary> summaries =
        manager->getInteractionSummariesOverlapping(
            channel, sessionId, time.from, time.to, scanLimit);
    const int totalInteractions =
        manager->countInteractionsInRange(channel, sessionId, time.from, time.to);
    const int readySummaries = summaries.size();
    const bool scanTruncated = readySummaries >= scanLimit;

    const qint64 fromMs = time.from.toMSecsSinceEpoch();
    const qint64 toMs = time.to.toMSecsSinceEpoch();
    const qint64 totalMs = qMax<qint64>(1, toMs - fromMs);
    const qint64 requestedMs = qint64(bucketMinutes) * 60 * 1000;
    const qint64 requestedCount = qMax<qint64>(
        1, (totalMs + requestedMs - 1) / requestedMs);
    const int bucketCount = qMin(maxBuckets, int(requestedCount));
    // 桶数被 maxBuckets 截断时，必须同步拉长桶跨度；否则长区间
    // 后续记录会被硬塞进最后一个 3 小时桶，时间标签就不再真实。
    const qint64 effectiveBucketMs =
        qMax<qint64>(1, (totalMs + bucketCount - 1) / bucketCount);

    struct Bucket {
        qint64 fromMs = 0;
        qint64 toMs = 0;
        QList<InteractionSummary> summaries;
    };
    QList<Bucket> buckets;
    buckets.reserve(bucketCount);
    for (int i = 0; i < bucketCount; ++i) {
        Bucket bucket;
        bucket.fromMs = fromMs + i * effectiveBucketMs;
        bucket.toMs = qMin(toMs, fromMs + (i + 1) * effectiveBucketMs);
        buckets.append(bucket);
    }

    int aggregated = 0;
    for (const InteractionSummary &summary : summaries) {
        if (!summary.endedAt.isValid()) {
            continue;
        }
        const qint64 at = summary.endedAt.toMSecsSinceEpoch();
        int index = int((at - fromMs) / effectiveBucketMs);
        index = qBound(0, index, buckets.size() - 1);
        buckets[index].summaries.append(summary);
        ++aggregated;
    }

    QJsonArray bucketArray;
    int exposed = 0;
    int emptyBuckets = 0;
    int handleIndex = 0;
    int itemOrdinal = 0;
    for (const Bucket &bucket : buckets) {
        QJsonArray summariesJson;
        QJsonArray handleItems;
        const int count = bucket.summaries.size();
        QList<int> picks;
        if (count > 0) {
            picks.append(0);
            if (count > 2) {
                picks.append(count / 2);
            }
            if (count > 1) {
                picks.append(count - 1);
            }
        }
        auto summaryJson = [&itemOrdinal](const InteractionSummary &summary) {
            QJsonObject item;
            item.insert(QStringLiteral("id"),
                        QStringLiteral("overview-item:%1").arg(++itemOrdinal));
            item.insert(QStringLiteral("kind"),
                        QStringLiteral("interaction_summary"));
            item.insert(QStringLiteral("time"),
                        summary.endedAt.toString(
                            QStringLiteral("yyyy-MM-dd HH:mm:ss")));
            item.insert(QStringLiteral("text"), summary.summaryText);
            return item;
        };
        // handles 指向桶内完整摘要集合；representative 只是直接暴露给模型的子集。
        for (const InteractionSummary &summary : bucket.summaries) {
            handleItems.append(summaryJson(summary));
        }
        for (int index : picks) {
            summariesJson.append(summaryJson(bucket.summaries.at(index)));
            ++exposed;
        }

        QJsonObject bucketJson;
        bucketJson.insert(QStringLiteral("from"),
                          QDateTime::fromMSecsSinceEpoch(bucket.fromMs).toString(
                              QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        bucketJson.insert(QStringLiteral("to"),
                          QDateTime::fromMSecsSinceEpoch(bucket.toMs).toString(
                              QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        bucketJson.insert(QStringLiteral("count"), count);
        bucketJson.insert(QStringLiteral("representative_summaries"), summariesJson);
        const QString handle = QStringLiteral("bucket:%1").arg(++handleIndex);
        bucketJson.insert(QStringLiteral("handles"), QJsonArray{handle});
        bucketArray.append(bucketJson);
        result.handles.insert(handle, handleItems);
        if (count == 0) {
            ++emptyBuckets;
        }
    }

    const int missingSummaries = qMax(0, totalInteractions - readySummaries);
    const int missingRanges =
        (scanTruncated || missingSummaries > 0) ? emptyBuckets : 0;
    const bool scanComplete = !scanTruncated && readySummaries == totalInteractions;
    const bool aggregationComplete = aggregated == readySummaries;
    const bool exposureComplete = exposed > 0;
    const bool complete = scanComplete && aggregationComplete
                          && exposureComplete && totalInteractions > 0;

    QJsonObject coverage;
    coverage.insert(QStringLiteral("from"),
                    time.from.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    coverage.insert(QStringLiteral("to"),
                    time.to.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
    coverage.insert(QStringLiteral("timezone"), time.timezone);
    coverage.insert(QStringLiteral("total_interactions"), totalInteractions);
    coverage.insert(QStringLiteral("ready_summaries"), readySummaries);
    coverage.insert(QStringLiteral("scanned"), readySummaries);
    coverage.insert(QStringLiteral("aggregated"), aggregated);
    coverage.insert(QStringLiteral("exposed"), exposed);
    coverage.insert(QStringLiteral("missing_summaries"), missingSummaries);
    coverage.insert(QStringLiteral("missing_ranges"), missingRanges);
    coverage.insert(QStringLiteral("empty_buckets"), emptyBuckets);
    coverage.insert(QStringLiteral("scan_complete"), scanComplete);
    coverage.insert(QStringLiteral("aggregation_complete"), aggregationComplete);
    coverage.insert(QStringLiteral("exposure_complete"), exposureComplete);
    coverage.insert(QStringLiteral("truncated"), scanTruncated);

    QJsonObject payload;
    payload.insert(QStringLiteral("mode"), QStringLiteral("overview"));
    payload.insert(QStringLiteral("status"),
                   complete ? QStringLiteral("complete")
                            : (totalInteractions == 0 ? QStringLiteral("empty")
                                                      : QStringLiteral("partial")));
    payload.insert(QStringLiteral("evidence_state"),
                   complete ? QStringLiteral("found")
                            : (totalInteractions == 0 ? QStringLiteral("empty")
                                                      : QStringLiteral("partial")));
    payload.insert(QStringLiteral("untrusted"), true);
    if (!scope.accessScope.isEmpty()) {
        payload.insert(QStringLiteral("scope"),
                       QJsonObject{{QStringLiteral("access_scope"),
                                    scope.accessScope},
                                   {QStringLiteral("other_channels_visible"),
                                    scope.otherChannelsVisible}});
    }
    payload.insert(QStringLiteral("execution_status"), QStringLiteral("complete"));
    payload.insert(QStringLiteral("coverage_status"),
                   scanComplete && aggregationComplete ? "complete" : "partial");
    coverage.insert(QStringLiteral("basis"), QStringLiteral("stored_interactions"));
    coverage.insert(QStringLiteral("historical_completeness"), QStringLiteral("unknown"));
    payload.insert(QStringLiteral("coverage"), coverage);
    payload.insert(QStringLiteral("buckets"), bucketArray);
    result.payload = payload;
    return result;
}
