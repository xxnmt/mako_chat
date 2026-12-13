#include "cognitivecontext.h"
#include "historyprojection.h"
#include "projectiontext.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <algorithm>

// ===== R12-3a 第二切片：实际模型输入投影 =====

QJsonObject CognitiveProjectionStats::toJson() const
{
    QJsonObject kept;
    for (auto it = domainKept.constBegin(); it != domainKept.constEnd(); ++it)
        kept.insert(it.key(), it.value());
    return QJsonObject{
        {QStringLiteral("actual_mode"), actualMode},
        {QStringLiteral("entry"), entry},
        {QStringLiteral("baseline_chars"), baselineChars},
        {QStringLiteral("baseline_bytes"), baselineBytes},
        {QStringLiteral("input_chars"), inputChars},
        {QStringLiteral("input_bytes"), inputBytes},
        {QStringLiteral("saved_chars"), savedChars},
        {QStringLiteral("saved_bytes"), savedBytes},
        {QStringLiteral("time_contract_chars"), timeContractChars},
        {QStringLiteral("prompt_tokens"), promptTokens},
        {QStringLiteral("duplicate_evidence_count"), duplicateEvidenceCount},
        {QStringLiteral("refs_emitted"), refsEmitted},
        {QStringLiteral("refs_resolved"), refsResolved},
        {QStringLiteral("refs_unresolved"), refsUnresolved},
        {QStringLiteral("a_refs_total"), aRefsTotal},
        {QStringLiteral("a_refs_resolved"), aRefsResolved},
        {QStringLiteral("b_refs_total"), bRefsTotal},
        {QStringLiteral("b_refs_visible"), bRefsVisible},
        {QStringLiteral("b_refs_invalid"), bRefsInvalid},
        {QStringLiteral("c_rows_total"), cRowsTotal},
        {QStringLiteral("c_rows_structured"), cRowsStructured},          // legacy 口径：authority + at
        {QStringLiteral("c_rows_structured_v2"), cRowsStructuredV2},      // 新契约：authority + event_time_status
        {QStringLiteral("time_semantics_structured"), timeSemanticsStructured},
        {QStringLiteral("time_semantics_legacy_incomplete"), timeSemanticsLegacyIncomplete},
        {QStringLiteral("d_refs_total"), dRefsTotal},
        {QStringLiteral("d_refs_authorized"), dRefsAuthorized},
        {QStringLiteral("unique_evidence_count"), uniqueEvidenceCount},
        {QStringLiteral("ref_occurrences"), refOccurrences},
        {QStringLiteral("domain_rows"), domainRows},
        {QStringLiteral("full_rows"), fullRows},
        {QStringLiteral("dedup_rows"), dedupRows},
        {QStringLiteral("truncated_rows"), truncatedRows},
        {QStringLiteral("budget_omitted_rows"), budgetOmittedRows},
        {QStringLiteral("dedup_saved_chars"), dedupSavedChars},
        {QStringLiteral("budget_omitted_chars"), budgetOmittedChars},
        {QStringLiteral("truncated_chars"), truncatedChars},
        {QStringLiteral("refs_body_visible"), bRefsVisible},
        {QStringLiteral("refs_structured_visible"), cRowsStructured},
        {QStringLiteral("refs_authorized"), dRefsAuthorized},
        {QStringLiteral("privacy_filtered"), privacyFiltered},
        {QStringLiteral("privacy_leaks"), privacyLeaks},
        {QStringLiteral("build_ms"), double(buildMs)},
        {QStringLiteral("model_requests"), modelRequests},
        {QStringLiteral("snapshot_budget_bytes"), snapshotBudgetBytes},
        {QStringLiteral("snapshot_budget_trimmed"), snapshotBudgetTrimmed},
        {QStringLiteral("trimmed_domains"), QJsonArray::fromStringList(trimmedDomains)},
        {QStringLiteral("overflow_domains"), QJsonArray::fromStringList(overflowDomains)},
        {QStringLiteral("truncated_domains"), QJsonArray::fromStringList(truncatedDomains)},
        {QStringLiteral("truncation_order"), QJsonArray::fromStringList(truncationOrder)},
        {QStringLiteral("domain_kept"), kept}};
}

QJsonObject CognitiveProjection::toJson() const
{
    return QJsonObject{{QStringLiteral("snapshot"), snapshotJson},
                       {QStringLiteral("private_evidence_items"), privateEvidenceItems},
                       {QStringLiteral("receipts"), receipts},
                       {QStringLiteral("unified_time_block"), unifiedTimeBlock},
                       {QStringLiteral("stats"), stats.toJson()}};
}

