#pragma once

#include "cognitivecontext.h"
#include "cognitiveorigin.h"
#include <QDebug>
#include <QJsonDocument>
#include <functional>

inline bool reflectionSourceVisible(const CognitiveEvidence &evidence, const QJsonObject &thread)
{
    qint64 turn = thread.value("id").toInteger();
    if (thread.contains("origin")) {
        CognitiveOrigin origin;
        if (!CognitiveOrigin::fromJson(thread.value("origin").toObject(), &origin)
            || origin.kind != CognitiveOrigin::Reflection || (turn && turn != origin.id))
            return false;
        turn = origin.id;
    }
    return turn > 0 && !evidence.text.isEmpty()
        && evidenceRefMatches(evidence, QStringLiteral("chat/%1").arg(turn))
        && thread.value("owner_statement").toString().contains(evidence.text);
}

inline CognitiveProjectionStats measureProjection(
    const QJsonArray &messages, const CognitiveContext &shadowContext,
    const CognitiveProjectionOptions &options, const CognitiveProjection &projection,
    const QStringList &refs, const std::function<bool(const QString &)> &resolves,
    int resolved, int promptChars, int promptBytes, const ShadowComparison &comparison)
{
    int inputChars = 0;
    int inputBytes = 0;
    QStringList finalContents;
    for (const auto &value : messages) {
        const QString content = value.toObject().value(QStringLiteral("content")).toString();
        inputChars += content.size();
        inputBytes += content.toUtf8().size();
        finalContents.append(content);
    }
    const auto evidenceByKey = [&shadowContext](const QString &key) -> const CognitiveEvidence * {
        for (const auto &evidence : shadowContext.evidence) {
            if (evidence.identity.stableKey() == key) return &evidence;
        }
        return nullptr;
    };
    const auto textVisibleInFinal = [&finalContents](const QString &text) {
        if (text.trimmed().isEmpty()) return true;
        for (const QString &content : finalContents)
            if (content.contains(text)) return true;
        return false;
    };
    const auto reviewStatementVisible = [&finalContents](const CognitiveEvidence &evidence,
                                                         const QString &source) {
        const QString field = source.mid(QStringLiteral("review_thread:").size());
        for (const auto &content : finalContents) {
            const auto thread = QJsonDocument::fromJson(content.toUtf8()).object();
            if (field == QStringLiteral("source_turn")) {
                if (reflectionSourceVisible(evidence, thread))
                    return true;
            } else if (field == QStringLiteral("concern_source")) {
                const auto statement = thread["concern"].toObject()["source_statement"].toObject();
                if (!statement["excerpt_truncated"].toBool(true)
                    && evidenceRefMatches(evidence, statement["ref"].toString())
                    && statement["text"].toString().contains(evidence.text))
                    return true;
            } else {
                for (const auto &value : thread.value(field).toArray()) {
                    const auto row = value.toObject();
                    const auto ref = QStringLiteral("chat/%1").arg(row.value("turn").toInteger());
                    if (evidenceRefMatches(evidence, ref)
                        && row.value("text").toString().contains(evidence.text))
                        return true;
                }
            }
        }
        return false;
    };
    // A：引用出现次数（分母）与服务端解析（分子）分开。
    int refOccurrences = 0;
    int aResolvedOccurrences = 0;
    int dAuthorizedOccurrences = 0;
    for (const QString &ref : refs) {
        int occurrences = 0;
        for (const QString &content : finalContents)
            occurrences += int(content.count(ref));
        if (occurrences <= 0) occurrences = 1; // 引用出现在投影结构里至少一次
        refOccurrences += occurrences;
        if (resolves(ref)) aResolvedOccurrences += occurrences;
        for (const auto &evidence : shadowContext.evidence) {
            if (evidenceRefMatches(evidence, ref)) {
                dAuthorizedOccurrences += occurrences;
                break;
            }
        }
    }
    // B：只有记录了实际承载来源且正文确实出现在最终输入，才允许 dedup。
    int bVisible = 0;
    int bInvalid = 0;
    QStringList invalidDedup;
    for (const QString &key : projection.refOnlyKeys) {
        const QString source = options.serializedSources.value(key);
        const auto *evidence = evidenceByKey(key);
        const bool sourceRecorded = !source.isEmpty()
            || projection.dedupSources.contains(key);
        const bool visible = evidence && (key.endsWith(QStringLiteral("#user_statement"))
                && source.startsWith(QStringLiteral("review_thread:"))
            ? reviewStatementVisible(*evidence, source) : textVisibleInFinal(evidence->text));
        if (sourceRecorded && visible) {
            ++bVisible;
        } else {
            ++bInvalid;
            if (invalidDedup.size() < 8) invalidDedup.append(key);
        }
    }
    if (!invalidDedup.isEmpty()) {
        qWarning().noquote() << "[Cognitive][Actual] invalid dedup (body not visible):"
                             << invalidDedup.join(QLatin1Char(','));
    }
    CognitiveProjectionStats stats = projection.stats;
    stats.baselineChars = promptChars;
    stats.baselineBytes = promptBytes;
    stats.inputChars = inputChars;
    stats.inputBytes = inputBytes;
    stats.savedChars = promptChars - inputChars;
    stats.savedBytes = promptBytes - inputBytes;
    stats.refsEmitted = int(refs.size());
    stats.refsResolved = resolved;
    stats.refsUnresolved = int(refs.size()) - resolved;
    stats.aRefsTotal = refOccurrences;
    stats.aRefsResolved = aResolvedOccurrences;
    stats.bRefsTotal = int(projection.refOnlyKeys.size());
    stats.bRefsVisible = bVisible;
    stats.bRefsInvalid = bInvalid;
    stats.dRefsTotal = refOccurrences;
    stats.dRefsAuthorized = dAuthorizedOccurrences;
    stats.refOccurrences = refOccurrences;
    stats.privacyFiltered = comparison.privacyFiltered;
    stats.privacyLeaks = comparison.privacyLeaks;
    return stats;
}
