#include <QtTest>

#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTemporaryDir>

#include "cognitivecontext.h"
#include "cognitivesnapshot.h"
#include "configmanager.h"
#include "memorymanager.h"
#include "promptassembler.h"
#include "projectiontext.h"
#include "sentencedata.h"

namespace {

QDateTime nowUtc()
{
    return QDateTime::currentDateTimeUtc();
}

QString iso(const QDateTime &time)
{
    return time.toUTC().toString(Qt::ISODateWithMs);
}

RequestMeta ownerMeta()
{
    RequestMeta meta;
    meta.channel = Channel::kPet;
    meta.sessionId = Channel::kDefaultSession;
    meta.subject = QStringLiteral("user");
    meta.speaker = QStringLiteral("欧尼酱");
    meta.runId = QStringLiteral("shadow-run");
    meta.eventId = QStringLiteral("shadow-event");
    return meta;
}

CognitiveContextRequest baseRequest(const QString &entry = QStringLiteral("foreground_reply"))
{
    CognitiveContextRequest request;
    request.entry = entry;
    request.meta = ownerMeta();
    request.runId = request.meta.runId;
    request.triggerRef = request.meta.eventId;
    request.purpose = entry;
    return request;
}

HistoryTurn historyTurn(qlonglong id, const QString &userInput, const QString &rawReply,
                        const QDateTime &at)
{
    HistoryTurn turn;
    turn.id = id;
    turn.timestamp = at;
    turn.userInput = userInput;
    turn.rawReply = rawReply;
    turn.subject = QStringLiteral("user");
    turn.turnKind = QStringLiteral("reply");
    return turn;
}

CognitiveFactRef fact(const QString &ref, EvidenceAuthority authority, const QString &text,
                      const QString &channel, const QString &session,
                      const QDateTime &at, const QString &privacy = QStringLiteral("private"))
{
    CognitiveFactRef value;
    value.ref = ref;
    value.authority = authority;
    value.subjectId = QStringLiteral("user");
    value.text = text;
    value.channel = channel;
    value.sessionId = session;
    value.occurredAtUtc = at;
    value.privacy = privacy;
    return value;
}

QStringList usageModules(const CognitiveEvidence &evidence)
{
    QSet<QString> modules;
    for (const QString &usage : evidence.usages)
        modules.insert(usage.section(QLatin1Char(':'), 0, 0));
    QStringList result;
    result.reserve(modules.size());
    for (const QString &module : modules) result.append(module);
    result.sort();
    return result;
}

} // namespace

class CognitiveContextTest : public QObject
{
    Q_OBJECT
private slots:
    void historyProjectionUsesSpokenBody();
    void identityNormalization();
    void refSpellingEquivalence();
    void sameEventAcrossModulesDedups();
    void differentEventsSameTextStayDistinct();
    void matterVersionsAndDerivedEvidenceDoNotMerge();
    void timeSemanticsAreServerOwned();
    void retrievalFailureIsNotEmptyHistory();
    void privacyProjectionBlocksPrivateInGroup();
    void memoryDataClaimsReuseAccessPolicy();
    void coverageDistinguishesEmptyDeniedNotQueried();
    void budgetAccountsDuplication();
    void legacyComparisonHonoursStableRefs();
    void snapshotBuilderMaterialsShareIdentity();
    void toolItemsMapToStableRefs();
    void projectionDedupesAndKeepsRefs();
    void projectionKeepsFullForUnserialized();
    void projectionBudgetTrimsExplicitly();
    void projectionBudgetTrimAlwaysMakesProgress();
    void projectionGroupHasNoPrivateDomains();
    void projectionStructuredFieldsPreserved();
    // P0-A：时间契约验收
    void timeContractKeepsDedupRowWithoutEventTime();
    void timeContractSameFactConsistentAcrossPaths();
    void projectionOriginKindDoesNotCrossMap();
    void projectionPurposePriority();
    void projectionReceiptsVisibilityGate();
    void t01UniqueBodyNeverFakeDedup();
    void t02TrimmedOrOmittedSourcesKeepRefsHonest();
    void t03SamePrefixDifferentEventsNotSubstituted();
    void t04PostTrimCountsMatchFinalRows();
    void t07ReceiptQueryStateDistinguishable();
    void t08LongMultiDomainKeepsRequiredSemantics();
};

void CognitiveContextTest::historyProjectionUsesSpokenBody()
{
    auto request = baseRequest();
    auto turn = historyTurn(12, "unsent prompt",
        R"({"sentences":[{"zh_text":"first"},{"zh_text":"second"}],"meta":"private metadata"})", nowUtc());
    turn.turnKind = "proactive";
    request.history.append(turn);
    request.history.append(historyTurn(13, "question", R"({"sentences":[]})", nowUtc()));
    const auto context = CognitiveContextBuilder(nullptr).buildShadow(request, nullptr);
    const auto options = foregroundProjectionOptions(true, 4096, request.history, {},
                                                    {}, {}, {}, {});
    const auto messages = PromptAssembler::buildHistoryMessages(request.history, request.meta, nullptr);
    const auto wire = QJsonDocument(messages).toJson();
    QVERIFY(wire.contains("firstsecond"));
    QVERIFY(!wire.contains("unsent prompt"));
    QVERIFY(!wire.contains("private metadata"));
    int historyCount = 0;
    for (const auto &evidence : context.evidence) {
        if (evidence.purpose != "history") continue;
        ++historyCount;
        QVERIFY(!options.serializedSource(evidence).isEmpty());
        QVERIFY(wire.contains(evidence.text.toUtf8()));
        auto other = evidence;
        other.text = "other body with same identity";
        QVERIFY(options.serializedSource(other).isEmpty());
    }
    QCOMPARE(historyCount, 2);
}

void CognitiveContextTest::identityNormalization()
{
    const auto reply = evidenceIdentityForRef(QStringLiteral("reply/12"));
    const auto expr = evidenceIdentityForRef(QStringLiteral("chat/12:assistant"));
    const auto user = evidenceIdentityForRef(QStringLiteral("chat/12:user"));
    QCOMPARE(reply.eventKey(), QStringLiteral("chat|chat/12"));
    QCOMPARE(reply.stableKey(), expr.stableKey());
    QCOMPARE(reply.facet, QStringLiteral("assistant_expression"));
    QCOMPARE(user.facet, QStringLiteral("user_statement"));
    QCOMPARE(user.eventKey(), reply.eventKey());
    QVERIFY(user.stableKey() != reply.stableKey());

    // 不同轮次的相同文本是不同事件（身份不含文本）。
    const auto other = evidenceIdentityForRef(QStringLiteral("chat/13"));
    QVERIFY(other.eventKey() != user.eventKey());

    // episode/interaction/long_summary 是既有拼写的归一化，不是新事件。
    QCOMPARE(evidenceIdentityForRef(QStringLiteral("episode/3")).stableKey(),
             evidenceIdentityForRef(QStringLiteral("episodic/3")).stableKey());
    QCOMPARE(evidenceIdentityForRef(QStringLiteral("interaction/4")).stableKey(),
             evidenceIdentityForRef(QStringLiteral("interaction_summary/4")).stableKey());
    QCOMPARE(evidenceIdentityForRef(QStringLiteral("long_summary/5")).stableKey(),
             evidenceIdentityForRef(QStringLiteral("summary/5")).stableKey());

    // matter 认识：revision/<matter>/<v> 与 matter 名+版本必须归一成同一身份。
    const auto revision = evidenceIdentityForRef(QStringLiteral("revision/作息/2"));
    const auto matter = evidenceIdentityForMatter(QStringLiteral("作息"), 2);
    QCOMPARE(revision.sourceKind, QStringLiteral("matter"));
    QCOMPARE(revision.eventKey(), matter.eventKey());
    QCOMPARE(revision.displayRef(), QStringLiteral("revision/作息/2"));
    QVERIFY(revision.stableKey() != evidenceIdentityForMatter(QStringLiteral("作息"), 3).stableKey());

    // 原始来源/自述与事项认识不是同一类型。
    const auto source = evidenceIdentityForRef(QStringLiteral("source/9"));
    QCOMPARE(source.sourceKind, QStringLiteral("source"));
    QVERIFY(source.eventKey() != matter.eventKey());

    // 每个事件的身份与 facet 可逆展示。
    QCOMPARE(user.displayRef(), QStringLiteral("chat/12"));
    QCOMPARE(evidenceIdentityForRef(QStringLiteral("current_input")).eventKey(),
             QStringLiteral("current_input|current_input"));
}

void CognitiveContextTest::refSpellingEquivalence()
{
    // reply 与 chat:assistant 在历史/检索/工具三条路径里都可能出现，身份必须一致。
    const QStringList assistantSpellings{QStringLiteral("reply/7"),
                                         QStringLiteral("chat/7:assistant")};
    QString firstKey;
    for (const QString &ref : assistantSpellings) {
        const auto identity = evidenceIdentityForRef(ref);
        if (firstKey.isEmpty()) firstKey = identity.stableKey();
        QCOMPARE(identity.stableKey(), firstKey);
    }
    // 同一行的 user facet 与 assistant facet 共享 eventKey，但可区分。
    const auto user = evidenceIdentityForRef(QStringLiteral("chat/7:user"));
    QCOMPARE(user.eventKey(), evidenceIdentityForRef(assistantSpellings.first()).eventKey());
    QVERIFY(user.stableKey() != firstKey);
}

