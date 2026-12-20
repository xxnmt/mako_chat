#include "evidencetime.h"
#include "mattersemantics.h"
#include "memorymanager.h"
#include "configmanager.h"
#include <QSqlError>
#include <QSqlQuery>
#include <QJsonDocument>

QJsonArray MemoryManager::historicalReports(const QString &subject, const QString &channel, const QString &session,
                                           const QString &before, const QStringList &terms, bool forRevision) const
{
    QSqlQuery q(m_db);
    q.prepare(R"(
        WITH candidates AS (
            SELECT h.id,coalesce(s.reported,h.timestamp) AS reported,user_input,
                (SELECT count(*) FROM json_each(:terms) WHERE instr(user_input,value)>0) matches
            FROM chat_history h LEFT JOIN cognitive_source s ON s.event=h.cognitive_event
            WHERE h.subject=:subject AND h.channel=:channel AND session_id=:session
              AND h.sensitive=0 AND h.turn_kind='reply' AND length(user_input)>0
              AND (:revision=0 OR s.id IS NOT NULL OR h.state_updates IS NOT NULL OR h.thought IS NOT NULL)
              AND coalesce(julianday(s.reported),julianday(h.timestamp,'utc'))<julianday(:before)
        ), ranked AS (
            SELECT *,row_number() OVER (ORDER BY matches DESC,id DESC) topic_rank,
                     row_number() OVER (ORDER BY id DESC) recent_rank FROM candidates
        )
        SELECT id,reported,user_input FROM ranked ORDER BY min(topic_rank,recent_rank),topic_rank LIMIT 6
    )");
    q.bindValue(":subject",subject);
    q.bindValue(":revision",int(forRevision));
    q.bindValue(":channel",channel);
    q.bindValue(":session",session);
    q.bindValue(":before",before);
    q.bindValue(":terms",QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(terms)).toJson(QJsonDocument::Compact)));
    QJsonArray reports;
    if (q.exec()) {
        while (q.next())
            reports.append(QJsonObject{{"turn",q.value(0).toLongLong()},{"reported_at",q.value(1).toString()},
                                       {"text",q.value(2).toString()}});
    }
    return reports;
}

bool MemoryManager::enqueueObservation(const RequestMeta &meta, const QString &input){
    if (!meta.persistTurn || !meta.longTermMemoryEnabled || meta.sensitive || meta.turnKind != "reply"
        || meta.eventId.isEmpty() || meta.subject.isEmpty() || input.trimmed().isEmpty()
        || (meta.channel != Channel::kPet && meta.actorId.isEmpty()))
        return false;

    const auto reported = meta.occurredAtUtc.isValid() ? meta.occurredAtUtc : meta.receivedAtUtc;
    QSqlQuery q(m_db);
    q.prepare("INSERT INTO cognitive_source(event,run,subject,channel,session,input,reported) "
              "VALUES(?,?,?,?,?,?,?) ON CONFLICT(event) DO NOTHING");
    q.addBindValue(meta.eventId);
    q.addBindValue(meta.runId);
    q.addBindValue(meta.subject);
    q.addBindValue(meta.channel);
    q.addBindValue(meta.sessionId);
    q.addBindValue(input);
    q.addBindValue((reported.isValid() ? reported.toUTC() : QDateTime::currentDateTimeUtc()).toString(Qt::ISODateWithMs));
    if (q.exec()) {
        qInfo() << "[Cognition] queued run=" << meta.runId << "inserted=" << q.numRowsAffected();
        return true;
    }
    qWarning() << "[Cognition] enqueue_failed run=" << meta.runId;
    return false;
}

