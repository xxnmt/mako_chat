#ifndef MEMORYOVERVIEW_H
#define MEMORYOVERVIEW_H

#include <QHash>
#include <atomic>
#include <memory>
#include "memoryreadpolicy.h"
#include <QJsonArray>
#include <QJsonObject>

#include "memoryagenttypes.h"
#include "memoryevidence.h"
#include "memoryrecalltypes.h"

class MemoryManager;

// A request owns a policy snapshot, never a live connection or service pointer.
struct ExperienceQuery {
    enum class Entry { Reply, Expression, Review };
    Entry entry = Entry::Reply;
    QString requestId;
    QString path;
    QList<QPair<QString,QString>> sources;
    MemoryReadPolicy policy;
    QDateTime before;
    QStringList terms;
    QSet<qint64> recent;
    int limit = 40;
    bool anchorOnly = false;
    // Isolated comparisons may supply an authorized query vector. No implicit egress.
    QString model;
    QVector<float> embedding;
};
ExperienceQuery experienceQuery(MemoryManager *db, const MemoryAgentScope &scope,
                                const QString &input, const QSet<qint64> &recent = {});
QJsonArray readExperience(const ExperienceQuery &query, const std::atomic_bool *cancel = nullptr);
// Re-read authorized originals before exposing a reminder of a past exchange.
QStringList experienceTerms(const QString &input);
QStringList memoryCues(const QString &text);
QJsonArray recallExperience(MemoryManager *db, const MemoryAgentScope &scope,
                            const QString &input, const QSet<qint64> &recent = {},
                            ExperienceQuery::Entry entry = ExperienceQuery::Entry::Reply);
QList<MemoryEvidence> reviewChatEvidence(const QList<MemoryEvidence> &ranked,
                                         const QString &query, int limit);

struct MemoryOverviewResult {
    QJsonObject payload;
    QHash<QString, QJsonArray> handles;
};

// 区间概览：扫描完整时间范围、按桶聚合、返回覆盖率与可展开句柄。
// 它不是 top-k 检索，也不是数据库新表。
MemoryOverviewResult buildMemoryOverview(MemoryManager *manager,
                                         const MemoryAgentScope &scope,
                                         const MemoryRecallPlan &plan,
                                         QString *error);

#endif // MEMORYOVERVIEW_H
