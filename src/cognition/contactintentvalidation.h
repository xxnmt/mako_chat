#pragma once

#include "memoryreadpolicy.h"

#include <QJsonObject>

inline QString contactIntentShapeError(const QJsonObject &contact,
                                       const MemoryReadPolicy &policy,
                                       const QString &channel, const QString &session)
{
    const auto timing = contact.value("timing").toString();
    if (timing != "private" && timing != "next_chat" && timing != "now")
        return QStringLiteral("contact_timing_invalid");
    const auto reasonValue = contact.value("reason");
    if (!reasonValue.isUndefined() && !reasonValue.isNull() && !reasonValue.isString())
        return QStringLiteral("contact_reason_invalid");
    const auto reason = reasonValue.toString().trimmed();
    if (reason.isEmpty()) return QStringLiteral("contact_reason_missing");
    if (reason.size() > 240) return QStringLiteral("contact_reason_too_long");
    if (!policy.allows(channel, session, reason)) return QStringLiteral("contact_reason_filtered");
    if (timing != "now") return {};

    const auto message = contact.value("message").toString().trimmed();
    if (message.isEmpty()) return QStringLiteral("contact_message_missing");
    if (message.size() > 300) return QStringLiteral("contact_message_too_long");
    if (!policy.allows(channel, session, message)) return QStringLiteral("contact_message_filtered");
    return {};
}