QJsonObject MemoryManager::pendingObservation(qint64 source) const
{
    QSqlQuery q(m_db);
    q.prepare("SELECT id,run,subject,input,reported,channel,session,last_error,"
              "CASE WHEN attempts>0 THEN (last_error='response_truncated' OR EXISTS (SELECT 1 FROM cognitive_audit a "
              "WHERE a.source=s.id AND a.kind='observation_attempt' AND json_extract(a.data,'$.outcome')='response_truncated')) "
              "ELSE 0 END FROM cognitive_source s "
                "WHERE (:source=0 OR id=:source) AND outcome IS NULL AND due<=unixepoch() AND NOT EXISTS "
                "(SELECT 1 FROM cognitive_source p WHERE p.subject=s.subject AND p.outcome IS NULL AND p.id<s.id) "
                "ORDER BY id LIMIT 1");
    q.bindValue(":source",source);
    if (!q.exec() || !q.next())
        return {};
    return {{"source",q.value(0).toLongLong()},{"run",q.value(1).toString()},
            {"subject",q.value(2).toString()},{"input",q.value(3).toString()},
            {"reported_at",q.value(4).toString()},{"channel",q.value(5).toString()},
            {"session",q.value(6).toString()},{"previous_error",q.value(7).toString()},{"truncated_before",q.value(8).toBool()}};
}

QJsonArray MemoryManager::matterHeads(const QString &subject, const QStringList &terms) const
{    QSqlQuery q(m_db);
    q.prepare("SELECT matter,version,topic,status,quote,kind,reported,event_time,understanding,initial_quote,initial_reported,semantics FROM "
              "(SELECT r.*,s.reported,first_value(quote) OVER history AS initial_quote,"
              "first_value(reported) OVER history AS initial_reported,row_number() OVER(PARTITION BY matter ORDER BY version DESC) pos "
              "FROM matter_revision r JOIN cognitive_source s ON s.id=r.source WHERE s.subject=? "
              "WINDOW history AS (PARTITION BY matter ORDER BY version)) "
              "WHERE pos=1 ORDER BY (SELECT count(*) FROM json_each(?) WHERE "
              "instr(topic,value)>0 OR instr(understanding,value)>0 OR instr(initial_quote,value)>0) DESC,"
              "source DESC,matter LIMIT 48");
    q.addBindValue(subject);
    q.addBindValue(QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(terms)).toJson(QJsonDocument::Compact)));
    QJsonArray heads;
    if (q.exec()) {
        while (q.next()) {
            QJsonObject head{{"matter",q.value(0).toString()},{"version",q.value(1).toLongLong()},
                {"topic",q.value(2).toString()},{"status",q.value(3).toString()},{"quote",q.value(4).toString()},
                {"kind",q.value(5).toString()},{"reported_at",q.value(6).toString()},{"event_time",q.value(7).toString()},{"understanding",q.value(8).toString()},
                {"initial_quote",q.value(9).toString()},{"initial_reported_at",q.value(10).toString()},
                {"semantics",q.value(11).isNull() ? MatterSemantics::legacy(q.value(3).toString()) : QJsonDocument::fromJson(q.value(11).toByteArray()).object()}};
            head["event_clock"] = EvidenceClock::historicalTime(head);
            heads.append(head);
        }
    }
    // P0-B.2 任务 B（路径 1）：候选/命中/返回/截断统计。只读查询，不改变排序与 LIMIT。
    {
        int candidates = -1;
        int matched = -1;
        QSqlQuery count(m_db);
        count.prepare(QStringLiteral(
            // 与原查询的排序键严格一致：原 ORDER BY 用的是 initial_quote（首版 quote），
            // 不是最新版 quote；这里同样取 first_value(quote)，否则 matched 会与真实排序脱节。
            "SELECT count(*),coalesce(sum(CASE WHEN EXISTS(SELECT 1 FROM json_each(:terms) j "
            "WHERE instr(topic,j.value)>0 OR instr(understanding,j.value)>0 OR instr(initial_quote,j.value)>0) "
            "THEN 1 ELSE 0 END),0) FROM (SELECT matter,topic,understanding,"
            "first_value(quote) OVER(PARTITION BY matter ORDER BY version) AS initial_quote,"
            "row_number() OVER(PARTITION BY matter ORDER BY version DESC) pos "
            "FROM matter_revision r JOIN cognitive_source s ON s.id=r.source WHERE s.subject=:subject) WHERE pos=1"));
        count.bindValue(QStringLiteral(":terms"),
                        QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(terms)).toJson(QJsonDocument::Compact)));
        count.bindValue(QStringLiteral(":subject"), subject);
        if (count.exec() && count.next()) {
            candidates = count.value(0).toInt();
            matched = count.value(1).toInt();
        }
        const int selected = int(heads.size());
        const bool known = candidates >= 0;
        noteContextShape(QStringLiteral("matter_heads"),
                         QJsonObject{{QStringLiteral("query_path"), QStringLiteral("matter_heads")},
                                     {QStringLiteral("scope"), QStringLiteral("subject")},
                                     {QStringLiteral("candidate_count"), known ? QJsonValue(candidates) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("matched_count"), matched >= 0 ? QJsonValue(matched) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("selected_count"), selected},
                                     {QStringLiteral("limit"), 48},
                                     {QStringLiteral("candidates_known"), known},
                                     {QStringLiteral("truncated_known"), known},
                                     {QStringLiteral("truncated"), known ? QJsonValue(candidates > 48) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("relevant_truncated"), known ? QJsonValue(matched > selected) : QJsonValue(QJsonValue::Null)}});
    }
    return heads;
}

