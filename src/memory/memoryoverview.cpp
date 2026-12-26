#include "memoryretrieval.h"
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QUuid>
#include <QRegularExpression>
#include "recentcontext.h"
#include "configmanager.h"
#include "memoryoverview.h"
#include "wakeobservation.h"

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
        int pending = sources.size();
        for (const auto &[ch,session] : sources) {
            // Reserve space for every authorized channel, including sparse late ones.
            const int allowance = qMax(1,(256-scanned)/pending--);
            if (scanned>=256) { partial=true; break; }
            bool limited = false;
            const auto turns = manager->privateConversation(scope,ch,session,time.from,time.to,allowance,limited);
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
        auto ordered = buckets.toVariantList();
        std::stable_sort(ordered.begin(),ordered.end(),[](const QVariant &a,const QVariant &b){
            return a.toMap()["from"].toString()<b.toMap()["from"].toString();
        });
        buckets = QJsonArray::fromVariantList(ordered);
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

QStringList memoryCues(const QString &text)
{
    const QString query = text.size() > 96 ? text.left(48)+" "+text.right(48) : text;
    // Temporal connectors can link turns, but cannot identify an object by themselves.
    static const QSet<QString> transitions{"后来","然后","之前","之后","当时","现在","最近","上次","那次"};
    QStringList terms;
    for (int i=0; i<query.size() && terms.size()<32; i+=5) {
        const auto words = RecentContextPlanner::extractTerms(query.mid(i,6));
        for (const auto &word : words)
            if (word.size() == 2 && query.contains(word) && !transitions.contains(word)
                && !terms.contains(word)) terms.append(word);
    }
    return terms;
}


namespace {
// These are selection hints only. Never derive a fact or a link from a verb.
bool transition(const QString &text)
{
    static const QRegularExpression change(
        "取消|改成|改到|换成|调整|已经|不再|还没|没能|确定|决定|其实|更正|延期|退了|完成|作废|不去|不退|没定|撤回|放弃");
    return text.contains(change);
}

struct Turn {
    qint64 id;
    QString channel, session, text;
    QDateTime time;
    double score = 0;
};

bool earlier(const Turn &a, const Turn &b)
{
    return a.time==b.time ? a.id<b.id : a.time<b.time;
}

void offer(QList<Turn> &ranked, Turn item, int limit)
{
    const auto pos = std::lower_bound(ranked.begin(),ranked.end(),item,[](const Turn &a,const Turn &b){
        return a.score==b.score ? earlier(b,a) : a.score>b.score;
    });
    if (pos==ranked.end() && ranked.size()>=limit) return;
    ranked.insert(pos,item);
    if (ranked.size()>limit) ranked.removeLast();
}

bool continuation(const QString &text)
{
    static const QRegularExpression bridge(
        "^(后来|然后|结果|最后|其实|已经|不过|还是|改成|改到|取消|它|那个|这个|盖子|还没|没去|不去|不退)");
    return text.size()<=32 && text.contains(bridge);
}
}

QList<MemoryEvidence> reviewChatEvidence(const QList<MemoryEvidence> &ranked,
                                         const QString &query, int limit)
{
    if (limit<=0) return {};
    QList<MemoryEvidence> chosen;
    QSet<QString> seen;
    const auto add = [&](const MemoryEvidence &e){
        const auto key=e.sourceRef+"|"+e.speakerRole;
        if (chosen.size()>=limit || seen.contains(key)) return;
        seen.insert(key);
        chosen.append(e);
    };
    if (!ranked.isEmpty()) add(ranked.first());
    const auto cues=experienceTerms(query);
    for (const auto &e : ranked)
        if (e.speakerRole=="user" && transition(e.text)
            && std::any_of(cues.begin(),cues.end(),[&](const auto &cue){return e.text.contains(cue);}))
            add(e);
    for (const auto &e : ranked) add(e);
    std::stable_sort(chosen.begin(),chosen.end(),[](const auto &a,const auto &b){
        return a.speechAt<b.speechAt;
    });
    return chosen;
}

QStringList experienceTerms(const QString &input)
{
    QStringList terms;
    static const QSet<QString> weak{"后来","然后","之前","之后","当时","现在","最近","上次","那次",
        "今天","明天","昨天","周末","出发","哪个","就是","来着","怎么","什么","时候","那个","这个","已经","还是","需要","还要","一下","可以","到了","看到"};
    auto cue=input.left(128);
    static const QRegularExpression filler("今天|明天|昨天|周末|出发|哪个|就是|来着|怎么|什么|时候|那个|这个|之前|后来|那次|现在|最近|上次|然后|看到|到了");
    cue.replace(filler," ");
    for (const auto &term : memoryIndexTokens(cue)) {
        if (term.size()>1 && !weak.contains(term) && !terms.contains(term)) terms.append(term);
        if (terms.size()>=32) break;
    }
    return terms;
}

ExperienceQuery experienceQuery(MemoryManager *db,const MemoryAgentScope &scope,
                                const QString &input,const QSet<qint64> &recent)
{
    ExperienceQuery q;
    q.requestId=scope.requestId;
    const auto mode=qEnvironmentVariable("MAKO_MEMORY_ASSOCIATION");
    const auto config=ConfigManager::instance().getMemoryPolicyConfig();
    if (!db || mode=="0" || !config.longTermMemoryEnabled || !config.retrieval.indexEnabled
        || !MemorySourcePolicy::isOwnerPrivate(scope)
        || !q.policy.allows(scope.channel,scope.sessionId,input)) return q;
    q.terms=experienceTerms(input);
    for (const auto &source : MemorySourcePolicy::chatSources(scope))
        if (q.policy.allowsSession(source.first,source.second)
            && MemorySourcePolicy::canReadChatHistory(scope,source.first,source.second))
            q.sources.append(source);
    q.path=db->databasePath();
    q.recent=recent;
    q.before=scope.now().addSecs(-1800);
    q.limit=qBound(1,config.retrieval.candidateLimit,80);
    q.anchorOnly=mode=="anchor";
    return q;
}

QJsonArray readExperience(const ExperienceQuery &q,const std::atomic_bool *cancel)
{
    if (q.sources.isEmpty() || q.path.isEmpty() || q.terms.isEmpty()) return {};
    QElapsedTimer clock;
    clock.start();
    const auto stopped=[&]{return (cancel && cancel->load()) || clock.elapsed()>=250;};
    const QString name=QUuid::createUuid().toString();
    QList<Turn> lexical, semantic;
    QJsonArray out;
    bool failed=true, truncated=false;
    const char *budget="none";
    int scanned=0, emitted=0;
    const auto cleanup=qScopeGuard([&]{
        QSqlDatabase::removeDatabase(name);
        const auto ms=clock.elapsed();
        const bool cancelled=cancel && cancel->load();
        if (WakeObservation::enabled() && WakeObservation::detail::runtimeSession.load()) {
            auto &rec=WakeObservation::detail::recorder();
            const auto entry=q.entry==ExperienceQuery::Entry::Expression ? "expression"
                : q.entry==ExperienceQuery::Entry::Review ? "review" : "reply";
            rec.push({{"phase","association"},{"entry",entry},{"run_id",rec.alias(q.requestId)},
                      {"elapsed_ms",ms},{"cancelled",cancelled},{"deadline_reached",ms>=250},
                      {"failed",failed && !stopped()},{"scanned",scanned},{"lexical",lexical.size()},
                      {"semantic",semantic.size()},{"returned",emitted},{"budget_reason",budget}});
        }
        qInfo() << "[Cognition] stage=association scan_rows=" << scanned
                << "lexical_count=" << lexical.size() << "semantic_count=" << semantic.size()
                << "association_items=" << emitted << "budget_truncated=" << int(truncated)
                << "association_timeout=" << int(ms>=250) << "association_cancelled=" << int(cancelled) << "association_failed=" << int(failed && !stopped())
                << "elapsed_ms=" << clock.elapsed();
    });
    auto db=QSqlDatabase::addDatabase("QSQLITE",name);
    db.setDatabaseName(q.path);
    db.setConnectOptions("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=15");
    if (!db.open() || !db.transaction()) return {};
    const bool vectors=!q.model.isEmpty() && !q.embedding.isEmpty();
    QStringList filters;
    for (int i=0;i<q.sources.size();++i) filters.append("(c.channel=? AND c.session_id=?)");
    const auto cutoff=q.before.toLocalTime().toString("yyyy-MM-dd HH:mm:ss");
    QHash<QString,int> df;
    qint64 length=0;
    // BM25 statistics are local to authorized matching documents. Cache only
    // small result sets. Broad queries stream a second pass on the same snapshot.
    QList<Turn> buffer;
    constexpr int bufferLimit=256;
    const auto scoreTurn=[&](Turn hit){
        for (const auto &term : q.terms) {
            if (!df.contains(term)) continue;
            const int tf=hit.text.count(term,Qt::CaseInsensitive);
            if (tf) hit.score+=memoryTermScore(tf,df.value(term),scanned,hit.text.size(),double(length)/scanned);
        }
        if (hit.score>0) offer(lexical,hit,q.limit);
    };
    for (int pass=0;pass<2;++pass) {
        const bool embed=pass && vectors;
        QSqlQuery rows(db);
        rows.setForwardOnly(true);
        QString sql="SELECT h.id,h.channel,h.session_id,h.user_input,h.timestamp";
        if (embed) sql+=",e.vector";
        sql+=" FROM memory_chunks c JOIN chat_history h ON h.id=CAST(substr(c.source_ref,6) AS INTEGER) ";
        if (embed) sql+=" LEFT JOIN memory_embeddings e ON e.chunk_id=c.id AND e.model_config=? "
                        "AND e.dimension=? AND e.index_generation=c.index_generation AND e.content_hash=c.content_hash ";
        sql+=" WHERE c.status='active' AND c.index_generation=1 AND c.source_type='chat' "
             "AND c.chunk_kind='turn_user' AND c.source_ref='chat/'||h.id||':user' "
             "AND h.subject='user' AND h.sensitive=0 AND h.turn_kind='reply' AND h.timestamp<=? "
             "AND h.channel=c.channel AND h.session_id=c.session_id AND trim(h.user_input)=c.text AND ("
             +filters.join(" OR ")+")";
        if (!embed) {
            QStringList matches;
            for (const auto &term : q.terms)
                matches.append(term.at(0).unicode()<128 ? "instr(lower(c.text),?)" : "instr(c.text,?)");
            sql+=" AND ("+matches.join(" OR ")+")";
        }
        if (!rows.prepare(sql)) return {};
        if (embed) {
            rows.addBindValue(q.model);
            rows.addBindValue(q.embedding.size());
        }
        rows.addBindValue(cutoff);
        for (const auto &s : q.sources) {
            rows.addBindValue(s.first);
            rows.addBindValue(s.second);
        }
        if (!embed) for (const auto &term : q.terms) rows.addBindValue(term);
        if (stopped() || !rows.exec()) return {};
        while (rows.next()) {
            if (stopped()) return {};
            const auto id=rows.value(0).toLongLong();
            if (q.recent.contains(id)) continue;
            const auto text=rows.value(3).toString();
            const auto ch=rows.value(1).toString(), sid=rows.value(2).toString();
            if (!q.policy.allows(ch,sid,text)) continue;
            Turn hit{id,ch,sid,text,rows.value(4).toDateTime()};
            if (!hit.time.isValid()) continue;
            if (!pass) {
                ++scanned;
                length+=text.size();
                if (scanned<=bufferLimit && !vectors) buffer.append(hit);
                for (const auto &term : q.terms)
                    if (text.contains(term,Qt::CaseInsensitive)) ++df[term];
                continue;
            }
            if (scanned) scoreTurn(hit);
            if (embed) {
                hit.score=memoryCosine(q.embedding,rows.value(5).toByteArray());
                // Experimental admission floor, never a probability of identity.
                if (qIsFinite(hit.score) && hit.score>=0.55) offer(semantic,hit,q.limit);
            }
        }
        if (rows.lastError().isValid()) return {};
        if (!pass && !vectors && scanned<=bufferLimit) {
            for (const auto &hit : std::as_const(buffer)) scoreTurn(hit);
            break;
        }
    }
    failed=false;
    if (stopped() || (lexical.isEmpty() && semantic.isEmpty())) return {};
    QHash<qint64,Turn> merged;
    for (const auto *list : {&lexical,&semantic}) {
        for (int i=0;i<list->size();++i) {
            auto hit=list->at(i);
            hit.score=merged.value(hit.id).score+memoryRankWeight(i);
            merged.insert(hit.id,hit);
        }
    }
    QList<Turn> ranked;
    for (const auto &hit : std::as_const(merged)) offer(ranked,hit,q.limit);
    // A compound naming only an accessory is weak evidence for its parent.
    // Keep a sentence that mentions both independently; never strip a suffix.
    static const QRegularExpression accessory("^(壳|套|盒|包|架|配件|保护膜|充电器)");
    const auto onlyAccessory=[&](const Turn &hit){
        bool qualified=false;
        for (const auto &term : q.terms) {
            for (int i=hit.text.indexOf(term);i>=0;i=hit.text.indexOf(term,i+1)) {
                const auto suffix=accessory.match(hit.text.mid(i+term.size()));
                if (!suffix.hasMatch() || q.terms.contains(term.right(1)+suffix.captured().left(1))) continue;
                if (hit.text.count(term)>1) continue;
                qualified=true;
            }
        }
        return qualified;
    };
    QList<Turn> accessories;
    for (const auto &item : std::as_const(ranked))
        if (onlyAccessory(item)) accessories.append(item);
    ranked.removeIf(onlyAccessory);
    constexpr int charBudget=320;
    // Never excerpt an utterance. Keep skipped hits in the change check below.
    const auto first=std::find_if(ranked.cbegin(),ranked.cend(),[](const Turn &item){
        return item.text.size()<=charBudget;
    });
    if (first!=ranked.cbegin()) { truncated=true; budget="oversize_anchor"; }
    if (first==ranked.cend()) return {};
    const auto anchor=*first;
    // A frequent suffix or a recent accessory must not define the subject alone.
    QStringList focus;
    for (const auto &term : q.terms)
        if (anchor.text.contains(term,Qt::CaseInsensitive)) focus.append(term);
    if (q.terms.size()>1 && semantic.isEmpty() && focus.size()==1 && df.value(focus.first())>3
        && df.value(focus.first())*2>scanned) return {};
    QList<Turn> selected;
    int remaining=charBudget;
    const auto add=[&](const Turn &hit){
        for (const auto &item : selected) if (item.id==hit.id) return true;
        if (selected.size()>=3 || hit.text.size()>remaining) {
            truncated=true;
            budget=selected.size()>=3 ? "item_limit" : "char_limit";
            return false;
        }
        remaining-=hit.text.size();
        selected.append(hit);
        return true;
    };
    add(anchor);
    if (selected.isEmpty()) return {};
    if (!q.anchorOnly) {
        QList<Turn> related;
        for (const auto &hit : ranked) {
            if (hit.id==anchor.id) continue;
            const bool shares=std::any_of(focus.begin(),focus.end(),[&](const auto &term){
                return hit.text.contains(term,Qt::CaseInsensitive);
            });
            if (shares || (focus.isEmpty() && std::any_of(semantic.cbegin(),semantic.cend(),
                [&](const Turn &v){return v.id==hit.id;}))) related.append(hit);
        }
        // Prefer the latest reported change, preserving the original utterance.
        std::stable_sort(related.begin(),related.end(),[](const Turn &a,const Turn &b){
            return earlier(b,a);
        });
        for (const auto &hit : std::as_const(related)) {
            if (!transition(hit.text)) continue;
            if (!add(hit) && !(earlier(hit,anchor) && transition(anchor.text))) {
                // Keep a later correction alone only if it names the same subject
                // in full. A pronoun, or an oversized correction, needs its anchor.
                if (!earlier(anchor,hit) || hit.text.size()>charBudget || focus.isEmpty()
                    || !std::all_of(focus.cbegin(),focus.cend(),[&](const QString &term){
                        return hit.text.contains(term,Qt::CaseInsensitive);
                    })) {
                    budget="unsafe_change";
                    return {};
                }
                selected.clear();
                remaining=charBudget;
                add(hit);
                budget="change_only";
            }
            break;
        }
        // Inspect the actual next turns in this session, including barriers.
        QSqlQuery next(db);
        next.prepare("SELECT id,timestamp,user_input,sensitive,subject,turn_kind FROM chat_history "
                     "WHERE channel=? AND session_id=? AND (timestamp,id)>(?,?) AND timestamp<=? "
                     "ORDER BY timestamp,id LIMIT 2");
        const auto startTurn=selected.first();
        next.addBindValue(startTurn.channel);
        next.addBindValue(startTurn.session);
        next.addBindValue(startTurn.time.toString("yyyy-MM-dd HH:mm:ss"));
        next.addBindValue(startTurn.id);
        next.addBindValue(cutoff);
        if (!next.exec()) {failed=true;return {};}
        auto last=startTurn.time;
        const bool keptAnchor=startTurn.id==anchor.id;
        while (next.next()) {
            Turn hit{next.value(0).toLongLong(),startTurn.channel,startTurn.session,
                     next.value(2).toString(),next.value(1).toDateTime()};
            if (next.value(3).toBool() || next.value(4)!="user" || next.value(5)!="reply"
                || q.recent.contains(hit.id) || !hit.time.isValid() || last.secsTo(hit.time)>90
                || !q.policy.allows(hit.channel,hit.session,hit.text)) break;
            // Only short bridges or a change at the start of a longer follow-up
            // belong here. Always add the whole utterance or drop the group.
            const auto lead=hit.text.left(32);
            if (!continuation(lead) || (hit.text.size()>32 && !transition(lead))) break;
            if (!add(hit)) {
                // A dependent continuation can negate the whole plan.
                budget="unsafe_continuation";
                return {};
            }
            last=hit.time;
        }
        for (const auto &hit : std::as_const(related)) {
            if (!keptAnchor || selected.size()>=3) break;
            if (transition(hit.text)) add(hit);
        }
        if (keptAnchor && !related.isEmpty()) add(related.last());
        // Do not leave an old joint plan unqualified if the accessory changed separately.
        std::sort(accessories.begin(),accessories.end(),[](const Turn &a,const Turn &b){
            return earlier(b,a);
        });
        for (const auto &part : std::as_const(accessories)) {
            if (!transition(part.text)) continue;
            const auto joint=[&](const Turn &prior){
                if (!earlier(prior,part)) return false;
                for (const auto &term : focus) {
                    const int pos=part.text.indexOf(term);
                    if (pos<0) continue;
                    const auto suffix=accessory.match(part.text.mid(pos+term.size()));
                    if (suffix.hasMatch() && prior.text.contains(term+suffix.captured())) return true;
                }
                return false;
            };
            if (!std::any_of(selected.cbegin(),selected.cend(),joint)) continue;
            add(part);
            if (std::none_of(selected.cbegin(),selected.cend(),[&](const Turn &t){return t.id==part.id;})) {
                truncated=true;
                budget="accessory_change";
                selected.removeIf(joint);
            }
            break;
        }
    }
    if (stopped()) return {};
    std::sort(selected.begin(),selected.end(),earlier);
    for (const auto &hit : std::as_const(selected))
        out.append(QJsonObject{{"kind","past_conversation"},{"time",hit.time.toString(Qt::ISODate)},
            {"text",hit.text},{"speaker_role","user"},{"evidence_ref","chat/"+QString::number(hit.id)}});
    emitted=out.size();
    return out;
}

QJsonArray recallExperience(MemoryManager *db,const MemoryAgentScope &scope,
                            const QString &input,const QSet<qint64> &recent,ExperienceQuery::Entry entry)
{
    auto query=experienceQuery(db,scope,input,recent);
    query.entry=entry;
    return readExperience(query);
}