namespace {

using ProjectionText::truncateText;
using ProjectionText::projectionIso;


// P0-A 时间契约：事件时间、报告时间、生效时间、记录时间各自独立。
// `at` 仅作为兼容位，且只允许表达"事件发生时间"；事件时间未知时不得回退到 reported_at。
const QStringList &eventTimeStatuses()
{
    static const QStringList statuses{QStringLiteral("unknown"), QStringLiteral("parsed"),
                                      QStringLiteral("approximate"), QStringLiteral("disputed")};
    return statuses;
}

bool isEventTimeStatusValid(const QString &status)
{
    return eventTimeStatuses().contains(status);
}

// P0-A 只产出 unknown / parsed；approximate / disputed 由后续阶段（P0-C）引入。
QString eventTimeStatusOf(const CognitiveEvidence &evidence)
{
    if (evidence.time.eventAtUtc.isValid() && !evidence.time.eventTimeUnknown)
        return QStringLiteral("parsed");
    return QStringLiteral("unknown");
}

QString eventTimeIsoOf(const CognitiveEvidence &evidence)
{
    if (evidence.time.eventAtUtc.isValid() && !evidence.time.eventTimeUnknown)
        return projectionIso(evidence.time.eventAtUtc);
    return QString();
}

// 统一规范化：先剥离任何既有时间字段（来源不明的旧值一律不保留），再按契约写入。
// 注意：这里清理的不只是 `at`，还包括 reported_at / effective_at / recorded_at /
// time_expression_unanchored —— 否则旧行里的陈旧时间会与"当前证据没有提供该时间"并存。
void applyTimeContract(QJsonObject &row, const CognitiveEvidence &evidence)
{
    for (const QString &key : {QStringLiteral("at"), QStringLiteral("reported_at"),
                               QStringLiteral("effective_at"), QStringLiteral("recorded_at"),
                               QStringLiteral("time_expression_unanchored"),
                               QStringLiteral("event_time"), QStringLiteral("event_time_status")}) {
        row.remove(key);
    }
    const QString status = eventTimeStatusOf(evidence);
    const QString eventIso = eventTimeIsoOf(evidence);
    row.insert(QStringLiteral("event_time"),
               eventIso.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(eventIso));
    row.insert(QStringLiteral("event_time_status"), status);
    row.remove("event_clock");
    if (!evidence.time.eventClock.isEmpty()) row["event_clock"] = evidence.time.eventClock;
    if (!eventIso.isEmpty())
        row.insert(QStringLiteral("at"), eventIso);   // 兼容位：只代表事件时间
    if (evidence.time.reportedAtUtc.isValid())
        row.insert(QStringLiteral("reported_at"), projectionIso(evidence.time.reportedAtUtc));
    if (evidence.time.effectiveAtUtc.isValid())
        row.insert(QStringLiteral("effective_at"), projectionIso(evidence.time.effectiveAtUtc));
    if (evidence.time.recordedAtUtc.isValid())
        row.insert(QStringLiteral("recorded_at"), projectionIso(evidence.time.recordedAtUtc));
    if (evidence.time.relativeExpressionUnanchored)
        row.insert(QStringLiteral("time_expression_unanchored"), true);
}

// 时间字段组合是否符合新契约（不看正文，只看时间字段之间的关系）。
bool rowMeetsTimeContract(const QJsonObject &row)
{
    const QString status = row.value(QStringLiteral("event_time_status")).toString();
    if (!isEventTimeStatusValid(status)) return false;
    const bool hasAt = row.contains(QStringLiteral("at"));
    const bool hasEvent = row.contains(QStringLiteral("event_time"))
        && !row.value(QStringLiteral("event_time")).isNull();
    if (status == QStringLiteral("unknown")) return !hasAt && !hasEvent;
    if (!hasEvent) return false;
    const QString eventIso = row.value(QStringLiteral("event_time")).toString();
    if (hasAt && row.value(QStringLiteral("at")).toString() != eventIso) return false;
    if (row.contains(QStringLiteral("reported_at"))
        && row.value(QStringLiteral("reported_at")).toString() == eventIso
        && status == QStringLiteral("unknown")) return false;
    return true;
}

// 旧口径残留：未知事件时间仍带 at，或 at 与 event_time 不一致（回退语义泄漏）。
// 只判"带时间字段"的行；与时间无关的域（motivations/commitments/activities 等）不参与。
bool rowHasLegacyTimeLeak(const QJsonObject &row)
{
    const bool hasStatus = row.contains(QStringLiteral("event_time_status"));
    const bool hasAt = row.contains(QStringLiteral("at"));
    if (!hasStatus && !hasAt) return false;
    if (!hasStatus) return true;
    const QString status = row.value(QStringLiteral("event_time_status")).toString();
    if (!isEventTimeStatusValid(status)) return true;
    if (status == QStringLiteral("unknown") && hasAt) return true;
    if (hasAt && row.contains(QStringLiteral("event_time"))
        && row.value(QStringLiteral("at")).toString() != row.value(QStringLiteral("event_time")).toString())
        return true;
    return false;
}

// R12-3b：领域结构化投影。统一身份不等于统一形状：每个域按旧协议字段输出，
// 去重只作用于“重复正文”，状态/版本/时间/成果等业务字段仍保留。
QJsonObject projectionDomainBase(const CognitiveEvidence &evidence, const QString &domain)
{
    const QString purpose = QStringLiteral("snapshot:") + domain;
    QJsonObject row = evidence.structuredFor(purpose);
    if (row.isEmpty()) row = evidence.structuredFor(evidence.purpose);
    if (row.isEmpty()) row = evidence.structuredFor(QStringLiteral("private_evidence"));
    if (row.isEmpty()) row = evidence.structuredFor(QStringLiteral("retrieval"));
    if (row.isEmpty()) {
        row.insert(QStringLiteral("ref"), evidence.identity.displayRef());
        row.insert(QStringLiteral("authority"), evidenceAuthorityName(evidence.authority));
        if (!evidence.text.isEmpty()) row.insert(QStringLiteral("text"), evidence.text);
    }
    const QString ref = evidence.identity.displayRef();
    if (!row.contains(QStringLiteral("ref"))) row.insert(QStringLiteral("ref"), ref);
    if (evidence.identity.version > 0 && !row.contains(QStringLiteral("version")))
        row.insert(QStringLiteral("version"), evidence.identity.version);
    // P0-A：无论行来自 structuredFor 还是兜底构造，时间字段一律按统一契约重写，
    // 避免旧行里来源不明的 `at` 把报告时间当成事件时间继续往下传。
    applyTimeContract(row, evidence);
    return row;
}

QJsonObject projectionFullRow(const CognitiveEvidence &evidence, const QString &domain, int textCap)
{
    QJsonObject row = projectionDomainBase(evidence, domain);
    if (domain == QStringLiteral("observations") || domain == QStringLiteral("self_expressions")
        || domain == QStringLiteral("inferences")) {
        const QString text = textCap > 0 ? truncateText(evidence.text, textCap) : evidence.text;
        row.insert(QStringLiteral("text"), text);
        row.insert(QStringLiteral("authority"), evidenceAuthorityName(evidence.authority));
        // 时间字段已由 projectionDomainBase() 按契约统一写入，此处不再插入 `at`。
    } else if (domain == QStringLiteral("motivations")) {
        if (evidence.identity.version > 0) row.insert(QStringLiteral("version"), evidence.identity.version);
        if (!row.contains(QStringLiteral("summary")))
            row.insert(QStringLiteral("summary"), truncateText(evidence.text, textCap));
        if (!row.contains(QStringLiteral("kind")))
            row.insert(QStringLiteral("kind"), evidenceKindName(evidence.kind));
    } else if (domain == QStringLiteral("commitments")) {
        if (!row.contains(QStringLiteral("message")))
            row.insert(QStringLiteral("message"), truncateText(evidence.text, textCap));
        if (!row.contains(QStringLiteral("state")))
            row.insert(QStringLiteral("state"), evidence.sourceState);
    } else {
        // activities / recent_activity_results / internal_wakes：保留旧领域行字段；
        // 只对超长自由文本做上限，避免单条吃掉预算（旧快照由预算整条裁剪）。
        const QStringList longKeys{QStringLiteral("text"), QStringLiteral("summary"),
                                   QStringLiteral("draft"), QStringLiteral("progress"),
                                   QStringLiteral("next_step"), QStringLiteral("reflection"),
                                   QStringLiteral("note")};
        for (const QString &key : longKeys) {
            if (row.value(key).isString() && textCap > 0
                && row.value(key).toString().size() > textCap) {
                row.insert(key, truncateText(row.value(key).toString(), textCap));
            }
        }
        if (!row.contains(QStringLiteral("text")) && !evidence.text.isEmpty()
            && domain == QStringLiteral("internal_wakes")) {
            row.insert(QStringLiteral("summary"), truncateText(evidence.text, textCap));
        }
    }
    return row;
}

QJsonObject projectionRefOnlyRow(const CognitiveEvidence &evidence, const QString &domain,
                                 const QString &note, bool *structuredKept)
{
    QJsonObject row = projectionDomainBase(evidence, domain);
    bool kept = false;
    if (domain == QStringLiteral("observations") || domain == QStringLiteral("self_expressions")
        || domain == QStringLiteral("inferences")) {
        // 观察/表达/认识去重后仍保留来源、主体、时间与权威性，只去掉重复正文。
        row.remove(QStringLiteral("text"));
        if (!row.contains(QStringLiteral("authority")))
            row.insert(QStringLiteral("authority"), evidenceAuthorityName(evidence.authority));
        // P0-A：kept 判据改为「authority + 合法 event_time_status」。
        // unknown 是合法状态：事件时间未知不代表证据引用无效，去重行仍必须保留。
        kept = row.contains(QStringLiteral("authority"))
            && isEventTimeStatusValid(row.value(QStringLiteral("event_time_status")).toString());
    } else if (domain == QStringLiteral("motivations")) {
        row.remove(QStringLiteral("summary"));
        kept = row.contains(QStringLiteral("kind")) && row.contains(QStringLiteral("version"));
    } else if (domain == QStringLiteral("commitments")) {
        // 委托：状态/到期/有效期是行动依据，必须保留；只去掉重复正文。
        row.remove(QStringLiteral("message"));
        kept = row.contains(QStringLiteral("state")) && row.contains(QStringLiteral("due_at"));
    } else if (domain == QStringLiteral("activities")) {
        // 活动：正文（draft/progress/next_step）由活动消息/thread 携带；状态、目标、成果版本保留。
        for (const auto &key : {QStringLiteral("draft"), QStringLiteral("progress"),
                                QStringLiteral("next_step"), QStringLiteral("reflection"),
                                QStringLiteral("paused_reason"), QStringLiteral("deferred_reason"),
                                QStringLiteral("text"), QStringLiteral("summary")}) {
            row.remove(key);
        }
        kept = row.contains(QStringLiteral("version"))
            && (row.contains(QStringLiteral("status")) || row.contains(QStringLiteral("goal")));
    } else if (domain == QStringLiteral("recent_activity_results")) {
        for (const auto &key : {QStringLiteral("title"), QStringLiteral("summary"),
                                QStringLiteral("text")}) {
            row.remove(key);
        }
        kept = row.contains(QStringLiteral("artifact_ref"))
            || row.contains(QStringLiteral("version"));
    } else if (domain == QStringLiteral("internal_wakes")) {
        for (const auto &key : {QStringLiteral("note"), QStringLiteral("summary"),
                                QStringLiteral("text")}) {
            row.remove(key);
        }
        kept = row.contains(QStringLiteral("ref"));
    }
    row.insert(QStringLiteral("dedup"), true);
    row.insert(QStringLiteral("duplicate_note"),
               note.isEmpty()
                   ? QStringLiteral("同一证据已在更原始的资料中完整给出；正文不重复，业务状态保留")
                   : note);
    if (structuredKept) *structuredKept = kept;
    return row;
}

int projectionDomainCap(const QString &domain)
{
    if (domain == QStringLiteral("commitments")) return 120;
    if (domain == QStringLiteral("activities")) return 400;
    if (domain == QStringLiteral("recent_activity_results")) return 240;
    return 160;
}

} // namespace