QJsonArray MemoryManager::internalMatters(const RequestMeta &meta, const QStringList &terms,
                                          const QStringList &historyOf, bool localOnly) const
{
    auto &config = ConfigManager::instance();
    const auto policy = config.getMemoryPolicyConfig();
    QJsonArray result;
    if (meta.sensitive || meta.subject.isEmpty() || !policy.longTermMemoryEnabled ||
        config.isBlindZone(meta.channel,meta.sessionId) ||
        (meta.channel != Channel::kPet && meta.actorId.isEmpty())) return result;

    QSqlQuery q(m_db);
    q.prepare(R"(
        WITH revisions AS (
            SELECT r.*,s.reported,s.channel,s.session,s.input,
                   row_number() OVER(PARTITION BY matter ORDER BY version DESC) pos
            FROM matter_revision r JOIN cognitive_source s ON s.id=r.source
            WHERE s.subject=:subject AND (:cross OR (s.channel=:channel AND s.session=:session))
              AND (:heads OR matter IN (SELECT value FROM json_each(:matters)))
        )
        SELECT matter,version,topic,quote,kind,status,understanding,event_time,reported,channel,session,input,source,recorded,semantics
        FROM revisions WHERE pos<=:depth
        ORDER BY (SELECT count(*) FROM json_each(:terms)
            WHERE instr(topic,value)>0 OR instr(quote,value)>0 OR instr(understanding,value)>0) DESC,
            version DESC,matter LIMIT 32
    )");
    q.bindValue(":subject",meta.subject);
    q.bindValue(":cross",!localOnly);
    q.bindValue(":channel",meta.channel);
    q.bindValue(":session",meta.sessionId);
    q.bindValue(":heads",historyOf.isEmpty());
    q.bindValue(":depth",historyOf.isEmpty() ? 1 : 8);
    q.bindValue(":matters",QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(historyOf)).toJson(QJsonDocument::Compact)));
    q.bindValue(":terms",QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(terms)).toJson(QJsonDocument::Compact)));
    if (!q.exec()) return result;
    QSet<QString> restricted;
    while (q.next()) {
        if (config.isBlindZone(q.value(9).toString(),q.value(10).toString())) {
            restricted.insert(q.value(0).toString());
            continue;
        }
        QJsonObject row{{"matter",q.value(0).toString()},{"version",q.value(1).toLongLong()},
            {"topic",q.value(2).toString()},{"quote",q.value(3).toString()},
            {"kind",q.value(4).toString()},{"status",q.value(5).toString()},
            {"understanding",q.value(6).toString()},{"event_time_expression",q.value(7).toString()},
            {"reported_at",q.value(8).toString()},{"original_report",q.value(11).toString()},
            {"evidence_ref",QString("source/%1").arg(q.value(12).toLongLong())},
            {"interpretation_recorded_at",q.value(13).toString()},
            {"semantics",q.value(14).isNull() ? MatterSemantics::legacy(q.value(5).toString()) : QJsonDocument::fromJson(q.value(14).toByteArray()).object()}};
        bool allowed = true;
        for (const auto &key : {"topic","quote","understanding","original_report","event_time_expression"}) {
            const auto scan = SensitiveContentFilter::sanitize(row[key].toString(),{},policy.privacyRules);
            if (scan.blocked || scan.redacted) { allowed = false; break; }
        }
        const auto semanticsScan = SensitiveContentFilter::sanitize(
            QString::fromUtf8(QJsonDocument(row["semantics"].toObject()).toJson()),{},policy.privacyRules);
        if (semanticsScan.blocked || semanticsScan.redacted) allowed = false;
        if (allowed) {
            row["event_clock"] = EvidenceClock::historicalTime(row);
            result.append(row);
        }
        else restricted.insert(row["matter"].toString());
    }
    for (qsizetype i=result.size(); i>0; --i)
        if (restricted.contains(result.at(i-1).toObject()["matter"].toString())) result.removeAt(i-1);
    // P0-B.2 任务 B（路径 2）：与 matter_heads 独立记录，不互相推断覆盖率。
    {
        int candidates = -1;
        int matched = -1;
        QSqlQuery count(m_db);
        count.prepare(QStringLiteral(
            "SELECT count(*),coalesce(sum(CASE WHEN EXISTS(SELECT 1 FROM json_each(:terms) j "
            "WHERE instr(topic,j.value)>0 OR instr(quote,j.value)>0 OR instr(understanding,j.value)>0) "
            "THEN 1 ELSE 0 END),0) FROM (SELECT r.matter,r.topic,r.quote,r.understanding,"
            "row_number() OVER(PARTITION BY r.matter ORDER BY r.version DESC) pos "
            "FROM matter_revision r JOIN cognitive_source s ON s.id=r.source "
            "WHERE s.subject=:subject AND (:cross OR (s.channel=:channel AND s.session=:session)) "
            "AND (:heads OR r.matter IN (SELECT value FROM json_each(:matters)))) WHERE pos<=:depth"));
        count.bindValue(QStringLiteral(":terms"),
                        QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(terms)).toJson(QJsonDocument::Compact)));
        count.bindValue(QStringLiteral(":subject"), meta.subject);
        count.bindValue(QStringLiteral(":cross"), !localOnly);
        count.bindValue(QStringLiteral(":channel"), meta.channel);
        count.bindValue(QStringLiteral(":session"), meta.sessionId);
        count.bindValue(QStringLiteral(":heads"), historyOf.isEmpty());
        count.bindValue(QStringLiteral(":depth"), historyOf.isEmpty() ? 1 : 8);
        count.bindValue(QStringLiteral(":matters"),
                        QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(historyOf)).toJson(QJsonDocument::Compact)));
        if (count.exec() && count.next()) {
            candidates = count.value(0).toInt();
            matched = count.value(1).toInt();
        }
        const int selected = int(result.size());
        const bool known = candidates >= 0;
        noteContextShape(QStringLiteral("internal_matters"),
                         QJsonObject{{QStringLiteral("query_path"), QStringLiteral("internal_matters")},
                                     {QStringLiteral("scope"), historyOf.isEmpty()
                                          ? QStringLiteral("heads") : QStringLiteral("history")},
                                     {QStringLiteral("candidate_count"), known ? QJsonValue(candidates) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("matched_count"), matched >= 0 ? QJsonValue(matched) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("selected_count"), selected},
                                     {QStringLiteral("visible_count"), selected},
                                     {QStringLiteral("limit"), 32},
                                     {QStringLiteral("candidates_known"), known},
                                     {QStringLiteral("truncated_known"), known},
                                     {QStringLiteral("truncated"), known ? QJsonValue(candidates > 32) : QJsonValue(QJsonValue::Null)},
                                     {QStringLiteral("relevant_truncated"), known ? QJsonValue(matched > selected) : QJsonValue(QJsonValue::Null)}});
    }
    return result;
}

