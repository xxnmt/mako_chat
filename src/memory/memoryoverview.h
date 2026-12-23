#ifndef MEMORYOVERVIEW_H
#define MEMORYOVERVIEW_H

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>

#include "memoryagenttypes.h"
#include "memoryevidence.h"
#include "memoryrecalltypes.h"

class MemoryManager;

// Re-read authorized originals before exposing a reminder of a past exchange.
QStringList memoryCues(const QString &text);
QJsonArray recallExperience(MemoryManager *db, const MemoryAgentScope &scope,
                            const QString &input, const QSet<qint64> &recent = {});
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