void CognitiveContextTest::sameEventAcrossModulesDedups()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("我来汇报");
    request.eventId = QStringLiteral("event-1");
    request.meta.receivedAtUtc = at;

    request.hasSnapshot = true;
    request.snapshot.runId = QStringLiteral("run");
    request.snapshot.purpose = QStringLiteral("foreground_reply");
    request.snapshot.builtAtUtc = at;
    request.snapshot.observations.append(fact(QStringLiteral("chat/1"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("我来汇报"),
                                              QStringLiteral("pet"), QStringLiteral("default"), at));
    request.snapshot.selfExpressions.append(fact(QStringLiteral("chat/1"),
                                                 EvidenceAuthority::AssistantExpression,
                                                 QStringLiteral("收到"), QStringLiteral("pet"),
                                                 QStringLiteral("default"), at));
    request.snapshotStats.domains.insert(QStringLiteral("observations"),
                                         SnapshotDomainStats{1, 1, 1, 0, true,
                                                             QStringLiteral("serialized")});
    request.snapshotStats.domains.insert(QStringLiteral("self_expressions"),
                                         SnapshotDomainStats{1, 1, 1, 0, true,
                                                             QStringLiteral("serialized")});
    request.history.append(historyTurn(1, QStringLiteral("我来汇报"),
                                       QStringLiteral("收到"), at));
    MemoryEvidence retrieved;
    retrieved.sourceRef = QStringLiteral("chat/1:user");
    retrieved.sourceType = QStringLiteral("chat");
    retrieved.derived = QStringLiteral("original");
    retrieved.speakerRole = QStringLiteral("user");
    retrieved.text = QStringLiteral("我来汇报");
    retrieved.eventTime = at;
    retrieved.privacy = QStringLiteral("private");
    request.retrieved.append(retrieved);
    request.retrievalDone = true;
    request.retrievalStatus = QStringLiteral("complete");
    request.privateEvidence.append(QJsonObject{{QStringLiteral("evidence_ref"), QStringLiteral("chat/1")},
                                               {QStringLiteral("reported_at"), iso(at)},
                                               {QStringLiteral("own"), true},
                                               {QStringLiteral("text"), QStringLiteral("我来汇报")}});
    MemoryAgentItem toolItem;
    toolItem.id = QStringLiteral("recent:9");
    toolItem.historyTurnId = 1;
    toolItem.derived = QStringLiteral("original");
    toolItem.speakerRole = QStringLiteral("user");
    toolItem.text = QStringLiteral("我来汇报");
    toolItem.time = at;
    request.toolItems.append(toolItem);
    request.toolStatus = QStringLiteral("complete");
    request.legacyEvidence = QJsonObject{
        {QStringLiteral("chat/1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("historical_report")}}},
        {QStringLiteral("reply/1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("prior_assistant_expression")}}},
        {QStringLiteral("ref:1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("index")}}}};

    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);

    const auto *user = context.findByKey(QStringLiteral("chat|chat/1#user_statement"));
    const auto *assistant = context.findByKey(QStringLiteral("chat|chat/1#assistant_expression"));
    QVERIFY2(user != nullptr, "同一条 chat/1 的 user 面应存在统一身份");
    QVERIFY2(assistant != nullptr, "同一条 chat/1 的 assistant 面应存在统一身份");
    // 5 个入口（快照观测/历史/检索/私密证据/工具）归并成一个 user 证据。
    QVERIFY2(usageModules(*user).size() == 5,
             qPrintable(QStringLiteral("actual usages: %1").arg(user->usages.join(QLatin1Char(',')))));
    QCOMPARE(usageModules(*assistant).size(), 2);
    // 事件 1 = chat/1（两个 facet），事件 2 = 当前输入本身（current_input 是独立入口身份，
    // 不与历史里的 chat/1 合并，因为它是本轮新事件）。
    QCOMPARE(context.uniqueEventCount(), 2);
    QCOMPARE(comparison.repeatedEventFacets, 1);
    QCOMPARE(comparison.duplicateAcrossModules, 2);
    QCOMPARE(comparison.identityConflicts, 0);
    // reply/1 与 chat/1:assistant 是同一事件；ref:1 是 run 内目录编号，不伪装成 stable_ref。
    QCOMPARE(comparison.matchedRefs, 2);
    QCOMPARE(comparison.missingInUnified, 0);
    QVERIFY(comparison.notes.join(QLatin1Char('\n')).contains(QStringLiteral("run_scoped")));
}

void CognitiveContextTest::differentEventsSameTextStayDistinct()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.history.append(historyTurn(1, QStringLiteral("同一句话"), QString(), at));
    request.history.append(historyTurn(2, QStringLiteral("同一句话"), QString(), at.addSecs(60)));
    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    QCOMPARE(context.evidenceCount(), 2);
    QCOMPARE(context.uniqueEventCount(), 2);
    QCOMPARE(comparison.identityConflicts, 0);
    QCOMPARE(comparison.repeatedEventFacets, 0);
    QCOMPARE(comparison.duplicateAcrossModules, 0);
    QVERIFY(context.findByKey(QStringLiteral("chat|chat/1#user_statement")) != nullptr);
    QVERIFY(context.findByKey(QStringLiteral("chat|chat/2#user_statement")) != nullptr);
    // 文本相同不构成合并理由：两条证据各自保留来源时间。
    for (const auto &evidence : context.evidence) {
        QVERIFY(evidence.time.eventAtUtc.isValid());
    }
}

void CognitiveContextTest::matterVersionsAndDerivedEvidenceDoNotMerge()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.canReadUnderstanding = true;
    // 同一事项两个历史版本 + 相同文本的原始来源：版本必须共存，派生认识不能与原始证据合并。
    const auto makeRow = [&](const QString &evidenceRef, int revision) {
        return QJsonObject{
            {QStringLiteral("topic"), QStringLiteral("作息")},
            {QStringLiteral("quote"), QStringLiteral("今天早睡")},
            {QStringLiteral("understanding"), QStringLiteral("主人打算调整作息")},
            {QStringLiteral("reported_at"), iso(at)},
            {QStringLiteral("revision"), revision},
            {QStringLiteral("evidence_ref"), evidenceRef},
            {QStringLiteral("self_report"), QJsonObject{
                 {QStringLiteral("quote"), QStringLiteral("今天早睡")},
                 {QStringLiteral("evidence_ref"), evidenceRef},
                 {QStringLiteral("reported_at"), iso(at)}}}};
    };
    auto second = makeRow(QStringLiteral("source/9"), 2);
    second["event_time_expression"] = "昨天上午9:30";
    request.understanding.append(second);
    request.understanding.append(makeRow(QStringLiteral("source/10"), 3));
    request.understandingMatters = QStringList{QStringLiteral("作息"), QStringLiteral("作息")};
    // 快照侧同一个事项的 revision 拼写：必须与 understanding 归一成同一身份。
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.inferences.append(fact(QStringLiteral("revision/作息/2"),
                                            EvidenceAuthority::SelfInference,
                                            QStringLiteral("主人打算调整作息"),
                                            QStringLiteral("pet"), QStringLiteral("default"), at));
    request.snapshot.inferences.append(fact(QStringLiteral("revision/作息/3"),
                                            EvidenceAuthority::SelfInference,
                                            QStringLiteral("主人打算调整作息"),
                                            QStringLiteral("pet"), QStringLiteral("default"), at));

    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    const auto *v2 = context.findByKey(QStringLiteral("matter|matter/作息@2"));
    const auto *v3 = context.findByKey(QStringLiteral("matter|matter/作息@3"));
    QVERIFY2(v2 != nullptr, "matter revision 2 应存在");
    QVERIFY2(v3 != nullptr, "matter revision 3 应存在");
    QVERIFY(v2->identity.stableKey() != v3->identity.stableKey());
    QCOMPARE(v2->time.eventAtUtc,QDateTime(at.toLocalTime().date().addDays(-1),QTime(9,30)).toUTC());
    QVERIFY(v3->time.eventTimeUnknown);
    QCOMPARE(v2->kind, EvidenceKind::SelfInference);
    QVERIFY(usageModules(*v2).contains(QStringLiteral("understanding")));
    QVERIFY(usageModules(*v2).contains(QStringLiteral("snapshot")));
    // 原始来源是另一个身份，不与派生认识合并。
    const auto *source = context.findByKey(QStringLiteral("source|source/9"));
    QVERIFY(source != nullptr);
    QCOMPARE(source->kind, EvidenceKind::UserStatement);
    QVERIFY(source->identity.eventKey() != v2->identity.eventKey());
    QVERIFY(v2->derivedFrom.contains(QStringLiteral("source/9")));
    QCOMPARE(comparison.crossVersionGroups, 1);
    QCOMPARE(comparison.identityConflicts, 0);
}

void CognitiveContextTest::timeSemanticsAreServerOwned()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("明天再说");
    request.meta.receivedAtUtc = at;
    // 文本含相对时间，但没有 event_time：必须标记“相对时间未锚定”，不能自己推断今天/明天。
    request.history.append(historyTurn(1, QStringLiteral("明天再说"), QString(), at));
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    CognitiveFactRef unknownTime = fact(QStringLiteral("chat/4"),
                                        EvidenceAuthority::UserStatement,
                                        QStringLiteral("昨天说的那件事"), QStringLiteral("pet"),
                                        QStringLiteral("default"), QDateTime{});
    request.snapshot.observations.append(unknownTime);

    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    QVERIFY(context.time.nowLocal.isValid());
    QVERIFY(context.time.nowUtc.isValid());
    QVERIFY(!context.time.timezone.isEmpty());
    QVERIFY(context.time.nowUtc == context.time.nowLocal.toUTC());
    // 服务端按本次构建的 now 计算相对标签，而不是继承文本。
    QVERIFY(context.time.relativeLabel(context.time.nowUtc).startsWith(QStringLiteral("今天")));
    QVERIFY(context.time.relativeLabel(context.time.nowUtc.addDays(-1)).startsWith(QStringLiteral("昨天")));
    QVERIFY(context.time.relativeLabel(context.time.nowUtc.addDays(1)).startsWith(QStringLiteral("明天")));
    QCOMPARE(context.time.relativeLabel(QDateTime{}), QStringLiteral("unknown"));
    // 未锚定相对时间的证据被标记；已知事件时间的不被误标。
    QVERIFY(comparison.relativeTimeUnanchored >= 1);
    bool sawUnanchored = false;
    for (const auto &evidence : context.evidence) {
        if (evidence.time.relativeExpressionUnanchored) sawUnanchored = true;
    }
    QVERIFY(sawUnanchored);
}

void CognitiveContextTest::retrievalFailureIsNotEmptyHistory()
{
    {
        CognitiveContextRequest request = baseRequest();
        request.retrievalDone = true;
        request.retrievalStatus = QStringLiteral("degraded");
        CognitiveContextBuilder builder(nullptr);
        const CognitiveContext context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("retrieval")),
                 QStringLiteral("degraded"));
        QCOMPARE(context.coverage.overall, QStringLiteral("degraded"));
        QVERIFY(!context.coverage.emptySources.contains(QStringLiteral("retrieval")));
        QVERIFY(context.coverage.notes.join(QLatin1Char('\n')).contains(QStringLiteral("检索失败")));
    }
    {
        CognitiveContextRequest request = baseRequest();
        request.retrievalDone = false;
        CognitiveContextBuilder builder(nullptr);
        const CognitiveContext context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("retrieval")),
                 QStringLiteral("not_queried"));
        QVERIFY(context.coverage.sourceStates.value(QStringLiteral("retrieval"))
                != context.coverage.sourceStates.value(QStringLiteral("history")));
    }
    {
        CognitiveContextRequest request = baseRequest();
        request.retrievalDone = true;
        request.retrievalStatus = QStringLiteral("complete");
        CognitiveContextBuilder builder(nullptr);
        const CognitiveContext context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("retrieval")),
                 QStringLiteral("empty"));
    }
}