void MemoryManager::deferObservation(qint64 source, const QString &reason, bool rejected)
{
    // 只有"再试也不会好"的失败才计入死信：网络/存储/证据变化属于可恢复，
    // 不能让一次 5 小时的断网把正在退避的条目永久打成 review_required。
    static const QSet<QString> terminalReasons{
        QStringLiteral("invalid_json"),QStringLiteral("missing_choice"),
        QStringLiteral("missing_content"),QStringLiteral("empty_completed"),
        QStringLiteral("response_truncated"),QStringLiteral("invalid_proposal"),
        QStringLiteral("invalid_change"),QStringLiteral("missing_semantics"),
        QStringLiteral("invalid_semantics"),QStringLiteral("unsupported_time_scope"),
        QStringLiteral("invalid_event_time"),QStringLiteral("base_mismatch")};
    constexpr int kMaximumAttempts = 12;
    const bool countsForDeadLetter = rejected || terminalReasons.contains(reason);
    QSqlQuery q(m_db);
    q.prepare("UPDATE cognitive_source SET attempts=attempts+1,last_error=?,"
              "rejections=rejections+?,"
              "outcome=CASE WHEN (? AND rejections>=2) OR (? AND attempts+1>=?) "
              "THEN 'review_required' END,"
              "due=unixepoch()+min(3600,30*(1<<min(attempts,7))) "
              "WHERE id=? AND outcome IS NULL");
    q.addBindValue(reason);
    q.addBindValue(int(rejected));
    q.addBindValue(int(rejected));
    q.addBindValue(int(countsForDeadLetter));
    q.addBindValue(kMaximumAttempts);
    q.addBindValue(source);
    if (!q.exec()) {
        qWarning() << "[Cognition] retry_schedule_failed source=" << source;
        return;
    }
    QSqlQuery read(m_db);
    read.prepare("SELECT outcome,attempts FROM cognitive_source WHERE id=?");
    read.addBindValue(source);
    if (read.exec() && read.next() && read.value(0).toString()==QStringLiteral("review_required"))
        qWarning() << "[Cognition] dead_letter source=" << source
                   << "attempts=" << read.value(1).toInt() << "last_error=" << reason;
}