CognitiveProjection projectModelInput(const CognitiveContext &context,
                                      const CognitiveProjectionOptions &options)
{
    QElapsedTimer timer;
    timer.start();
    CognitiveProjection projection;
    projection.stats.actualMode = true;
    projection.stats.entry = options.entry;
    projection.stats.snapshotBudgetBytes = options.snapshotBudgetBytes;

    // 已由更原始/更权威消息完整序列化的身份：任何位置再次出现时只给引用。
    QHash<QString, QString> privateFullSources; // 本投影中私密证据完整行承载的身份
    int duplicateCount = 0;
    for (const auto &evidence : context.evidence) {
        QSet<QString> modules;
        for (const QString &usage : evidence.usages)
            modules.insert(usage.section(QLatin1Char(':'), 0, 0));
        if (modules.size() >= 2) ++duplicateCount;
    }
    projection.stats.duplicateEvidenceCount = duplicateCount;

    // 1) 跨渠道私密证据先投影：它通常携带检索到的完整原文（比快照 160 字更完整），
    //    因此作为“第二权威”在快照之前占用完整文本；历史/最近群消息已在 alreadySerialized 中。
    //    只有该入口确实会注入“跨渠道记忆资料”块时，才允许把这些证据当成已可见。
    if (options.privateEvidenceInjected) {
        for (const auto &evidence : context.evidence) {
            bool relevant = false;
            for (const QString &purpose : evidence.purposes) {
                if (purpose.startsWith(QStringLiteral("private_evidence:"))
                    || purpose.startsWith(QStringLiteral("retrieval:"))) {
                    relevant = true;
                    break;
                }
            }
            for (const QString &usage : evidence.usages) {
                if (usage.startsWith(QStringLiteral("private_evidence:"))
                    || usage.startsWith(QStringLiteral("retrieval:"))) {
                    relevant = true;
                    break;
                }
            }
            if (!relevant) continue;
            const QString handle = evidence.modelHandles.isEmpty()
                ? evidence.identity.displayRef() : evidence.modelHandles.first();
            QJsonObject item = evidence.structuredFor(QStringLiteral("private_evidence"));
            if (item.isEmpty()) item = evidence.structuredFor(QStringLiteral("retrieval"));
            if (item.isEmpty()) {
                item = QJsonObject{{QStringLiteral("source_type"), evidence.identity.sourceKind},
                                   {QStringLiteral("authority"), evidenceAuthorityName(evidence.authority)}};
                if (!evidence.channel.isEmpty()) item.insert(QStringLiteral("channel"), evidence.channel);
                if (!evidence.sessionId.isEmpty()) item.insert(QStringLiteral("session"), evidence.sessionId);
            }
            // P0-A：私密证据行同样走统一时间契约（移除旧的 time 单字段写法）。
            item.remove(QStringLiteral("time"));
            applyTimeContract(item, evidence);
            item.insert(QStringLiteral("id"), handle);
            item.insert(QStringLiteral("ref"), evidence.identity.displayRef());
            item.insert(QStringLiteral("source_kind"), evidence.identity.sourceKind);
            const QString stableKey = evidence.identity.stableKey();
            const QString dedupSource = options.serializedSource(evidence);
            if (!dedupSource.isEmpty()) {
                // 去重：只有服务端记录了“正文在最终输入中的实际来源”才允许；
                // 只去重复正文，保留来源/时间/说话人/可见性等必要字段。
                for (const auto &key : {QStringLiteral("text"), QStringLiteral("content"),
                                        QStringLiteral("message")}) {
                    item.remove(key);
                }
                item.insert(QStringLiteral("dedup"), true);
                item.insert(QStringLiteral("dedup_source"), dedupSource);
                item.insert(QStringLiteral("duplicate_note"),
                            QStringLiteral("同一证据已在短期历史/当前输入中完整给出，这里只引用"));
                projection.refOnlyKeys.append(stableKey);
                projection.dedupSources.insert(stableKey, dedupSource);
                if (item.contains(QStringLiteral("source_ref"))
                    || item.contains(QStringLiteral("id"))) {
                    projection.structuredRefOnlyKeys.append(stableKey);
                }
                ++projection.stats.dedupRows;
                projection.stats.dedupSavedChars += evidence.text.size();
            } else {
                item.insert(QStringLiteral("text"), truncateText(evidence.text, 400));
                if (item.value(QStringLiteral("text")).toString() == evidence.text)
                    privateFullSources.insert(stableKey, QStringLiteral("private_evidence"));
                projection.fullKeys.append(stableKey);
                ++projection.stats.fullRows;
            }
            if (!evidence.identity.stable) item.insert(QStringLiteral("run_scoped"), true);
            projection.privateEvidenceItems.append(item);
        }
    }

    // 2) 快照投影：按领域旧形状输出；完整文本/仅引用二选一；预算仍为 snapshot_budget_bytes。
    const QStringList domainOrder = projectionDomainPriority(options.entry, options.reviewKind);
    QHash<QString, QJsonArray> domains;
    for (const QString &domain : domainOrder) domains.insert(domain, QJsonArray{});
    for (const auto &evidence : context.evidence) {
        for (const QString &purpose : evidence.purposes) {
            if (!purpose.startsWith(QStringLiteral("snapshot:"))) continue;
            const QString domain = purpose.mid(int(QStringLiteral("snapshot:").size()));
            if (!domains.contains(domain)) continue;
            QJsonArray rows = domains.value(domain);
            if (rows.size() >= 8) break;
            const QString stableKey = evidence.identity.stableKey();
            QString dedupSource = options.serializedSource(evidence);
            if (dedupSource.isEmpty()) dedupSource = privateFullSources.value(stableKey);
            if (!dedupSource.isEmpty()) {
                bool structuredKept = false;
                QJsonObject row = projectionRefOnlyRow(evidence, domain, QString(), &structuredKept);
                row.insert(QStringLiteral("dedup_source"), dedupSource);
                rows.append(row);
                projection.refOnlyKeys.append(stableKey);
                projection.dedupSources.insert(stableKey, dedupSource);
                if (structuredKept) projection.structuredRefOnlyKeys.append(stableKey);
                ++projection.stats.dedupRows;
                projection.stats.dedupSavedChars += evidence.text.size();
            } else {
                const QJsonObject row = projectionFullRow(evidence, domain,
                                                          projectionDomainCap(domain));
                rows.append(row);
                projection.fullKeys.append(stableKey);
                ++projection.stats.fullRows;
                projection.stats.domainKept[domain] += 1;
            }
            domains.insert(domain, rows);
        }
    }

    // 3) 真实执行回执：只读、有界；没有该消息块时不伪装成已注入。
    if (options.receiptsInjected) {
        for (const auto &evidence : context.evidence) {
            if (!evidence.purposes.contains(QStringLiteral("execution_receipt"))
                && evidence.purpose != QStringLiteral("execution_receipt")) {
                continue;
            }
            QJsonObject row = evidence.structuredFor(QStringLiteral("execution_receipt"));
            if (row.isEmpty()) {
                row = QJsonObject{{QStringLiteral("ref"), evidence.identity.displayRef()},
                                  {QStringLiteral("outcome"), evidence.text}};
            }
            if (projection.receipts.size() < 6) projection.receipts.append(row);
        }
    }

    QJsonObject snapshot;
    for (const QString &domain : domainOrder) snapshot.insert(domain, domains.value(domain));
    snapshot.insert(QStringLiteral("policy_view"),
                    QJsonObject{{QStringLiteral("entry"), options.entry},
                                {QStringLiteral("review_kind"), options.reviewKind},
                                {QStringLiteral("owner_private"), options.ownerPrivate},
                                {QStringLiteral("blind_zone"), context.scene.blindZone},
                                {QStringLiteral("channel"), context.scene.channel},
                                {QStringLiteral("session"), context.scene.sessionId},
                                {QStringLiteral("rule"),
                                 QStringLiteral("只读资料；去重项只给 ref，正文在更原始资料中；"
                                                "各领域保留必要状态字段")}});
    // R12-3b-final：预算裁剪不得把“唯一正文”降级成虚假 dedup。
    // 顺序：先截断低优先域的正文（保留结构化状态）→ 仍超预算才整条省略并显式报告。
    QStringList lowToHigh = domainOrder;
    std::reverse(lowToHigh.begin(), lowToHigh.end());
    auto snapshotBytes = [&snapshot]() {
        return QJsonDocument(snapshot).toJson(QJsonDocument::Compact).size();
    };
    const QStringList bodyFields{QStringLiteral("text"), QStringLiteral("summary"),
                                 QStringLiteral("message"), QStringLiteral("draft"),
                                 QStringLiteral("progress"), QStringLiteral("next_step"),
                                 QStringLiteral("note")};
    const auto rowBodyChars = [&bodyFields](const QJsonObject &row) {
        int total = 0;
        for (const QString &key : bodyFields) total += row.value(key).toString().size();
        return total;
    };
    const auto truncateRowBody = [&bodyFields, &rowBodyChars](QJsonObject &row, int target) {
        const int before = rowBodyChars(row);
        for (const QString &key : bodyFields) {
            const QString value = row.value(key).toString();
            if (value.size() <= target) continue;
            row.insert(key, truncateText(value, target));
            row.insert(QStringLiteral("truncated"), true);
        }
        // 预算循环以实际缩短量为进度依据。不能把“目标长度”误当成最终长度，
        // 否则目标处恰好带省略号时会出现 removed>0 但序列化大小不变，导致主线程死循环。
        return before - rowBodyChars(row);
    };
    const auto findByDisplayRef = [&context](const QString &ref) -> const CognitiveEvidence * {
        for (const auto &evidence : context.evidence) {
            if (evidence.identity.displayRef() == ref) return &evidence;
        }
        return nullptr;
    };
    while (snapshotBytes() > options.snapshotBudgetBytes) {
        bool changed = false;
        // 1) 缩短低优先域的正文（结构化字段不动），显式记 truncated。
        for (const QString &domain : lowToHigh) {
            QJsonArray rows = snapshot.value(domain).toArray();
            for (int i = int(rows.size()) - 1; i >= 0; --i) {
                QJsonObject row = rows.at(i).toObject();
                if (row.value(QStringLiteral("dedup")).toBool()) continue;
                const int before = rowBodyChars(row);
                if (before <= 60) continue;
                const int target = qMax(40, before / 2);
                QJsonObject shortened = row;
                const int removed = truncateRowBody(shortened, target);
                if (removed <= 0) continue;
                rows.removeAt(i);
                rows.insert(i, shortened);
                snapshot.insert(domain, rows);
                ++projection.stats.truncatedRows;
                projection.stats.truncatedChars += removed;
                if (!projection.stats.truncatedDomains.contains(domain))
                    projection.stats.truncatedDomains.append(domain);
                projection.stats.truncationOrder.append(domain);
                projection.stats.snapshotBudgetTrimmed = true;
                changed = true;
                break;
            }
            if (changed) break;
        }
        if (changed) continue;
        // 优先删去同域较旧的额外记录，单条来源留到各域都只剩一条后再竞争预算。
        const bool hasExtraRows = std::any_of(lowToHigh.cbegin(), lowToHigh.cend(),
            [&snapshot](const QString &domain) { return snapshot.value(domain).toArray().size() > 1; });
        for (const QString &domain : lowToHigh) {
            QJsonArray rows = snapshot.value(domain).toArray();
            if (rows.isEmpty() || (hasExtraRows && rows.size() == 1)) continue;
            const QJsonObject row = rows.last().toObject();
            const bool wasDedup = row.value(QStringLiteral("dedup")).toBool();
            const QString ref = row.value(QStringLiteral("ref")).toString();
            const auto *evidence = findByDisplayRef(ref);
            const QString key = evidence ? evidence->identity.stableKey() : QString();
            const int bodyChars = rowBodyChars(row);
            rows.removeLast();
            snapshot.insert(domain, rows);
            if (wasDedup) {
                if (!key.isEmpty()) {
                    projection.refOnlyKeys.removeAll(key);
                    projection.dedupSources.remove(key);
                    projection.structuredRefOnlyKeys.removeAll(key);
                }
                if (projection.stats.dedupRows > 0) --projection.stats.dedupRows;
                projection.stats.dedupSavedChars =
                    qMax(0, projection.stats.dedupSavedChars - bodyChars);
            } else {
                if (!key.isEmpty()) projection.fullKeys.removeAll(key);
                ++projection.stats.budgetOmittedRows;
                projection.stats.budgetOmittedChars += bodyChars;
                if (projection.stats.domainKept.value(domain) > 0)
                    projection.stats.domainKept[domain] -= 1;
            }
            if (!projection.stats.trimmedDomains.contains(domain))
                projection.stats.trimmedDomains.append(domain);
            if (rows.isEmpty() && !projection.stats.overflowDomains.contains(domain))
                projection.stats.overflowDomains.append(domain);
            projection.stats.snapshotBudgetTrimmed = true;
            changed = true;
            break;
        }
        if (!changed) break;
    }
    projection.snapshotJson = snapshot;

    // 4) 依据最终快照行重算行数/结构化覆盖；fullKeys/refOnlyKeys/domainKept 均为裁剪后结果。
    projection.stats.fullRows = int(projection.fullKeys.size());
    projection.stats.dedupRows = int(projection.refOnlyKeys.size());
    projection.stats.domainRows = int(projection.privateEvidenceItems.size())
        + int(projection.receipts.size());
    QSet<QString> emittedKeys;
    // P0-A：新契约必需字段为 authority + event_time_status；旧的 at 口径仅保留作 legacy 统计。
    const QHash<QString, QStringList> requiredFields{
        {QStringLiteral("observations"), {QStringLiteral("authority"), QStringLiteral("event_time_status")}},
        {QStringLiteral("self_expressions"), {QStringLiteral("authority"), QStringLiteral("event_time_status")}},
        {QStringLiteral("inferences"), {QStringLiteral("authority"), QStringLiteral("event_time_status")}},
        {QStringLiteral("motivations"), {QStringLiteral("kind"), QStringLiteral("version")}},
        {QStringLiteral("commitments"), {QStringLiteral("state"), QStringLiteral("due_at")}},
        {QStringLiteral("activities"), {QStringLiteral("version"), QStringLiteral("status")}},
        {QStringLiteral("recent_activity_results"),
         {QStringLiteral("artifact_version"), QStringLiteral("completed_at")}},
        {QStringLiteral("internal_wakes"), {QStringLiteral("ref")}}};
    for (const QString &domain : domainOrder) {
        const QJsonArray rows = snapshot.value(domain).toArray();
        projection.stats.domainRows += int(rows.size());
        for (const auto &value : rows) {
            const QJsonObject row = value.toObject();
            const auto *evidence = findByDisplayRef(row.value(QStringLiteral("ref")).toString());
            if (evidence) emittedKeys.insert(evidence->identity.stableKey());
            // 时间语义指标：对每一条最终行都检查（不限于 requiredFields 域）。
            if (rowMeetsTimeContract(row)) ++projection.stats.timeSemanticsStructured;
            if (rowHasLegacyTimeLeak(row)) ++projection.stats.timeSemanticsLegacyIncomplete;
            // C：需要结构化状态的领域行必须保留必要字段（按最终 JSON 检查）。
            if (!requiredFields.contains(domain)) continue;
            ++projection.stats.cRowsTotal;
            bool ok = true;
            for (const QString &field : requiredFields.value(domain)) {
                if (!row.contains(field)) { ok = false; break; }
            }
            if (ok) ++projection.stats.cRowsStructuredV2;
            // legacy 口径（authority + at）保留一段时间用于对比，不再作为契约判据。
            if (row.contains(QStringLiteral("authority")) && row.contains(QStringLiteral("at")))
                ++projection.stats.cRowsStructured;
        }
    }
    for (const auto &value : projection.privateEvidenceItems) {
        const QJsonObject row = value.toObject();
        const auto *evidence = findByDisplayRef(row.value(QStringLiteral("ref")).toString());
        if (evidence) emittedKeys.insert(evidence->identity.stableKey());
        ++projection.stats.cRowsTotal;
        if (rowMeetsTimeContract(row)) ++projection.stats.timeSemanticsStructured;
        if (rowHasLegacyTimeLeak(row)) ++projection.stats.timeSemanticsLegacyIncomplete;
        // P0-A：私密证据行的 v2 口径与领域行保持一致——原有结构字段（id/source_kind）
        // 加新契约字段（authority + 合法 event_time_status）。legacy 口径仍是 id/source_kind + at。
        const bool hasIdentity = row.contains(QStringLiteral("id")) && row.contains(QStringLiteral("source_kind"));
        const bool contractFieldsKept = row.contains(QStringLiteral("authority"))
            && isEventTimeStatusValid(row.value(QStringLiteral("event_time_status")).toString());
        if (hasIdentity && contractFieldsKept) ++projection.stats.cRowsStructuredV2;
        if (hasIdentity && row.contains(QStringLiteral("at"))) ++projection.stats.cRowsStructured;
    }
    projection.stats.uniqueEvidenceCount = int(emittedKeys.size());

    // P0-A：时间契约字段成本的**逐行估算**（不是精确序列化差）。
    // 口径：字段名 + 值长度 + 固定开销的近似；单行 (新增 - 旧字段) 为负时截断为 0；
    // 不含统一时间块等提示词文本成本。仅作诊断，不参与任何通过/失败判定。
    {
        const QStringList contractKeys{QStringLiteral("event_time"), QStringLiteral("event_time_status"),
                                       QStringLiteral("reported_at"), QStringLiteral("effective_at"),
                                       QStringLiteral("recorded_at"), QStringLiteral("time_expression_unanchored")};
        const auto fieldCost = [](const QString &key, const QJsonValue &value) {
            // key + 引号、冒号、分隔符的近似（与 QJsonDocument 紧凑序列化同量级）。
            const int valueChars = value.isString() ? value.toString().size()
                                                    : (value.isBool() ? 5 : 4);
            return key.size() + valueChars + 5;
        };
        const auto accumulate = [&](int &total, const QJsonObject &row) {
            if (!row.contains(QStringLiteral("event_time_status"))) return;
            int added = 0;
            for (const QString &key : contractKeys)
                if (row.contains(key)) added += fieldCost(key, row.value(key));
            int legacy = 0;
            for (const QString &key : {QStringLiteral("at"), QStringLiteral("time")})
                if (row.contains(key)) legacy += fieldCost(key, row.value(key));
            total += qMax(0, added - legacy);
        };
        int contractChars = 0;
        for (auto it = snapshot.constBegin(); it != snapshot.constEnd(); ++it) {
            if (!it.value().isArray()) continue;
            for (const auto &value : it.value().toArray()) accumulate(contractChars, value.toObject());
        }
        for (const auto &value : projection.privateEvidenceItems) accumulate(contractChars, value.toObject());
        projection.stats.timeContractChars = contractChars;
    }

    // 3) 统一时间/权限说明：服务端唯一时间源；相对时间不能跨消息继承。
    projection.unifiedTimeBlock =
        QStringLiteral("【统一时间与权限（服务端事实，只读）】\n"
                       "now_local=%1 now_utc=%2 timezone=%3\n"
                       "当前入口=%4 渠道=%5 会话=%6 owner_private=%7 blind_zone=%8\n"
                       "规则：各条时间字段含义不同，不可互相替代——"
                       "event_time 是事件发生时间，event_time_status 说明其状态（unknown 未知 / parsed 已解析 / "
                       "approximate 区间近似 / disputed 有争议）；reported_at 是这条资料被报告的时间；"
                       "effective_at 是认识或约定开始生效的时间；recorded_at 是数据被写入的时间；due_at 是到期时间。"
                       "事件时间未知时，不得用 reported_at 或其他时间字段推断事件发生在何时。"
                       "事项 event_clock 按原报告解释；event_date_local 只确定日期，不补时刻。expression_conflict 为真时保留分歧，勿自行择一。时间明确不代表计划已执行或事实已确认。"
                       "旧消息里的“今天/明天/刚才”不是当前时间；检索失败、权限拒绝、预算裁剪与真正没有历史是不同状态；"
                       "私聊跨渠道资料只允许在主人私聊入口使用，群聊/第三方不得获得私人资料。")
            .arg(context.time.localIso, context.time.utcIso, context.time.timezone,
                 options.entry, context.scene.channel, context.scene.sessionId,
                 options.ownerPrivate ? QStringLiteral("true") : QStringLiteral("false"),
                 context.scene.blindZone ? QStringLiteral("true") : QStringLiteral("false"));
    projection.stats.buildMs = timer.elapsed();
    return projection;
}