void CognitiveContextTest::privacyProjectionBlocksPrivateInGroup()
{
    const QDateTime at = nowUtc();
    auto fill = [&](CognitiveContextRequest &request) {
        request.currentInput = QStringLiteral("在吗");
        request.meta.receivedAtUtc = at;
        request.hasSnapshot = true;
        request.snapshot.builtAtUtc = at;
        request.snapshot.motivations.append(
            SelfMotivation{QStringLiteral("concern/1"), QStringLiteral("concern"),
                           QStringLiteral("想问问主人的睡眠"), 3});
        request.snapshot.commitments.append(
            DelegatedCommitment{QStringLiteral("reminder/2"), QStringLiteral("reminder"),
                                QStringLiteral("pending"), at.addSecs(3600), QDateTime{},
                                QStringLiteral("提醒主人喝水")});
        request.snapshot.activities.append(
            QJsonObject{{QStringLiteral("ref"), QStringLiteral("activity/1")},
                        {QStringLiteral("version"), 2},
                        {QStringLiteral("summary"), QStringLiteral("写了一小段草稿")}});
        request.snapshot.internalWakes.append(
            QJsonObject{{QStringLiteral("ref"), QStringLiteral("wake/1")},
                        {QStringLiteral("version"), 1},
                        {QStringLiteral("summary"), QStringLiteral("下一次内部回顾")}});
        request.concerns.append(QJsonObject{
            {QStringLiteral("ref"), QStringLiteral("reflection/5")},
            {QStringLiteral("root_ref"), QStringLiteral("concern/5")},
            {QStringLiteral("version"), 2},
            {QStringLiteral("own_reflection"), QStringLiteral("想问问主人的睡眠")},
            {QStringLiteral("reported_at"), iso(at)}});
        request.privateEvidence.append(QJsonObject{
            {QStringLiteral("evidence_ref"), QStringLiteral("chat/9")},
            {QStringLiteral("own"), true},
            {QStringLiteral("speaker_role"), QStringLiteral("user")},
            {QStringLiteral("reported_at"), iso(at)},
            {QStringLiteral("text"), QStringLiteral("私聊里的一句话")}});
    };

    {
        CognitiveContextRequest request = baseRequest();
        fill(request);
        CognitiveContextBuilder builder(nullptr);
        ShadowComparison comparison;
        const CognitiveContext owner = builder.buildShadow(request, &comparison);
        QVERIFY(owner.scene.ownerPrivate);
        QVERIFY(owner.findByKey(QStringLiteral("concern|concern/5@2")) != nullptr);
        QVERIFY(owner.findByKey(QStringLiteral("reminder|reminder/2")) != nullptr);
        QVERIFY(owner.findByKey(QStringLiteral("activity|activity/1@2#activity")) != nullptr);
        QCOMPARE(comparison.privacyLeaks, 0);
    }
    {
        CognitiveContextRequest request = baseRequest();
        request.meta.channel = Channel::kQQGroup;
        request.meta.sessionId = QStringLiteral("30001");
        request.meta.actorId = QStringLiteral("10001");
        // 第三方群成员入口：私人资料必须全部过滤。
        request.meta.subject = QStringLiteral("qq:10001");
        fill(request);
        CognitiveContextBuilder builder(nullptr);
        ShadowComparison comparison;
        const CognitiveContext group = builder.buildShadow(request, &comparison);
        QVERIFY(!group.scene.ownerPrivate);
        QVERIFY(comparison.privacyFiltered > 0);
        QCOMPARE(comparison.privacyLeaks, 0);
        QVERIFY(!group.deniedDomains.isEmpty());
        // owner 私有域与私聊证据一律不进入群聊投影。
        QVERIFY(group.findByKey(QStringLiteral("concern|concern/5@2")) == nullptr);
        QVERIFY(group.findByKey(QStringLiteral("reminder|reminder/2")) == nullptr);
        QVERIFY(group.findByKey(QStringLiteral("activity|activity/1@2#activity")) == nullptr);
        QVERIFY(group.findByKey(QStringLiteral("private_evidence|chat/9")) == nullptr);
        QVERIFY(group.findByKey(QStringLiteral("chat|chat/9")) == nullptr);
        for (const auto &evidence : group.evidence) {
            QVERIFY(evidence.privacy != QStringLiteral("private"));
        }
    }
}

void CognitiveContextTest::memoryDataClaimsReuseAccessPolicy()
{
    PromptAssembler::MemoryContext material;
    MemoryClaim claim;
    claim.id = 3;
    claim.statement = QStringLiteral("群里说周末去爬山");
    claim.claimStatus = QStringLiteral("active");
    claim.privacyLevel = 1;
    claim.sourceChannel = QStringLiteral("qq_group");
    claim.sourceSessionId = QStringLiteral("g1");
    claim.aboutPersonId = QStringLiteral("owner");
    claim.privacyOwnerPersonId = QStringLiteral("owner");
    claim.assertedByPersonId = QStringLiteral("owner");
    material.claims.append(claim);

    auto request = baseRequest();
    request.hasMemoryContext = true;
    request.memoryContext = material;
    request.access.viewerPersonId = QStringLiteral("owner");
    request.access.viewerIsOwner = true;
    request.access.channel = QStringLiteral("pet");
    request.access.allowedGroupIds = QStringList{QStringLiteral("g1")};
    {
        CognitiveContextBuilder builder(nullptr);
        const CognitiveContext context = builder.buildShadow(request);
        QVERIFY(context.findByKey(QStringLiteral("claim|claim/3")) != nullptr);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("memory_data")),
                 QStringLiteral("complete"));
    }
    // 同一份 claim 在无授权访问上下文里不得进入统一目录（复用 MemoryAccessPolicy 结果）。
    request.access.allowedGroupIds.clear();
    {
        CognitiveContextBuilder builder(nullptr);
        const CognitiveContext context = builder.buildShadow(request);
        QVERIFY(context.findByKey(QStringLiteral("claim|claim/3")) == nullptr);
    }
}

void CognitiveContextTest::coverageDistinguishesEmptyDeniedNotQueried()
{
    CognitiveContextRequest request = baseRequest();
    request.canReadUnderstanding = false;
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    const auto &states = context.coverage.sourceStates;
    QCOMPARE(states.value(QStringLiteral("history")), QStringLiteral("empty"));
    QCOMPARE(states.value(QStringLiteral("current_understanding")), QStringLiteral("denied"));
    QCOMPARE(states.value(QStringLiteral("retrieval")), QStringLiteral("not_queried"));
    QCOMPARE(states.value(QStringLiteral("memory_tool")), QStringLiteral("not_queried"));
    QCOMPARE(states.value(QStringLiteral("execution_receipt")), QStringLiteral("not_queried"));
    QCOMPARE(states.value(QStringLiteral("snapshot")), QStringLiteral("not_queried"));
    QCOMPARE(context.coverage.overall, QStringLiteral("partial"));
    QVERIFY(context.coverage.emptySources.contains(QStringLiteral("history")));
    QVERIFY(context.coverage.deniedSources.contains(QStringLiteral("current_understanding")));
    QVERIFY(context.coverage.notQueriedSources.contains(QStringLiteral("retrieval")));

    // 明确“没有读取”的入口不能伪装成 empty。
    CognitiveContextRequest skipped = baseRequest();
    skipped.missingSources = QStringList{QStringLiteral("recent")};
    CognitiveContextBuilder skippedBuilder(nullptr);
    const CognitiveContext skippedContext = skippedBuilder.buildShadow(skipped);
    QCOMPARE(skippedContext.coverage.sourceStates.value(QStringLiteral("recent_group_context")),
             QStringLiteral("not_queried"));

    // 读到了但确实为空时是 empty（不是 denied / error）。
    CognitiveContextRequest emptyUnderstanding = baseRequest();
    emptyUnderstanding.canReadUnderstanding = true;
    CognitiveContextBuilder emptyBuilder(nullptr);
    const CognitiveContext emptyContext = emptyBuilder.buildShadow(emptyUnderstanding);
    QCOMPARE(emptyContext.coverage.sourceStates.value(QStringLiteral("current_understanding")),
             QStringLiteral("empty"));
}