QJsonObject MemoryManager::observationQueueStatus() const
{
    QJsonObject result;
    QSqlQuery q(m_db);
    QJsonObject pendingByError, byOutcome;
    int pending = 0;
    if (q.exec("SELECT coalesce(last_error,''),count(*) FROM cognitive_source "
               "WHERE outcome IS NULL GROUP BY 1")) {
        while (q.next()) {
            const auto key = q.value(0).toString().isEmpty() ? QStringLiteral("none") : q.value(0).toString();
            pendingByError[key] = q.value(1).toInt();
            pending += q.value(1).toInt();
        }
    }
    result["pending"] = pending;
    result["pending_by_last_error"] = pendingByError;
    qint64 oldestDue = 0;
    q.prepare("SELECT coalesce(min(due),0) FROM cognitive_source WHERE outcome IS NULL");
    if (q.exec() && q.next()) oldestDue = q.value(0).toLongLong();
    result["oldest_due_epoch"] = oldestDue;
    if (oldestDue > 0) {
        const auto now = QDateTime::currentSecsSinceEpoch();
        result["oldest_due_age_seconds"] = qMax<qint64>(0, now - oldestDue);
    }
    if (q.exec("SELECT outcome,count(*) FROM cognitive_source WHERE outcome IS NOT NULL GROUP BY 1")) {
        while (q.next()) byOutcome[q.value(0).toString()] = q.value(1).toInt();
    }
    result["by_outcome"] = byOutcome;
    return result;
}

