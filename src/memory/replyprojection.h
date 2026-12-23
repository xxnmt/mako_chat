#pragma once
#include <QSqlQuery>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>

// Preserve historical rows without a ledger. For tracked QQ replies only expose accepted units.
inline QString confirmedReply(QSqlDatabase db, qlonglong turn, const QString &raw)
{
    QSqlQuery q(db);
    q.prepare("SELECT ref,state,text FROM delivery_ledger WHERE kind='reply' AND ref>=? AND ref<?");
    const QString prefix=QString("reply:%1:").arg(turn);
    q.addBindValue(prefix);
    q.addBindValue(QString("reply:%1;").arg(turn));
    if (!q.exec()) return {};
    bool tracked=false;
    QMap<int,QString> accepted;
    while (q.next()) {
        tracked=true;
        bool ok=false;
        const int index=q.value(0).toString().mid(prefix.size()).toInt(&ok);
        if (ok && q.value(1).toString()=="protocol_accepted") accepted[index]=q.value(2).toString();
    }
    if (!tracked) return raw;
    const auto sentences=QJsonDocument::fromJson(raw.toUtf8()).object()["sentences"].toArray();
    QJsonArray visible;
    for(int i=0;i<sentences.size();++i)
        if (accepted.contains(i) && sentences[i].toObject()["zh_text"].toString().trimmed()==accepted[i])
            visible.append(sentences[i]);
    if (visible.isEmpty()) return {};
    return QString::fromUtf8(QJsonDocument(QJsonObject{{"sentences",visible}}).toJson(QJsonDocument::Compact));
}

// 她说过的话：raw_reply 是 {sentences:[{zh_text,...}]}；老数据可能是纯文本。
inline QString expressionText(const QString &rawReply)
{
    const QString raw = rawReply.trimmed();
    if (raw.isEmpty()) return {};
    const QJsonDocument document = QJsonDocument::fromJson(raw.toUtf8());
    if (document.isObject()) {
        QStringList parts;
        for (const auto &value : document.object().value(QStringLiteral("sentences")).toArray()) {
            const auto text = value.toObject().value(QStringLiteral("zh_text")).toString().trimmed();
            if (!text.isEmpty()) parts.append(text);
        }
        if (!parts.isEmpty()) return parts.join(QLatin1Char('\n'));
    }
    return raw.startsWith(QLatin1Char('{')) ? QString{} : raw;
}
