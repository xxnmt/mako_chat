#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include "historyturn.h"

namespace HistoryProjection {

// 从 JSON 回复中提取中文文本；非 JSON 时退回剥离标签的纯文本
inline QString replyBody(const QString &rawReply)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(rawReply.toUtf8(), &parseError);
    if (parseError.error == QJsonParseError::NoError && doc.isObject()) {
        QStringList zhTexts;
        const QJsonArray sentences = doc.object()["sentences"].toArray();
        for (const QJsonValue &sv : sentences) {
            zhTexts.append(sv.toObject()["zh_text"].toString());
        }
        return zhTexts.join("");
    }

    QString text = rawReply;
    text.remove(QRegularExpression("\\[[^\\]]+\\]"));
    return text.trimmed();
}

inline bool hasUserMessage(const HistoryTurn &turn)
{
    return !turn.userInput.isEmpty() && turn.turnKind != QStringLiteral("proactive")
           && turn.turnKind != QStringLiteral("perception");
}

} // namespace HistoryProjection
