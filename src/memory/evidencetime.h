#pragma once

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QTimeZone>
#include <QRegularExpression>

// Exact, source-anchored calendar expressions only. Retrieval windows and their
// default hours are deliberately not instants. Stored chat timestamps are local.
namespace EvidenceClock {
struct Resolution {
    QDate day;
    QDateTime instant;
};

// Reject an extracted fragment of a longer time token.
inline bool completeSpan(const QString &input, const QString &expression)
{
    if (expression.isEmpty()) return false;
    for (int at = input.indexOf(expression); at >= 0; at = input.indexOf(expression,at+1)) {
        const int end = at + expression.size();
        if (at && (input.at(at-1).isDigit() || (input.at(at-1)==u'大'
            && (expression.startsWith("前天") || expression.startsWith("后天"))))) continue;
        if (end<input.size() && (input.at(end).isDigit()
            || QStringLiteral("半分秒:：").contains(input.at(end)))) continue;
        return true;
    }
    return false;
}

inline Resolution resolve(const QString &expression, const QDateTime &reported)
{
    static const QRegularExpression pattern(QStringLiteral(
        R"(^(?:(大前天|前天|昨天|昨日|今天|今日|明天|明日|后天)|(?:(\d{4})[-年/])?(\d{1,2})[-月/](\d{1,2})[日号]?)(?:[ T]*(凌晨|早上|上午|中午|下午|晚上)?(\d{1,2})(?:[:：](\d{2})(?::(\d{2}))?|[点时](?:(半)|(\d{1,2})分?)?))?$)"));
    const auto m = pattern.match(expression.trimmed());
    if (!m.hasMatch()) return {};
    const auto local = reported.toLocalTime();
    QDate day;
    if (!m.captured(1).isEmpty()) {
        static const QHash<QString,int> offsets{{"大前天",-3},{"前天",-2},{"昨天",-1},{"昨日",-1},
            {"今天",0},{"今日",0},{"明天",1},{"明日",1},{"后天",2}};
        day = local.date().addDays(offsets.value(m.captured(1)));
    } else {
        // A month/day alone does not establish a year, especially at New Year.
        if (m.captured(2).isEmpty()) return {};
        day = QDate(m.captured(2).toInt(),m.captured(3).toInt(),m.captured(4).toInt());
    }
    if (!day.isValid()) return {};
    if (m.captured(6).isEmpty()) return {day,{}};
    const auto period = m.captured(5);
    int hour = m.captured(6).toInt();
    if (!period.isEmpty()) {
        if (hour > 12) return {};
        if (period=="下午" || period=="晚上" || period=="中午") {
            if (!hour || (period=="中午" && hour>2 && hour<11)
                || (hour==12 && period=="晚上")) return {};
            if (hour<12 && !(period=="中午" && hour==11)) hour+=12;
        } else if (hour==12) {
            if (period!="凌晨") return {};
            hour=0;
        }
    }
    const int minute = !m.captured(9).isEmpty() ? 30
        : m.captured(7).isEmpty() ? m.captured(10).toInt() : m.captured(7).toInt();
    const QTime clock(hour,minute,m.captured(8).toInt());
    if (!clock.isValid()) return {};
    const QDateTime instant(day,clock,QTimeZone::LocalTime,QDateTime::TransitionResolution::Reject);
    return {day,instant};
}

// The reporting turn anchors the original expression only. An inherited
// semantic expression keeps its own anchor, even on a newer revision.
inline QJsonObject historicalTime(const QJsonObject &row)
{
    const auto semantics = row["semantics"].toObject();
    const auto raw = row["event_time_expression"].toString(row["event_time"].toString()).trimmed();
    const auto semantic = semantics["time_expression"].toString().trimmed();
    const auto reported = QDateTime::fromString(row["reported_at"].toString(), Qt::ISODate);
    const auto anchor = QDateTime::fromString(semantics["time_anchor"].toString(), Qt::ISODate);
    const bool conflict = !raw.isEmpty() && !semantic.isEmpty()
        && (raw != semantic || (anchor.isValid() && reported.isValid()
            && resolve(raw,anchor).day != resolve(raw,reported).day));
    QJsonObject clock{{"expression_conflict",conflict},{"event_time",QJsonValue::Null},
                      {"event_time_status","unknown"}};
    if (row.contains("revision") || row.contains("version"))
        clock["revision"] = row.contains("revision") ? row["revision"] : row["version"];
    if (conflict) return clock;
    const auto resolved = raw.isEmpty() ? resolve(semantic,anchor) : resolve(raw,reported);
    if (resolved.day.isValid()) clock["event_date_local"] = resolved.day.toString(Qt::ISODate);
    if (resolved.instant.isValid()) {
        clock["event_time"] = resolved.instant.toUTC().toString(Qt::ISODate);
        clock["event_time_status"] = "parsed";
    }
    return clock;
}
}