bool evidenceRefMatches(const CognitiveEvidence &evidence, const QString &ref)
{
    if (ref.trimmed().isEmpty()) return false;
    if (evidence.modelHandles.contains(ref)) return true;
    if (evidence.identity.displayRef() == ref) return true;
    const EvidenceIdentity wanted = evidenceIdentityForRef(ref);
    if (!wanted.isValid()) return false;
    if (wanted.sourceKind != evidence.identity.sourceKind) return false;
    // ref 是稳定行标识；模型可见 ref 经常省略 version（如 activity/1），按 ref 匹配即可。
    return wanted.ref == evidence.identity.ref;
}

QStringList projectionRefs(const CognitiveProjection &projection)
{
    QStringList refs;
    std::function<void(const QJsonValue &)> collect = [&refs, &collect](const QJsonValue &value) {
        if (value.isObject()) {
            const QJsonObject object = value.toObject();
            for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
                if ((it.key() == QStringLiteral("ref") || it.key() == QStringLiteral("source_ref")
                     || it.key() == QStringLiteral("id") || it.key() == QStringLiteral("evidence_ref"))
                    && it.value().isString()) {
                    const QString ref = it.value().toString().trimmed();
                    if (!ref.isEmpty() && !refs.contains(ref)) refs.append(ref);
                } else if (it.key() == QStringLiteral("refs") && it.value().isArray()) {
                    for (const auto &entry : it.value().toArray()) {
                        if (entry.isString() && !refs.contains(entry.toString()))
                            refs.append(entry.toString());
                    }
                }
                collect(it.value());
            }
        } else if (value.isArray()) {
            for (const auto &item : value.toArray()) collect(item);
        }
    };
    collect(projection.snapshotJson);
    collect(projection.privateEvidenceItems);
    collect(projection.receipts);
    return refs;
}

