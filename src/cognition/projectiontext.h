#pragma once

#include <QDateTime>

namespace ProjectionText {

inline QString truncateText(const QString &text, int maxChars)
{
    if (maxChars <= 0 || text.size() <= maxChars) return text;
    if (maxChars == 1) return QStringLiteral("…");
    return text.left(maxChars - 1) + QStringLiteral("…");
}

inline QString projectionIso(const QDateTime &value)
{
    return value.isValid() ? value.toUTC().toString(Qt::ISODateWithMs) : QString();
}

} // namespace ProjectionText