void CognitiveContextTest::budgetAccountsDuplication()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.legacyPromptBytes = 4321;
    request.legacyDataBytes = 1234;
    request.history.append(historyTurn(1, QStringLiteral("重复的一句话"), QString(), at));
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    // 与历史相同的原始事件：归一化后只存一份文本。
    request.snapshot.observations.append(fact(QStringLiteral("chat/1"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("重复的一句话"),
                                              QStringLiteral("pet"), QStringLiteral("default"), at));
    request.legacyEvidence = QJsonObject{
        {QStringLiteral("chat/1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("historical_report")}}}};

    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    QVERIFY(context.budget.contextBytes > 0);
    QVERIFY(context.budget.contextChars > 0);
    QVERIFY(context.budget.estimatedTokens > 0);
    QVERIFY(context.budget.totalMaterialBytes > context.budget.uniqueEvidenceBytes);
    QVERIFY(context.budget.duplicateMaterialBytes > 0);
    QCOMPARE(context.budget.legacyPromptBytes, 4321);
    QCOMPARE(context.budget.legacyDataBytes, 1234);
    QCOMPARE(context.budget.snapshotBudgetBytes, CognitiveSnapshotBuilder::promptByteBudget());
    QVERIFY(context.budget.snapshotBudgetBytes >= 2048);
    QVERIFY(context.budget.snapshotBudgetBytes <= 8192);
    QCOMPARE(context.budget.evidenceCount, context.evidenceCount());
    QVERIFY(context.budget.uniqueEventCount <= context.budget.evidenceCount);
    QCOMPARE(context.budget.duplicateMaterialBytes,
             context.budget.totalMaterialBytes - context.budget.uniqueEvidenceBytes);
}

void CognitiveContextTest::legacyComparisonHonoursStableRefs()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.history.append(historyTurn(1, QStringLiteral("在吗"), QString(), at));
    request.canReadUnderstanding = true;
    request.understanding.append(QJsonObject{
        {QStringLiteral("topic"), QStringLiteral("作息")},
        {QStringLiteral("quote"), QStringLiteral("早睡")},
        {QStringLiteral("understanding"), QStringLiteral("想调整作息")},
        {QStringLiteral("reported_at"), iso(at)},
        {QStringLiteral("revision"), 2},
        {QStringLiteral("evidence_ref"), QStringLiteral("source/5")}});
    request.understandingMatters = QStringList{QStringLiteral("作息")};
    request.legacyEvidence = QJsonObject{
        {QStringLiteral("chat/1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("historical_report")}}},
        {QStringLiteral("reply/1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("prior_assistant_expression")}}},
        {QStringLiteral("revision/作息/2"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("current_understanding")}}},
        {QStringLiteral("source/5"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("current_understanding")}}},
        {QStringLiteral("current_input"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("current_utterance")}}},
        {QStringLiteral("ref:1"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("index")}}},
        {QStringLiteral("chunk/77"), QJsonObject{{QStringLiteral("scope"), QStringLiteral("retrieval")}}}};

    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    QCOMPARE(comparison.missingInUnified, 0);
    QVERIFY(comparison.matchedRefs >= 5);
    QVERIFY(context.findByKey(QStringLiteral("matter|matter/作息@2")) != nullptr);
    QCOMPARE(comparison.rawEvidenceTotal, 4); // chat/1、reply/1、source/5、current_input
    QCOMPARE(comparison.rawEvidenceCovered, 4);
    QCOMPARE(comparison.rawEvidenceCoverage, 1.0);
    const QString notes = comparison.notes.join(QLatin1Char('\n'));
    QVERIFY(notes.contains(QStringLiteral("run_scoped")));
}

void CognitiveContextTest::snapshotBuilderMaterialsShareIdentity()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    MemoryManager db(dir.filePath(QStringLiteral("shadow-shared.db")));
    RequestMeta meta = ownerMeta();
    QDateTime at = QDateTime::currentDateTime();
    meta.receivedAtUtc = at.toUTC();
    meta.occurredAtUtc = at.toUTC();
    meta.eventId = QStringLiteral("shared-1");
    meta.runId = QStringLiteral("shared-run-1");
    const qlonglong turn = db.recordInput(QStringLiteral("周末一起去看展"), meta, true);
    QVERIFY(turn > 0);
    SentenceText sentence;
    sentence.zhText = QStringLiteral("好呀");
    sentence.jaText = QStringLiteral("いいよ");
    QVERIFY(db.saveQATurn(QStringLiteral("周末一起去看展"),
                          QStringLiteral("{\"sentences\":[{\"zh_text\":\"好呀\"}]}"),
                          {sentence}, meta, turn));

    CognitiveSnapshotBuilder snapshotBuilder(&db);
    const CognitiveSnapshot snapshot = snapshotBuilder.build(meta, meta.runId,
                                                             meta.eventId,
                                                             QStringLiteral("foreground_reply"));
    QVERIFY(!snapshot.observations.isEmpty());

    // 入口 A：前台（快照 + 短期历史 + 当前输入）。
    CognitiveContextRequest foreground = baseRequest();
    foreground.meta = meta;
    foreground.currentInput = QStringLiteral("周末一起去看展");
    foreground.meta.receivedAtUtc = meta.receivedAtUtc;
    foreground.hasSnapshot = true;
    foreground.snapshot = snapshot;
    foreground.snapshotStats = snapshotBuilder.stats();
    foreground.history.append(historyTurn(turn, QStringLiteral("周末一起去看展"),
                                          QStringLiteral("{\"sentences\":[{\"zh_text\":\"好呀\"}]}"), at));
    foreground.legacyEvidence = QJsonObject{
        {QStringLiteral("chat/%1").arg(turn), QJsonObject{{QStringLiteral("scope"), QStringLiteral("historical_report")}}}};

    // 入口 B：私下回顾（同一快照 + 回顾 thread 的来源发言/历史）。
    CognitiveContextRequest review = baseRequest(QStringLiteral("private_review"));
    review.meta = meta;
    review.hasSnapshot = true;
    review.snapshot = snapshot;
    review.snapshotStats = snapshotBuilder.stats();
    review.reviewThread = QJsonObject{
        {QStringLiteral("kind"), QStringLiteral("reflection")},
        {QStringLiteral("owner_statement"), QStringLiteral("周末一起去看展")},
        {QStringLiteral("reported_at"), iso(meta.occurredAtUtc)},
        {QStringLiteral("history"), QJsonArray{QJsonObject{
             {QStringLiteral("turn"), turn},
             {QStringLiteral("text"), QStringLiteral("周末一起去看展")},
             {QStringLiteral("reported_at"), iso(meta.occurredAtUtc)}}}}};
    review.reviewSourceTurn = turn;

    CognitiveContextBuilder builder(&db);
    ShadowComparison foregroundComparison;
    const CognitiveContext foregroundContext = builder.buildShadow(foreground, &foregroundComparison);
    ShadowComparison reviewComparison;
    const CognitiveContext reviewContext = builder.buildShadow(review, &reviewComparison);

    // 两条入口对同一 chat 轮次得到同一个证据身份（不同投影，但身份共享）。
    const QString chatKey = QStringLiteral("chat|chat/%1#user_statement").arg(turn);
    const auto *foregroundChat = foregroundContext.findByKey(chatKey);
    const auto *reviewChat = reviewContext.findByKey(chatKey);
    QVERIFY2(foregroundChat != nullptr, "前台入口应包含来源 chat 轮次");
    QVERIFY2(reviewChat != nullptr, "回顾入口应包含同一来源 chat 轮次");
    QCOMPARE(foregroundChat->identity.displayRef(), reviewChat->identity.displayRef());
    QCOMPARE(foregroundChat->kind, reviewChat->kind);
    QVERIFY(foregroundComparison.rawEvidenceCovered >= 1);
    QCOMPARE(foregroundComparison.privacyLeaks, 0);
    QCOMPARE(reviewComparison.privacyLeaks, 0);
}

void CognitiveContextTest::toolItemsMapToStableRefs()
{
    CognitiveContextRequest request = baseRequest(QStringLiteral("memory_recall"));
    request.toolStatus = QStringLiteral("complete");
    MemoryAgentItem chatted;
    chatted.id = QStringLiteral("chat:1");
    chatted.historyTurnId = 1;
    chatted.speakerRole = QStringLiteral("user");
    chatted.text = QStringLiteral("工具命中的同一轮");
    chatted.time = nowUtc();
    request.toolItems.append(chatted);
    MemoryAgentItem raw;
    raw.id = QStringLiteral("recent:9");
    raw.rawEventId = 9;
    raw.speakerRole = QStringLiteral("other");
    raw.text = QStringLiteral("群消息");
    raw.time = nowUtc();
    request.toolItems.append(raw);
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    QVERIFY(context.findByKey(QStringLiteral("chat|chat/1#user_statement")) != nullptr);
    QVERIFY(context.findByKey(QStringLiteral("raw|raw/9")) != nullptr);
    QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("memory_tool")),
             QStringLiteral("complete"));
}

void CognitiveContextTest::projectionDedupesAndKeepsRefs()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("周末一起去看展");
    request.meta.receivedAtUtc = at;
    request.history.append(historyTurn(1, QStringLiteral("周末一起去看展"),
                                       QStringLiteral("好呀"), at));
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.observations.append(fact(QStringLiteral("chat/1"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("周末一起去看展"),
                                              QStringLiteral("pet"), QStringLiteral("default"), at));
    request.snapshot.selfExpressions.append(fact(QStringLiteral("chat/1"),
                                                 EvidenceAuthority::AssistantExpression,
                                                 QStringLiteral("好呀"), QStringLiteral("pet"),
                                                 QStringLiteral("default"), at));
    MemoryEvidence retrieved;
    retrieved.sourceRef = QStringLiteral("chat/1:user");
    retrieved.sourceType = QStringLiteral("chat");
    retrieved.derived = QStringLiteral("original");
    retrieved.speakerRole = QStringLiteral("user");
    retrieved.text = QStringLiteral("周末一起去看展");
    retrieved.eventTime = at;
    request.retrieved.append(retrieved);
    request.retrievalDone = true;
    request.retrievalStatus = QStringLiteral("complete");
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);

    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = context.scene.ownerPrivate;
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("chat/1"), QString(), 0,
                               QStringLiteral("user_statement")).stableKey(),
        QStringLiteral("history:user"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("reply/1")).stableKey(),
        QStringLiteral("history:assistant"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("current_input")).stableKey(),
        QStringLiteral("current_input"));
    const CognitiveProjection projection = projectModelInput(context, options);
    // 历史已完整序列化的 user/assistant 面在快照与检索块里只给 ref，不重复正文。
    QVERIFY(projection.stats.dedupRows >= 2);
    QVERIFY(projection.stats.dedupRows >= 2);
    QVERIFY(projection.stats.dedupSavedChars > 0);
    QVERIFY(projection.stats.bRefsInvalid == 0);
    const QString snapshotJson = QString::fromUtf8(
        QJsonDocument(projection.snapshotJson).toJson(QJsonDocument::Compact));
    QVERIFY(snapshotJson.contains(QStringLiteral("chat/1")));
    bool sawRefOnly = false;
    for (const auto &value : projection.snapshotJson.value(QStringLiteral("observations")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/1")
            && row.value(QStringLiteral("dedup")).toBool()) {
            sawRefOnly = true;
            QVERIFY2(!row.contains(QStringLiteral("text")),
                     "去重项不得再携带完整正文");
        }
    }
    QVERIFY(sawRefOnly);
    bool sawDedupEvidence = false;
    for (const auto &value : projection.privateEvidenceItems) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("dedup")).toBool()) {
            sawDedupEvidence = true;
            QVERIFY(!row.contains(QStringLiteral("text")));
        }
    }
    QVERIFY(sawDedupEvidence);
    const QStringList refs = projectionRefs(projection);
    QVERIFY(refs.contains(QStringLiteral("chat/1")));
    QVERIFY(projection.unifiedTimeBlock.contains(QStringLiteral("now_local")));
    QVERIFY(projection.unifiedTimeBlock.contains(QStringLiteral("不是当前时间")));
    // 引用仍按既有 stable_ref 解析回目录（去重不丢来源）。
    bool resolvable = false;
    for (const auto &evidence : context.evidence) {
        if (evidence.identity.displayRef() == QStringLiteral("chat/1")) resolvable = true;
    }
    QVERIFY(resolvable);
}

