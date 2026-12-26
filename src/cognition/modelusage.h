#pragma once

#include "wakeobservation.h"
#include <QElapsedTimer>
#include <QNetworkReply>
#include <QUuid>

// One diagnostic pair per physical provider request. Never serialize a provider
// envelope, user-selected model name or service URL into the diagnostic stream.
namespace ModelUsage {
inline bool active()
{
    return WakeObservation::enabled() && WakeObservation::detail::runtimeSession.load();
}

inline QJsonObject usageFields(const QJsonObject &envelope)
{
    const auto usage = envelope.value("usage").toObject();
    QJsonObject fields;
    const auto take = [&](const char *name, QJsonValue value) {
        const auto count = value.toInteger(-1);
        if (count >= 0 && !fields.contains(name)) fields.insert(name, count);
    };
    for (const auto *key : {"prompt_tokens","completion_tokens","total_tokens",
                            "prompt_cache_hit_tokens","prompt_cache_miss_tokens","reasoning_tokens"})
        take(key, usage.value(key));
    take("prompt_tokens", usage.value("input_tokens"));
    take("completion_tokens", usage.value("output_tokens"));
    for (const auto *key : {"prompt_tokens_details","input_tokens_details"})
        take("prompt_cache_hit_tokens", usage.value(key).toObject().value("cached_tokens"));
    for (const auto *key : {"completion_tokens_details","output_tokens_details"})
        take("reasoning_tokens", usage.value(key).toObject().value("reasoning_tokens"));
    const bool complete = fields.contains("prompt_tokens") && fields.contains("completion_tokens");
    fields["usage_state"] = fields.isEmpty() ? "missing" : complete ? "reported" : "partial";
    const auto choices = envelope.value("choices").toArray();
    const auto reason = choices.isEmpty() ? QString() : choices.first().toObject().value("finish_reason").toString();
    if (!reason.isEmpty())
        fields["finish_reason"] = QStringList{"stop","length","tool_calls","content_filter"}.contains(reason)
            ? reason : QStringLiteral("other");
    return fields;
}

inline void begin(QNetworkReply *reply, const char *entry, const QString &model,
                  QJsonObject fields, const QString &run = {}, const QJsonObject &privateData = {})
{
    if (!active()) return;
    auto &rec = WakeObservation::detail::recorder();
    const auto id = QUuid::createUuid().toString(QUuid::Id128);
    reply->setProperty("makoTrace", id);
    QElapsedTimer timer;
    timer.start();
    reply->setProperty("makoUsageClock", QVariant::fromValue(timer));
    fields["phase"] = "model_request";
    fields["entry"] = QLatin1String(entry);
    if (!fields.contains("stage")) fields["stage"] = "initial";
    fields["call_id"] = id;
    if (!run.isEmpty()) fields["run_id"] = rec.alias(run);
    fields["model"] = QStringList{"deepseek-v4-flash","text-embedding-v4","qwen3-rerank",
        "qwen-vl-plus","qwen-vl-max","qwen3-vl-flash","qwen3-vl-plus"}.contains(model)
        ? model : rec.alias(model);
    rec.push(fields, privateData);
}

// May run from the manager callback before reply::finished, or from the
// cancellation/obsolete-response fallback. Only the first observer emits.
inline void finish(QNetworkReply *reply, const QJsonObject &envelope)
{
    if (!active() || reply->property("makoUsageDone").toBool()) return;
    const auto id = reply->property("makoTrace").toString();
    if (id.isEmpty()) return;
    reply->setProperty("makoUsageDone", true);
    auto row = usageFields(envelope);
    row["phase"] = "model_transport";
    row["call_id"] = id;
    row["elapsed_ms"] = reply->property("makoUsageClock").value<QElapsedTimer>().elapsed();
    row["http"] = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    row["network_code"] = int(reply->error());
    row["outcome"] = reply->property("makoTimedOut").toBool() ? "timeout"
        : reply->error() == QNetworkReply::OperationCanceledError ? "cancelled"
        : reply->error() == QNetworkReply::TimeoutError ? "timeout"
        : reply->error() != QNetworkReply::NoError ? "error" : "received";
    WakeObservation::detail::recorder().push(row);
}

inline void watch(QNetworkReply *reply)
{
    if (!active()) return;
    QObject::connect(reply, &QNetworkReply::finished, reply, [reply] {
        if (!active() || reply->property("makoUsageDone").toBool()) return;
        // An obsolete response can still be billable. Leave its bytes untouched.
        finish(reply, reply->isReadable()
            ? QJsonDocument::fromJson(reply->peek(reply->bytesAvailable())).object() : QJsonObject{});
    });
}
} // namespace ModelUsage