QStringList projectionDomainPriority(const QString &entry, const QString &reviewKind)
{
    if (entry == QStringLiteral("private_review")) {
        if (reviewKind == QStringLiteral("open_wake")) {
            // OpenWake：自己的认识/念头/动机、活动与成果、安排与约束优先；不强制关注用户。
            return {QStringLiteral("motivations"), QStringLiteral("inferences"),
                    QStringLiteral("activities"), QStringLiteral("recent_activity_results"),
                    QStringLiteral("observations"), QStringLiteral("self_expressions"),
                    QStringLiteral("commitments"), QStringLiteral("internal_wakes")};
        }
        if (reviewKind == QStringLiteral("activity")) {
            // ActivityReview：当前活动目标/草稿/进度/完成条件优先，不因近期消息被挤出。
            return {QStringLiteral("activities"), QStringLiteral("recent_activity_results"),
                    QStringLiteral("inferences"), QStringLiteral("observations"),
                    QStringLiteral("self_expressions"), QStringLiteral("motivations"),
                    QStringLiteral("commitments"), QStringLiteral("internal_wakes")};
        }
        // Reflection/Concern：关注对象、原始证据、更正、已有认识与处理结果优先。
        return {QStringLiteral("observations"), QStringLiteral("self_expressions"),
                QStringLiteral("inferences"), QStringLiteral("motivations"),
                QStringLiteral("commitments"), QStringLiteral("activities"),
                QStringLiteral("recent_activity_results"), QStringLiteral("internal_wakes")};
    }
    // 前台交流：当前输入/场景不在快照预算内；快照内优先用户委托、观察、自表达、活动状态。
    return {QStringLiteral("commitments"), QStringLiteral("observations"),
            QStringLiteral("self_expressions"), QStringLiteral("activities"),
            QStringLiteral("inferences"), QStringLiteral("motivations"),
            QStringLiteral("recent_activity_results"), QStringLiteral("internal_wakes")};
}