void CognitiveContextTest::projectionKeepsFullForUnserialized()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    MemoryEvidence older;
    older.sourceRef = QStringLiteral("chat/40:user");
    older.sourceType = QStringLiteral("chat");
    older.derived = QStringLiteral("original");
    older.speakerRole = QStringLiteral("user");
    older.text = QStringLiteral("很久以前说过的一句话");
    older.eventTime = at.addDays(-30);
    older.recordedAt = at;
    older.handle = QStringLiteral("chunk/40");
    request.retrieved.append(older);
    request.retrievalDone = true;
    request.retrievalStatus = QStringLiteral("complete");
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("current_input")).stableKey(),
        QStringLiteral("current_input"));
    const CognitiveProjection projection = projectModelInput(context, options);
    bool sawFull = false;
    for (const auto &value : projection.privateEvidenceItems) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/40")) {
            sawFull = true;
            QVERIFY(!row.contains("reported_at"));
            QVERIFY(row.contains("recorded_at"));
            QVERIFY(!row.value(QStringLiteral("dedup")).toBool());
            QVERIFY(row.value(QStringLiteral("text")).toString().contains(
                QStringLiteral("很久以前")));
        }
    }
    QVERIFY2(sawFull, "未被其它模块完整序列化的旧证据必须保留正文");
}

void CognitiveContextTest::projectionBudgetTrimsExplicitly()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    for (int i = 0; i < 8; ++i) {
        request.snapshot.observations.append(fact(
            QStringLiteral("chat/%1").arg(100 + i), EvidenceAuthority::UserStatement,
            QString(160, QLatin1Char('x')), QStringLiteral("pet"), QStringLiteral("default"), at));
        request.snapshot.motivations.append(SelfMotivation{
            QStringLiteral("concern/%1").arg(200 + i), QStringLiteral("concern"),
            QString(160, QLatin1Char('y')), 1});
    }
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.snapshotBudgetBytes = 900; // 故意压到旧快照 4096 以下，验证显式裁剪
    const CognitiveProjection projection = projectModelInput(context, options);
    QVERIFY(projection.stats.snapshotBudgetTrimmed);
    const int bytes = QJsonDocument(projection.snapshotJson)
                          .toJson(QJsonDocument::Compact).size();
    QVERIFY2(bytes <= options.snapshotBudgetBytes,
             qPrintable(QStringLiteral("snapshot projection bytes=%1").arg(bytes)));
    QVERIFY(projection.stats.snapshotBudgetBytes == 900);
}

void CognitiveContextTest::projectionBudgetTrimAlwaysMakesProgress()
{
    using ProjectionText::truncateText;

    // 41 -> 40 必须真的缩短一个字符。旧实现生成“40 字 + 省略号”，
    // 长度仍为 41，却向预算循环报告删除了 1 字，形成无限重试。
    QCOMPARE(truncateText(QString(41, QLatin1Char('x')), 40).size(), 40);

    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.activities.append(QJsonObject{
        {QStringLiteral("ref"), QStringLiteral("activity/41")},
        {QStringLiteral("version"), 3},
        {QStringLiteral("status"), QStringLiteral("active")},
        {QStringLiteral("goal"), QString(1200, QLatin1Char('g'))},
        {QStringLiteral("draft"), QString(41, QLatin1Char('x'))},
        {QStringLiteral("summary"), QString(35, QLatin1Char('y'))}});
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);

    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.snapshotBudgetBytes = 900;
    const CognitiveProjection projection = projectModelInput(context, options);
    const int bytes = QJsonDocument(projection.snapshotJson)
                          .toJson(QJsonDocument::Compact).size();
    QVERIFY2(bytes <= options.snapshotBudgetBytes,
             qPrintable(QStringLiteral("snapshot projection bytes=%1").arg(bytes)));
    QVERIFY(projection.stats.snapshotBudgetTrimmed);
}

void CognitiveContextTest::projectionGroupHasNoPrivateDomains()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("大家好");
    request.meta.channel = Channel::kQQGroup;
    request.meta.sessionId = QStringLiteral("30001");
    request.meta.actorId = QStringLiteral("10001");
    request.meta.subject = QStringLiteral("qq:10001");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.motivations.append(SelfMotivation{
        QStringLiteral("concern/1"), QStringLiteral("concern"), QStringLiteral("私事"), 2});
    request.snapshot.commitments.append(DelegatedCommitment{
        QStringLiteral("reminder/2"), QStringLiteral("reminder"), QStringLiteral("pending"),
        at.addSecs(3600), QDateTime{}, QStringLiteral("私密提醒")});
    request.privateEvidence.append(QJsonObject{
        {QStringLiteral("evidence_ref"), QStringLiteral("chat/9")},
        {QStringLiteral("own"), true}, {QStringLiteral("reported_at"), iso(at)},
        {QStringLiteral("text"), QStringLiteral("私聊内容")}});
    CognitiveContextBuilder builder(nullptr);
    ShadowComparison comparison;
    const CognitiveContext context = builder.buildShadow(request, &comparison);
    QVERIFY(!context.scene.ownerPrivate);
    QVERIFY(comparison.privacyLeaks == 0);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = context.scene.ownerPrivate;
    const CognitiveProjection projection = projectModelInput(context, options);
    const QString json = QString::fromUtf8(
        QJsonDocument(projection.snapshotJson).toJson(QJsonDocument::Compact));
    QVERIFY(!json.contains(QStringLiteral("私事")));
    QVERIFY(!json.contains(QStringLiteral("私密提醒")));
    for (const auto &value : projection.privateEvidenceItems)
        QVERIFY(!value.toObject().value(QStringLiteral("text")).toString().contains(
            QStringLiteral("私聊内容")));
    QVERIFY(projection.unifiedTimeBlock.contains(QStringLiteral("owner_private=false")));
}

void CognitiveContextTest::projectionStructuredFieldsPreserved()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.observations.append(fact(QStringLiteral("chat/1"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("重复的观察正文"),
                                              QStringLiteral("pet"), QStringLiteral("default"), at));
    request.snapshot.motivations.append(SelfMotivation{
        QStringLiteral("concern/5"), QStringLiteral("concern"),
        QStringLiteral("重复的动机正文"), 3});
    request.snapshot.commitments.append(DelegatedCommitment{
        QStringLiteral("reminder/5"), QStringLiteral("reminder"),
        QStringLiteral("pending"), at.addSecs(3600), at.addSecs(7200),
        QStringLiteral("重复的委托正文")});
    request.snapshot.activities.append(QJsonObject{
        {QStringLiteral("ref"), QStringLiteral("activity/5")},
        {QStringLiteral("version"), 4},
        {QStringLiteral("status"), QStringLiteral("active")},
        {QStringLiteral("goal"), QStringLiteral("完成草稿")},
        {QStringLiteral("draft"), QStringLiteral("重复的活动正文")},
        {QStringLiteral("progress"), QStringLiteral("写了两段")}});
    request.snapshot.recentActivityResults.append(QJsonObject{
        {QStringLiteral("ref"), QStringLiteral("activity/5")},
        {QStringLiteral("version"), 4},
        {QStringLiteral("artifact_ref"), QStringLiteral("activity/5")},
        {QStringLiteral("artifact_version"), 4},
        {QStringLiteral("status"), QStringLiteral("completed")},
        {QStringLiteral("completed_at"), iso(at)},
        {QStringLiteral("summary"), QStringLiteral("重复的成果正文")}});
    request.snapshot.internalWakes.append(QJsonObject{
        {QStringLiteral("ref"), QStringLiteral("wake/5")},
        {QStringLiteral("version"), 2},
        {QStringLiteral("kind"), QStringLiteral("open_wake")},
        {QStringLiteral("own_next_review_at"), iso(at.addSecs(1800))},
        {QStringLiteral("note"), QStringLiteral("重复的内部记录正文")}});
    // 同一 chat/1 同时从跨渠道证据进入统一目录：用于验证“多用途不丢域归属”。
    request.privateEvidence.append(QJsonObject{
        {QStringLiteral("evidence_ref"), QStringLiteral("chat/1")},
        {QStringLiteral("own"), true},
        {QStringLiteral("speaker_role"), QStringLiteral("user")},
        {QStringLiteral("reported_at"), iso(at)},
        {QStringLiteral("text"), QStringLiteral("重复的观察正文")}});
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    QVERIFY(context.scene.ownerPrivate);

    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    // 全部标记为已在其他消息完整序列化，验证“去重但结构化状态保留”。
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("chat/1"), QString(), 0,
                               QStringLiteral("user_statement")).stableKey(),
        QStringLiteral("history:user"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("concern/5"), QString(), 3,
                               QStringLiteral("motivation")).stableKey(),
        QStringLiteral("concern_message"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("reminder/5")).stableKey(),
        QStringLiteral("reminder_message"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("activity/5"), QString(), 4,
                               QStringLiteral("activity")).stableKey(),
        QStringLiteral("activity_message"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("activity/5"), QString(), 4,
                               QStringLiteral("artifact")).stableKey(),
        QStringLiteral("activity_result_message"));
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("wake/5"), QString(), 2).stableKey(),
        QStringLiteral("wake_message"));
    const CognitiveProjection projection = projectModelInput(context, options);
    const QJsonObject snapshot = projection.snapshotJson;

    bool sawObservationDedup = false;
    for (const auto &value : snapshot.value(QStringLiteral("observations")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() != QStringLiteral("chat/1")) continue;
        sawObservationDedup = true;
        QVERIFY(row.value(QStringLiteral("dedup")).toBool());
        QVERIFY(!row.contains(QStringLiteral("text")));
        // 观察：来源/权威性/时间必须保留。
        QVERIFY(row.contains(QStringLiteral("authority")));
        QVERIFY(row.contains(QStringLiteral("at")));
    }
    QVERIFY(sawObservationDedup);

    bool sawCommitmentState = false;
    for (const auto &value : snapshot.value(QStringLiteral("commitments")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() != QStringLiteral("reminder/5")) continue;
        sawCommitmentState = true;
        QVERIFY(row.value(QStringLiteral("dedup")).toBool());
        QVERIFY(!row.contains(QStringLiteral("message")));
        // 委托：状态/到期/有效期保留。
        QCOMPARE(row.value(QStringLiteral("state")).toString(), QStringLiteral("pending"));
        QVERIFY(!row.value(QStringLiteral("due_at")).toString().isEmpty());
        QVERIFY(!row.value(QStringLiteral("expires_at")).toString().isEmpty());
    }
    QVERIFY(sawCommitmentState);

    bool sawActivityState = false;
    for (const auto &value : snapshot.value(QStringLiteral("activities")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() != QStringLiteral("activity/5")) continue;
        sawActivityState = true;
        QVERIFY(row.value(QStringLiteral("dedup")).toBool());
        QVERIFY(!row.contains(QStringLiteral("draft")));
        // 活动：版本/状态/目标/成果元数据保留。
        QCOMPARE(row.value(QStringLiteral("version")).toInt(), 4);
        QCOMPARE(row.value(QStringLiteral("status")).toString(), QStringLiteral("active"));
        QVERIFY(row.contains(QStringLiteral("goal")));
    }
    QVERIFY(sawActivityState);

    bool sawArtifact = false;
    for (const auto &value : snapshot.value(QStringLiteral("recent_activity_results")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() != QStringLiteral("activity/5")) continue;
        sawArtifact = true;
        QVERIFY(row.value(QStringLiteral("dedup")).toBool());
        QVERIFY(!row.contains(QStringLiteral("summary")));
        QCOMPARE(row.value(QStringLiteral("artifact_version")).toInt(), 4);
        QVERIFY(!row.value(QStringLiteral("completed_at")).toString().isEmpty());
    }
    QVERIFY(sawArtifact);

    bool sawWake = false;
    for (const auto &value : snapshot.value(QStringLiteral("internal_wakes")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() != QStringLiteral("wake/5")) continue;
        sawWake = true;
        QVERIFY(row.value(QStringLiteral("dedup")).toBool());
        QVERIFY(!row.contains(QStringLiteral("note")));
        QVERIFY(!row.value(QStringLiteral("own_next_review_at")).toString().isEmpty());
    }
    QVERIFY(sawWake);

    // 同一证据多个用途：chat/1 同时来自 snapshot observations 与历史。
    bool sawMultiPurpose = false;
    for (const auto &evidence : context.evidence) {
        if (evidence.purposes.size() >= 2) sawMultiPurpose = true;
    }
    QVERIFY(sawMultiPurpose);
}

