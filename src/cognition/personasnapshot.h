#pragma once

#include <QCryptographicHash>
#include <QFile>
#include <QString>

struct PersonaSnapshot
{
    QString persona;
    QString dialogueProtocol;
    QString revision;
    QString source;
    bool ambiguousReviewProtocol = false;

    QString dialoguePrompt() const { return persona + dialogueProtocol; }

    static PersonaSnapshot load(const QString &path)
    {
        QFile file(path);
        QString text;
        QString source = QStringLiteral("local");
        if (file.open(QIODevice::ReadOnly | QIODevice::Text))
            text = QString::fromUtf8(file.readAll());
        if (text.trimmed().isEmpty()) {
            source = QStringLiteral("bundled");
            QFile fallback(QStringLiteral(":/image/default_config/prompt.txt"));
            if (fallback.open(QIODevice::ReadOnly | QIODevice::Text))
                text = QString::fromUtf8(fallback.readAll());
        }
        if (text.trimmed().isEmpty()) {
            source = QStringLiteral("minimal");
            text = QStringLiteral("你扮演桌宠角色，名字叫千岛茉子（Mako）。");
        }
        text.remove(QStringLiteral("6. 即使当前没有特别想说的，也必须输出至少一个句子"));
        text = text.trimmed();
        int boundary = -1;
        int offset = 0;
        for (const auto &line : text.split(QLatin1Char('\n'))) {
            const auto title = line.trimmed();
            if (title == QStringLiteral("【最高指令：JSON 格式输出协议】")
                || title == QStringLiteral("【交谈输出协议】")) {
                boundary = offset;
                break;
            }
            offset += line.size() + 1;
        }
        const bool ambiguous = boundary < 0 && text.contains(QStringLiteral("\"sentences\""))
            && (text.contains(QStringLiteral("\"zh_text\""))
                || text.contains(QStringLiteral("\"ja_text\"")));
        const QString persona = boundary < 0 ? text : text.left(boundary);
        return {persona, boundary < 0 ? QString{} : text.mid(boundary),
                QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex()),
                source, ambiguous};
    }
};