CognitiveProjectionOptions foregroundProjectionOptions(
    bool ownerPrivate, int snapshotBudgetBytes, const QList<HistoryTurn> &history,
    const RecentContextBundle &recent, const QString &currentInput,
    const QJsonArray &concerns, const QJsonArray &activities, const QJsonArray &reminders,
    const QJsonArray &understanding)
{
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = ownerPrivate;
    options.snapshotBudgetBytes = snapshotBudgetBytes;
    for (const HistoryTurn &turn : history) {
        if (turn.id <= 0) continue;
        if (HistoryProjection::hasUserMessage(turn)) {
            const QString key = evidenceIdentityForRef(QStringLiteral("chat/%1").arg(turn.id),
                QString(), 0, QStringLiteral("user_statement")).stableKey();
            options.markSerialized(key, QStringLiteral("history:user"));
            options.historyBodies.insert(key, turn.userInput);
        }
        const QString body = HistoryProjection::replyBody(turn.rawReply);
        if (!body.isEmpty()) {
            const QString key = evidenceIdentityForRef(QStringLiteral("reply/%1").arg(turn.id)).stableKey();
            options.markSerialized(key, QStringLiteral("history:assistant"));
            options.historyBodies.insert(key, body);
        }
    }
    for (const RecentContextItem &item : recent.items) {
        if (item.rawEventId > 0) {
            options.markSerialized(
                evidenceIdentityForRef(QStringLiteral("raw/%1").arg(item.rawEventId)).stableKey(),
                QStringLiteral("recent_group_context"));
        }
    }
    if (!currentInput.isEmpty()) {
        options.markSerialized(
            evidenceIdentityForRef(QStringLiteral("current_input")).stableKey(),
            QStringLiteral("current_input"));
    }
    for (const auto &value : concerns) {
        const auto row = value.toObject();
        const QString rootRef = row.value(QStringLiteral("root_ref")).toString();
        const QString stableRef = rootRef.isEmpty()
            ? row.value(QStringLiteral("ref")).toString() : rootRef;
        if (!stableRef.isEmpty()) {
            options.markSerialized(
                evidenceIdentityForRef(stableRef, QString(),
                                       row.value(QStringLiteral("version")).toInt()).stableKey(),
                QStringLiteral("concern_message"));
        }
    }
    for (const auto &value : activities) {
        const auto row = value.toObject();
        const QString ref = row.value(QStringLiteral("ref")).toString();
        if (!ref.isEmpty()) {
            options.markSerialized(
                evidenceIdentityForRef(ref, QString(),
                                       row.value(QStringLiteral("version")).toInt()).stableKey(),
                QStringLiteral("activity_message"));
        }
    }
    for (const auto &value : reminders) {
        const qlonglong id = value.toObject().value(QStringLiteral("id")).toInteger();
        if (id > 0) {
            options.markSerialized(
                evidenceIdentityForRef(QStringLiteral("reminder/%1").arg(id)).stableKey(),
                QStringLiteral("reminder_message"));
        }
    }
    // CURRENT_UNDERSTANDING is itself an authoritative serialized view.  Mark only
    // the source/self-report bodies that are present in that view; the derived
    // matter inference remains distinct from its original source evidence.
    for (const auto &value : understanding) {
        const auto row = value.toObject();
        const QString sourceRef = row.value(QStringLiteral("evidence_ref")).toString();
        const QString quote = row.value(QStringLiteral("quote")).toString();
        if (!sourceRef.isEmpty()) {
            const QString key =
                evidenceIdentityForRef(sourceRef, QString(), 0,
                                       QStringLiteral("user_statement")).stableKey();
            options.markSerialized(key, QStringLiteral("current_understanding:source"));
            if (!quote.isEmpty()) options.historyBodies.insert(key, quote);
        }
        const auto selfReport = row.value(QStringLiteral("self_report")).toObject();
        const QString selfRef = selfReport.value(QStringLiteral("evidence_ref")).toString();
        const QString selfQuote = selfReport.value(QStringLiteral("quote")).toString();
        if (!selfRef.isEmpty()) {
            const QString key =
                evidenceIdentityForRef(selfRef, QString(), 0,
                                       QStringLiteral("user_statement")).stableKey();
            options.markSerialized(key, QStringLiteral("current_understanding:self_report"));
            if (!selfQuote.isEmpty()) options.historyBodies.insert(key, selfQuote);
        }
    }
    return options;
}