// P0-A T22：事件时间未知的去重引用行必须仍然保留（kept），且不得出现 at。
void CognitiveContextTest::timeContractKeepsDedupRowWithoutEventTime()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.observations.append(fact(QStringLiteral("chat/77"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("时间未知的观察正文"),
                                              QStringLiteral("pet"), QStringLiteral("default"),
                                              QDateTime{}));
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    const QString key = evidenceIdentityForRef(QStringLiteral("chat/77"), QString(), 0,
                                               QStringLiteral("user_statement")).stableKey();
    options.markSerialized(key, QStringLiteral("history:user"));
    const CognitiveProjection projection = projectModelInput(context, options);

    QJsonObject row;
    for (const auto &value : projection.snapshotJson.value(QStringLiteral("observations")).toArray()) {
        const auto candidate = value.toObject();
        if (candidate.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/77")) {
            row = candidate;
            break;
        }
    }
    QVERIFY2(!row.isEmpty(), "事件时间未知的去重引用行必须仍被投影保留");
    QVERIFY(row.value(QStringLiteral("dedup")).toBool());
    QVERIFY(row.contains(QStringLiteral("authority")));
    QCOMPARE(row.value(QStringLiteral("event_time_status")).toString(), QStringLiteral("unknown"));
    QVERIFY2(!row.contains(QStringLiteral("at")), "未知事件时间不得写出兼容位 at");
    QVERIFY(row.value(QStringLiteral("event_time")).isNull());
    QVERIFY2(projection.structuredRefOnlyKeys.contains(key),
             "kept 判据必须接受 unknown 状态（否则去重引用关系会丢失）");
}

// P0-A：同一个事实同时经过 Evidence 与 Snapshot 两条路径时，事件时间语义必须一致。
void CognitiveContextTest::timeContractSameFactConsistentAcrossPaths()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    // chat/88：事件时间已知；chat/89：事件时间未知（但报告时间已知）。
    request.snapshot.observations.append(fact(QStringLiteral("chat/88"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("时间已知的观察正文"),
                                              QStringLiteral("pet"), QStringLiteral("default"), at));
    request.snapshot.observations.append(fact(QStringLiteral("chat/89"),
                                              EvidenceAuthority::UserStatement,
                                              QStringLiteral("时间未知的观察正文"),
                                              QStringLiteral("pet"), QStringLiteral("default"),
                                              QDateTime{}));
    // 同一 ref 再从跨渠道证据进入：此时两条路径都持有同一事实。
    request.privateEvidence.append(QJsonObject{
        {QStringLiteral("evidence_ref"), QStringLiteral("chat/88")},
        {QStringLiteral("own"), true},
        {QStringLiteral("speaker_role"), QStringLiteral("user")},
        {QStringLiteral("reported_at"), iso(at)},
        {QStringLiteral("text"), QStringLiteral("时间已知的观察正文")}});
    request.privateEvidence.append(QJsonObject{
        {QStringLiteral("evidence_ref"), QStringLiteral("chat/89")},
        {QStringLiteral("own"), true},
        {QStringLiteral("speaker_role"), QStringLiteral("user")},
        {QStringLiteral("reported_at"), iso(at)},
        {QStringLiteral("text"), QStringLiteral("时间未知的观察正文")}});
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    const CognitiveProjection projection = projectModelInput(context, options);

    const auto snapshotRow = [&projection](const QString &ref) {
        for (const auto &value : projection.snapshotJson.value(QStringLiteral("observations")).toArray()) {
            const auto row = value.toObject();
            if (row.value(QStringLiteral("ref")).toString() == ref) return row;
        }
        return QJsonObject{};
    };
    const auto evidenceRow = [&projection](const QString &ref) {
        for (const auto &value : projection.privateEvidenceItems) {
            const auto row = value.toObject();
            if (row.value(QStringLiteral("ref")).toString() == ref) return row;
        }
        return QJsonObject{};
    };

    for (const auto &pair : {qMakePair(QStringLiteral("chat/88"), true),
                             qMakePair(QStringLiteral("chat/89"), false)}) {
        const QString ref = pair.first;
        const bool eventKnown = pair.second;
        const QJsonObject fromSnapshot = snapshotRow(ref);
        const QJsonObject fromEvidence = evidenceRow(ref);
        QVERIFY2(!fromSnapshot.isEmpty(), qPrintable(QStringLiteral("snapshot 缺少 %1").arg(ref)));
        QVERIFY2(!fromEvidence.isEmpty(), qPrintable(QStringLiteral("evidence 缺少 %1").arg(ref)));
        const QString expectedStatus = eventKnown ? QStringLiteral("parsed") : QStringLiteral("unknown");
        QCOMPARE(fromSnapshot.value(QStringLiteral("event_time_status")).toString(), expectedStatus);
        QCOMPARE(fromEvidence.value(QStringLiteral("event_time_status")).toString(), expectedStatus);
        QCOMPARE(fromEvidence.value(QStringLiteral("event_time")),
                 fromSnapshot.value(QStringLiteral("event_time")));
        QCOMPARE(fromEvidence.contains(QStringLiteral("at")),
                 fromSnapshot.contains(QStringLiteral("at")));
        if (fromSnapshot.contains(QStringLiteral("at")))
            QCOMPARE(fromEvidence.value(QStringLiteral("at")), fromSnapshot.value(QStringLiteral("at")));
        if (!eventKnown) {
            QVERIFY(!fromSnapshot.contains(QStringLiteral("at")));
            QVERIFY(!fromEvidence.contains(QStringLiteral("at")));
        }
    }
}

