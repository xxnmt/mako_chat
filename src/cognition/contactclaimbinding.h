#pragma once
#include <QJsonObject>
#include <QJsonArray>

namespace ContactBinding {
inline bool claimIsCoreClaim(const QJsonObject &claim, const QJsonObject &contact)
{
    const auto type = claim.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("user_commitment") || type == QStringLiteral("execution_result"))
        return true;
    if (claim.value(QStringLiteral("core")).toBool()) return true;
    const auto id = claim.value(QStringLiteral("id")).toString();
    for (const auto &value : contact.value(QStringLiteral("core_claim_ids")).toArray())
        if (value.toString() == id) return true;
    return false;
}

inline QJsonObject bindContactClaims(const QJsonObject &contact,const QJsonArray &expressed)
{
    QJsonArray claims,coreIds;
    const auto original=contact["claims"].toArray();
    for (const auto &item : expressed) {
        auto claim=item.toObject();
        bool core=claimIsCoreClaim(claim,{});
        for (const auto &value : original) {
            const auto prior=value.toObject();
            if (prior["type"]!=claim["type"] || prior["refs"]!=claim["refs"]) continue;
            const bool sameText=prior["text"].isString() && prior["text"]==claim["text"];
            const bool sameId=prior["id"]==claim["id"] && !claim["id"].toString().startsWith("expression-");
            if ((sameText || sameId) && claimIsCoreClaim(prior,contact)) core=true;
        }
        if (core) {
            claim["core"]=true;
            coreIds.append(claim["id"]);
        }
        claims.append(claim);
    }
    return {{"claims",claims},{"core_claim_ids",coreIds}};
}

} // namespace ContactBinding
