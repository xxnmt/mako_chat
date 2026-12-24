#ifndef MEMORYRETRIEVAL_H
#define MEMORYRETRIEVAL_H

#include <cmath>
#include <memory>

#include "memoryevidence.h"
#include "memoryembedding.h"

class MemoryManager;

class MemoryReranker
{
public:
    virtual ~MemoryReranker() = default;
    virtual QString id() const = 0;
    virtual QList<MemoryEvidence> rerank(const QString &query,
                                         const QList<MemoryEvidence> &candidates,
                                         int limit, QString *error = nullptr) const = 0;
};

class IdentityMemoryReranker : public MemoryReranker
{
public:
    QString id() const override { return QStringLiteral("identity_rrf"); }
    QList<MemoryEvidence> rerank(const QString &query,
                                  const QList<MemoryEvidence> &candidates,
                                  int limit, QString *error = nullptr) const override;
};

// 无真实 Reranker Provider 时的本地启发式：RRF 顺序 + 词面命中 + 时间近因。
// 它不是语义重排，只用于在降级路径上避免完全按时间截断。
class HeuristicMemoryReranker : public MemoryReranker
{
public:
    QString id() const override { return QStringLiteral("heuristic_lexical_recency"); }
    QList<MemoryEvidence> rerank(const QString &query,
                                  const QList<MemoryEvidence> &candidates,
                                  int limit, QString *error = nullptr) const override;
};

inline double memoryTermScore(int tf, int df, int docs, int length, double average)
{
    const double idf = std::log(1.0 + (docs - df + 0.5) / (df + 0.5));
    return idf * tf * 2.2 / (tf + 1.2 * (0.25 + 0.75 * length / average));
}

inline double memoryRankWeight(int rank) { return 1.0 / (61.0 + rank); }
double memoryCosine(const QVector<float> &query, const QByteArray &blob);
QStringList memoryIndexTokens(const QString &text);

class MemoryRetrievalService
{
public:
    explicit MemoryRetrievalService(MemoryManager *manager = nullptr,
                                    std::shared_ptr<MemoryEmbeddingProvider> embedding = {},
                                    std::shared_ptr<MemoryReranker> reranker = {});
    void setMemoryManager(MemoryManager *manager);
    void setEmbeddingProvider(std::shared_ptr<MemoryEmbeddingProvider> embedding);
    void setReranker(std::shared_ptr<MemoryReranker> reranker);
    RetrievalResult retrieve(const RetrievalRequest &request) const;

private:
    QList<MemoryEvidence> retrieveIndexed(const RetrievalRequest &request,
                                          RetrievalResult *result) const;
    MemoryManager *m_manager = nullptr;
    std::shared_ptr<MemoryEmbeddingProvider> m_embedding;
    std::shared_ptr<MemoryReranker> m_reranker;
};

#endif // MEMORYRETRIEVAL_H