void CognitiveContextTest::projectionOriginKindDoesNotCrossMap()
{
    const qlonglong sharedId = 5;
    const QString chatKey = QStringLiteral("chat|chat/%1#user_statement").arg(sharedId);
    const QString reflectionKey = QStringLiteral("reflection|reflection/%1").arg(sharedId);
    const QString wakeKey = QStringLiteral("wake|wake/%1@1").arg(sharedId);
    const QString activityKey = QStringLiteral("activity|activity/%1@1").arg(sharedId);

    {
        const auto options = reviewProjectionOptions(
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("reflection")},
                        {QStringLiteral("owner_statement"), QStringLiteral("来源发言正文")}},
            QStringLiteral("reflection"), sharedId, 1, true, 4096);
        QVERIFY(options.serializedSources.contains(chatKey));
        QVERIFY(options.serializedSources.contains(reflectionKey));
        QVERIFY(!options.serializedSources.contains(wakeKey));
        QCOMPARE(options.serializedSources.value(chatKey),
                 QStringLiteral("review_thread:source_turn"));
    }
    {
        // 关注 thread 没有来源发言原文：不得把 chat/<head> 当成已序列化（B 可见性要求）。
        const auto options = reviewProjectionOptions(
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")},
                        {QStringLiteral("concern"),
                         QJsonObject{{QStringLiteral("ref"), QStringLiteral("concern/5")},
                                     {QStringLiteral("head"), QStringLiteral("reflection/2")}}},
                        {QStringLiteral("since"), QJsonArray{QJsonObject{
                             {QStringLiteral("turn"), 7},
                             {QStringLiteral("text"), QStringLiteral("后续更正")}}}}},
            QStringLiteral("concern"), sharedId, 2, true, 4096);
        QVERIFY(!options.serializedSources.contains(chatKey));
        QVERIFY(!options.serializedSources.contains(reflectionKey));
        QVERIFY(options.serializedSources.contains(QStringLiteral("concern|concern/5")));
        QVERIFY(options.serializedSources.contains(QStringLiteral("reflection|reflection/2#note")));
        QVERIFY(options.serializedSources.contains(
            QStringLiteral("chat|chat/7#user_statement")));
        CognitiveEvidence statement;
        statement.identity = evidenceIdentityForRef(QStringLiteral("chat/7"), QString(), 0,
                                                     QStringLiteral("user_statement"));
        statement.text = QStringLiteral("后续更正");
        QCOMPARE(options.serializedSource(statement), QStringLiteral("review_thread:since"));
        statement.text += QStringLiteral("，但完整原话还有下半句");
        QVERIFY(options.serializedSource(statement).isEmpty());
        statement.text = QStringLiteral("同一引用下的其他正文");
        QVERIFY(options.serializedSource(statement).isEmpty());
        statement.identity = evidenceIdentityForRef(QStringLiteral("chat/7"), QString(), 0,
                                                     QStringLiteral("assistant_expression"));
        QVERIFY(options.serializedSource(statement).isEmpty());
        QVERIFY(!options.serializedSources.contains(wakeKey));
    }
    {
        const QJsonObject thread{
            {QStringLiteral("kind"), QStringLiteral("open_wake")},
            {QStringLiteral("origin"), QJsonObject{
                 {QStringLiteral("kind"), QStringLiteral("open_wake")},
                 {QStringLiteral("ref"), QStringLiteral("wake/5")},
                 {QStringLiteral("id"), sharedId},
                 {QStringLiteral("version"), 1}}}};
        const auto options = reviewProjectionOptions(
            thread, QStringLiteral("open_wake"), sharedId, 1, true, 4096);
        QVERIFY(options.serializedSources.contains(wakeKey));
        // OpenWake 数值 id 不得映射成 chat/reflection 身份。
        QVERIFY(!options.serializedSources.contains(chatKey));
        QVERIFY(!options.serializedSources.contains(reflectionKey));
        QCOMPARE(options.serializedSources.value(wakeKey),
                 QStringLiteral("review_thread:open_wake_origin"));
    }
    {
        const QJsonObject thread{
            {QStringLiteral("kind"), QStringLiteral("activity")},
            {QStringLiteral("activity_ref"), QStringLiteral("activity/5")},
            {QStringLiteral("version"), 1},
            {QStringLiteral("activity"), QJsonObject{}}};
        const auto options = reviewProjectionOptions(
            thread, QStringLiteral("activity"), sharedId, 1, true, 4096);
        QVERIFY(options.serializedSources.contains(activityKey));
        QVERIFY(!options.serializedSources.contains(chatKey));
        QVERIFY(!options.serializedSources.contains(reflectionKey));
        QCOMPARE(options.serializedSources.value(activityKey),
                 QStringLiteral("review_thread:activity"));
    }
    // 反向：同一数值 id 在统一目录里是不同身份。
    const auto chat = evidenceIdentityForRef(QStringLiteral("chat/5"));
    const auto reflection = evidenceIdentityForRef(QStringLiteral("reflection/5"));
    const auto wake = evidenceIdentityForRef(QStringLiteral("wake/5"));
    const auto activity = evidenceIdentityForRef(QStringLiteral("activity/5"));
    QSet<QString> keys{chat.eventKey(), reflection.eventKey(), wake.eventKey(), activity.eventKey()};
    QCOMPARE(keys.size(), 4);
}

void CognitiveContextTest::projectionPurposePriority()
{
    const QDateTime at = nowUtc();
    CognitiveContextBuilder builder(nullptr);
    auto build = [&]() {
        CognitiveContextRequest request = baseRequest();
        request.currentInput = QStringLiteral("在吗");
        request.meta.receivedAtUtc = at;
        request.hasSnapshot = true;
        request.snapshot.builtAtUtc = at;
        for (int i = 0; i < 6; ++i) {
            request.snapshot.observations.append(fact(
                QStringLiteral("chat/%1").arg(300 + i), EvidenceAuthority::UserStatement,
                QString(300, QLatin1Char('o')), QStringLiteral("pet"),
                QStringLiteral("default"), at));
            request.snapshot.motivations.append(SelfMotivation{
                QStringLiteral("concern/%1").arg(400 + i), QStringLiteral("concern"),
                QString(300, QLatin1Char('m')), 1});
            request.snapshot.activities.append(QJsonObject{
                {QStringLiteral("ref"), QStringLiteral("activity/%1").arg(500 + i)},
                {QStringLiteral("version"), 1},
                {QStringLiteral("status"), QStringLiteral("active")},
                {QStringLiteral("goal"), QStringLiteral("目标%1").arg(i)},
                {QStringLiteral("draft"), QString(300, QLatin1Char('d'))}});
        }
        return builder.buildShadow(request);
    };
    const CognitiveContext context = build();
    auto project = [&](const QString &entry, const QString &kind) {
        CognitiveProjectionOptions options;
        options.entry = entry;
        options.reviewKind = kind;
        options.ownerPrivate = true;
        options.snapshotBudgetBytes = 4096;
        return projectModelInput(context, options);
    };
    const auto rowsTruncated = [](const QJsonObject &snapshot, const QString &domain) {
        for (const auto &value : snapshot.value(domain).toArray()) {
            if (value.toObject().value(QStringLiteral("truncated")).toBool()) return true;
        }
        return false;
    };
    const auto orderIndex = [](const CognitiveProjection &projection, const QString &domain) {
        return int(projection.stats.truncationOrder.indexOf(domain));
    };
    // 前台：观察优先级高；低优先动机在观察之前被缩短。
    const auto foreground = project(QStringLiteral("foreground_reply"), {});
    QVERIFY(foreground.stats.snapshotBudgetTrimmed);
    QVERIFY(rowsTruncated(foreground.snapshotJson, QStringLiteral("motivations")));
    const int fgObservation = orderIndex(foreground, QStringLiteral("observations"));
    const int fgMotivation = orderIndex(foreground, QStringLiteral("motivations"));
    QVERIFY(fgMotivation >= 0);
    QVERIFY(fgObservation < 0 || fgObservation > fgMotivation);
    // OpenWake：动机优先级高；观察在动机之前被缩短。
    const auto openWake = project(QStringLiteral("private_review"), QStringLiteral("open_wake"));
    QVERIFY(rowsTruncated(openWake.snapshotJson, QStringLiteral("observations")));
    const int owObservation = orderIndex(openWake, QStringLiteral("observations"));
    const int owMotivation = orderIndex(openWake, QStringLiteral("motivations"));
    QVERIFY(owObservation >= 0);
    QVERIFY(owMotivation < 0 || owObservation < owMotivation);
    // ActivityReview：活动/成果优先级高；观察/动机先被缩短。
    const auto activity = project(QStringLiteral("private_review"), QStringLiteral("activity"));
    const int actObservation = orderIndex(activity, QStringLiteral("observations"));
    const int actMotivation = orderIndex(activity, QStringLiteral("motivations"));
    const int actActivity = orderIndex(activity, QStringLiteral("activities"));
    QVERIFY(actObservation >= 0 || actMotivation >= 0);
    QVERIFY(actActivity < 0
            || (actActivity > actObservation && (actMotivation < 0 || actActivity > actMotivation)));
}

void CognitiveContextTest::projectionReceiptsVisibilityGate()
{
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = nowUtc();
    request.receipts.append(QJsonObject{
        {QStringLiteral("ref"), QStringLiteral("wake:1:1:contact")},
        {QStringLiteral("kind"), QStringLiteral("contact")},
        {QStringLiteral("state"), QStringLiteral("handed_off")},
        {QStringLiteral("outcome"), QStringLiteral("handed_off")},
        {QStringLiteral("updated_at"), iso(nowUtc())},
        {QStringLiteral("channel"), QStringLiteral("pet")},
        {QStringLiteral("session"), QStringLiteral("default")}});
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.receiptsInjected = true;
    auto withReceipts = projectModelInput(context, options);
    QCOMPARE(withReceipts.receipts.size(), 1);
    QCOMPARE(withReceipts.receipts.first().toObject().value(QStringLiteral("outcome")).toString(),
             QStringLiteral("handed_off"));
    options.receiptsInjected = false;
    auto withoutReceipts = projectModelInput(context, options);
    QVERIFY(withoutReceipts.receipts.isEmpty());
}

void CognitiveContextTest::t01UniqueBodyNeverFakeDedup()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    request.snapshot.observations.append(fact(
        QStringLiteral("chat/1"), EvidenceAuthority::UserStatement,
        QStringLiteral("这是唯一一份正文，不允许被裁剪成 dedup"), QStringLiteral("pet"),
        QStringLiteral("default"), at));
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.snapshotBudgetBytes = 120; // 紧张预算
    const CognitiveProjection projection = projectModelInput(context, options);
    QVERIFY(projection.stats.snapshotBudgetTrimmed);
    QCOMPARE(projection.stats.dedupRows, 0);
    QCOMPARE(projection.stats.bRefsTotal, 0);
    bool anyDedup = false;
    for (const QString &domain : {QStringLiteral("observations")}) {
        for (const auto &value : projection.snapshotJson.value(domain).toArray()) {
            const auto row = value.toObject();
            if (row.value(QStringLiteral("dedup")).toBool()) anyDedup = true;
        }
    }
    QVERIFY(!anyDedup);
    // 正文要么被缩短/省略，要么完整；但不会被伪装成“重复引用”。
    QVERIFY(projection.stats.truncatedRows + projection.stats.budgetOmittedRows > 0);
}