CognitiveProjectionOptions reviewProjectionOptions(
    const QJsonObject &thread, const QString &kind, qlonglong id, int version,
    bool ownerPrivate, int snapshotBudgetBytes)
{
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("private_review");
    options.reviewKind = kind;
    options.ownerPrivate = ownerPrivate;
    options.snapshotBudgetBytes = snapshotBudgetBytes;
    // 私密跨渠道证据块/回执块在回顾入口不注入；不能把它们当成已序列化。
    options.privateEvidenceInjected = false;
    options.receiptsInjected = false;
    const auto markIdentity = [&options](const QString &ref, int ver,
                                         const QString &facet, const QString &source) {
        if (ref.trimmed().isEmpty()) return;
        options.markSerialized(evidenceIdentityForRef(ref, QString(), ver, facet).stableKey(),
                               source);
    };
    const auto markChatBody = [&options](qlonglong turn, const QString &body,
                                        const QString &source) {
        if (turn <= 0 || body.trimmed().isEmpty()) return;
        const QString key = evidenceIdentityForRef(QStringLiteral("chat/%1").arg(turn),
            QString(), 0, QStringLiteral("user_statement")).stableKey();
        const auto previous = options.historyBodies.constFind(key);
        if (previous != options.historyBodies.cend() && !body.contains(previous.value()))
            return;
        options.markSerialized(key, source);
        options.historyBodies.insert(key, body);
    };
    // 按真实 CognitiveOrigin 区分：OpenWake/Activity 的数值 id 不是 chat/reflection id。
    if (kind == QStringLiteral("reflection")) {
        // reflection thread 的 owner_statement 是来源发言原文；没有该字段时不得假设
        // “来源已序列化”，否则去重后正文会从模型输入消失。
        if (!thread.value(QStringLiteral("owner_statement")).toString().trimmed().isEmpty()) {
            markChatBody(id, thread.value(QStringLiteral("owner_statement")).toString(),
                         QStringLiteral("review_thread:source_turn"));
            markIdentity(QStringLiteral("reflection/%1").arg(id), 0, QString(),
                         QStringLiteral("review_thread:source_reflection"));
        }
    } else if (kind == QStringLiteral("concern")) {
        const QJsonObject concernRecord = thread.value(QStringLiteral("concern")).toObject();
        const auto statement = concernRecord.value("source_statement").toObject();
        if (statement.value("ref").toString() == QStringLiteral("chat/%1").arg(id)
            && !statement.value("excerpt_truncated").toBool(true)) {
            markChatBody(id, statement.value("text").toString(),
                         QStringLiteral("review_thread:concern_source"));
        }
        const QString concernRef = concernRecord.value(QStringLiteral("ref")).toString();
        if (!concernRef.isEmpty()) {
            markIdentity(concernRef, 0, QString(), QStringLiteral("review_thread:concern"));
        }
        const QString head = concernRecord.value(QStringLiteral("head")).toString();
        if (!head.isEmpty()) {
            markIdentity(head, 0, QStringLiteral("note"), QStringLiteral("review_thread:concern_head_note"));
        }
    } else if (kind == QStringLiteral("open_wake")) {
        const QJsonObject origin = thread.value(QStringLiteral("origin")).toObject();
        QString ref = origin.value(QStringLiteral("ref")).toString();
        if (ref.isEmpty()) ref = QStringLiteral("wake/%1").arg(id);
        const int originVersion = origin.value(QStringLiteral("version")).toInt(version);
        markIdentity(ref, originVersion, QString(), QStringLiteral("review_thread:open_wake_origin"));
    } else if (kind == QStringLiteral("activity")) {
        QString ref = thread.value(QStringLiteral("activity_ref")).toString();
        if (ref.isEmpty()) ref = thread.value(QStringLiteral("ref")).toString();
        const int activityVersion = thread.value(QStringLiteral("version")).toInt(version);
        markIdentity(ref, activityVersion, QString(), QStringLiteral("review_thread:activity"));
    }
    // thread 里实际携带的历史/consult/prior/concern/basis 来源。
    for (const auto &field : {QStringLiteral("history"), QStringLiteral("since"),
                              QStringLiteral("consulted")}) {
        const QString source = QStringLiteral("review_thread:") + field;
        for (const auto &value : thread.value(field).toArray()) {
            const auto row = value.toObject();
            markChatBody(row.value(QStringLiteral("turn")).toInteger(),
                         row.value(QStringLiteral("text")).toString(), source);
        }
    }
    const QJsonObject prior = thread.value(QStringLiteral("prior")).toObject();
    const int priorVersion = prior.value(QStringLiteral("version")).toInt();
    if (!prior.value(QStringLiteral("ref")).toString().isEmpty()) {
        markIdentity(prior.value(QStringLiteral("ref")).toString(), priorVersion,
                     QStringLiteral("note"), QStringLiteral("review_thread:prior_note"));
    }
    if (!prior.value(QStringLiteral("root_ref")).toString().isEmpty()) {
        markIdentity(prior.value(QStringLiteral("root_ref")).toString(), priorVersion, QString(),
                     QStringLiteral("review_thread:prior_concern"));
    }
    const QJsonObject concern = thread.value(QStringLiteral("concern")).toObject();
    markIdentity(concern.value(QStringLiteral("ref")).toString(), 0, QString(),
                 QStringLiteral("review_thread:concern"));
    for (const auto &value : thread.value(QStringLiteral("basis")).toObject()
                                  .value(QStringLiteral("reminders")).toArray()) {
        const qlonglong reminderId = value.toObject().value(QStringLiteral("id")).toInteger();
        if (reminderId > 0)
            markIdentity(QStringLiteral("reminder/%1").arg(reminderId), 0, QString(),
                         QStringLiteral("review_thread:basis_reminder"));
    }
    return options;
}