bool MemoryManager::commitObservation(qint64 source, const QJsonObject &proposal, QString *failure,
                                      const QJsonArray &historyEvidence, QJsonObject *conflict)
{
    if (conflict) *conflict = {};
    if (failure) *failure = QStringLiteral("invalid_proposal");
    const QString outcome = proposal["outcome"].toString();
    const auto changes = proposal["changes"].toArray();
    if ((outcome != "updated" && outcome != "no_change" && outcome != "needs_evidence")
        || !proposal["changes"].isArray() || (outcome == "updated") != !changes.isEmpty()
        || changes.size() > 8)
        return false;

    if (!m_db.transaction()) {
        if (failure) *failure = QStringLiteral("storage_error");
        return false;
    }
    // P0-B.2 任务 A：时间字段组合观测。只在事务外写审计（回滚之后 / 提交之后），
    // 且审计失败只告警，绝不影响提交结果。只记 id、枚举、长度、布尔值，不记原文。
    const auto auditTimeShape = [this, source, &proposal, &changes](bool committed, const QString &reason) {
        QJsonArray rows;
        for (int i = 0; i < int(changes.size()); ++i) {
            const auto change = changes.at(i).toObject();
            const QString eventTime = change[QStringLiteral("event_time")].toString().trimmed();
            const QJsonObject semantics = change[QStringLiteral("semantics")].toObject();
            const QString expression = semantics[QStringLiteral("time_expression")].toString().trimmed();
            QString shape;
            if (!eventTime.isEmpty() && !expression.isEmpty())
                shape = eventTime == expression ? QStringLiteral("both_equal") : QStringLiteral("both_differ");
            else if (!eventTime.isEmpty()) shape = QStringLiteral("event_only");
            else if (!expression.isEmpty()) shape = QStringLiteral("expression_only");
            else shape = QStringLiteral("both_empty");
            const QString matter = change[QStringLiteral("matter")].toString().trimmed();
            rows.append(QJsonObject{
                {QStringLiteral("source_id"), source},
                {QStringLiteral("matter"), matter.isEmpty()
                     ? QStringLiteral("m%1.%2").arg(source).arg(i) : matter},
                {QStringLiteral("matter_new"), matter.isEmpty()},
                {QStringLiteral("change_index"), i},
                {QStringLiteral("time_field_shape"), shape},
                {QStringLiteral("event_time_len"), int(eventTime.size())},
                {QStringLiteral("expression_len"), int(expression.size())},
                {QStringLiteral("has_time_anchor"), !semantics[QStringLiteral("time_anchor")].toString().isEmpty()},
                {QStringLiteral("has_semantics"), !semantics.isEmpty()},
                {QStringLiteral("lifecycle"), semantics[QStringLiteral("lifecycle")].toString()},
                {QStringLiteral("certainty"), semantics[QStringLiteral("certainty")].toString()},
                {QStringLiteral("outcome"), committed ? proposal[QStringLiteral("outcome")].toString() : reason},
                {QStringLiteral("reject_reason"), committed ? QJsonValue(QJsonValue::Null) : QJsonValue(reason)}});
        }
        QSqlQuery audit(m_db);
        audit.prepare(QStringLiteral("INSERT INTO cognitive_audit(recorded,kind,run,source,data) "
                                     "VALUES(datetime('now'),'commit_shape','',?,?)"));
        audit.addBindValue(source);
        audit.addBindValue(QString::fromUtf8(
            QJsonDocument(QJsonObject{{QStringLiteral("changes"), rows}}).toJson(QJsonDocument::Compact)));
        if (!audit.exec())
            qWarning() << "[Memory] commit_shape_audit_failed" << audit.lastError().text();
    };
    auto abort = [this, failure, &auditTimeShape](const QString &reason) {
        if (failure) *failure = reason;
        m_db.rollback();
        auditTimeShape(false, reason);
        return false;
    };
    QSqlQuery q(m_db);
    q.prepare("SELECT input,subject,reported FROM cognitive_source WHERE id=? AND outcome IS NULL");
    q.addBindValue(source);
    if (!q.exec()) return abort("storage_error");
    if (!q.next()) return abort("source_unavailable");
    const QString input = q.value(0).toString();
    const QString subject = q.value(1).toString();
    const QString reported = q.value(2).toString();
    q.finish();
    static const QSet<QString> statuses{"confirmed","tentative","disputed","unconfirmed","cancelled","ended"};
    static const QSet<QString> kinds{"self_report","reported","inference"};
    for (qsizetype i=0; i<changes.size(); ++i) {
        const auto change = changes[i].toObject();
        QString matter = change["matter"].toString();
        const qint64 version = change["version"].toInteger(-1);
        const QString topic = change["topic"].toString().trimmed();
        const QString quote = change["quote"].toString().trimmed();
        QString status = change["status"].toString();
        const QString kind = change["kind"].toString();
        if (change.contains("event_time") && !change["event_time"].isString()
            && !change["event_time"].isNull()) return abort("invalid_event_time");
        const QString time = change["event_time"].toString().trimmed();
        const auto understanding = change["understanding"].toString().trimmed();
        if (proposal["semantics_version"].toInt() == 1 && !change.contains("semantics"))
            return abort("missing_semantics");
        if (change.contains("semantics")) {
            if (!change["semantics"].isObject() || !MatterSemantics::valid(change["semantics"].toObject()))
                return abort("invalid_semantics");
            status = MatterSemantics::compatibilityStatus(change["semantics"].toObject());
        }
        if (understanding.isEmpty() || understanding.size()>512 || !change["matter"].isString() || version < 0 || topic.isEmpty() || topic.size()>96
            || quote.isEmpty() || quote.size()>512 || !input.contains(quote)
            || !statuses.contains(status) || !kinds.contains(kind))
            return abort("invalid_change");
        if (time.size()>128 || (!time.isEmpty() && !input.contains(time)))
            return abort("invalid_event_time");
        QJsonObject priorSemantics;
        QString priorTime, priorReported;
        if (matter.isEmpty()) {
            if (version != 0) return abort("invalid_change");
            matter = QStringLiteral("m%1.%2").arg(source).arg(i);
        } else {
            q.prepare("SELECT version,s.subject,s.id,r.semantics,r.event_time,s.reported FROM matter_revision r JOIN cognitive_source s ON s.id=r.source "
                      "WHERE r.matter=? ORDER BY version DESC LIMIT 1");
            q.addBindValue(matter);
            if (!q.exec()) return abort("storage_error");
            const bool found = q.next();
            QString mismatch;
            if (!found) mismatch = "missing_matter";
            else if (q.value(1).toString()!=subject) mismatch = "subject_mismatch";
            else if (q.value(0).toLongLong()!=version) mismatch = "version_mismatch";
            else if (q.value(2).toLongLong()>=source) mismatch = "source_order";
            if (!mismatch.isEmpty()) {
                if (conflict) *conflict = {{"change_index",i},{"matter",matter},{"expected_version",version},
                    {"actual_version",found ? QJsonValue(q.value(0).toLongLong()) : QJsonValue::Null},
                    {"reason",mismatch}};
                return abort("base_mismatch");
            }
            priorSemantics = QJsonDocument::fromJson(q.value(3).toByteArray()).object();
            priorTime = q.value(4).toString();
            priorReported = q.value(5).toString();
            q.finish();
        }
        QJsonObject semantics = change["semantics"].toObject();
        if (!semantics.isEmpty()) {
            const auto expression = semantics["time_expression"].toString().trimmed();
            semantics["time_expression"] = expression;
            QString anchor;
            if (!expression.isEmpty()) {
                if (input.contains(expression)) anchor = reported;
                else if (expression == priorSemantics["time_expression"].toString())
                    anchor = priorSemantics["time_anchor"].toString();
                else if (expression == priorTime) anchor = priorReported;
                else {
                    q.prepare("SELECT s.reported FROM matter_revision r JOIN cognitive_source s ON s.id=r.source "
                              "WHERE r.matter=? AND r.event_time=? ORDER BY r.version DESC LIMIT 1");
                    q.addBindValue(matter);
                    q.addBindValue(expression);
                    if (!q.exec()) return abort("storage_error");
                    if (!q.next()) return abort("unsupported_time_scope");
                    anchor = q.value(0).toString();
                    q.finish();
                }
            }
            // Preserve both supported expressions. A mismatch is not permission
            // to choose a date or to reject an otherwise valid revision.
            if (!time.isEmpty() && !expression.isEmpty() && time!=expression)
                semantics["expression_conflict"] = true;
            semantics["time_anchor"] = anchor;
            semantics["legacy"] = false;
        }
        q.prepare("INSERT INTO matter_revision(matter,version,source,topic,status,quote,kind,event_time,understanding,semantics) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?)");
        for (const QVariant &value : QVariantList{matter,source,source,topic,status,quote,kind,time,understanding})
            q.addBindValue(value);
        q.addBindValue(semantics.isEmpty() ? QVariant() :
            QVariant(QString::fromUtf8(QJsonDocument(semantics).toJson(QJsonDocument::Compact))));
        if (!q.exec()) return abort("storage_error");
    }
    for (const auto &item : historyEvidence) {
        const auto report = item.toObject();
        q.prepare("INSERT INTO observation_history(source,turn) SELECT ?,id FROM chat_history "
                  "WHERE id=? AND subject=? AND sensitive=0 AND instr(user_input,?)=1");
        q.addBindValue(source);
        q.addBindValue(report["turn"].toInteger());
        q.addBindValue(subject);
        q.addBindValue(report["text"].toString());
        if (!q.exec()) return abort("storage_error");
        if (q.numRowsAffected()!=1) return abort("evidence_changed");
    }
    q.prepare("UPDATE cognitive_source SET outcome=?,last_error=NULL,input=CASE WHEN ?='no_change' "
              // Private reviews recheck event identity and exact text at commit.
              "AND NOT EXISTS(SELECT 1 FROM chat_history h WHERE h.cognitive_event=cognitive_source.event "
              "AND h.subject='user' AND h.subject=cognitive_source.subject AND h.channel=cognitive_source.channel "
              "AND h.session_id=cognitive_source.session AND h.user_input=cognitive_source.input "
              "AND h.sensitive=0 AND h.turn_kind='reply' AND h.channel IN ('pet','qq_private')) "
              "AND NOT EXISTS(SELECT 1 FROM observation_history WHERE source=cognitive_source.id) THEN '' ELSE input END WHERE id=? AND outcome IS NULL");
    q.addBindValue(outcome);
    q.addBindValue(outcome);
    q.addBindValue(source);
    if (!q.exec() || q.numRowsAffected()!=1 || !m_db.commit()) return abort("storage_error");
    auditTimeShape(true, QString());
    if (outcome == "updated") emit understandingChanged();
    return true;
}

// P0-B.2 任务 B：上下文形状统计（只读、仅计数与布尔，不含任何原始文本）。
void MemoryManager::noteContextShape(const QString &path, const QJsonObject &shape) const
{
    // 语义：覆盖该路径上一次的记录（last-writer-wins）。加锁只保证不撕裂内存，
    // 不保证"读到的就是本线程刚写的那一次"——需要关联轮次时必须另外带 run。
    QJsonObject observed = shape;
    {
        QMutexLocker locker(&m_contextShapeLock);
        observed.insert(QStringLiteral("sequence"), ++m_contextShapeSeq);
        observed.insert(QStringLiteral("observed_at_utc"),
                        QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        m_contextShape.insert(path, observed);
    }
    qInfo().noquote() << "[Cognition] context_shape"
                      << QString::fromUtf8(QJsonDocument(observed).toJson(QJsonDocument::Compact));
}

QJsonObject MemoryManager::contextShape(const QString &path) const
{
    // 读也必须持锁：否则与 noteContextShape() 的 insert 并发时可能读到半写入的 QHash。
    QMutexLocker locker(&m_contextShapeLock);
    return m_contextShape.value(path);
}