void CognitiveContextTest::t02TrimmedOrOmittedSourcesKeepRefsHonest()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    // A：历史中确有正文（可安全 dedup）；B：唯一正文（预算不足时只能省略/缩短）。
    request.snapshot.observations.append(fact(
        QStringLiteral("chat/1"), EvidenceAuthority::UserStatement,
        QStringLiteral("历史里已经完整存在的一段正文"), QStringLiteral("pet"),
        QStringLiteral("default"), at));
    request.snapshot.observations.append(fact(
        QStringLiteral("chat/2"), EvidenceAuthority::UserStatement,
        QStringLiteral("另一条唯一正文不能变成 dedup 引用"), QStringLiteral("pet"),
        QStringLiteral("default"), at));
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.snapshotBudgetBytes = 220;
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("chat/1"), QString(), 0,
                               QStringLiteral("user_statement")).stableKey(),
        QStringLiteral("history:user"));
    const CognitiveProjection projection = projectModelInput(context, options);
    // chat/1 的 dedup 必须带实际来源；chat/2 绝不出现 dedup=true。
    bool sawChat1Dedup = false;
    bool chat2FakeDedup = false;
    for (const auto &value : projection.snapshotJson.value(QStringLiteral("observations")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/1")
            && row.value(QStringLiteral("dedup")).toBool()) {
            sawChat1Dedup = true;
            QCOMPARE(row.value(QStringLiteral("dedup_source")).toString(),
                     QStringLiteral("history:user"));
        }
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/2")
            && row.value(QStringLiteral("dedup")).toBool()) {
            chat2FakeDedup = true;
        }
    }
    if (sawChat1Dedup) {
        QCOMPARE(projection.stats.dedupRows, 1);
    } else {
        // 预算紧张时允许整条省略 dedup 行，但不得留下“无来源的引用”。
        QCOMPARE(projection.stats.dedupRows, 0);
        QVERIFY(projection.refOnlyKeys.isEmpty());
    }
    QVERIFY(!chat2FakeDedup);
    QVERIFY(projection.stats.bRefsInvalid == 0);
    QCOMPARE(projection.stats.bRefsTotal, int(projection.refOnlyKeys.size()));
}

void CognitiveContextTest::t03SamePrefixDifferentEventsNotSubstituted()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    const QString sharedPrefix = QStringLiteral("这是完全相同的前缀文本开头，但事件不同：");
    request.snapshot.observations.append(fact(
        QStringLiteral("chat/1"), EvidenceAuthority::UserStatement,
        sharedPrefix + QStringLiteral("事件A"), QStringLiteral("pet"),
        QStringLiteral("default"), at));
    request.snapshot.observations.append(fact(
        QStringLiteral("chat/2"), EvidenceAuthority::UserStatement,
        sharedPrefix + QStringLiteral("事件B"), QStringLiteral("pet"),
        QStringLiteral("default"), at));
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.markSerialized(
        evidenceIdentityForRef(QStringLiteral("chat/1"), QString(), 0,
                               QStringLiteral("user_statement")).stableKey(),
        QStringLiteral("history:user"));
    const CognitiveProjection projection = projectModelInput(context, options);
    bool chat1Dedup = false;
    bool chat2Full = false;
    for (const auto &value : projection.snapshotJson.value(QStringLiteral("observations")).toArray()) {
        const auto row = value.toObject();
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/1"))
            chat1Dedup = row.value(QStringLiteral("dedup")).toBool();
        if (row.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/2")) {
            chat2Full = !row.value(QStringLiteral("dedup")).toBool()
                && row.value(QStringLiteral("text")).toString().contains(QStringLiteral("事件B"));
        }
    }
    QVERIFY(chat1Dedup);
    QVERIFY2(chat2Full, "相同前缀的不同事件不能被当成同一证据去重");
    QVERIFY(projection.stats.bRefsInvalid == 0);
}

void CognitiveContextTest::t04PostTrimCountsMatchFinalRows()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    for (int i = 0; i < 6; ++i) {
        request.snapshot.observations.append(fact(
            QStringLiteral("chat/%1").arg(900 + i), EvidenceAuthority::UserStatement,
            QString(300, QLatin1Char('o')), QStringLiteral("pet"),
            QStringLiteral("default"), at));
        request.snapshot.motivations.append(SelfMotivation{
            QStringLiteral("concern/%1").arg(950 + i), QStringLiteral("concern"),
            QString(300, QLatin1Char('m')), 1});
    }
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions options;
    options.entry = QStringLiteral("foreground_reply");
    options.ownerPrivate = true;
    options.snapshotBudgetBytes = 900;
    const CognitiveProjection projection = projectModelInput(context, options);
    int rowsInFinal = int(projection.privateEvidenceItems.size()) + int(projection.receipts.size());
    for (const QString &domain : {QStringLiteral("observations"), QStringLiteral("motivations"),
                                  QStringLiteral("inferences"), QStringLiteral("commitments"),
                                  QStringLiteral("activities"), QStringLiteral("recent_activity_results"),
                                  QStringLiteral("internal_wakes")}) {
        rowsInFinal += int(projection.snapshotJson.value(domain).toArray().size());
    }
    QCOMPARE(projection.stats.domainRows, rowsInFinal);
    QCOMPARE(projection.stats.fullRows, int(projection.fullKeys.size()));
    QCOMPARE(projection.stats.dedupRows, int(projection.refOnlyKeys.size()));
    QCOMPARE(projection.stats.snapshotBudgetTrimmed, true);
    const int bytes = QJsonDocument(projection.snapshotJson).toJson(QJsonDocument::Compact).size();
    QVERIFY(bytes <= 900);
}

void CognitiveContextTest::t07ReceiptQueryStateDistinguishable()
{
    auto request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = nowUtc();
    CognitiveContextBuilder builder(nullptr);
    {
        request.receiptsState = QStringLiteral("error");
        const auto context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("execution_receipt")),
                 QStringLiteral("error"));
        QCOMPARE(context.coverage.overall, QStringLiteral("error"));
    }
    {
        request.receiptsState = QStringLiteral("complete");
        const auto context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("execution_receipt")),
                 QStringLiteral("empty"));
    }
    {
        request.receiptsState = QStringLiteral("not_queried");
        const auto context = builder.buildShadow(request);
        QCOMPARE(context.coverage.sourceStates.value(QStringLiteral("execution_receipt")),
                 QStringLiteral("not_queried"));
    }
}

void CognitiveContextTest::t08LongMultiDomainKeepsRequiredSemantics()
{
    const QDateTime at = nowUtc();
    CognitiveContextRequest request = baseRequest();
    request.currentInput = QStringLiteral("在吗");
    request.meta.receivedAtUtc = at;
    request.hasSnapshot = true;
    request.snapshot.builtAtUtc = at;
    for (int i = 0; i < 3; ++i) {
        request.snapshot.observations.append(fact(
            QStringLiteral("chat/%1").arg(700 + i), EvidenceAuthority::UserStatement,
            QString(400, QLatin1Char('o')), QStringLiteral("pet"),
            QStringLiteral("default"), at));
        request.snapshot.selfExpressions.append(fact(
            QStringLiteral("chat/%1").arg(700 + i), EvidenceAuthority::AssistantExpression,
            QString(400, QLatin1Char('s')), QStringLiteral("pet"),
            QStringLiteral("default"), at));
        request.snapshot.inferences.append(fact(
            QStringLiteral("revision/住所/%1").arg(i + 1), EvidenceAuthority::SelfInference,
            QString(400, QLatin1Char('i')), QStringLiteral("pet"),
            QStringLiteral("default"), at));
        request.snapshot.motivations.append(SelfMotivation{
            QStringLiteral("concern/%1").arg(800 + i), QStringLiteral("concern"),
            QString(400, QLatin1Char('m')), i + 1});
        request.snapshot.commitments.append(DelegatedCommitment{
            QStringLiteral("reminder/%1").arg(830 + i), QStringLiteral("reminder"),
            QStringLiteral("pending"), at.addSecs(3600 + i), at.addSecs(7200),
            QString(300, QLatin1Char('c'))});
        request.snapshot.activities.append(QJsonObject{
            {QStringLiteral("ref"), QStringLiteral("activity/%1").arg(840 + i)},
            {QStringLiteral("version"), i + 1},
            {QStringLiteral("status"), QStringLiteral("active")},
            {QStringLiteral("goal"), QStringLiteral("目标%1").arg(i)},
            {QStringLiteral("draft"), QString(400, QLatin1Char('d'))}});
        request.snapshot.recentActivityResults.append(QJsonObject{
            {QStringLiteral("ref"), QStringLiteral("activity/%1").arg(840 + i)},
            {QStringLiteral("version"), i + 1},
            {QStringLiteral("artifact_ref"), QStringLiteral("activity/%1").arg(840 + i)},
            {QStringLiteral("artifact_version"), i + 1},
            {QStringLiteral("status"), QStringLiteral("completed")},
            {QStringLiteral("completed_at"), iso(at)},
            {QStringLiteral("summary"), QString(300, QLatin1Char('r'))}});
        request.snapshot.internalWakes.append(QJsonObject{
            {QStringLiteral("ref"), QStringLiteral("wake/%1").arg(850 + i)},
            {QStringLiteral("version"), i + 1},
            {QStringLiteral("kind"), QStringLiteral("open_wake")},
            {QStringLiteral("own_next_review_at"), iso(at.addSecs(1800))},
            {QStringLiteral("note"), QString(300, QLatin1Char('w'))}});
    }
    CognitiveContextBuilder builder(nullptr);
    const CognitiveContext context = builder.buildShadow(request);
    CognitiveProjectionOptions foreground;
    foreground.entry = QStringLiteral("foreground_reply");
    foreground.ownerPrivate = true;
    foreground.snapshotBudgetBytes = 4096;
    const auto fg = projectModelInput(context, foreground);
    QVERIFY(fg.stats.snapshotBudgetTrimmed);
    // 前台：委托与观察最低语义覆盖优先保留。
    QVERIFY(fg.snapshotJson.value(QStringLiteral("commitments")).toArray().size() >= 1);
    QVERIFY(fg.snapshotJson.value(QStringLiteral("observations")).toArray().size() >= 1);
    // 被省略/缩短必须显式报告。
    QVERIFY(fg.stats.truncatedRows + fg.stats.budgetOmittedRows > 0);
    // ActivityReview：活动与成果优先保留。
    CognitiveProjectionOptions activity = foreground;
    activity.entry = QStringLiteral("private_review");
    activity.reviewKind = QStringLiteral("activity");
    const auto act = projectModelInput(context, activity);
    QVERIFY(act.snapshotJson.value(QStringLiteral("activities")).toArray().size() >= 1);
    QVERIFY(act.snapshotJson.value(QStringLiteral("recent_activity_results")).toArray().size() >= 1);
}

QTEST_MAIN(CognitiveContextTest)
#include "tst_cognitivecontext.moc"
