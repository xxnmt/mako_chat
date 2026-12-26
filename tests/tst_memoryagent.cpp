#include "../src/cognition/contactclaimbinding.h"
#include "projectiondiagnostics.h"
#include <QUuid>
#include "actionoutboxdispatcher.h"
#include <QtTest>
#include <QDateTime>
#include <QSqlQuery>
#include <QSqlDatabase>
#include <QJsonDocument>
#include <QFile>
#include <QSignalSpy>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>
#include <QTcpServer>
#include <QTcpSocket>
#include <memory>
#include "llmservice.h"
#include "actionorigin.h"
#include "actionpolicy.h"
#include "configmanager.h"
#include "cognitivecoordinator.h"
#include "cognitivesnapshot.h"
#include "cognitivecontext.h"
#include "memorydashscope.h"
#include "modelusage.h"

#include "memoryagent.h"
#include "memoryexecutor.h"
#include "memorymanager.h"
#include <QTimeZone>
#include "wakeexposure.h"
#include "runtimelog.h"

#include <QScopeGuard>
#include "memoryrecalltool.h"
#include "memoryrecalltypes.h"
#include "memorytimerange.h"
#include "memorytimeresolver.h"
#include "memorytimeframe.h"
#include "timeframeresolver.h"
#include "memoryoverview.h"
#include "evidenceaudit.h"
#include "expressioncontract.h"
#include "memoryresultjson.h"
#include "debuglog.h"
#include <QImage>

namespace {

// MemoryManager 之外的独立连接：用于伪造"当前活动"的 thought_result（只测试需要）。
class RawSqlConnection
{
public:
    RawSqlConnection(const QString &path, const QString &tag)
        : m_conn(QStringLiteral("tst_agent_raw_") + tag)
    {
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_conn);
        m_db.setDatabaseName(path);
    }
    ~RawSqlConnection()
    {
        if (m_db.isOpen()) m_db.close();
        m_db = QSqlDatabase();
        if (QSqlDatabase::contains(m_conn)) QSqlDatabase::removeDatabase(m_conn);
    }
    bool open() { return m_db.open(); }
    bool exec(const QString &sql, const QString &text = {})
    {
        QSqlQuery q(m_db);
        q.prepare(sql);
        if (!text.isEmpty()) q.addBindValue(text);
        return q.exec();
    }

private:
    QString m_conn;
    QSqlDatabase m_db;
};

QString defaultProactiveExpressionReply()
{
    return QStringLiteral(
        R"({"conversation_action":"reply","evidence_decision":{)"
        R"("question":"是否开口","question_type":"fact","used_evidence":[],)"
        R"("evidence_status":"sufficient","basis":"自发动机",)"
        R"("unresolved_conflicts":[],"consult_required":false,"claims":[]},)"
        R"("sentences":[{"zh_text":"在吗？","ja_text":"いる？",)"
        R"("tags":{"emotion":"neutral","blush":"none","distance":"normal","clothing":"default"}}],)"
        R"("action_claims":[]})");
}

void serveCompletions(QTcpServer &server,QList<QByteArray> &bodies,std::function<QString(int)> respond,
                      std::function<QString(int)> finish=[](int){return QString("stop");},
                      std::function<QJsonObject(int)> usage=[](int){return QJsonObject{};},
                      bool nativeRecall = false,
                      std::function<QByteArray(int)> httpStatus=[](int){return QByteArray("200 OK");})
{
    QObject::connect(&server,&QTcpServer::newConnection,&server,[&server,&bodies,respond,finish,usage,nativeRecall,httpStatus] {
        auto *socket = server.nextPendingConnection();
        QObject::connect(socket,&QTcpSocket::readyRead,socket,[socket,&bodies,respond,finish,usage,nativeRecall,httpStatus] {
            const auto bytes = socket->peek(socket->bytesAvailable());
            const auto header = bytes.indexOf("\r\n\r\n");
            if (header < 0)
                return;
            const auto length = QRegularExpression("content-length: (\\d+)",
                QRegularExpression::CaseInsensitiveOption).match(QString::fromLatin1(bytes.left(header)));
            if (!length.hasMatch() || bytes.size()-header-4 < length.captured(1).toInt())
                return;
            socket->readAll();
            bodies.append(bytes.mid(header+4));
            QString answer = respond(bodies.size());
            if (bodies.last().contains(QString::fromUtf8("【主动交谈表达】").toUtf8())
                && !answer.contains(QStringLiteral("handles"))
                && !answer.contains(QStringLiteral("needs"))
                && !answer.contains(QStringLiteral("conversation_action"))) {
                answer = defaultProactiveExpressionReply();
            }
            QJsonObject msg{{"finish_reason",finish(bodies.size())},{"message",QJsonObject{{"content",answer}}}};
            if (nativeRecall && finish(bodies.size()) == "tool_calls") {
                const QString name = QJsonDocument::fromJson(answer.toUtf8()).object().contains("handles")
                    ? QStringLiteral("memory_read") : QStringLiteral("memory_recall");
                const QJsonObject call{{"id",QString("call_%1").arg(bodies.size())},{"type","function"},
                    {"function",QJsonObject{{"name",name},{"arguments",answer}}}};
                msg["message"] = QJsonObject{{"role","assistant"},{"tool_calls",QJsonArray{call}},{"reasoning_content","mock-round"}};
            }
            QJsonObject envelope{{"choices",QJsonArray{msg}}};
            // R12-2c-final-1：可选 usage（prompt/completion/reasoning tokens），用于验证
            // verifier 完成诊断日志字段；缺省不改变既有 mock 行为。
            const QJsonObject usageObj = usage(bodies.size());
            if (!usageObj.isEmpty()) envelope.insert(QStringLiteral("usage"), usageObj);
            const auto body = QJsonDocument(envelope).toJson();
            socket->write("HTTP/1.1 " + httpStatus(bodies.size())
                          + "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                          + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });
}

// 从请求体里取出"能力清单"那条 system 提示词，返回前缀之后的 JSON 文本。
// 找不到时返回空串，便于断言"没有注入"。
QString capabilityPromptText(const QByteArray &body)
{
    const QString prefix = QStringLiteral(
        "【你当前被授予的能力（服务端核验，只读）。不要声称未列出的能力。】");
    const QJsonArray messages = QJsonDocument::fromJson(body).object()
                                    .value(QStringLiteral("messages")).toArray();
    for (const auto &value : messages) {
        const auto message = value.toObject();
        const QString content = message.value(QStringLiteral("content")).toString();
        if (message.value(QStringLiteral("role")).toString() == QStringLiteral("system")
            && content.startsWith(prefix)) {
            return content.mid(prefix.size());
        }
    }
    return {};
}

// R12-2c-1：从 verifier 请求体里取出用户输入 JSON（request_id/action_key/来源身份/
// payload_digest/预算诊断都在这里）。
QJsonObject verifierUserInput(const QByteArray &body)
{
    const auto messages = QJsonDocument::fromJson(body).object()
                              .value(QStringLiteral("messages")).toArray();
    for (const auto &value : messages) {
        const auto message = value.toObject();
        if (message.value(QStringLiteral("role")).toString() != QStringLiteral("user"))
            continue;
        return QJsonDocument::fromJson(
            message.value(QStringLiteral("content")).toString().toUtf8()).object();
    }
    return {};
}

// 构造 verifier 应答：原样回显 request_id（缺失会被服务端判 schema_invalid 并 withheld）。
// 只用于测试真实 HTTP 契约，不改变服务端判定逻辑。
QString verifierAnswer(const QByteArray &body, const QString &coverage,
                       const QString &result, const QString &reasonCode,
                       const QJsonArray &missingClaims = QJsonArray{})
{
    return QString::fromUtf8(QJsonDocument(QJsonObject{
        {QStringLiteral("request_id"),
         verifierUserInput(body).value(QStringLiteral("request_id")).toString()},
        {QStringLiteral("claim_coverage"), coverage},
        {QStringLiteral("missing_claims"), missingClaims},
        {QStringLiteral("result"), result},
        {QStringLiteral("supporting_refs"), QJsonArray{}},
        {QStringLiteral("reason_code"), reasonCode}}).toJson(QJsonDocument::Compact));
}

// R12-2c-1：延迟应答的 completion mock。请求体收齐后先不回包，测试用 respond(index)
// 手动决定回包时机，用来构造"verifier 晚到/跨 generation"的竞态。
class DeferredCompletionServer
{
public:
    bool listen() { return server.listen(QHostAddress::LocalHost); }
    quint16 port() const { return server.serverPort(); }
    QList<QByteArray> bodies;

    DeferredCompletionServer()
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                const auto bytes = socket->peek(socket->bytesAvailable());
                const auto header = bytes.indexOf("\r\n\r\n");
                if (header < 0) return;
                const auto length = QRegularExpression("content-length: (\\d+)",
                    QRegularExpression::CaseInsensitiveOption).match(
                        QString::fromLatin1(bytes.left(header)));
                if (!length.hasMatch()
                    || bytes.size() - header - 4 < length.captured(1).toInt())
                    return;
                socket->readAll();
                bodies.append(bytes.mid(header + 4));
                sockets.append(socket);
            });
        });
    }

    void respond(int index, const QString &content, const QString &finish = QStringLiteral("stop"))
    {
        if (index < 0 || index >= static_cast<int>(sockets.size()) || !sockets.at(index)) return;
        auto *socket = sockets.at(index);
        const QJsonObject message{{QStringLiteral("finish_reason"), finish},
                                  {QStringLiteral("message"),
                                   QJsonObject{{QStringLiteral("content"), content}}}};
        const auto payload = QJsonDocument(
            QJsonObject{{QStringLiteral("choices"), QJsonArray{message}}}).toJson();
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                      "Content-Length: "
                      + QByteArray::number(payload.size()) + "\r\n\r\n" + payload);
        socket->disconnectFromHost();
        sockets[index] = nullptr;
    }

private:
    QTcpServer server;
    QList<QTcpSocket *> sockets; // socket 由 QTcpServer 托管，测试对象存活期内有效
};

class TestPersonaFile
{
public:
    TestPersonaFile() : path(QDir(ConfigManager::instance().getConfigDirPath()).filePath("prompt.txt"))
    {
        QFile file(path);
        existed = file.open(QIODevice::ReadOnly);
        if (existed) original = file.readAll();
    }

    ~TestPersonaFile()
    {
        if (existed) save(original);
        else QFile::remove(path);
    }

    bool save(const QByteArray &text) const
    {
        return ConfigManager::instance().writeConfigDocument("prompt.txt", text, nullptr);
    }

private:
    QString path;
    bool existed = false;
    QByteArray original;
};

// 语义核验/主动联系用例的配置守卫：写 setting.json + identity.json，析构时恢复原文件。
// 与 tst_actionoutbox 的 ProactiveIdentityGuard 同思路，但额外要求长期记忆与语义核验开启。
class SemanticReviewConfigGuard
{
public:
    SemanticReviewConfigGuard()
    {
        auto &cfg = ConfigManager::instance();
        QFile setting(cfg.getConfigFilePath());
        m_settingExisted = setting.open(QIODevice::ReadOnly);
        if (m_settingExisted) m_setting = setting.readAll();
        setting.close();
        const QString identityPath = cfg.getConfigDirPath() + "/identity.json";
        QFile identity(identityPath);
        m_identityExisted = identity.open(QIODevice::ReadOnly);
        if (m_identityExisted) m_identity = identity.readAll();
        identity.close();
        m_identityPath = identityPath;
    }
    ~SemanticReviewConfigGuard()
    {
        auto &cfg = ConfigManager::instance();
        cfg.writeConfigDocument(QStringLiteral("setting.json"),
                                m_settingExisted ? m_setting : QByteArray("{}"), nullptr);
        if (m_identityExisted) {
            cfg.writeConfigDocument(QStringLiteral("identity.json"), m_identity, nullptr);
        } else {
            QFile::remove(m_identityPath);
            cfg.reloadIdentity();
        }
    }
    bool enable()
    {
        auto &cfg = ConfigManager::instance();
        if (!cfg.writeConfigDocument(QStringLiteral("setting.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                                           QJsonObject{{QStringLiteral("long_term_memory_enabled"), true}}}})
                    .toJson(),
                nullptr))
            return false;
        // 主动联系目标可达、安静时段置空、冷却 0、语义核验开启，避免用例受执行时刻影响。
        return cfg.writeConfigDocument(QStringLiteral("identity.json"), QByteArray(
            R"({"proactive":{"enabled":true,"private_writing":true,"cooldown_seconds":0,)"
            R"("quiet_hours":{"start":"00:00","end":"00:00"},)"
            R"("targets":[{"channel":"pet","session_id":"default"}]},)"
            R"("cognition":{"semantic_verifier":{"enabled":true,"max_verifier_calls":1,"max_repairs":1}}})"),
            nullptr);
    }

private:
    QString m_identityPath;
    QByteArray m_setting;
    QByteArray m_identity;
    bool m_settingExisted = false;
    bool m_identityExisted = false;
};

// 造一个到期关注（来源轮次 + close 收口 + consider），再把关注重新领取到 pending。
// close 仍作为前台状态记录，但不再抑制主动联系。
// 返回 turn，*version 为本次到期回顾版本；失败返回 0。
qlonglong seedDueConcernForSemanticReview(MemoryManager &db, const QString &path,
                                          const QString &tag, int *version,
                                          const QString &statement = QStringLiteral("明天想去看海"),
                                          const QDateTime &reported = QDateTime::currentDateTimeUtc())
{
    RequestMeta meta;
    meta.channel = Channel::kPet;
    meta.sessionId = Channel::kDefaultSession;
    meta.subject = QStringLiteral("user");
    meta.turnKind = QStringLiteral("reply");
    meta.eventId = meta.runId = QStringLiteral("semantic-coverage-%1").arg(tag);
    meta.receivedAtUtc = reported;
    const auto turn = db.recordInput(statement, meta, true);
    if (turn <= 0 || !db.recordQuiet(turn, QStringLiteral("close"))) return 0;
    const auto claim = db.claimPrivateReflection(12, 60);
    if (claim.value(QStringLiteral("id")).toInteger() != turn) return 0;
    if (!db.finishPrivateReflection(turn, 1, QStringLiteral("consider"),
                                    statement, QJsonObject{}, QJsonArray{},
                                    QJsonObject{}, QString{}, QJsonObject{}))
        return 0;
    {
        RawSqlConnection raw(path, tag);
        if (!raw.open()) return 0;
        if (!raw.exec(QStringLiteral("UPDATE private_reflection SET next_check_at=unixepoch()-1 "
                                     "WHERE turn_id=%1").arg(turn)))
            return 0;
        if (!raw.exec(QStringLiteral("UPDATE thought_review_log SET started_at=started_at-120")))
            return 0;
    }
    const auto context = db.claimDueConcern(12, 60);
    if (context.value(QStringLiteral("id")).toInteger() != turn) return 0;
    if (version) *version = context.value(QStringLiteral("version")).toInt();
    return turn;
}

// R12-1a：OpenWake 运行时用例的配置守卫。setting.json 打开长期记忆；identity.json
// 保持 privateWriting=false / proactive=false，只启用 cognition.open_wake，用来验证
// OpenWake 是独立的内部认知入口。析构时恢复原文件，避免影响其它用例。
class OpenWakeConfigGuard
{
    static bool save(const QString &file, const QByteArray &data, const char *stage)
    {
        QString error;
        if (ConfigManager::instance().writeConfigDocument(file, data, &error)) return true;
        qWarning() << "OpenWake fixture" << stage << file
                   << (error.isEmpty() ? "reload" : "validation_or_save")
                   << (error.isEmpty() ? QByteArray() :
                       QCryptographicHash::hash(error.toUtf8(), QCryptographicHash::Sha256).toHex().left(12));
        return false;
    }
public:
    OpenWakeConfigGuard()
    {
        auto &cfg = ConfigManager::instance();
        QFile setting(cfg.getConfigFilePath());
        m_settingExisted = setting.open(QIODevice::ReadOnly);
        if (m_settingExisted) m_setting = setting.readAll();
        setting.close();
        m_identityPath = cfg.getConfigDirPath() + "/identity.json";
        QFile identity(m_identityPath);
        m_identityExisted = identity.open(QIODevice::ReadOnly);
        if (m_identityExisted) m_identity = identity.readAll();
        identity.close();
    }
    ~OpenWakeConfigGuard()
    {
        auto &cfg = ConfigManager::instance();
        save(QStringLiteral("setting.json"), m_settingExisted ? m_setting : QByteArray("{}"), "restore");
        if (m_identityExisted) {
            save(QStringLiteral("identity.json"), m_identity, "restore");
        } else {
            QFile::remove(m_identityPath);
            cfg.reloadIdentity();
        }
    }
    // dailyLimit<0 时不写 daily_limit，沿用配置默认值 3。
    bool write(const QJsonObject &openWake, const QJsonObject &proactiveOverrides = {},
               int dailyLimit = -1)
    {
        if (!save(QStringLiteral("setting.json"),
                QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                                           QJsonObject{{QStringLiteral("long_term_memory_enabled"), true}}}})
                    .toJson(),
                "setup"))
            return false;
        QJsonObject proactive{{QStringLiteral("enabled"), false},
                              {QStringLiteral("private_writing"), false},
                              {QStringLiteral("idle_seconds"), 0}};
        for (auto it = proactiveOverrides.constBegin(); it != proactiveOverrides.constEnd(); ++it)
            proactive.insert(it.key(), it.value());
        if (dailyLimit >= 0) proactive.insert(QStringLiteral("daily_limit"), dailyLimit);
        const QJsonObject root{
            {QStringLiteral("proactive"), proactive},
            {QStringLiteral("cognition"), QJsonObject{{QStringLiteral("open_wake"), openWake}}}};
        return save(QStringLiteral("identity.json"), QJsonDocument(root).toJson(QJsonDocument::Compact), "setup");
    }

private:
    QString m_identityPath;
    QByteArray m_setting;
    QByteArray m_identity;
    bool m_settingExisted = false;
    bool m_identityExisted = false;
};

QJsonObject openWakeTestJson(bool enabled, int maxPerDay, int maxNonOpen = 3,
                             int sharedBudgetPercent = 30)
{
    return QJsonObject{{QStringLiteral("enabled"), enabled},
                       {QStringLiteral("allow_contact"), false},
                       {QStringLiteral("initial_delay_seconds"), 60},
                       {QStringLiteral("min_interval_seconds"), 300},
                       {QStringLiteral("default_interval_seconds"), 300},
                       {QStringLiteral("max_interval_seconds"), 86400},
                       {QStringLiteral("max_non_open_jobs_when_due"), maxNonOpen},
                       {QStringLiteral("max_model_steps_per_wake"), 3},
                       {QStringLiteral("max_per_day"), maxPerDay},
                       {QStringLiteral("shared_budget_percent"), sharedBudgetPercent}};
}

// OpenWake rest/reflect 的合法 proposal（_origin 由服务端回显，测试里显式给出）。
QJsonObject openWakeProposal(const QJsonObject &origin, const QString &decision,
                             const QString &note = {}, int afterMinutes = 30)
{
    QJsonObject proposal{{QStringLiteral("schema_version"), 1},
                         {QStringLiteral("decision"), decision},
                         {QStringLiteral("next_wake"),
                          QJsonObject{{QStringLiteral("mode"), QStringLiteral("after")},
                                      {QStringLiteral("after_minutes"), afterMinutes}}},
                         {QStringLiteral("_origin"), origin}};
    if (!note.isEmpty()) proposal.insert(QStringLiteral("note"), note);
    return proposal;
}

bool execMemorySql(const QString &sql)
{
    QSqlQuery query(QSqlDatabase::database("memory_db_connection"));
    return query.exec(sql);
}

qint64 scalarMemorySql(const QString &sql)
{
    QSqlQuery query(QSqlDatabase::database("memory_db_connection"));
    if (!query.exec(sql) || !query.next()) return -1;
    return query.value(0).toLongLong();
}

QString textMemorySql(const QString &sql)
{
    QSqlQuery query(QSqlDatabase::database("memory_db_connection"));
    if (!query.exec(sql) || !query.next()) return {};
    return query.value(0).toString();
}

// R12-1b：新 saveQATurn 不再写 chat_history.thought；仍在验证 legacy 适配/旧写作路径的
// 用例必须显式造"存量活动行"。
static qlonglong seedLegacyThoughtAgent(MemoryManager &db, const QString &interest,
                                        const QString &channel = Channel::kPet,
                                        const QString &session = Channel::kDefaultSession,
                                        const QString &userText = QStringLiteral("legacy write"))
{
    Q_UNUSED(db)
    const auto nowIso = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    QSqlQuery q(QSqlDatabase::database("memory_db_connection"));
    q.prepare(QStringLiteral(
        "INSERT INTO chat_history(user_input,raw_reply,channel,session_id,speaker,sensitive,"
        "turn_kind,subject,thought,thought_result,review_after,timestamp) "
        "VALUES(?,'',?,?,?,0,'reply','user',?,?,0,datetime('now','localtime'))"));
    q.addBindValue(userText);
    q.addBindValue(channel);
    q.addBindValue(session);
    q.addBindValue(QStringLiteral("欧尼酱"));
    q.addBindValue(interest);
    const QJsonObject initial{
        {QStringLiteral("status"), QStringLiteral("active")},
        {QStringLiteral("goal_kind"), QStringLiteral("interest")},
        {QStringLiteral("created_at"), nowIso},
        {QStringLiteral("updated_at"), nowIso},
        {QStringLiteral("artifact_ref"), QString{}}};
    q.addBindValue(QString::fromUtf8(QJsonDocument(initial).toJson(QJsonDocument::Compact)));
    if (!q.exec()) return 0;
    const qlonglong id = q.lastInsertId().toLongLong();
    if (id <= 0) return 0;
    QSqlQuery source(QSqlDatabase::database("memory_db_connection"));
    source.prepare(QStringLiteral(
        "UPDATE chat_history SET thought_result=json_set(thought_result,'$.source_turn',?) "
        "WHERE id=?"));
    source.addBindValue(id);
    source.addBindValue(id);
    if (!source.exec()) return 0;
    return id;
}

// 把 OpenWake 调度拨到"现在到期"，并回拨回顾冷却，模拟等待期已过。
bool rewindOpenWakeClock()
{
    return execMemorySql(QStringLiteral("UPDATE thought_review_log SET started_at=started_at-120"))
        && execMemorySql(QStringLiteral("UPDATE open_wake_state SET next_due_at=unixepoch()-1"));
}

// 造一个可领取的新来源回顾（recordInput + close 收口），返回 turn。
qlonglong seedRuntimeReflectionSource(MemoryManager &db, const QString &tag)
{
    RequestMeta meta;
    meta.eventId = meta.runId = QStringLiteral("runtime-source-%1").arg(tag);
    meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
    const auto turn = db.recordInput(QStringLiteral("今天把窗台擦干净了"), meta, true);
    if (turn <= 0 || !db.recordQuiet(turn, QStringLiteral("close"))) return 0;
    return turn;
}

MemoryAgentScope ownerGroupScope(const QString &groupId, const QDateTime &now)
{
    MemoryAgentScope scope;
    scope.requestId = QStringLiteral("test-agent");
    scope.channel = Channel::kQQGroup;
    scope.sessionId = groupId;
    scope.viewerPersonId = QStringLiteral("owner");
    scope.viewerIsOwner = true;
    scope.allowedGroupIds = {groupId};
    scope.membershipVerified = true;
    scope.maxResults = 8;
    scope.timeoutMs = 500;
    scope.maxRounds = 2;

    scope.access.viewerPersonId = QStringLiteral("owner");
    scope.access.channel = Channel::kQQGroup;
    scope.access.sessionId = groupId;
    scope.access.allowedGroupIds = {groupId};
    scope.access.viewerIsOwner = true;
    scope.access.membershipVerified = true;

    scope.recentQueryTemplate.viewerIds = {QStringLiteral("20001")};
    scope.recentQueryTemplate.viewerPersonId = QStringLiteral("owner");
    scope.recentQueryTemplate.locationChannel = Channel::kQQGroup;
    scope.recentQueryTemplate.locationSessionId = groupId;
    scope.recentQueryTemplate.allowedGroupIds = {groupId};
    scope.recentQueryTemplate.since = now.addSecs(-3600);
    scope.recentQueryTemplate.perGroupCandidateLimit = 50;
    scope.recentQueryTemplate.maxGroups = 2;
    scope.recentQueryTemplate.itemLimit = 10;
    scope.recentQueryTemplate.itemLimitOverview = 50;
    scope.recentQueryTemplate.charBudget = 1200;
    scope.recentQueryTemplate.overviewCharBudget = 2200;
    scope.recentQueryTemplate.hotWindowItems = 10;
    scope.recentQueryTemplate.warmLineMaxChars = 24;
    return scope;
}

MemoryAgentScope ownerPrivateScope(const QDateTime &now, bool crossChannel)
{
    MemoryAgentScope scope;
    scope.requestId = QStringLiteral("test-private");
    scope.channel = Channel::kQQPrivate;
    scope.sessionId = QStringLiteral("2014366825");
    scope.viewerPersonId = QStringLiteral("owner");
    scope.viewerIsOwner = true;
    scope.allowedGroupIds = {QStringLiteral("30001")};
    scope.membershipVerified = true;
    scope.maxResults = 8;
    scope.timeoutMs = 500;
    scope.maxRounds = 2;
    scope.ownerCrossChannelPrivate = crossChannel;
    scope.access.viewerPersonId = QStringLiteral("owner");
    scope.access.channel = Channel::kQQPrivate;
    scope.access.sessionId = scope.sessionId;
    scope.access.allowedGroupIds = scope.allowedGroupIds;
    scope.access.viewerIsOwner = true;
    scope.access.membershipVerified = true;
    scope.recentQueryTemplate.viewerIds = {QStringLiteral("20001")};
    scope.recentQueryTemplate.viewerPersonId = QStringLiteral("owner");
    scope.recentQueryTemplate.locationChannel = Channel::kQQPrivate;
    scope.recentQueryTemplate.locationSessionId = scope.sessionId;
    scope.recentQueryTemplate.allowedGroupIds = scope.allowedGroupIds;
    scope.recentQueryTemplate.since = now.addSecs(-3600);
    scope.recentQueryTemplate.perGroupCandidateLimit = 50;
    scope.recentQueryTemplate.maxGroups = 2;
    scope.recentQueryTemplate.itemLimit = 10;
    scope.recentQueryTemplate.itemLimitOverview = 50;
    scope.recentQueryTemplate.charBudget = 1200;
    scope.recentQueryTemplate.overviewCharBudget = 2200;
    scope.recentQueryTemplate.hotWindowItems = 10;
    scope.recentQueryTemplate.warmLineMaxChars = 24;
    return scope;
}

qlonglong makeInteraction(MemoryManager &mm,
                          const QString &groupId,
                          const QString &message,
                          const QString &senderId,
                          const QString &senderName)
{
    const QDateTime now = QDateTime::currentDateTime();
    if (!mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup, groupId,
                           QStringLiteral("message"), message,
                           QStringLiteral("ma-%1").arg(senderId),
                           QStringLiteral("in"), senderId, senderName,
                           QString(), now.addSecs(-30))) {
        return -1;
    }
    const QList<RawEvent> events = mm.getUnprocessedGroupEvents(groupId, 10);
    if (events.isEmpty()) {
        return -1;
    }
    InteractionDraft draft;
    draft.channel = Channel::kQQGroup;
    draft.sessionId = groupId;
    draft.startedAt = events.first().occurredAt;
    draft.endedAt = events.first().occurredAt;
    draft.sourceEventIds = {QString::number(events.first().id)};
    return mm.createInteractionBatch(draft, {events.first().id});
}

qlonglong makeInteractionAt(MemoryManager &mm,
                            const QString &groupId,
                            const QDateTime &at,
                            const QString &message,
                            const QString &senderId,
                            const QString &senderName)
{
    if (!mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup, groupId,
                           QStringLiteral("message"), message,
                           QStringLiteral("mt-%1-%2").arg(senderId).arg(at.toMSecsSinceEpoch()),
                           QStringLiteral("in"), senderId, senderName,
                           QString(), at)) {
        return -1;
    }
    const QList<RawEvent> events = mm.getUnprocessedGroupEvents(groupId, 10);
    if (events.isEmpty()) {
        return -1;
    }
    InteractionDraft draft;
    draft.channel = Channel::kQQGroup;
    draft.sessionId = groupId;
    draft.startedAt = events.first().occurredAt;
    draft.endedAt = events.first().occurredAt;
    draft.sourceEventIds = {QString::number(events.first().id)};
    return mm.createInteractionBatch(draft, {events.first().id});
}

// R12-0 日志降噪断言用：捕获 qInfo/qDebug 行（安装期间不转发到默认处理器）。
// 只在单线程测试中使用，作用域退出时恢复之前的处理器。
class MessageCapture
{
public:
    struct Line {
        QtMsgType type;
        QString message;
    };
    MessageCapture()
    {
        s_active = this;
        m_previous = qInstallMessageHandler(&MessageCapture::handle);
    }
    ~MessageCapture()
    {
        qInstallMessageHandler(m_previous);
        s_active = nullptr;
    }
    QList<Line> lines() const { return m_lines; }

private:
    static void handle(QtMsgType type, const QMessageLogContext &, const QString &message)
    {
        if (!s_active) return;
        s_active->m_lines.append({type, message});
    }
    static MessageCapture *s_active;
    QtMessageHandler m_previous = nullptr;
    QList<Line> m_lines;
};
MessageCapture *MessageCapture::s_active = nullptr;

} // namespace

class TestMemoryAgent : public QObject
{
    Q_OBJECT

private slots:
    void memoryRevisionKeepsLookup_data()
    {
        QTest::addColumn<QString>("change");
        for (const auto *name : {"revision","delete","reload"})
            QTest::newRow(name) << QString(name);
    }

    void memoryRevisionKeepsLookup()
    {
        QFETCH(QString,change);
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &config = ConfigManager::instance();
        QVERIFY(config.writeConfigDocument("setting.json",R"({"memory":{"agent_protocol":"native"}})",nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("requery.db"));
        RequestMeta meta;
        meta.eventId = meta.runId = "past";
        QVERIFY(db.saveQATurn("野餐集合点叫蓝桥。","{}",{},meta));
        auto revise = [&](const QString &text) {
            RequestMeta m;
            m.eventId=text;
            const auto prev=db.matterHeads("user");
            const auto head=prev.isEmpty()?QJsonObject{}:prev.first().toObject();
            if (!db.enqueueObservation(m,text)) return false;
            QJsonObject row{{"matter",head["matter"].toString()},{"version",head["version"].toInteger()},
                {"topic","盆栽"},{"quote",text},{"status","confirmed"},{"kind","self_report"},{"understanding",text}};
            return db.commitObservation(db.pendingObservation()["source"].toInteger(),
                {{"outcome","updated"},{"changes",QJsonArray{row}}});
        };
        QVERIFY(revise("盆栽在南窗"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        bool changed=false;
        serveCompletions(server,bodies,[&](int n)->QString{
            if (n==1) return R"({"needs":[{"id":"test","query":"野餐集合点","kinds":["chat_history"]}]})";
            if (n==2) {
                if (change=="revision") changed=revise("盆栽搬到西窗");
                if (change=="delete") changed=db.deleteTurnByID(1);
                if (change=="reload") { config.reloadIdentity(); changed=true; }
            }
            return R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})";
        },[](int n){return QString(n==1?"tool_calls":"stop");},[](int){return QJsonObject{};},true);
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setCognitiveContextActualEnabled(true);
        model.setMemoryManager(&db);
        QSignalSpy spoken(&model,&LLMService::sentencesReady), failed(&model,&LLMService::replyAbnormal);
        meta.runId=meta.eventId="now";
        model.askDeepSeek("盆栽呢？",{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size()+failed.size(),1,8000);
        QVERIFY(changed);
        if (change!="revision") {
            QCOMPARE(bodies.size(),2);
            QCOMPARE(failed.size(),1);
            QCOMPARE(failed.first().first().toString(),QString("memory_access_changed"));
            return;
        }
        QCOMPARE(spoken.size(),1);
        QCOMPARE(bodies.size(),3);
        QVERIFY(bodies.last().contains("盆栽搬到西窗"));
        auto preserved=[](QByteArray body) {
            QJsonArray out;
            for (const auto &v : QJsonDocument::fromJson(body).object()["messages"].toArray()) {
                const auto msg=v.toObject();
                if (msg["role"]=="tool" || msg.contains("tool_calls") ||
                    msg["content"].toString().contains("统一时间与权限")) out.append(msg);
            }
            return out;
        };
        QCOMPARE(preserved(bodies[1]).size(),3);
        QCOMPARE(preserved(bodies.last()),preserved(bodies[1]));
        QVERIFY(bodies.last().contains("蓝桥"));
        QCOMPARE(model.lastEvidenceDirectory()["item:1"].toObject()["action_ref"].toString(),QString("chat/1"));
    }

    void experienceAcrossSessions()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("experience.db"));
        RequestMeta m;
        MemoryAgentScope scope;
        scope.channel=m.channel;
        scope.sessionId=m.sessionId;
        scope.viewerIsOwner=true;
        scope.ownerCrossChannelPrivate=true;
        scope.recentQueryTemplate.viewerIds.append("111222333");
        m.receivedAtUtc=QDateTime::currentDateTimeUtc().addDays(-10);
        m.eventId="before";
        QVERIFY(db.saveQATurn("画展本来在东馆","{}",{},m));
        m.channel=Channel::kQQPrivate;
        m.sessionId=m.actorId="111222333";
        m.receivedAtUtc=m.receivedAtUtc.addDays(5);
        m.eventId="after";
        QVERIFY(db.saveQATurn("画展改到西馆","{}",{},m));
        QVERIFY(db.rebuildSearchIndex());
        QVERIFY(!memoryCues("那辆车后来怎么样").contains("后来"));
        auto rows=recallExperience(&db,scope,"画展");
        QCOMPARE(rows.size(),2);
        QCOMPARE(rows.last().toObject()["text"].toString(),QString("画展改到西馆"));
        scope.ownerCrossChannelPrivate=false;
        QCOMPARE(recallExperience(&db,scope,"画展").size(),1);
        scope.viewerIsOwner=false;
        QVERIFY(recallExperience(&db,scope,"画展").isEmpty());
    }

    void associationBudgetProtectsCorrections()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("budget.db"));
        RequestMeta meta;
        MemoryAgentScope scope;
        scope.channel=meta.channel;
        scope.sessionId=meta.sessionId;
        scope.viewerIsOwner=true;
        int i=0;
        const auto save=[&](const QString &line){
            meta.eventId=meta.runId=QString::number(++i);
            meta.receivedAtUtc=QDateTime::currentDateTimeUtc().addDays(-4).addSecs(i*30);
            return db.saveQATurn(line,"{}",{},meta);
        };
        const auto pad=QString(310,QChar(0x7532));
        QVERIFY(save(QString("茶展").repeated(175)));
        QVERIFY(save("茶展在西楼"));
        QVERIFY(save("诗会原定周六"));
        const auto followUp=QString("后来取消了，因为天气预报说从周五开始会连续下暴雨，大家都觉得还是留在家比较好");
        QVERIFY(save(followUp));
        QVERIFY(save("书展原定周五"));
        QVERIFY(save("后来取消了"+QString(330,QChar(0x7532))));
        QVERIFY(save("茶会原定周五"));
        QVERIFY(save("茶会取消了"+QString(330,QChar(0x7532))));
        QVERIFY(save("花展原定周末"+pad));
        QVERIFY(save("后来取消了，已经不打算去了"));
        QVERIFY(save("画展原定周五"));
        const auto correction=QString("画展已经决定取消了")+pad;
        QVERIFY(save(correction));
        QVERIFY(db.rebuildSearchIndex());
        const auto read=[&](const QString &term){
            auto q=experienceQuery(&db,scope,term);
            q.terms={term};
            return readExperience(q);
        };
        QCOMPARE(read("茶展").at(0).toObject()["text"].toString(),QString("茶展在西楼"));
        QVERIFY(read("茶会").isEmpty());
        QVERIFY(read("书展").isEmpty());
        const auto revised=read("诗会");
        QCOMPARE(revised.size(),2);
        QCOMPARE(revised.last().toObject()["text"].toString(),followUp);
        QVERIFY(read("花展").isEmpty());
        const auto items=read("画展");
        QCOMPARE(items.size(),1);
        QCOMPARE(items.first().toObject()["text"].toString(),correction);
    }

    void associationRelevanceAndBoundaries()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("bounded.db"));
        RequestMeta m;
        MemoryAgentScope scope;
        scope.channel=m.channel;
        scope.sessionId=m.sessionId;
        scope.viewerIsOwner=true;
        int n=0;
        auto save=[&](const QString &text){
            m.eventId=QString::number(++n);
            m.receivedAtUtc=QDateTime::currentDateTimeUtc().addDays(-7).addSecs(30*n);
            return db.saveQATurn(text,"{}",{},m);
        };
        QVERIFY(save("手工课原定在东楼"));
        QVERIFY(save("手工课取消了，没去"));
        QVERIFY(save("相机不用退了"));
        QVERIFY(save("相机包已经退了"));
        QVERIFY(save("球拍和球拍套都想退"));
        QVERIFY(save("球拍已经退了"));
        QVERIFY(save("球拍套不退了"));
        QVERIFY(save("吉他和吉他包都想退"));
        QVERIFY(save("吉他已经预约退货"));
        QVERIFY(save("吉他确定要退"));
        QVERIFY(save("吉他包不退了"));
        QVERIFY(save("车票我买好了"));
        m.sensitive=true;
        QVERIFY(save("私下谈的另一件事"));
        m.sensitive=false;
        QVERIFY(save("后来改成周三了"));
        for (int i=0;i<72;++i) QVERIFY(save("周末出发去公园散步"+QString::number(i)));
        QVERIFY(db.rebuildSearchIndex());
        const auto items=recallExperience(&db,scope,"手工课周末出发去哪个教室");
        QCOMPARE(items.size(),2);
        QCOMPARE(items.last().toObject()["text"].toString(),QString("手工课取消了，没去"));
        MemoryAgentTools tools(&db,scope);
        QString error;
        const auto search=tools.execute("memory_search",{{"query","手工课周末出发去哪个教室"},
            {"kinds",QJsonArray{"chat_history"}},{"limit",4}},&error);
        QVERIFY2(error.isEmpty(),qPrintable(error));
        QVERIFY(QJsonDocument(search).toJson().contains(QString("手工课取消了").toUtf8()));
        QCOMPARE(recallExperience(&db,scope,"相机").size(),1);
        QCOMPARE(recallExperience(&db,scope,"车票").size(),1);
        const auto joint=recallExperience(&db,scope,"球拍");
        QCOMPARE(joint.size(),3);
        QCOMPARE(joint.last().toObject()["text"].toString(),QString("球拍套不退了"));
        const auto crowded=recallExperience(&db,scope,"吉他");
        const auto projected=QJsonDocument(crowded).toJson();
        QVERIFY(projected.contains(QString("吉他确定要退").toUtf8()));
        QVERIFY(!projected.contains(QString("都想退").toUtf8())
                || projected.contains(QString("吉他包不退了").toUtf8()));
        QVERIFY(recallExperience(&db,scope,"就是今天呀").isEmpty());
        QVERIFY(recallExperience(&db,scope,"鲸鱼").isEmpty());
        auto query=experienceQuery(&db,scope,"火车");
        query.model="synthetic";
        query.embedding={1,0};
        for (const auto &value : db.memoryChunksForEmbedding(0)) {
            const auto row=value.toObject();
            if (row["text"]!="车票我买好了") continue;
            const float v[]={1,0};
            QVERIFY(db.storeChunkEmbedding(row["id"].toInteger(),query.model,2,
                QByteArray(reinterpret_cast<const char *>(v),sizeof(v)),row["content_hash"].toString()));
        }
        QCOMPARE(readExperience(query).size(),1);
        std::atomic_bool stop=true;
        QVERIFY(readExperience(query,&stop).isEmpty());
        query.embedding.append(0);
        QVERIFY(readExperience(query).isEmpty());
        query.embedding.removeLast();
        query.model="other";
        QVERIFY(readExperience(query).isEmpty());
    }

    void profileOriginalAndRevisions()
    {
        QTemporaryDir dir;
        const auto file=dir.filePath("profile-source.db");
        RequestMeta m;
        m.eventId="test";
        QJsonObject row{{"subject","user"},{"key","杯子"},{"value","我喜欢蓝杯"},
                        {"original","我喜欢蓝杯"},{"previous",""}};
        {
            MemoryManager db(file);
            const auto id=db.recordInput("我喜欢蓝杯",m,false);
            QVERIFY(id>0);
            row["source_turn"]=id;
            auto fragment=row;
            fragment["value"]="蓝杯";
            QVERIFY(!db.applyProfileUpdate(fragment,m));
            QVERIFY(db.applyProfileUpdate(row,m));
            QVERIFY(!db.applyProfileUpdate(row,m));
            m.eventId="test2";
            const auto next=db.recordInput("我喜欢白杯",m,false);
            auto change=row;
            change["source_turn"]=next;
            change["value"]="我喜欢白杯";
            change["original"]="我喜欢白杯";
            QVERIFY(!db.applyProfileUpdate(change,m));
            change["previous"]="我喜欢蓝杯";
            change["value"]="他喜欢红杯";
            QVERIFY(!db.applyProfileUpdate(change,m));
            change["value"]="我喜欢白杯";
            QVERIFY(db.applyProfileUpdate(change,m));
            row["previous"]="我喜欢白杯";
            QVERIFY(!db.applyProfileUpdate(row,m));
        }
        MemoryManager reopened(file);
        const auto profiles=reopened.getCharacterProfiles("user");
        QCOMPARE(profiles.size(),1);
        QCOMPARE(profiles.first().value,QString("我喜欢白杯"));
        QSqlQuery q(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(q.exec("DELETE FROM chat_history"));
        QVERIFY(reopened.getCharacterProfiles("user").isEmpty());
    }

    void privateAssociationWindow_data()
    {
        QTest::addColumn<QByteArray>("mode");
        QTest::newRow("off") << QByteArray("0");
        QTest::newRow("anchor") << QByteArray("anchor");
        QTest::newRow("context") << QByteArray("1");
    }

    void privateAssociationWindow()
    {
        QFETCH(QByteArray,mode);
        const auto previous=qgetenv("MAKO_MEMORY_ASSOCIATION");
        auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("MAKO_MEMORY_ASSOCIATION");
            else qputenv("MAKO_MEMORY_ASSOCIATION",previous);
        });
        qputenv("MAKO_MEMORY_ASSOCIATION",mode);
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",
            R"({"memory":{"agent_enabled":true,"agent_protocol":"native","agent_mode":"tool","owner_cross_channel_private":false}})",nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("association.db"));
        RequestMeta meta;
        const auto then=QDateTime::currentDateTimeUtc().addDays(-24);
        int n=0;
        const auto save=[&](const QString &message){
            meta.receivedAtUtc=then.addSecs(50*(++n));
            meta.eventId=QString::number(n);
            return db.saveQATurn(message,"{}",{},meta);
        };
        QVERIFY(save("港口模型的纪念品我先放在红盒里。"));
        QVERIFY(save("盖子坏了。"));
        QVERIFY(save("后来换成木匣了。"));
        meta.sensitive=true;
        QVERIFY(save("港口模型不能透露的编号。"));
        meta.sensitive=false;
        meta.channel=Channel::kQQPrivate;
        meta.sessionId=meta.actorId="333444555";
        QVERIFY(save("港口模型只在别处提过的暗号。"));
        QVERIFY(db.rebuildSearchIndex());
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int){
            return QString(R"({"sentences":[{"zh_text":"嗯","ja_text":"うん","tags":{"emotion":"happy"}}]})");
        });
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy spoken(&model,&LLMService::sentencesReady);
        RequestMeta now;
        now.runId=now.eventId="association";
        model.askDeepSeek("港口模型呢？",{},now);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(),1,8000);
        QCOMPARE(bodies.size(),1);
        const auto messages=QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray();
        QByteArray memory;
        for (const auto &msg : messages) {
            const auto content=msg.toObject()["content"].toString();
            if (content.contains("past_conversation")) memory=content.toUtf8();
        }
        QCOMPARE(memory.contains("红盒"),mode!="0");
        QCOMPARE(memory.contains("盖子坏了"),mode=="1");
        QCOMPARE(memory.contains("木匣"),mode=="1");
        QVERIFY(!memory.contains("编号") && !memory.contains("暗号"));
    }

    void deliveryIsConsistentAcrossMemoryReaders()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("delivery.db"));
        RequestMeta m;
        m.eventId="multi";
        m.channel=Channel::kQQPrivate;
        m.actorId=m.sessionId="10101";
        m.receivedAtUtc=QDateTime::currentDateTimeUtc();
        const QString raw=R"({"sentences":[{"zh_text":"已收到的蓝鲸"},{"zh_text":"拒收的雪豹"},{"zh_text":"未知的山羊"}]})";
        QList<SentenceText> sentences;
        for (const auto &value : QJsonDocument::fromJson(raw.toUtf8()).object()["sentences"].toArray()) {
            SentenceText sentence;
            sentence.zhText=value.toObject()["zh_text"].toString();
            sentences.append(sentence);
        }
        QVERIFY(db.saveQATurn("用户的雪花",raw,sentences,m));
        int i=0;
        for (auto entry : QJsonDocument::fromJson(raw.toUtf8()).object()["sentences"].toArray()) {
            const auto ref=QString("reply:1:%1").arg(i);
            QVERIFY(db.recordDelivery("reply",ref,m.channel,m.sessionId,entry.toObject()["zh_text"].toString()));
            QVERIFY(db.recordDeliveryAttempt("reply",ref));
            QVERIFY(db.recordDeliveryOutcome("reply",ref,QStringList{"protocol_accepted","rejected","unknown"}.at(i++)));
        }
        m.eventId="sensitive";
        m.sensitive=true;
        QVERIFY(db.saveQATurn("不收录的燕子",raw,sentences,m));
        for (int rebuild=0;rebuild<2;++rebuild) {
            if (rebuild) QVERIFY(db.rebuildSearchIndex());
            const auto chunks=QJsonDocument(db.searchMemoryChunks({},10)).toJson();
            QVERIFY(chunks.contains("用户的雪花") && chunks.contains("蓝鲸"));
            QVERIFY(!chunks.contains("雪豹") && !chunks.contains("山羊") && !chunks.contains("燕子"));
            qlonglong last=0;
            QList<qlonglong> ids;
            const auto turns=db.getUnsummarizedTurns(last,ids,m.channel,m.sessionId);
            QCOMPARE(turns.size(),1);
            QCOMPARE(turns.first().userInput,QString("用户的雪花"));
            QVERIFY(turns.first().rawReply.contains("蓝鲸"));
            QVERIFY(!turns.first().rawReply.contains("山羊") && !turns.first().rawReply.contains("雪豹"));
        }
        QVERIFY(db.deleteTurnByID(1));
        QVERIFY(db.searchMemoryChunks({},8).isEmpty());
    }

    void shortProfileCorrectionAndLongQuotation()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("profile.db"));
        QVERIFY(db.upsertCharacterProfile("user","茶杯","以前喜欢带蓝色边框的奶白杯子"));
        QVERIFY(db.upsertCharacterProfile("user","茶壶","白色"));
        QVERIFY(db.upsertCharacterProfile("user","茶杯","青瓷"));
        const auto profiles=db.getCharacterProfiles("user");
        QCOMPARE(profiles.size(),2);
        for (const auto &p : profiles) QCOMPARE(p.value,p.key=="茶杯"?QString("青瓷"):QString("白色"));
        MemoryAgentResult result;
        result.status="complete";
        MemoryAgentItem item;
        item.text="原来在东边"+QString(1200,'x')+"后来搬去了西边";
        result.items.append(item);
        const auto json=memoryAgentResultToJson(result);
        QVERIFY(json["truncated"].toBool());
        const auto text=json["items"].toArray().first().toObject()["text"].toString();
        QVERIFY(text.contains("原来") && text.contains("中段省略") && text.contains("西边"));
    }

    void privateTimePagesAreScoped()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("window.db"));
        RequestMeta m;
        const auto now=QDateTime::currentDateTime();
        for (int i=0;i<22;++i) {
            m.eventId=QString::number(i);
            m.receivedAtUtc=QDateTime(now.date().addDays(-1),QTime(11,0,i)).toUTC();
            m.sensitive=i==21;
            QVERIFY(db.saveQATurn(QString("原话%1").arg(i),"{}",{},m));
        }
        auto scope=ownerGroupScope("30001",now);
        scope.channel=Channel::kPet;
        scope.sessionId=Channel::kDefaultSession;
        scope.ownerCrossChannelPrivate=false;
        scope.referenceTime=now;
        scope.timezone=QString::fromUtf8(QTimeZone::systemTimeZoneId());
        const auto plan=QJsonDocument::fromJson(R"({"mode":"overview","needs":[{"id":"p","kinds":["chat_history"],"query":"聊天","time":{"expression":"昨天","target":"message_time","frame":{"anchor":{"type":"relative_day","offset":-1}}}}]})").object();
        MemoryRecallTool tool(&db,scope);
        QString error;
        const auto overview=tool.execute(plan,&error);
        QVERIFY2(error.isEmpty(),qPrintable(error));
        QCOMPARE(overview["coverage"].toObject()["scanned"].toInt(),21);
        const auto pages=overview["buckets"].toArray().first().toObject()["handles"].toArray();
        QCOMPARE(pages.size(),2);
        const auto second=tool.execute(plan,&error);
        QVERIFY(second["buckets"].toArray().first().toObject()["handles"].toArray()!=pages);
        auto three=pages;
        const auto later=second["buckets"].toArray().first().toObject()["handles"].toArray().first();
        three.append(later);
        const auto limited=tool.read({{"handles",three}},&error);
        QCOMPARE(limited["remaining_handles"].toArray(),QJsonArray{later});
        QVERIFY(limited["truncated"].toBool());
        const auto both=tool.read({{"handles",pages}},&error);
        QCOMPARE(both["items"].toArray().size(),21);
        QVERIFY(!both["truncated"].toBool());
        auto read=[&](int i){return tool.read({{"handles",QJsonArray{pages[i]}}},&error);};
        const auto first=read(0);
        QCOMPARE(first["items"].toArray().size(),16);
        QVERIFY(!QJsonDocument(first).toJson().contains("_turn"));
        const auto tail=read(1);
        QCOMPARE(tail["items"].toArray().size(),5);
        QCOMPARE(tail["items"].toArray().last().toObject()["text"].toString(),QString("原话20"));
        QCOMPARE(tool.result().items.last().historyTurnId,21);
        QVERIFY(db.deleteTurnByID(1));
        QCOMPARE(read(0)["status"].toString(),QString("denied"));
    }

    void conversationDecision_data()
    {
        QTest::addColumn<QString>("scenario");
        for (const auto *name : {"direct_pending", "index_ref", "consult", "related", "unrelated", "churn", "quiet", "invalid_ref"})
            QTest::newRow(name) << QString(name);
    }

    void conversationDecision()
    {
        QFETCH(QString, scenario);
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("decision.db"));
        RequestMeta meta;
        meta.runId = "foreground";
        int event = 0;
        const auto observe = [&](const QString &text, const QJsonObject &head, bool commit) {
            meta.eventId = QString::number(++event);
            if (!db.enqueueObservation(meta, text)) return false;
            if (!commit) return true;
            const QJsonObject change{{"matter",head["matter"].toString()},{"version",head["version"].toInteger()},
                {"topic","预约"},{"quote",text},{"status","tentative"},{"understanding",text},{"kind","self_report"}};
            return db.commitObservation(db.pendingObservation()["source"].toInteger(),
                {{"outcome","updated"},{"changes",QJsonArray{change}}});
        };
        QVERIFY(observe("初始时间", {}, true));
        if (scenario == "direct_pending") QVERIFY(observe("待整理", {}, false));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        bool updatesOk = true;
        serveCompletions(server, bodies, [&](int count) -> QString {
            if (count == 1) {
                if (scenario == "index_ref") return R"({"evidence_decision":{"used_evidence":["ref:1","ref:999"]},"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})";
                if (scenario == "quiet") return R"({"conversation_action":"defer","sentences":[]})";
                if (scenario == "invalid_ref") return R"({"action":"consult","refs":[100]})";
                if (scenario != "direct_pending") return R"({"action":"consult","refs":[1]})";
            }
            if (count == 2 && scenario == "unrelated")
                updatesOk &= observe("另一事项", {}, true);
            if ((count == 2 && scenario == "related") || (count >= 2 && scenario == "churn"))
                updatesOk &= observe(QString("更新%1").arg(count), db.matterHeads("user").first().toObject(), true);
            return QString(R"({"sentences":[{"zh_text":"答复%1","ja_text":"いいよ","tags":{"emotion":"happy"}}]})").arg(count);
        });
        LLMService service("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        service.setMemoryManager(&db);
        QSignalSpy spoken(&service,&LLMService::sentencesReady);
        QSignalSpy quiet(&service,&LLMService::replyQuiet);
        QSignalSpy failed(&service,&LLMService::replyAbnormal);
        service.askDeepSeek("继续吗",{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size()+quiet.size()+failed.size(),1,5000);
        QVERIFY(updatesOk);
        if (scenario == "index_ref") {
            QCOMPARE(spoken.size(),1);
            QSqlQuery audit(QSqlDatabase::database("memory_db_connection"));
            QVERIFY(audit.exec("SELECT data FROM cognitive_audit WHERE kind='answer_decision'"));
            QVERIFY(audit.next());
            const auto decision = QJsonDocument::fromJson(audit.value(0).toByteArray()).object();
            QCOMPARE(decision["unknown_evidence_refs"].toArray(), QJsonArray{"ref:999"});
            QCOMPARE(decision["cited_evidence"].toObject()["ref:1"].toObject()["scope"].toString(),QString("index"));
            return;
        }
        if (scenario == "quiet") {
            QCOMPARE(quiet.size(),1);
            QCOMPARE(bodies.size(),1);
        } else if (scenario == "invalid_ref" || scenario == "churn") {
            QCOMPARE(failed.size(),1);
            QCOMPARE(failed.first().first().toString(), scenario == "churn" ?
                QString("referenced_matter_changed") : QString("unknown_matter_ref"));
        } else {
            QCOMPARE(spoken.size(),1);
            const int requests = scenario == "direct_pending" ? 1 : scenario == "related" ? 3 : 2;
            QCOMPARE(bodies.size(),requests);
            QVERIFY(spoken.first().at(1).toString().contains(QString("答复%1").arg(requests)));
            if (requests >= 2) QVERIFY(bodies.at(1).contains(QString("初始时间").toUtf8()));
            if (requests == 3) QVERIFY(bodies.last().contains(QString("更新2").toUtf8()));
        }
    }

    void understandingSnapshotAtDispatch_data()
    {
        QTest::addColumn<bool>("updateBeforeRequest");
        QTest::newRow("committed before dispatch") << true;
        QTest::newRow("committed after dispatch") << false;
    }

    void understandingSnapshotAtDispatch()
    {
        QFETCH(bool, updateBeforeRequest);
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("snapshot.db"));
        RequestMeta report;
        report.channel = Channel::kQQGroup;
        report.sessionId = "group";
        report.actorId = "owner";
        report.eventId = "group-report";
        QVERIFY(db.enqueueObservation(report, "预约延期"));
        const auto source = db.pendingObservation()["source"].toInteger();

        RequestMeta group;
        group.channel = Channel::kQQGroup;
        group.sessionId = "group";
        group.actorId = "owner";
        group.eventId = "group-message";
        group.runId = "snapshot";
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const auto commit = [&] {
            const QJsonObject change{{"matter",""},{"version",0},{"topic","预约"},{"quote","预约延期"},
                {"status","tentative"},{"understanding","预约日期待定"},{"kind","self_report"}};
            return db.commitObservation(source, {{"outcome","updated"},{"changes",QJsonArray{change}}});
        };
        bool committed = updateBeforeRequest && commit();
        serveCompletions(server, bodies, [&](int) -> QString {
            if (!updateBeforeRequest && !committed) committed = commit();
            return R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})";
        });
        LLMService service("test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        service.setMemoryManager(&db);
        QSignalSpy spoken(&service, &LLMService::sentencesReady);
        QSignalSpy quiet(&service, &LLMService::replyQuiet);
        service.askDeepSeek("预约", {}, group);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size() + quiet.size(), 1, 5000);
        QVERIFY(committed);
        QCOMPARE(bodies.size(), 1);
        // The server callback commits after receiving the immutable first HTTP body.
        const auto first = bodies.first();
        QCOMPARE(first.contains(QStringLiteral("预约延期").toUtf8()), updateBeforeRequest);
        QCOMPARE(first.contains(QStringLiteral("预约日期待定").toUtf8()), updateBeforeRequest);
        QCOMPARE(first.contains("CURRENT_UNDERSTANDING\\n"), updateBeforeRequest);
        QCOMPARE(spoken.size(), 1);

        group.eventId = group.runId = "snapshot-next";
        service.askDeepSeek("预约", {}, group);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size() + quiet.size(), 2, 5000);
        QCOMPARE(spoken.size(), 2);
        QCOMPARE(bodies.size(), 2);
        QCOMPARE(bodies.first(), first);
        QVERIFY(bodies.last().contains("CURRENT_UNDERSTANDING\\n"));
        QVERIFY(bodies.last().contains(QStringLiteral("预约延期").toUtf8()));
        QVERIFY(bodies.last().contains(QStringLiteral("预约日期待定").toUtf8()));
    }

    // 切片 A：前台 owner-private 请求体带服务端认知快照（事实分层、internal_wakes 等域）；
    // 群聊请求体不注入，避免把私人来源与自发动机当成群内公开事实。
    void foregroundPromptCarriesCognitiveSnapshot()
    {
        auto &cfg = ConfigManager::instance();
        const QString settingPath = cfg.getConfigFilePath();
        QFile setting(settingPath);
        const bool settingExisted = setting.open(QIODevice::ReadOnly);
        const QByteArray settingOriginal = settingExisted ? setting.readAll() : QByteArray{};
        setting.close();
        auto restoreSetting = qScopeGuard([&] {
            cfg.writeConfigDocument(QStringLiteral("setting.json"),
                settingExisted ? settingOriginal : QByteArray("{}"), nullptr);
            if (!settingExisted) QFile::remove(settingPath);
        });
        QVERIFY(cfg.writeConfigDocument(
            QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true}}}}).toJson(),
            nullptr));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("foreground-snapshot.db")));
        RequestMeta ownerMeta;
        ownerMeta.eventId = ownerMeta.runId = QStringLiteral("snapshot-private");
        QVERIFY(db.recordInput(QStringLiteral("主人私聊里的一句话"), ownerMeta, true) > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService service("test", nullptr,
            QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        service.setMemoryManager(&db);
        QSignalSpy spoken(&service, &LLMService::sentencesReady);
        QSignalSpy failed(&service, &LLMService::replyAbnormal);

        service.askDeepSeek(QStringLiteral("在吗"), {}, ownerMeta);
        QTRY_VERIFY_WITH_TIMEOUT(!bodies.isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() + failed.size() > 0, 5000);
        QCOMPARE(spoken.size(), 1);

        const QString prefix = CognitiveSnapshotBuilder::promptPrefix();
        QString snapshotContent;
        QString snapshotFixedRules;
        for (const auto &value : QJsonDocument::fromJson(bodies.first()).object()
                                     .value(QStringLiteral("messages")).toArray()) {
            const auto message = value.toObject();
            const QString content = message.value(QStringLiteral("content")).toString();
            if (message.value(QStringLiteral("role")).toString() == QStringLiteral("system")
                && content.startsWith(prefix)) {
                snapshotContent = content.mid(prefix.size());
            }
        }
        QVERIFY2(!snapshotContent.isEmpty(),
                 "owner-private foreground request must carry cognitive snapshot");
        // R12-1a：固定说明（事实分层/只读边界）在 system content 的固定规则行里，
        // 不占快照数据 JSON 预算；JSON 只含数据域，不再有 note/internal_wake_note 静态键。
        const qsizetype jsonStart = snapshotContent.indexOf(QLatin1Char('{'));
        QVERIFY2(jsonStart > 0, qPrintable(snapshotContent.left(120)));
        snapshotFixedRules = snapshotContent.left(jsonStart);
        QVERIFY2(snapshotFixedRules.contains(QStringLiteral("服务端事实分层")),
                 qPrintable(snapshotFixedRules));
        QVERIFY2(snapshotFixedRules.contains(QStringLiteral("内部唤醒不是主人约定")),
                 qPrintable(snapshotFixedRules));
        const QJsonObject snapshotJson =
            QJsonDocument::fromJson(snapshotContent.mid(jsonStart).toUtf8()).object();
        QVERIFY(snapshotJson.contains(QStringLiteral("internal_wakes")));
        QVERIFY(snapshotJson.contains(QStringLiteral("observations")));
        QVERIFY(snapshotJson.contains(QStringLiteral("commitments")));
        QVERIFY(!snapshotJson.contains(QStringLiteral("note")));
        QVERIFY(!snapshotJson.contains(QStringLiteral("internal_wake_note")));

        RequestMeta groupMeta;
        groupMeta.channel = Channel::kQQGroup;
        groupMeta.sessionId = QStringLiteral("30001");
        groupMeta.actorId = QStringLiteral("10001");
        groupMeta.eventId = groupMeta.runId = QStringLiteral("snapshot-group");
        const int groupBodiesStart = bodies.size();
        service.askDeepSeek(QStringLiteral("大家好"), {}, groupMeta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(), 2, 5000);
        QVERIFY(bodies.size() > groupBodiesStart);
        for (int i = groupBodiesStart; i < bodies.size(); ++i) {
            const auto messages = QJsonDocument::fromJson(bodies.at(i)).object()
                                      .value(QStringLiteral("messages")).toArray();
            for (const auto &value : messages)
                QVERIFY(!value.toObject().value(QStringLiteral("content")).toString()
                             .contains(prefix));
        }
    }

    // R12-3a：统一认知上下文 shadow —— 前台与私下回顾两个入口共享同一证据身份；
    // shadow 只观测：模型请求数不因 shadow 增加（mock 服务器按请求计数）。
    void cognitiveShadowSharesIdentityAcrossEntries()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(),
            nullptr));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("shadow-shared.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.speaker = QStringLiteral("欧尼酱");
        meta.runId = QStringLiteral("shadow-foreground");
        meta.eventId = QStringLiteral("shadow-source");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        meta.occurredAtUtc = meta.receivedAtUtc;
        const auto turn = db.recordInput(QStringLiteral("周末一起去看展"), meta, true);
        QVERIFY(turn > 0);
        SentenceText sentence;
        sentence.zhText = QStringLiteral("好呀");
        sentence.jaText = QStringLiteral("いいよ");
        QVERIFY(db.saveQATurn(QStringLiteral("周末一起去看展"),
                              QStringLiteral(R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ"}]})"),
                              {sentence}, meta, turn));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService service(QStringLiteral("test"), nullptr,
                           QUrl(QStringLiteral("http://127.0.0.1:%1/")
                                    .arg(server.serverPort())));
        service.setMemoryManager(&db);
        service.setCognitiveShadowEnabled(true);
        QSignalSpy spoken(&service, &LLMService::sentencesReady);
        QSignalSpy failed(&service, &LLMService::replyAbnormal);
        service.askDeepSeek(QStringLiteral("周末一起去看展"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() + failed.size() > 0, 8000);
        QCOMPARE(spoken.size(), 1);
        QCOMPARE(bodies.size(), 1); // shadow 没有增加任何模型请求

        const auto keysOf = [](const QJsonObject &report) {
            QStringList keys;
            for (const auto &value : report.value(QStringLiteral("identities")).toArray())
                keys.append(value.toObject().value(QStringLiteral("stable_key")).toString());
            return keys;
        };
        const auto foreground = service.lastCognitiveShadowReport();
        QCOMPARE(foreground.value(QStringLiteral("entry")).toString(),
                 QStringLiteral("foreground_reply"));
        QCOMPARE(foreground.value(QStringLiteral("comparison")).toObject()
                     .value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(foreground.value(QStringLiteral("comparison")).toObject()
                     .value(QStringLiteral("identity_conflicts")).toInt(), 0);
        QVERIFY(foreground.value(QStringLiteral("evidence_count")).toInt() > 0);
        QVERIFY(foreground.value(QStringLiteral("legacy_prompt_bytes")).toInt() > 0);
        const QString chatKey = QStringLiteral("chat|chat/%1#user_statement").arg(turn);
        QVERIFY2(keysOf(foreground).contains(chatKey),
                 qPrintable(keysOf(foreground).join(QLatin1Char(','))));

        // 同一来源轮次进入私下回顾：必须得到与前台的同一个证据身份。
        const auto context = db.claimPrivateReflection(12, 0);
        QCOMPARE(context.value(QStringLiteral("id")).toInteger(), turn);
        const int version = context.value(QStringLiteral("version")).toInt();
        QSignalSpy finished(&service, &LLMService::privateReviewFinished);
        service.requestPrivateReview(turn, version, context);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 2, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() >= 1, 8000);
        QCOMPARE(bodies.size(), 2); // 回顾自身一次请求；shadow 仍为零额外请求

        const auto review = service.lastCognitiveShadowReport();
        QCOMPARE(review.value(QStringLiteral("entry")).toString(),
                 QStringLiteral("private_review"));
        QCOMPARE(review.value(QStringLiteral("comparison")).toObject()
                     .value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QVERIFY2(keysOf(review).contains(chatKey),
                 qPrintable(keysOf(review).join(QLatin1Char(','))));
        QCOMPARE(review.value(QStringLiteral("snapshot_budget_bytes")).toInt(),
                 CognitiveSnapshotBuilder::promptByteBudget());
    }

    // R12-3a 第二切片：前台实际接管。同一临时库、同一轮历史分别跑“actual 关闭/开启”：
    // 实际输入字节应减少、重复证据被改写为引用、引用解析成功、模型主请求仍各一次。
    void toolModeDefersHistoricalRetrieval()
    {
        SemanticReviewConfigGuard guard;
        auto &cfg = ConfigManager::instance();
        const auto writeMode = [&cfg](bool tools) {
            return cfg.writeConfigDocument(
                QStringLiteral("setting.json"),
                QJsonDocument(QJsonObject{
                    {QStringLiteral("memory"),
                     QJsonObject{
                         {QStringLiteral("long_term_memory_enabled"), true},
                         {QStringLiteral("agent_enabled"), tools},
                         {QStringLiteral("agent_mode"), QStringLiteral("tool")},
                         {QStringLiteral("agent_protocol"), QStringLiteral("native")},
                         {QStringLiteral("owner_cross_channel_private"), true}}}})
                    .toJson(),
                nullptr);
        };
        QVERIFY(writeMode(true));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("c4-auto-retrieval.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.longTermMemoryEnabled = true;
        meta.turnKind = QStringLiteral("reply");

        const QString oldFact =
            QStringLiteral("C4-OLD-FACT 旧档案编号是海风七号");
        QVERIFY(db.addLongTermSummary(
            oldFact, 1, QStringLiteral("[]"),
            Channel::kPet, Channel::kDefaultSession));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        const QUrl endpoint(
            QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));

        LLMService toolModel(QStringLiteral("test"), nullptr, endpoint);
        toolModel.setMemoryManager(&db);
        QSignalSpy toolRequests(&toolModel, &LLMService::chatRequestPrepared);
        QSignalSpy toolSpoken(&toolModel, &LLMService::sentencesReady);
        QSignalSpy toolFailed(&toolModel, &LLMService::replyAbnormal);
        meta.eventId = meta.runId = QStringLiteral("c4-tool-mode");
        toolModel.askDeepSeek(QStringLiteral("你好"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(
            toolSpoken.size() + toolFailed.size() > 0, 8000);
        QCOMPARE(toolFailed.size(), 0);
        QCOMPARE(toolRequests.size(), 1);
        const QJsonObject toolBody = toolRequests.first().first().toJsonObject();
        QCOMPARE(toolBody.value(QStringLiteral("tool_choice")).toString(),
                 QStringLiteral("auto"));
        QVERIFY(!QJsonDocument(toolBody).toJson().contains(oldFact.toUtf8()));
        QCOMPARE(toolModel.lastRetrievalResult().backend,
                 QStringLiteral("deferred_to_tool"));

        QVERIFY(writeMode(false));
        LLMService fallbackModel(QStringLiteral("test"), nullptr, endpoint);
        fallbackModel.setMemoryManager(&db);
        QSignalSpy fallbackRequests(&fallbackModel,
                                    &LLMService::chatRequestPrepared);
        QSignalSpy fallbackSpoken(&fallbackModel,
                                  &LLMService::sentencesReady);
        QSignalSpy fallbackFailed(&fallbackModel,
                                  &LLMService::replyAbnormal);
        meta.eventId = meta.runId = QStringLiteral("c4-fallback-mode");
        fallbackModel.askDeepSeek(QStringLiteral("旧档案是什么"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(
            fallbackSpoken.size() + fallbackFailed.size() > 0, 15000);
        QCOMPARE(fallbackFailed.size(), 0);
        QCOMPARE(fallbackRequests.size(), 1);
        QVERIFY(fallbackModel.lastRetrievalResult().backend
                != QStringLiteral("unknown"));
        QVERIFY(QJsonDocument(fallbackRequests.first().first().toJsonObject())
                    .toJson().contains(oldFact.toUtf8()));
    }

    void overlappingProjectionUsage()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("overlap.db"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        bool overlapped=false;
        serveCompletions(server,bodies,[&](int n) {
            if (n==1) {
                model.requestProactiveExpression({{"target",QJsonObject{{"channel",Channel::kPet},
                    {"session_id",Channel::kDefaultSession}}},{"topic","下午好"},
                    {"motivation",QJsonObject{{"type","self_desire"},{"summary","想问候"}}}});
                overlapped=model.cognitiveShadowReports().size()==2;
                return QString(R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
            }
            return defaultProactiveExpressionReply();
        },[](int){return QString("stop");},[](int n){return QJsonObject{{"prompt_tokens",200+n}};});
        QSignalSpy spoken(&model,&LLMService::sentencesReady);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        RequestMeta meta;
        meta.eventId=meta.runId="overlap";
        model.askDeepSeek("下午好",{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(),1,5000);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
        QVERIFY(overlapped);
        const auto reports=model.cognitiveShadowReports();
        QCOMPARE(reports.size(),2);
        for (int i=0;i<2;++i)
            QCOMPARE(reports.at(i).toObject()["projection"].toObject()["prompt_tokens"].toInt(),201+i);
    }

    void proactiveAssociationOnlyOriginals()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",
            R"({"memory":{"short_term_length":2,"long_term_memory_enabled":true,"owner_cross_channel_private":true}})",nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("association.db"));
        RequestMeta meta;
        int n=0;
        auto save=[&](const QString &line) {
            meta.eventId=meta.runId=QString::number(++n);
            meta.receivedAtUtc=QDateTime::currentDateTimeUtc().addDays(-5).addSecs(n*180);
            return db.saveQATurn(line,"{}",{},meta);
        };
        const QString original="画展在西楼，窗外有棵桂花树";
        QVERIFY(save("最近在看书"));
        QVERIFY(save(original));
        const auto id=scalarMemorySql("SELECT max(id) FROM chat_history");
        QVERIFY(id>1);
        const auto ref="chat/"+QString::number(id);
        for (int i=0;i<5;++i) QVERIFY(save("今天在家看书"+QString::number(i)));
        QVERIFY(db.rebuildSearchIndex());
        QVERIFY(db.upsertCharacterProfile("user","画展","喜欢油画"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[ref](int) {
            auto root=QJsonDocument::fromJson(defaultProactiveExpressionReply().toUtf8()).object();
            auto decision=root["evidence_decision"].toObject();
            decision["claims"]=QJsonArray{QJsonObject{{"sentence_index",0},{"relation","historical_fact"},
                {"text","以前提到画展在西楼"},{"refs",QJsonArray{ref}}}};
            root["evidence_decision"]=decision;
            return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
        },[](int){return QString("stop");},[](int){return QJsonObject{{"prompt_tokens",421}};});
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{{"channel",Channel::kPet},
            {"session_id",Channel::kDefaultSession}}},{"topic","画展"},
            {"motivation",QJsonObject{{"type","self_desire"},{"summary","想聊画展"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
        QCOMPARE(bodies.size(),1);
        QJsonObject intent;
        for (const auto &v : QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray()) {
            const auto text=v.toObject()["content"].toString();
            if (text.startsWith("【主动交谈意图"))
                intent=QJsonDocument::fromJson(text.section('\n',1).toUtf8()).object();
        }
        QVERIFY(bodies.first().contains(original.toUtf8()));
        QVERIFY(bodies.first().contains("past_conversation"));
        QVERIFY(bodies.first().contains("profile/"));
        QVERIFY(!bodies.first().contains("quiet_hours"));
        QVERIFY(intent["available_refs"].toArray().contains(ref));
        for (const auto &v : intent["available_refs"].toArray())
            QVERIFY(!v.toString().startsWith("profile/"));
        QCOMPARE(intent["reference_examples_by_handle"].toObject()[ref].toArray(),QJsonArray{"historical_fact"});
        const auto spoken=done.first().first().toJsonObject();
        QCOMPARE(spoken["state"].toString(),QString("expressed"));
        QJsonArray sources;
        QVERIFY(ActionPolicy(&db).proposalEvidence(spoken["claims"].toArray(),&sources));
        QCOMPARE(sources.size(),1);
        const auto row=sources.first().toObject();
        QCOMPARE(row["ref"].toString(),ref);
        QCOMPARE(row["speaker_role"].toString(),QString("user"));
        QCOMPARE(row["text"].toString(),original);
        QCOMPARE(model.lastCognitiveShadowReport()["projection"].toObject()["prompt_tokens"].toInt(),421);
    }

    void proactiveExpressionUsesActualProjection()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(
            QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{
                {QStringLiteral("memory"),
                 QJsonObject{
                     {QStringLiteral("long_term_memory_enabled"), true},
                     {QStringLiteral("agent_enabled"), true},
                     {QStringLiteral("agent_mode"), QStringLiteral("tool")},
                     {QStringLiteral("agent_protocol"), QStringLiteral("native")},
                     {QStringLiteral("owner_cross_channel_private"), true}}}})
                .toJson(),
            nullptr));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("c4-proactive.db")));
        RequestMeta source;
        source.channel = Channel::kPet;
        source.sessionId = Channel::kDefaultSession;
        source.subject = QStringLiteral("user");
        source.longTermMemoryEnabled = true;
        source.eventId = source.runId = QStringLiteral("c4-proactive-source");
        source.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-600);
        QVERIFY(db.recordInput(QStringLiteral("今天把书桌收好了"),
                               source, true) > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) {
            return defaultProactiveExpressionReply();
        });
        LLMService model(
            QStringLiteral("test"), nullptr,
            QUrl(QStringLiteral("http://127.0.0.1:%1/")
                     .arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy requests(&model, &LLMService::chatRequestPrepared);
        model.requestProactiveExpression(
            {{QStringLiteral("target"),
              QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                          {QStringLiteral("session_id"),
                           Channel::kDefaultSession}}},
             {QStringLiteral("topic"),
              QStringLiteral("想自然承接刚才整理书桌的近况")},
             {QStringLiteral("motivation"),
              QJsonObject{{QStringLiteral("type"),
                           QStringLiteral("self_desire")},
                          {QStringLiteral("summary"),
                           QStringLiteral("想关心主人今天过得怎样")}}}});
        QTRY_VERIFY_WITH_TIMEOUT(!requests.isEmpty(), 8000);
        const QByteArray request =
            QJsonDocument(requests.first().first().toJsonObject()).toJson();
        QVERIFY(request.contains(
            QStringLiteral("当前入口=proactive_expression").toUtf8()));
        const auto report = model.lastCognitiveShadowReport();
        QCOMPARE(report.value(QStringLiteral("entry")).toString(),
                 QStringLiteral("proactive_expression"));
        QCOMPARE(report.value(QStringLiteral("actual_mode")).toBool(), true);
        const auto projection =
            report.value(QStringLiteral("projection")).toObject();
        QCOMPARE(projection.value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("refs_unresolved")).toInt(), 0);
    }

    void unifiedContextActualForeground()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("actual-foreground.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.speaker = QStringLiteral("欧尼酱");
        for (int i = 1; i <= 3; ++i) {
            RequestMeta turnMeta = meta;
            turnMeta.eventId = QStringLiteral("actual-%1").arg(i);
            turnMeta.runId = QStringLiteral("actual-run-%1").arg(i);
            turnMeta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-i * 60);
            turnMeta.occurredAtUtc = turnMeta.receivedAtUtc;
            const QString text = QStringLiteral("第%1次说同一件事：周末去看展").arg(i);
            const auto turn = db.recordInput(text, turnMeta, true);
            QVERIFY(turn > 0);
            SentenceText sentence;
            sentence.zhText = QStringLiteral("好呀");
            sentence.jaText = QStringLiteral("いいよ");
            QVERIFY(db.saveQATurn(text,
                                  QStringLiteral(R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ"}]})"),
                                  {sentence}, turnMeta, turn));
        }
        const auto history = db.getHistoryTurn(10, meta.channel, meta.sessionId, 0);
        QVERIFY(history.size() >= 3);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        const QUrl endpoint(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));
        const QByteArray mainMarker = QStringLiteral("【输出要求】").toUtf8();
        const auto mainRequests = [&bodies, &mainMarker]() {
            int count = 0;
            for (const auto &body : bodies) if (body.contains(mainMarker)) ++count;
            return count;
        };
        const auto lastMainBody = [&bodies, &mainMarker]() {
            for (int i = int(bodies.size()) - 1; i >= 0; --i)
                if (bodies.at(i).contains(mainMarker)) return bodies.at(i);
            return QByteArray{};
        };

        LLMService baseline(QStringLiteral("test"), nullptr, endpoint);
        baseline.setMemoryManager(&db);
        baseline.setCognitiveShadowEnabled(false);
        baseline.setCognitiveContextActualEnabled(false);
        QSignalSpy baselineSpoken(&baseline, &LLMService::sentencesReady);
        QSignalSpy baselineFailed(&baseline, &LLMService::replyAbnormal);
        baseline.askDeepSeek(QStringLiteral("周末去看展吗"), history, meta);
        QTRY_VERIFY_WITH_TIMEOUT(baselineSpoken.size() + baselineFailed.size() > 0, 8000);
        QCOMPARE(baselineSpoken.size(), 1);
        QCOMPARE(mainRequests(), 1);
        const QByteArray baselineBody = lastMainBody();
        QVERIFY(!baselineBody.isEmpty());
        QVERIFY(!baselineBody.contains(QStringLiteral("统一时间与权限").toUtf8()));
        QVERIFY(!baselineBody.contains(QStringLiteral("duplicate_note").toUtf8()));

        LLMService actual(QStringLiteral("test"), nullptr, endpoint);
        actual.setMemoryManager(&db);
        actual.setCognitiveShadowEnabled(false);
        actual.setCognitiveContextActualEnabled(true);
        QSignalSpy actualSpoken(&actual, &LLMService::sentencesReady);
        QSignalSpy actualFailed(&actual, &LLMService::replyAbnormal);
        actual.askDeepSeek(QStringLiteral("周末去看展吗"), history, meta);
        QTRY_VERIFY_WITH_TIMEOUT(actualSpoken.size() + actualFailed.size() > 0, 8000);
        QCOMPARE(actualSpoken.size(), 1);
        // 投影不增加模型主请求：两轮各一次。
        QCOMPARE(mainRequests(), 2);
        const QByteArray actualBody = lastMainBody();
        QVERIFY(actualBody.contains(QStringLiteral("统一时间与权限").toUtf8()));
        QVERIFY2(actualBody.contains(QStringLiteral("duplicate_note").toUtf8()),
                 "实际模型输入应包含去重后的引用项");
        // “重复证据减少”按同一原始文本在请求体里的出现次数度量：历史/快照/检索原来各一份，
        // 投影后快照/检索只留引用，正文只保留历史里的那一份。
        const auto countNeedle = [](const QByteArray &haystack, const QByteArray &needle) {
            int count = 0;
            qsizetype pos = 0;
            while ((pos = haystack.indexOf(needle, pos)) >= 0) {
                ++count;
                pos += needle.size();
            }
            return count;
        };
        const QByteArray duplicatedText =
            QStringLiteral("第2次说同一件事：周末去看展").toUtf8();
        const int baselineOccurrences = countNeedle(baselineBody, duplicatedText);
        const int actualOccurrences = countNeedle(actualBody, duplicatedText);
        qInfo() << "[C4 wire comparison] baseline_bytes" << baselineBody.size()
                << "actual_bytes" << actualBody.size() << "baseline_occurrences" << baselineOccurrences
                << "actual_occurrences" << actualOccurrences;
        QVERIFY2(baselineOccurrences >= 2,
                 qPrintable(QStringLiteral("baseline occurrences=%1")
                                .arg(baselineOccurrences)));
        QVERIFY2(actualOccurrences < baselineOccurrences,
                 qPrintable(QStringLiteral("actual occurrences=%1 baseline=%2")
                                .arg(actualOccurrences)
                                .arg(baselineOccurrences)));
        // P0-A：时间语义契约引入 event_time / event_time_status / reported_at 等字段，
        // 认知快照与证据投影两条路径都会带来预期体积增长（2026-12-11 实测 +1724 字节）。
        // 因此把警戒线从 +1200 调整为 +2200；该断言仍用于阻止后续"非预期"膨胀，
        // 不是把阈值调大当作通过标准。
        QVERIFY2(actualBody.size() <= baselineBody.size() + 2200,
                 qPrintable(QStringLiteral("actual=%1 baseline=%2")
                                .arg(actualBody.size())
                                .arg(baselineBody.size())));

        // P0-A 终验：直接检查最终进入模型的请求体，而不是中间对象。
        // (1) 快照路径：逐行校验时间字段之间不矛盾。
        const auto snapshotOfBody = [&actualBody]() {
            const auto doc = QJsonDocument::fromJson(actualBody);
            for (const auto &value : doc.object().value(QStringLiteral("messages")).toArray()) {
                const QString content = value.toObject().value(QStringLiteral("content")).toString();
                const int marker = content.indexOf(QStringLiteral("【认知快照"));
                if (marker < 0) continue;
                const int brace = content.indexOf(QLatin1Char('{'), marker);
                if (brace < 0) continue;
                return QJsonDocument::fromJson(content.mid(brace).toUtf8()).object();
            }
            return QJsonObject{};
        }();
        QVERIFY2(!snapshotOfBody.isEmpty(), "模型输入里必须存在认知快照块");
        int timedRows = 0;
        for (auto it = snapshotOfBody.constBegin(); it != snapshotOfBody.constEnd(); ++it) {
            if (!it.value().isArray()) continue;
            for (const auto &value : it.value().toArray()) {
                const auto row = value.toObject();
                if (!row.contains(QStringLiteral("event_time_status"))) continue;
                ++timedRows;
                const QString status = row.value(QStringLiteral("event_time_status")).toString();
                const QStringList allowedStatuses{QStringLiteral("unknown"), QStringLiteral("parsed"),
                                                  QStringLiteral("approximate"), QStringLiteral("disputed")};
                QVERIFY2(allowedStatuses.contains(status),
                         qPrintable(QStringLiteral("非法 event_time_status: %1").arg(status)));
                if (status == QStringLiteral("unknown")) {
                    QVERIFY2(!row.contains(QStringLiteral("at")),
                             "未知事件时间不得保留 at（回退语义泄漏）");
                    QVERIFY(row.value(QStringLiteral("event_time")).isNull());
                } else if (row.contains(QStringLiteral("at"))) {
                    QCOMPARE(row.value(QStringLiteral("at")).toString(),
                             row.value(QStringLiteral("event_time")).toString());
                }
            }
        }
        QVERIFY2(timedRows > 0, "快照路径必须出现时间契约字段");
        // (2) 证据投影路径：本 fixture 不启用补查工具，私密证据块可能为空，
        // 因此这里只断言"契约字段出现次数不少于快照行数"，证据行的合规性由第 (4) 步的投影统计验证。
        const int statusOccurrences = int(actualBody.count("event_time_status"));
        QVERIFY2(statusOccurrences >= timedRows,
                 qPrintable(QStringLiteral("status_occurrences=%1 snapshot_rows=%2")
                                .arg(statusOccurrences)
                                .arg(timedRows)));
        qInfo() << "[P0-A contract] snapshot_timed_rows" << timedRows
                << "status_occurrences" << statusOccurrences;
        // (3) 统一时间块必须解释字段语义，避免模型把报告时间当事件时间。
        QVERIFY(actualBody.contains(QStringLiteral("不得用 reported_at 或其他时间字段推断事件发生在何时")
                                        .toUtf8()));
        // 原有资料类型未被删除：历史原文仍完整存在，CURRENT_UNDERSTANDING/跨渠道资料块仍在。
        QVERIFY(actualBody.contains(QStringLiteral("第3次说同一件事").toUtf8()));
        QVERIFY(actualBody.contains(QStringLiteral("跨渠道记忆资料").toUtf8()));

        const auto report = actual.lastCognitiveShadowReport();
        QCOMPARE(report.value(QStringLiteral("actual_mode")).toBool(), true);
        const auto projection = report.value(QStringLiteral("projection")).toObject();
        // P0-A：分开记账。saved_chars 衡量去重节省，time_contract_chars 衡量时间契约的固定字段成本；
        // 单看 saved_chars 会被契约成本掩盖，因此合并指标与独立输出都要保留。
        // P0-A：分开记账，三者是不同统计层次的量，不构造"必须大于零"的合并断言：
        //   saved_chars        —— 统一投影相对旧拼装的实际字符节省（本 fixture 为负，如实保留）
        //   time_contract_chars—— 时间契约字段的净序列化成本（诊断用，必须由最终字段结算）
        //   body_delta         —— 新旧最终请求体的真实体积差（实测）
        // 体积是否越界由上面的体积护栏单独把关，不用合并公式替代。
        const int savedChars = projection.value(QStringLiteral("saved_chars")).toInt();
        const int timeContractChars = projection.value(QStringLiteral("time_contract_chars")).toInt();
        const int bodyDelta = int(actualBody.size() - baselineBody.size());
        qInfo() << "[P0-A meter] saved_chars" << savedChars
                << "time_contract_chars" << timeContractChars
                << "body_delta" << bodyDelta;
        QVERIFY2(timeContractChars > 0,
                 "时间契约成本必须由最终序列化字段结算，不能为 0 或写死");        QVERIFY(projection.value(QStringLiteral("input_chars")).toInt() > 0);
        QVERIFY(projection.value(QStringLiteral("dedup_rows")).toInt() > 0);
        // 本 fixture 的历史覆盖了全部快照/检索原文，因此投影里没有“新的完整证据”，
        // full_rows=0 是正确结果（正文只有历史里的一份）。
        QVERIFY(projection.contains(QStringLiteral("full_rows")));
        QCOMPARE(projection.value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("refs_unresolved")).toInt(), 0);
        QVERIFY(projection.value(QStringLiteral("refs_emitted")).toInt() > 0);
        // R12-3b-final：A/B/C/D 分母分子分开，并以最终输入为准。
        QVERIFY2(projection.value(QStringLiteral("b_refs_visible")).toInt() > 0,
                 "去重引用的正文必须在最终输入里可见（B）");
        QCOMPARE(projection.value(QStringLiteral("b_refs_invalid")).toInt(), 0);
        QVERIFY2(projection.value(QStringLiteral("c_rows_structured")).toInt() > 0,
                 "必要结构化状态必须在最终输入里可见（C）");
        QCOMPARE(projection.value(QStringLiteral("c_rows_structured")).toInt(),
                 projection.value(QStringLiteral("c_rows_total")).toInt());
        // P0-A：新契约口径（authority + event_time_status）必须与 legacy 口径同时成立，
        // 且不得出现"未知事件时间仍带 at"这类旧回退泄漏。
        QVERIFY2(projection.value(QStringLiteral("c_rows_structured_v2")).toInt() > 0,
                 "新契约的结构化行必须可见");
        QCOMPARE(projection.value(QStringLiteral("c_rows_structured_v2")).toInt(),
                 projection.value(QStringLiteral("c_rows_total")).toInt());
        QVERIFY2(projection.value(QStringLiteral("time_semantics_structured")).toInt() > 0,
                 "时间语义合规行数必须为正");
        QCOMPARE(projection.value(QStringLiteral("time_semantics_legacy_incomplete")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("d_refs_authorized")).toInt(),
                 projection.value(QStringLiteral("d_refs_total")).toInt());
        QCOMPARE(projection.value(QStringLiteral("d_refs_authorized")).toInt(),
                 projection.value(QStringLiteral("a_refs_resolved")).toInt());
        QVERIFY(projection.value(QStringLiteral("dedup_saved_chars")).toInt() > 0);
        QCOMPARE(projection.value(QStringLiteral("budget_omitted_rows")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("truncated_rows")).toInt(), 0);
        // 时间一致性：统一时间块是服务端时间源，旧相对时间不能当当前时间。
        QVERIFY(actualBody.contains(QStringLiteral("now_utc=").toUtf8()));
        QVERIFY(actualBody.contains(QStringLiteral("timezone=").toUtf8()));
        QVERIFY(actualBody.contains(QStringLiteral("不是当前时间").toUtf8()));
        QCOMPARE(projection.value(QStringLiteral("snapshot_budget_bytes")).toInt(),
                 CognitiveSnapshotBuilder::promptByteBudget());
        // 引用解析：投影发出的 ref 都能在旧 evidence 目录或统一身份里找到。
        const auto refs = report.value(QStringLiteral("projection_refs")).toArray();
        const auto directory = actual.lastEvidenceDirectory();
        int checkedRefs = 0;
        for (const auto &value : refs) {
            const QString ref = value.toString();
            if (ref.isEmpty()) continue;
            ++checkedRefs;
            bool resolved = directory.contains(ref);
            for (const auto &entry : report.value(QStringLiteral("identities")).toArray()) {
                const auto identity = entry.toObject();
                if (identity.value(QStringLiteral("display_ref")).toString() == ref
                    || identity.value(QStringLiteral("stable_key")).toString().contains(ref)) {
                    resolved = true;
                    break;
                }
            }
            QVERIFY2(resolved, qPrintable(QStringLiteral("unresolved ref: %1").arg(ref)));
        }
        QVERIFY(checkedRefs > 0);
    }

    // R12-3a 第二切片：四个回顾来源（Reflection/Concern/OpenWake/ActivityReview）
    // 共用同一实际投影；各自仍只发一次模型请求，且隐私/引用不回归。
    void unifiedContextActualReviewKinds_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("reflection") << QStringLiteral("reflection");
        QTest::newRow("concern") << QStringLiteral("concern");
        QTest::newRow("open_wake") << QStringLiteral("open_wake");
        QTest::newRow("activity") << QStringLiteral("activity");
    }

    void unifiedContextActualReviewKinds()
    {
        QFETCH(QString, kind);
        TestPersonaFile persona;
        QVERIFY(persona.save("CURRENT_SHARED_PERSONA\n【交谈输出协议】\nFOREGROUND_ONLY_PROTOCOL"));
        std::unique_ptr<SemanticReviewConfigGuard> semanticGuard;
        std::unique_ptr<OpenWakeConfigGuard> openWakeGuard;
        if (kind == QStringLiteral("open_wake")) {
            openWakeGuard = std::make_unique<OpenWakeConfigGuard>();
            QVERIFY(openWakeGuard->write(openWakeTestJson(true, 12, 3), QJsonObject{
                {"enabled", true}, {"private_writing", false},
                {"quiet_hours", QJsonObject{{"start", "00:00"}, {"end", "00:00"}}}}));
        } else {
            semanticGuard = std::make_unique<SemanticReviewConfigGuard>();
            QVERIFY(semanticGuard->enable());
        }
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto observePath=dir.filePath("entry.jsonl");
        const auto previous=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qputenv("MAKO_WAKE_OBSERVE_PATH",observePath.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE","1");
        auto cleanupObservation=qScopeGuard([&] {
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE","0");
            qputenv("MAKO_WAKE_OBSERVE_PATH",previous);
        });
        const QString path = dir.filePath(QStringLiteral("actual-review.db"));
        MemoryManager db(path);
        const QByteArray reviewMarker = QStringLiteral("【回顾输出协议").toUtf8();
        const auto reviewRequestCount = [](const QList<QByteArray> &bodies, const QByteArray &marker) {
            int count = 0;
            for (const auto &body : bodies) if (body.contains(marker)) ++count;
            return count;
        };
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const QString kindCopy = kind;
        serveCompletions(server, bodies, [kindCopy](int) -> QString {
            if (kindCopy == QStringLiteral("open_wake"))
                return QStringLiteral(R"({"schema_version":1,"decision":"rest","note":"",)"
                                      R"("next_wake":{"mode":"after","after_minutes":30}})");
            if (kindCopy == QStringLiteral("concern"))
                return QStringLiteral(R"({"choice":"keep","forget":{"next_check_after_minutes":0}})");
            if (kindCopy == QStringLiteral("activity"))
                return QStringLiteral(R"({"status":"paused","reason":"test"})");
            return QStringLiteral(R"({"choice":"rest"})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);

        qlonglong id = 0;
        int version = 0;
        QJsonObject context;
        if (kind == QStringLiteral("reflection") || kind == QStringLiteral("concern")) {
            RequestMeta meta;
            meta.channel = Channel::kPet;
            meta.sessionId = Channel::kDefaultSession;
            meta.subject = QStringLiteral("user");
            meta.eventId = meta.runId = QStringLiteral("actual-review-") + kind;
            meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
            const auto turn = db.recordInput(QStringLiteral("明天想去看海"), meta, true);
            QVERIFY(turn > 0);
            QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
            if (kind == QStringLiteral("reflection")) {
                context = db.claimPrivateReflection(12, 60);
                QVERIFY(!context.isEmpty());
                id = context.value(QStringLiteral("id")).toInteger();
                version = context.value(QStringLiteral("version")).toInt();
            } else {
                // 先领取成 pending，再提交 consider（finishPrivateReflection 要求 pending 行）。
                const auto claim = db.claimPrivateReflection(12, 60);
                QVERIFY(!claim.isEmpty());
                QCOMPARE(claim.value(QStringLiteral("id")).toInteger(), turn);
                QVERIFY(db.finishPrivateReflection(turn, 1, QStringLiteral("consider"),
                                                   QStringLiteral("看海"), QJsonObject{},
                                                   QJsonArray{}, QJsonObject{}, QString{},
                                                   QJsonObject{}));
                {
                    RawSqlConnection raw(path, QStringLiteral("actual-concern"));
                    QVERIFY(raw.open());
                    QVERIFY(raw.exec(QStringLiteral("UPDATE private_reflection SET next_check_at="
                                                    "unixepoch()-1 WHERE turn_id=%1").arg(turn)));
                    QVERIFY(raw.exec(QStringLiteral("UPDATE thought_review_log SET started_at="
                                                    "started_at-120")));
                }
                context = db.claimDueConcern(12, 60);
                QVERIFY(!context.isEmpty());
                id = context.value(QStringLiteral("id")).toInteger();
                version = context.value(QStringLiteral("version")).toInt();
            }
        } else if (kind == QStringLiteral("open_wake")) {
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            context = db.claimOpenWake(12, 60, 12, 50, 3);
            QVERIFY(!context.isEmpty());
            id = context.value(QStringLiteral("id")).toInteger();
            version = context.value(QStringLiteral("version")).toInt();
        } else {
            const auto activity = db.createActivity(
                QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
                QStringLiteral("写一小段雨声"), QStringLiteral("完成正文"),
                QStringLiteral("foreground"), QStringLiteral("chat/1"),
                QStringLiteral("actual-activity"));
            QVERIFY(!activity.value(QStringLiteral("ref")).toString().isEmpty());
            {
                RawSqlConnection raw(path, QStringLiteral("actual-activity"));
                QVERIFY(raw.open());
                QVERIFY(raw.exec(QStringLiteral("UPDATE internal_activity SET review_after="
                                                "unixepoch()-1")));
            }
            const auto due = db.nextDueActivity(QStringLiteral("owner"));
            QVERIFY(!due.isEmpty());
            const QString ref = due.value(QStringLiteral("ref")).toString();
            const auto claim = db.claimActivity(ref, due.value(QStringLiteral("version")).toInt(),
                                                12, 60);
            QVERIFY(!claim.isEmpty());
            const int activityId = claim.value(QStringLiteral("id")).toInteger();
            version = claim.value(QStringLiteral("version")).toInt();
            const auto stored = claim.value(QStringLiteral("activity")).toObject();
            const QJsonObject visible = db.activityForModel(
                ref, stored.value(QStringLiteral("channel")).toString(),
                stored.value(QStringLiteral("session")).toString(),
                QStringLiteral("user"), true);
            QVERIFY(!visible.isEmpty());
            id = activityId;
            context = QJsonObject{
                {QStringLiteral("kind"), QStringLiteral("activity")},
                {QStringLiteral("id"), activityId},
                {QStringLiteral("version"), version},
                {QStringLiteral("interest"), visible.value(QStringLiteral("interest"))},
                {QStringLiteral("activity_ref"), ref},
                {QStringLiteral("ref"), ref},
                {QStringLiteral("origin_kind"), QStringLiteral("foreground")},
                {QStringLiteral("activity"), visible},
                {QStringLiteral("source_channel"), Channel::kPet},
                {QStringLiteral("source_session"), Channel::kDefaultSession}};
        }
        QVERIFY(id > 0);
        model.requestPrivateReview(id, version, context);
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() >= 1, 8000);
        if (kind=="open_wake") QVERIFY(db.cancelOpenWake(id,version,"test"));
        WakeObservation::detail::recorder().stop();
        QCOMPARE(QFile::exists(observePath),kind=="open_wake");
        QCOMPARE(WakeObservation::stats()["tracked"].toInt(),0);
        const int requests = reviewRequestCount(bodies, reviewMarker);
        QCOMPARE(requests, 1); // 实际投影不增加模型请求
        QVERIFY(bodies.last().contains("CURRENT_SHARED_PERSONA"));
        QVERIFY(!bodies.last().contains("FOREGROUND_ONLY_PROTOCOL"));
        bool found = false;
        for (const auto &body : bodies) {
            if (!body.contains(reviewMarker)) continue;
            // 回顾入口的时间语义由服务端 time_context 提供（不重复插入统一时间块），
            // 但实际投影必须已生效（快照数据块/引用或 actual 标记可见于请求体）。
            found = body.contains(QStringLiteral("time_context").toUtf8())
                && body.contains(QStringLiteral("去重项只给 ref").toUtf8());
        }
        QVERIFY(found);
        const auto report = model.lastCognitiveShadowReport();
        QCOMPARE(report.value(QStringLiteral("entry")).toString(), QStringLiteral("private_review"));
        QCOMPARE(report.value(QStringLiteral("actual_mode")).toBool(), true);
        const auto projection = report.value(QStringLiteral("projection")).toObject();
        QCOMPARE(projection.value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("refs_unresolved")).toInt(), 0);
        // 时间说明与去重引用的 JSON 开销在极小样本里可能抵消部分文本节省：
        // 本切片要求“重复正文被替换为引用”，不要求每轮总字节都必然下降。
        QVERIFY(projection.value(QStringLiteral("input_chars")).toInt() > 0);
        QVERIFY(projection.contains(QStringLiteral("saved_chars")));
        QCOMPARE(projection.value(QStringLiteral("snapshot_budget_bytes")).toInt(),
                 CognitiveSnapshotBuilder::promptByteBudget());
    }

    // R12-3b 场景一：OpenWake 产生真实内部记录后，前台能读取“自己想过/计划做”的内部状态，
    // 且不会把内部念头伪装成真实对话/用户承诺。
    void actualOpenWakeToForegroundContinuity()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3)));
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(), nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("r12b-openwake.db")));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        const auto wake = db.claimOpenWake(12, 60, 12, 50, 3);
        QVERIFY(!wake.isEmpty());
        const qlonglong wakeId = wake.value(QStringLiteral("id")).toInteger();
        const int wakeVersion = wake.value(QStringLiteral("version")).toInt();
        QVERIFY(db.finishOpenWake(wakeId, wakeVersion, QStringLiteral("reflect"),
                                  QStringLiteral("想起了周末去看展，也许可以先去查路线"),
                                  QJsonObject{}, 30));
        const auto activity = db.createActivity(
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
            QStringLiteral("研究周末展览"), QStringLiteral("规划看展路线"),
            QStringLiteral("open_wake"), QStringLiteral("wake/%1").arg(wakeId),
            QStringLiteral("r12b-openwake-activity"));
        QVERIFY(!activity.value(QStringLiteral("ref")).toString().isEmpty());

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy spoken(&model, &LLMService::sentencesReady);
        QSignalSpy failed(&model, &LLMService::replyAbnormal);
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.speaker = QStringLiteral("欧尼酱");
        meta.eventId = meta.runId = QStringLiteral("r12b-openwake-foreground");
        model.askDeepSeek(QStringLiteral("在吗"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() + failed.size() > 0, 8000);
        QCOMPARE(spoken.size(), 1);
        QByteArray body;
        for (const auto &value : bodies)
            if (value.contains(QStringLiteral("【输出要求】").toUtf8())) body = value;
        QVERIFY(!body.isEmpty());
        // 内部记录以 internal_state / wake ref 进入，而不是 chat/用户事实。
        QVERIFY(body.contains(QStringLiteral("internal_state").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("wake/%1").arg(wakeId).toUtf8()));
        QVERIFY(body.contains(QStringLiteral("想起了周末去看展").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("chat/%1").arg(wakeId).toUtf8()));
        // 活动安排/真实状态可被前台读取。
        QVERIFY(body.contains(activity.value(QStringLiteral("ref")).toString().toUtf8()));
        QVERIFY(body.contains(QStringLiteral("研究周末展览").toUtf8()));
    }

    // R12-3b 场景二：活动有真实进度后，前台能读取状态；随后 ActivityReview 继续使用
    // 同一活动 ref/version 与已有草稿，不无故重新开始。
    void actualActivityContinuityForegroundAndReview()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(), nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("r12b-activity.db"));
        MemoryManager db(path);
        const auto activity = db.createActivity(
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
            QStringLiteral("写雨声故事"), QStringLiteral("完成两段正文"),
            QStringLiteral("foreground"), QStringLiteral("chat/1"),
            QStringLiteral("r12b-activity-run"));
        const QString ref = activity.value(QStringLiteral("ref")).toString();
        QVERIFY(!ref.isEmpty());
        {
            QSqlQuery raw(QSqlDatabase::database(QStringLiteral("memory_db_connection")));
            QVERIFY(raw.exec(QStringLiteral(
                "UPDATE internal_activity SET result_json='{\"draft\":\"初稿正文已写两段\","
                "\"progress\":\"完成两段\",\"next_step\":\"继续第三段\"}',"
                "review_after=unixepoch()-1 WHERE id=%1")
                .arg(activity.value(QStringLiteral("id")).toInteger())));
        }

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int count) -> QString {
            if (count == 2)
                return QStringLiteral(R"({"status":"paused","reason":"continuity-test"})");
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy spoken(&model, &LLMService::sentencesReady);
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.eventId = meta.runId = QStringLiteral("r12b-activity-foreground");
        model.askDeepSeek(QStringLiteral("在写什么"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() > 0, 8000);
        QByteArray foregroundBody;
        for (const auto &value : bodies)
            if (value.contains(QStringLiteral("【输出要求】").toUtf8())) foregroundBody = value;
        QVERIFY(!foregroundBody.isEmpty());
        QVERIFY(foregroundBody.contains(ref.toUtf8()));
        QVERIFY(foregroundBody.contains(QStringLiteral("初稿正文已写两段").toUtf8()));
        QVERIFY(foregroundBody.contains(QStringLiteral("active").toUtf8()));

        // ActivityReview：实际投影仍需携带同一活动 ref/version/草稿。
        const auto due = db.nextDueActivity(QStringLiteral("owner"));
        QVERIFY(!due.isEmpty());
        const auto claim = db.claimActivity(ref, due.value(QStringLiteral("version")).toInt(), 12, 60);
        QVERIFY(!claim.isEmpty());
        const int activityId = claim.value(QStringLiteral("id")).toInteger();
        const int claimVersion = claim.value(QStringLiteral("version")).toInt();
        const auto stored = claim.value(QStringLiteral("activity")).toObject();
        const QJsonObject visible = db.activityForModel(
            ref, stored.value(QStringLiteral("channel")).toString(),
            stored.value(QStringLiteral("session")).toString(), QStringLiteral("user"), true);
        QVERIFY(!visible.isEmpty());
        const QJsonObject context{
            {QStringLiteral("kind"), QStringLiteral("activity")},
            {QStringLiteral("id"), activityId},
            {QStringLiteral("version"), claimVersion},
            {QStringLiteral("interest"), visible.value(QStringLiteral("interest"))},
            {QStringLiteral("activity_ref"), ref},
            {QStringLiteral("ref"), ref},
            {QStringLiteral("origin_kind"), QStringLiteral("foreground")},
            {QStringLiteral("activity"), visible},
            {QStringLiteral("source_channel"), Channel::kPet},
            {QStringLiteral("source_session"), Channel::kDefaultSession}};
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        const int bodiesBefore = bodies.size();
        model.requestPrivateReview(activityId, claimVersion, context);
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() >= 1, 8000);
        QByteArray reviewBody;
        for (int i = bodiesBefore; i < bodies.size(); ++i)
            if (bodies.at(i).contains(QStringLiteral("【回顾输出协议").toUtf8()))
                reviewBody = bodies.at(i);
        QVERIFY(!reviewBody.isEmpty());
        QVERIFY(reviewBody.contains(ref.toUtf8()));
        QVERIFY(reviewBody.contains(QStringLiteral("初稿正文已写两段").toUtf8()));
        QVERIFY(reviewBody.contains(QStringLiteral("\\\"version\\\":%1").arg(claimVersion).toUtf8()));
        const auto report = model.lastCognitiveShadowReport();
        QCOMPARE(report.value(QStringLiteral("actual_mode")).toBool(), true);
        QCOMPARE(report.value(QStringLiteral("projection")).toObject()
                     .value(QStringLiteral("refs_unresolved")).toInt(), 0);
    }

    // R12-3b 场景三：真实执行回执进入前台模型输入，区分“完成/已投递”，不伪造已送达。
    void actualExecutionReceiptVisible()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(), nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("r12b-receipt.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.eventId = meta.runId = QStringLiteral("r12b-receipt-source");
        const auto turn = db.recordInput(QStringLiteral("提醒我喝水"), meta, true);
        QVERIFY(turn > 0);
        qlonglong reminderId = 0;
        {
            QSqlQuery raw(QSqlDatabase::database(QStringLiteral("memory_db_connection")));
            QVERIFY(raw.exec(QStringLiteral(
                "INSERT INTO reminder(turn,channel,session,due,expires,message,state) "
                "VALUES(%1,'pet','default',unixepoch()-1,unixepoch()+3600,'该喝水了','pending')")
                .arg(turn)));
            reminderId = raw.lastInsertId().toLongLong();
        }
        QVERIFY(reminderId > 0);
        const auto committed = db.commitReminderDeliveryAction(reminderId);
        QVERIFY2(!committed.contains(QStringLiteral("error")),
                 qPrintable(committed.value(QStringLiteral("error")).toString()));
        const QString actionKey = committed.value(QStringLiteral("action_key")).toString();
        QVERIFY(actionKey.startsWith(QStringLiteral("reminder:")));
        const auto job = db.claimOutbox(QStringLiteral("test"), 60);
        QCOMPARE(job.value(QStringLiteral("action_key")).toString(), actionKey);
        QVERIFY(db.settleOutboxAction(actionKey, QStringLiteral("handed_off")));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy spoken(&model, &LLMService::sentencesReady);
        meta.eventId = meta.runId = QStringLiteral("r12b-receipt-foreground");
        model.askDeepSeek(QStringLiteral("刚才提醒发了吗"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() > 0, 8000);
        QByteArray body;
        for (const auto &value : bodies)
            if (value.contains(QStringLiteral("【输出要求】").toUtf8())) body = value;
        QVERIFY(!body.isEmpty());
        QVERIFY(body.contains(QStringLiteral("真实执行回执").toUtf8()));
        QVERIFY(body.contains(actionKey.toUtf8()));
        QVERIFY(body.contains(QStringLiteral("handed_off").toUtf8()));
        // 既有权威账本仍只有一份，未新增第二份执行账本。
        QSqlQuery count(QSqlDatabase::database(QStringLiteral("memory_db_connection")));
        QVERIFY(count.exec(QStringLiteral("SELECT count(*) FROM delivery_ledger WHERE kind='reminder'")));
        QVERIFY(count.next());
        QCOMPARE(count.value(0).toInt(), 1);
    }

    // R12-3b 场景四/五：跨渠道更正后，有权限入口读取最新认识；旧版本不覆盖新状态。
    void actualCrossChannelCorrectionContinuity()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false},
                            {QStringLiteral("owner_cross_channel_private"), true}}}}).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("r12b-correction.db")));
        RequestMeta qq;
        qq.channel = Channel::kQQPrivate;
        qq.sessionId = qq.actorId = QStringLiteral("10001");
        qq.subject = QStringLiteral("user");
        qq.eventId = QStringLiteral("r12b-correction-old");
        qq.runId = qq.eventId;
        qq.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-3600);
        QVERIFY(db.enqueueObservation(qq, QStringLiteral("我住在苏州")));
        const QJsonObject oldChange{
            {QStringLiteral("matter"), QString()},
            {QStringLiteral("version"), 0},
            {QStringLiteral("topic"), QStringLiteral("居住地")},
            {QStringLiteral("quote"), QStringLiteral("我住在苏州")},
            {QStringLiteral("status"), QStringLiteral("confirmed")},
            {QStringLiteral("understanding"), QStringLiteral("主人住在苏州")},
            {QStringLiteral("kind"), QStringLiteral("self_report")}};
        QVERIFY(db.commitObservation(db.pendingObservation().value(QStringLiteral("source")).toInteger(),
            QJsonObject{{QStringLiteral("outcome"), QStringLiteral("updated")},
                        {QStringLiteral("changes"), QJsonArray{oldChange}}}));
        QString matterName;
        qlonglong matterVersion = 0;
        {
            QSqlQuery q(QSqlDatabase::database(QStringLiteral("memory_db_connection")));
            QVERIFY(q.exec(QStringLiteral(
                "SELECT matter,version FROM matter_revision ORDER BY version DESC LIMIT 1")));
            QVERIFY(q.next());
            matterName = q.value(0).toString();
            matterVersion = q.value(1).toLongLong();
            QVERIFY(!matterName.isEmpty());
        }
        RequestMeta correction = qq;
        correction.eventId = QStringLiteral("r12b-correction-new");
        correction.runId = correction.eventId;
        correction.receivedAtUtc = QDateTime::currentDateTimeUtc();
        QVERIFY(db.enqueueObservation(correction, QStringLiteral("更正：我搬到杭州了")));
        const QJsonObject newChange{
            {QStringLiteral("matter"), matterName},
            {QStringLiteral("version"), matterVersion},
            {QStringLiteral("topic"), QStringLiteral("居住地")},
            {QStringLiteral("quote"), QStringLiteral("更正：我搬到杭州了")},
            {QStringLiteral("status"), QStringLiteral("confirmed")},
            {QStringLiteral("understanding"), QStringLiteral("主人现在住在杭州")},
            {QStringLiteral("kind"), QStringLiteral("self_report")}};
        QVERIFY(db.commitObservation(db.pendingObservation().value(QStringLiteral("source")).toInteger(),
            QJsonObject{{QStringLiteral("outcome"), QStringLiteral("updated")},
                        {QStringLiteral("changes"), QJsonArray{newChange}}}));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy spoken(&model, &LLMService::sentencesReady);
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.eventId = meta.runId = QStringLiteral("r12b-correction-foreground");
        model.askDeepSeek(QStringLiteral("我现在住哪"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() > 0, 8000);
        QByteArray body;
        for (const auto &value : bodies)
            if (value.contains(QStringLiteral("【输出要求】").toUtf8())) body = value;
        QVERIFY(!body.isEmpty());
        QVERIFY(body.contains(QStringLiteral("主人现在住在杭州").toUtf8()));
        // 最新版本与历史版本是可区分的身份；不能把旧版本当最新状态重复序列化。
        const auto report = model.lastCognitiveShadowReport();
        const auto comparison = report.value(QStringLiteral("comparison")).toObject();
        QVERIFY(comparison.value(QStringLiteral("cross_version_groups")).toInt() >= 1);
        QCOMPARE(report.value(QStringLiteral("projection")).toObject()
                     .value(QStringLiteral("refs_unresolved")).toInt(), 0);

        QVERIFY(cfg.writeConfigDocument("setting.json",
            R"({"memory":{"long_term_memory_enabled":true,"agent_enabled":false,"owner_cross_channel_private":false}})", nullptr));
        bodies.clear();
        spoken.clear();
        meta.eventId = meta.runId = QStringLiteral("local-correction-foreground");
        model.askDeepSeek(QStringLiteral("我现在住哪"), {}, meta);
        QTRY_VERIFY_WITH_TIMEOUT(!spoken.isEmpty(), 8000);
        QVERIFY(!bodies.isEmpty());
        for (const auto &request : bodies) {
            QVERIFY(!request.contains(QStringLiteral("主人现在住在杭州").toUtf8()));
            QVERIFY(!request.contains(QStringLiteral("我住在苏州").toUtf8()));
        }
        QVERIFY(db.matterEvidence(meta, matterName).isEmpty());
        QVERIFY(!db.matterEvidence(correction, matterName).isEmpty());
    }

    // R12-3b-final T05/T06：最终模型输入层的权限复验。宠物/QQ 私聊可取本会话资料；
    // 群内主人、群内第三方、非主人私聊、盲区不得自动获得私人 Pet/私聊原文。
    void actualPermissionAudiencesDoNotLeakPrivateBody()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false},
                            {QStringLiteral("owner_cross_channel_private"), false}}}}).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QCOMPARE(ConfigManager::instance().getMemoryPolicyConfig().agent.ownerCrossChannelPrivate,
                 false);
        MemoryManager db(dir.filePath(QStringLiteral("r12b-permissions.db")));
        const QString petText = QStringLiteral("PET_PRIVATE_TEXT_ONLY_FOR_PET");
        const QString qqText = QStringLiteral("QQ_PRIVATE_TEXT_ONLY_FOR_QQ");
        {
            RequestMeta pet;
            pet.channel = Channel::kPet;
            pet.sessionId = Channel::kDefaultSession;
            pet.subject = QStringLiteral("user");
            pet.eventId = pet.runId = QStringLiteral("r12b-perm-pet");
            QVERIFY(db.recordInput(petText, pet, true) > 0);
            RequestMeta qq;
            qq.channel = Channel::kQQPrivate;
            qq.sessionId = qq.actorId = QStringLiteral("10001");
            qq.subject = QStringLiteral("user");
            qq.eventId = qq.runId = QStringLiteral("r12b-perm-qq");
            QVERIFY(db.recordInput(qqText, qq, true) > 0);
        }
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        const auto run = [&](const RequestMeta &meta) -> QPair<QByteArray, QJsonObject> {
            const int before = bodies.size();
            LLMService model(QStringLiteral("test"), nullptr,
                             QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
            model.setMemoryManager(&db);
            model.setCognitiveContextActualEnabled(true);
            QSignalSpy spoken(&model, &LLMService::sentencesReady);
            QSignalSpy failed(&model, &LLMService::replyAbnormal);
            model.askDeepSeek(QStringLiteral("在吗"), {}, meta);
            for (int waited = 0; waited < 8000 && spoken.size() + failed.size() == 0; waited += 50)
                QTest::qWait(50);
            if (spoken.size() + failed.size() == 0) {
                qWarning() << "permission audit: no reply within timeout";
                return {QByteArray(), QJsonObject()};
            }
            if (spoken.size() != 1) return {QByteArray(), QJsonObject()};
            QByteArray body;
            for (int i = before; i < bodies.size(); ++i)
                if (bodies.at(i).contains(QStringLiteral("【输出要求】").toUtf8()))
                    body = bodies.at(i);
            if (body.isEmpty()) return {QByteArray(), QJsonObject()};
            return qMakePair(body, model.lastCognitiveShadowReport());
        };

        RequestMeta pet;
        pet.channel = Channel::kPet;
        pet.sessionId = Channel::kDefaultSession;
        pet.subject = QStringLiteral("user");
        pet.eventId = pet.runId = QStringLiteral("r12b-perm-visit-pet");
        const auto petResult = run(pet);
        QVERIFY(!petResult.first.isEmpty());
        QVERIFY(petResult.first.contains(petText.toUtf8()));
        QVERIFY(!petResult.first.contains(qqText.toUtf8()));
        QCOMPARE(petResult.second.value(QStringLiteral("projection")).toObject()
                     .value(QStringLiteral("privacy_leaks")).toInt(), 0);

        RequestMeta qq;
        qq.channel = Channel::kQQPrivate;
        qq.sessionId = qq.actorId = QStringLiteral("10001");
        qq.subject = QStringLiteral("user");
        qq.eventId = qq.runId = QStringLiteral("r12b-perm-visit-qq");
        const auto qqResult = run(qq);
        QVERIFY(!qqResult.first.isEmpty());
        QVERIFY(qqResult.first.contains(qqText.toUtf8()));
        QVERIFY(!qqResult.first.contains(petText.toUtf8()));

        RequestMeta groupOwner;
        groupOwner.channel = Channel::kQQGroup;
        groupOwner.sessionId = QStringLiteral("group-1");
        groupOwner.actorId = QStringLiteral("20143");
        groupOwner.subject = QStringLiteral("user");
        groupOwner.eventId = groupOwner.runId = QStringLiteral("r12b-perm-visit-group-owner");
        const auto groupOwnerResult = run(groupOwner);
        QVERIFY(!groupOwnerResult.first.isEmpty());
        QVERIFY(!groupOwnerResult.first.contains(petText.toUtf8()));
        QVERIFY(!groupOwnerResult.first.contains(qqText.toUtf8()));

        RequestMeta groupThird;
        groupThird.channel = Channel::kQQGroup;
        groupThird.sessionId = QStringLiteral("group-1");
        groupThird.actorId = QStringLiteral("10002");
        groupThird.subject = QStringLiteral("qq:10002");
        groupThird.eventId = groupThird.runId = QStringLiteral("r12b-perm-visit-group-third");
        const auto groupThirdResult = run(groupThird);
        QVERIFY(!groupThirdResult.first.isEmpty());
        QVERIFY(!groupThirdResult.first.contains(petText.toUtf8()));
        QVERIFY(!groupThirdResult.first.contains(qqText.toUtf8()));

        RequestMeta nonOwner;
        nonOwner.channel = Channel::kQQPrivate;
        nonOwner.sessionId = nonOwner.actorId = QStringLiteral("10002");
        nonOwner.subject = QStringLiteral("qq:10002");
        nonOwner.eventId = nonOwner.runId = QStringLiteral("r12b-perm-visit-nonowner");
        const auto nonOwnerResult = run(nonOwner);
        QVERIFY(!nonOwnerResult.first.isEmpty());
        QVERIFY(!nonOwnerResult.first.contains(petText.toUtf8()));
        QVERIFY(!nonOwnerResult.first.contains(qqText.toUtf8()));

        // 盲区：即使主人 Pet 会话也不读取/注入私人正文。
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("identity.json"),
            QJsonDocument(QJsonObject{
                {QStringLiteral("memory"), QJsonObject{
                     {QStringLiteral("blind_zones"), QJsonArray{QJsonObject{
                          {QStringLiteral("channel"), Channel::kPet},
                          {QStringLiteral("session_id"), Channel::kDefaultSession}}}}}}}).toJson(),
            nullptr));
        RequestMeta blind = pet;
        blind.eventId = blind.runId = QStringLiteral("r12b-perm-visit-blind");
        const auto blindResult = run(blind);
        QVERIFY(!blindResult.first.isEmpty());
        QVERIFY(!blindResult.first.contains(petText.toUtf8()));
        QVERIFY(!blindResult.first.contains(qqText.toUtf8()));

        // T05：明确开启跨渠道权限的主人私聊入口，可以使用合法跨渠道证据（来源仍可区分）。
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("identity.json"),
            QJsonDocument(QJsonObject{
                {QStringLiteral("memory"), QJsonObject{{QStringLiteral("blind_zones"), QJsonArray{}}}}}).toJson(),
            nullptr));
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false},
                            {QStringLiteral("owner_cross_channel_private"), true}}}}).toJson(),
            nullptr));
        RequestMeta petCross = pet;
        petCross.eventId = petCross.runId = QStringLiteral("r12b-perm-visit-pet-cross");
        const auto crossResult = run(petCross);
        QVERIFY(!crossResult.first.isEmpty());
        QVERIFY2(crossResult.first.contains(qqText.toUtf8()),
                 "开启跨渠道权限的主人私聊应能使用合法跨渠道证据");
        QCOMPARE(crossResult.second.value(QStringLiteral("projection")).toObject()
                     .value(QStringLiteral("privacy_leaks")).toInt(), 0);
    }

    // R12-3b-final T07：回执查询失败不得伪装成“已完整查询且没有回执”。
    void receiptQueryFailureIsNotCompleteEmpty()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("r12b-receipt-status.db")));
        const auto complete = db.recentActionReceiptsWithStatus(6);
        QCOMPARE(complete.value(QStringLiteral("status")).toString(), QStringLiteral("complete"));
        QVERIFY(complete.value(QStringLiteral("items")).toArray().isEmpty());
        {
            QSqlQuery raw(QSqlDatabase::database(QStringLiteral("memory_db_connection")));
            QVERIFY(raw.exec(QStringLiteral("DROP TABLE cognitive_action")));
        }
        const auto failed = db.recentActionReceiptsWithStatus(6);
        QCOMPARE(failed.value(QStringLiteral("status")).toString(), QStringLiteral("error"));
        QVERIFY(!failed.value(QStringLiteral("error")).toString().isEmpty());
    }

    // R12-3b-final：actual 配置开关与环境变量覆盖优先级。
    // 环境变量显式设置（含 0/false/off）优先于 identity.json；setter 仍可强制覆盖（测试用）。
    void actualConfigAndEnvironmentPrecedence()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        const auto writeConfig = [&cfg](bool enabled) {
            return cfg.writeConfigDocument(QStringLiteral("identity.json"),
                QJsonDocument(QJsonObject{
                    {QStringLiteral("memory"), QJsonObject{
                         {QStringLiteral("long_term_memory_enabled"), true}}},
                    {QStringLiteral("cognition"), QJsonObject{
                         {QStringLiteral("context_actual_enabled"), enabled}}}}).toJson(),
                nullptr);
        };
        const QUrl endpoint(QStringLiteral("http://127.0.0.1:1/"));
        qunsetenv("MAKO_COGNITIVE_CONTEXT_ACTUAL");
        QVERIFY(writeConfig(true));
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            QVERIFY(model.cognitiveContextActualEnabled());
        }
        // 显式 0 覆盖配置 true（进程启动读取一次环境变量）。
        qputenv("MAKO_COGNITIVE_CONTEXT_ACTUAL", "0");
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            QVERIFY(!model.cognitiveContextActualEnabled());
        }
        // 显式 false/off 同样视为关闭。
        qputenv("MAKO_COGNITIVE_CONTEXT_ACTUAL", "off");
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            QVERIFY(!model.cognitiveContextActualEnabled());
        }
        // 环境变量开启覆盖配置 false。
        QVERIFY(writeConfig(false));
        qputenv("MAKO_COGNITIVE_CONTEXT_ACTUAL", "1");
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            QVERIFY(model.cognitiveContextActualEnabled());
        }
        // setter 仍有效：测试/调用方强制关闭优先于环境变量。
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            model.setCognitiveContextActualEnabled(false);
            QVERIFY(!model.cognitiveContextActualEnabled());
        }
        qunsetenv("MAKO_COGNITIVE_CONTEXT_ACTUAL");
        {
            LLMService model(QStringLiteral("test"), nullptr, endpoint);
            QVERIFY(!model.cognitiveContextActualEnabled());
        }
        // 配置值不永久缓存：同一 LLMService 在下一次独立调用读取当前有效配置。
        QVERIFY(writeConfig(true));
        LLMService hot(QStringLiteral("test"), nullptr, endpoint);
        QVERIFY(hot.cognitiveContextActualEnabled());
        QVERIFY(writeConfig(false));
        QVERIFY(!hot.cognitiveContextActualEnabled());
        QVERIFY(writeConfig(true));
        QVERIFY(hot.cognitiveContextActualEnabled());
        // 环境变量在运行期显式设置也立即覆盖（含关闭）。
        qputenv("MAKO_COGNITIVE_CONTEXT_ACTUAL", "0");
        QVERIFY(!hot.cognitiveContextActualEnabled());
        qunsetenv("MAKO_COGNITIVE_CONTEXT_ACTUAL");
        QVERIFY(hot.cognitiveContextActualEnabled());
        // setter 仍在环境变量/配置之上。
        qputenv("MAKO_COGNITIVE_CONTEXT_ACTUAL", "0");
        hot.setCognitiveContextActualEnabled(true);
        QVERIFY(hot.cognitiveContextActualEnabled());
        hot.setCognitiveContextActualEnabled(false);
        QVERIFY(!hot.cognitiveContextActualEnabled());
        qunsetenv("MAKO_COGNITIVE_CONTEXT_ACTUAL");
    }

    // R12-3a 第二切片：隔离数据库上的真实模型集成（opt-in；凭据来自环境变量）。
    // 只验证真实 provider 能接受投影后的实际输入并返回可解析结果；不接任何真实渠道、
    // 不发送真实消息、不写生产库。
    void realModelUnifiedContextIntegration()
    {
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (key.isEmpty() || url.isEmpty()) QSKIP("Opt-in real model acceptance.");
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument(QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{{QStringLiteral("memory"),
                QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                            {QStringLiteral("agent_enabled"), false}}}}).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("real-actual.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.speaker = QStringLiteral("欧尼酱");
        meta.eventId = meta.runId = QStringLiteral("real-actual-history");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-120);
        meta.occurredAtUtc = meta.receivedAtUtc;
        const QString earlier = QStringLiteral("我昨天整理了一下书架");
        const auto earlierTurn = db.recordInput(earlier, meta, true);
        QVERIFY(earlierTurn > 0);
        {
            SentenceText sentence;
            sentence.zhText = QStringLiteral("辛苦啦");
            sentence.jaText = QStringLiteral("お疲れ様");
            QVERIFY(db.saveQATurn(earlier,
                                  QStringLiteral(R"({"sentences":[{"zh_text":"辛苦啦","ja_text":"お疲れ様"}]})"),
                                  {sentence}, meta, earlierTurn));
        }
        const auto history = db.getHistoryTurn(10, meta.channel, meta.sessionId, 0);
        QVERIFY(!history.isEmpty());
        LLMService model(key, nullptr, QUrl(url));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy spoken(&model, &LLMService::sentencesReady);
        QSignalSpy failed(&model, &LLMService::replyAbnormal);
        model.askDeepSeek(QStringLiteral("我刚才说整理什么了？"), history, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() + failed.size() > 0, 90000);
        // 真实模型集成只验证：投影后的实际输入被真实 provider 接受并返回可解析内容。
        // 输出格式（tags/字段完整性）由既有输出守卫生效，属于模型随机性范围，不计为本切片回归。
        QCOMPARE(spoken.size() + failed.size(), 1);
        if (!failed.isEmpty()) {
            const QString reason = failed.first().at(0).toString();
            QVERIFY2(reason != QStringLiteral("network_error"),
                     qPrintable(QStringLiteral("real foreground failure=%1").arg(reason)));
            qInfo() << "[R12-3a] real model returned parseable output but guard rejected:"
                    << reason;
        }
        const auto report = model.lastCognitiveShadowReport();
        QCOMPARE(report.value(QStringLiteral("actual_mode")).toBool(), true);
        const auto projection = report.value(QStringLiteral("projection")).toObject();
        QCOMPARE(projection.value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(projection.value(QStringLiteral("refs_unresolved")).toInt(), 0);
        QVERIFY2(projection.value(QStringLiteral("prompt_tokens")).toInt() > 0,
                 "真实响应应回填 usage.prompt_tokens");
        qInfo() << "[R12-3a] real foreground projection:" << projection;

        // 回顾入口真实模型（只发一次请求，不接渠道）。
        RequestMeta reviewMeta = meta;
        reviewMeta.eventId = reviewMeta.runId = QStringLiteral("real-actual-review");
        reviewMeta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        reviewMeta.occurredAtUtc = reviewMeta.receivedAtUtc;
        const auto turn = db.recordInput(QStringLiteral("最近有点忙"), reviewMeta, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
        const auto context = db.claimPrivateReflection(12, 60);
        QCOMPARE(context.value(QStringLiteral("id")).toInteger(), turn);
        QSignalSpy reviewFinished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(turn, context.value(QStringLiteral("version")).toInt(), context);
        QTRY_VERIFY_WITH_TIMEOUT(reviewFinished.size() >= 1, 90000);
        const QString reviewError = reviewFinished.first().at(3).toString();
        QVERIFY2(reviewError != QStringLiteral("network_error"),
                 qPrintable(QStringLiteral("real review error=%1").arg(reviewError)));
        const auto reviewReport = model.lastCognitiveShadowReport();
        QCOMPARE(reviewReport.value(QStringLiteral("actual_mode")).toBool(), true);
        const auto reviewProjection = reviewReport.value(QStringLiteral("projection")).toObject();
        QCOMPARE(reviewProjection.value(QStringLiteral("privacy_leaks")).toInt(), 0);
        QCOMPARE(reviewProjection.value(QStringLiteral("refs_unresolved")).toInt(), 0);
        QVERIFY(reviewProjection.value(QStringLiteral("prompt_tokens")).toInt() > 0);
        qInfo() << "[R12-3a] real review projection:" << reviewProjection;
    }

    void realModelActualToolRecall_data()
    {
        QTest::addColumn<bool>("proactive");
        QTest::newRow("foreground") << false;
        QTest::newRow("proactive") << true;
    }

    void realModelActualToolRecall()
    {
        QFETCH(bool, proactive);
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (key.isEmpty() || url.isEmpty()) QSKIP("Opt-in real model acceptance.");
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("real-tool.db"));
        const auto code = QStringLiteral("星档-") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8).toUpper();
        const QString fact = QStringLiteral("星图观测的归档编号是 %1。").arg(code);
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = "user";
        if (proactive) {
            RequestMeta history = meta;
            history.eventId = history.runId = QStringLiteral("archive-source");
            history.receivedAtUtc = QDateTime::currentDateTimeUtc().addDays(-3);
            QVERIFY(db.saveQATurn(fact, "{}", {}, history));
            // The supporting user statement must be retrieved. It is older than both
            // the short history and the observation snapshot windows.
            const int fillerCount = qMax(8, ConfigManager::instance().getShortMemoryLength()) + 1;
            for (int i = 0; i < fillerCount; ++i) {
                history.eventId = history.runId = QStringLiteral("recent-exchange-%1").arg(i);
                history.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-1800 + i);
                QVERIFY(db.saveQATurn(QStringLiteral("后来又聊了一些日常。"), "{}", {}, history));
            }
        } else {
            QVERIFY(db.addLongTermSummary(fact, 1, "[]", Channel::kPet, Channel::kDefaultSession));
        }
        meta.runId = meta.eventId = "real-lookup";
        LLMService model(key, nullptr, QUrl(url));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        // Limit automatic preparation to chat. The authorized summary remains available to tools.
        model.setBenchmarkChatOnly(true);
        QSignalSpy requests(&model,&LLMService::chatRequestPrepared);
        QSignalSpy spoken(&model,&LLMService::sentencesReady);
        QSignalSpy failed(&model,&LLMService::replyAbnormal);
        QString answer;
        if (proactive) {
            QSignalSpy finished(&model,&LLMService::proactiveExpressionFinished);
            model.requestProactiveExpression({{"target",QJsonObject{{"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}},
                {"topic",QStringLiteral("想和主人分享旧星图观测的归档编号，需要准确的原编号。")},
                {"motivation",QJsonObject{{"type","self_desire"},{"summary",QStringLiteral("想接着聊那份星图记录")}}}});
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,120000);
            const auto result = finished.first().first().toJsonObject();
            qInfo() << "[Acceptance] proactive recall" << result["state"].toString() << "requests" << requests.size();
            if (result["state"] == "declined") {
                QVERIFY(result["message"].toString().isEmpty());
                return;
            }
            QVERIFY2(result["state"] == "expressed", qPrintable(result["error"].toString()));
            answer = result["message"].toString();
        } else {
        model.askDeepSeek("我想核对一条旧记录。请把长期摘要里写星图观测归档编号的那句完整中文原话复述给我。",{},meta);
        QTRY_VERIFY_WITH_TIMEOUT(!spoken.isEmpty() || !failed.isEmpty(),120000);
        QCOMPARE(failed.size(),0);
        QCOMPARE(spoken.size(),1);
            for (const auto &sentence : spoken.first().first().value<QList<SentenceText>>()) answer += sentence.zhText;
        }
        QVERIFY(requests.size() >= 2);
        const auto first = requests.first().first().toJsonObject();
        QCOMPARE(first["tool_choice"].toString(),QString("auto"));
        QVERIFY(!QJsonDocument(first).toJson().contains(code.toUtf8()));
        QSet<QString> calls;
        bool supported = false;
        for (const auto &value : requests.last().first().toJsonObject()["messages"].toArray()) {
            const auto msg = value.toObject();
            if (msg["role"] == "assistant") {
                for (const auto &v : msg["tool_calls"].toArray()) {
                    const auto call = v.toObject();
                    const auto id = call["id"].toString();
                    if (!id.isEmpty() && call["function"].toObject()["name"] == "memory_recall")
                        calls.insert(id);
                }
            }
            if (msg["role"] != "tool" || msg["name"] != "memory_recall"
                || !calls.contains(msg["tool_call_id"].toString())) continue;
            const auto payload = QJsonDocument::fromJson(msg["content"].toString().toUtf8()).object();
            if (payload.contains("error") || (payload["status"] != "complete" && payload["status"] != "partial")) continue;
            for (const auto &item : payload["items"].toArray())
                supported |= item.toObject()["kind"] == (proactive ? "chat_history" : "long_term_summary")
                    && item.toObject()["text"] == fact;
        }
        QVERIFY2(supported,"No successful correlated recall returned the expected source text.");
        QVERIFY2(answer.contains(proactive ? code : fact), qPrintable(answer));
    }

    void privateReportStaysPrivateAndAvailableToOwner_data()
    {
        QTest::addColumn<QString>("secret");
        QTest::addColumn<QString>("status");
        QTest::addColumn<QString>("followup");
        QFile file(QFINDTESTDATA("fixtures/cognitive_replay.json"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto scenarios = QJsonDocument::fromJson(file.readAll()).array();
        QVERIFY(!scenarios.isEmpty());
        for (auto scenario : scenarios) {
            const auto row = scenario.toObject();
            QTest::newRow(qPrintable(row["name"].toString())) << row["report"].toString()
                << row["status"].toString() << row["followup"].toString();
        }
    }

    void privateReportStaysPrivateAndAvailableToOwner()
    {
        SemanticReviewConfigGuard configGuard;
        QVERIFY(configGuard.enable());
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{
                {QStringLiteral("memory"),
                 QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                             {QStringLiteral("agent_enabled"), false}}}})
                .toJson(),
            nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("reflection.db"));
        RequestMeta meta;
        meta.channel = Channel::kQQPrivate;
        meta.sessionId = meta.actorId = "10101";
        QFETCH(QString, secret);
        QFETCH(QString, status);
        QFETCH(QString, followup);
        const QJsonObject change{{"matter",""},{"version",0},{"topic","近况"},{"status",status},
            {"kind","self_report"},{"quote",secret},{"understanding",secret},
            {"semantics",QJsonObject{{"lifecycle",status=="ended" ? "ended" : "unknown"},
                {"certainty",status=="tentative" ? "tentative" : "confirmed"},
                {"temporal_scope","unknown"},{"completion_condition",""},{"time_expression",""}}}};
        const QString update = QString::fromUtf8(QJsonDocument(QJsonObject{{"outcome","updated"},
            {"changes",QJsonArray{change}}}).toJson(QJsonDocument::Compact));
        meta.eventId = "replay-report";
        meta.runId = "replay-private";
        meta.occurredAtUtc = QDateTime::currentDateTimeUtc();
        const bool needsHistory = status == "tentative";
        const QString earlier = QStringLiteral("上次我们谈到同一件事");
        if (needsHistory) {
            auto previous = meta;
            previous.eventId = "earlier-event";
            previous.occurredAtUtc = meta.occurredAtUtc.addSecs(-60);
            QVERIFY(db.enqueueObservation(previous,earlier));
            QVERIFY(db.saveQATurn(earlier,"{}",{},previous));
            QVERIFY(db.commitObservation(db.pendingObservation()["source"].toInteger(),
                QJsonObject{{"outcome","no_change"},{"changes",QJsonArray{}}}));
        }
        QVERIFY(db.enqueueObservation(meta, secret));
        QVERIFY(db.saveQATurn(secret, "{}", {}, meta));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&](int count) {
                const int step = count-int(needsHistory);
                return step==0 ? QStringLiteral(R"({"outcome":"needs_evidence","changes":[]})")
                    : step==1 ? update
                    : QStringLiteral(R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        LLMService service("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        // This scenario checks the legacy projection wording independently of Actual.
        service.setCognitiveContextActualEnabled(false);
        service.setMemoryManager(&db);
        service.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(db.matterHeads(meta.subject).size(),1,5000);
        if (needsHistory) {
            QCOMPARE(bodies.size(),2);
            QVERIFY(!bodies.first().contains(earlier.toUtf8()));
            QVERIFY(bodies.last().contains(earlier.toUtf8()));
        }
        QSignalSpy replies(&service,&LLMService::sentencesReady);
        meta.channel = Channel::kQQGroup;
        meta.sessionId = "20202";
        meta.runId = "group";
        service.askDeepSeek(followup,{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(replies.size(),1,5000);
        QCOMPARE(bodies.size(),2+int(needsHistory));
        QCOMPARE(replies.at(0).at(2).toString(), followup);
        QCOMPARE(replies.at(0).at(3).value<RequestMeta>().runId, meta.runId);
        QCOMPARE(replies.at(0).at(3).value<RequestMeta>().sessionId, meta.sessionId);
        QVERIFY(!bodies.last().contains(secret.toUtf8()));
        const auto requestMessages=QJsonDocument::fromJson(bodies.last()).object()["messages"].toArray();
        QCOMPARE(requestMessages.last().toObject()["content"].toString(),expressionOutputContract());
        int contracts=0;
        for(const auto &message:requestMessages)
            contracts+=message.toObject()["content"].toString()==expressionOutputContract();
        QCOMPARE(contracts,1);
        QVERIFY(!bodies.last().contains("revision/"));
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            QStringLiteral("setting.json"),
            QJsonDocument(QJsonObject{
                {QStringLiteral("memory"),
                 QJsonObject{{QStringLiteral("long_term_memory_enabled"), true},
                             {QStringLiteral("agent_enabled"), false},
                             {QStringLiteral("owner_cross_channel_private"), true}}}})
                .toJson(),
            nullptr));
        service.askDeepSeek("我刚才说了什么",{},RequestMeta{});
        QTRY_COMPARE_WITH_TIMEOUT(replies.size(),2,5000);
        QCOMPARE(bodies.size(),3+int(needsHistory));
        QVERIFY(bodies.last().contains(secret.toUtf8()));
        if (needsHistory) {
            QVERIFY(db.deleteTurnByID(1));
            QVERIFY(db.matterHeads(meta.subject).isEmpty());
            QCOMPARE(db.pendingObservation()["input"].toString(),secret);
        }
    }

    void privatePromiseKeepsSpeakerAndCareScope_data()
    {
        QTest::addColumn<bool>("actual");
        QTest::newRow("legacy") << false;
        QTest::newRow("actual") << true;
    }

    void privatePromiseKeepsSpeakerAndCareScope()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("attribution.db"));
        RequestMeta seed;
        seed.channel = Channel::kQQPrivate;
        seed.sessionId = seed.actorId = QStringLiteral("2014366825");
        seed.runId = seed.eventId = QStringLiteral("seed");
        const QString assistantReply = QStringLiteral(
            R"({"sentences":[{"zh_text":"今晚能不能试着早一点点睡呀？","ja_text":"いいよ","tags":{"emotion":"caring"}}]})");
        QList<SentenceText> seedSentences;
        SentenceText seedSentence;
        seedSentence.zhText = QStringLiteral("今晚能不能试着早一点点睡呀？");
        seedSentence.jaText = QStringLiteral("いいよ");
        seedSentence.rawTags.insert(QStringLiteral("emotion"), QStringLiteral("caring"));
        seedSentences.append(seedSentence);
        QVERIFY(db.saveQATurn("我答应茉子，会努力调整作息", assistantReply, seedSentences, seed));
        QVERIFY(db.enqueueObservation(seed, "我答应茉子，会努力调整作息"));
        const auto source = db.pendingObservation()["source"].toInteger();
        const QJsonObject promise{{"matter",""},{"version",0},{"topic","作息"},
            {"quote","我答应茉子，会努力调整作息"},{"status","confirmed"},
            {"understanding","答应努力调整作息"},{"kind","self_report"}};
        QVERIFY(db.commitObservation(source,
            QJsonObject{{"outcome","updated"},{"changes",QJsonArray{promise}}}));

        RawEventWrite groupEvent;
        groupEvent.platform = QStringLiteral("qq");
        groupEvent.channel = Channel::kQQGroup;
        groupEvent.sessionId = QStringLiteral("999");
        groupEvent.senderId = QStringLiteral("999");
        groupEvent.senderName = QStringLiteral("群友");
        groupEvent.eventType = QStringLiteral("message");
        groupEvent.content = QStringLiteral("已经躺下");
        groupEvent.occurredAt = QDateTime::currentDateTime();
        QVERIFY(db.appendRawEvent(groupEvent));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            if (bodies.last().contains("speaker_is_owner"))
                return QStringLiteral(
                    R"({"decision":"normal","care":[{"topic":"上床","user_response":"done","care_action":"acknowledge"}]})");
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"你答应过要早点睡","ja_text":"いいよ","tags":{"emotion":"caring"}}],"evidence_decision":{"used_evidence":["reply/1"],"claims":[{"sentence_index":0,"refs":["reply/1"],"relation":"reported_fact"}],"evidence_status":"sufficient","basis":"test"}})");
        });
        LLMService service("test", nullptr,
            QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        QFETCH(bool, actual);
        service.setCognitiveContextActualEnabled(actual);
        service.setMemoryManager(&db);
        RequestMeta meta = seed;
        meta.runId = meta.eventId = QStringLiteral("final");
        const auto history = db.getHistoryTurn(10, meta.channel, meta.sessionId);
        QSignalSpy spoken(&service, &LLMService::sentencesReady);
        QSignalSpy failed(&service, &LLMService::replyAbnormal);
        service.askDeepSeek("已经躺下了", history, meta);
        QTRY_VERIFY_WITH_TIMEOUT(spoken.size() + failed.size() > 0, 5000);
        if (spoken.isEmpty())
            qDebug() << "[test] attribution bodies" << bodies.size() << "failed" << failed.size()
                     << (failed.isEmpty() ? QString{} : failed.first().first().toString());
        QCOMPARE(spoken.size(), 1);

        const QString finalRequest = QString::fromUtf8(bodies.last());
        QVERIFY(finalRequest.contains(QStringLiteral("当前场景")));
        QVERIFY(finalRequest.contains(QStringLiteral("self_report")));
        QCOMPARE(finalRequest.count(QStringLiteral("用户已经回应")), 1);
        QVERIFY(finalRequest.contains(QStringLiteral("继续施压")));
        QVERIFY(finalRequest.contains(QStringLiteral("我答应茉子，会努力调整作息")));
        QVERIFY(finalRequest.contains(QStringLiteral("今晚能不能试着早一点点睡呀？")));
        QVERIFY(finalRequest.contains(QStringLiteral("不要推断其他事项已完成")));

        QSqlQuery audit(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(audit.exec("SELECT data FROM cognitive_audit WHERE kind='answer_decision' ORDER BY id DESC LIMIT 1"));
        QVERIFY(audit.next());
        const auto decision = QJsonDocument::fromJson(audit.value(0).toByteArray()).object();
        const auto attribution = decision["attribution_check"].toObject();
        QCOMPARE(attribution["speaker_check"].toString(), QStringLiteral("assistant_expression"));
        QVERIFY(attribution["issues"].toArray().contains(
            QJsonValue(QStringLiteral("assistant_suggestion_as_user_promise"))));
    }

    void groupExpressionReceivesAttributedRevisions()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("projection.db"));
        RequestMeta seed;
        seed.channel = Channel::kQQGroup;
        seed.sessionId = "group";
        seed.actorId = "owner";
        seed.eventId = "public-class";
        const QString original = "我的陶艺课取消了，细节以后再讲";
        QVERIFY(db.recordInput(original,seed,true)>0);
        const QJsonObject change{{"matter",""},{"version",0},{"topic","兴趣课"},{"quote","陶艺课取消了"},
            {"status","cancelled"},{"understanding","课程已经取消"},{"kind","self_report"}};
        QVERIFY(db.commitObservation(db.pendingObservation()["source"].toInteger(),
            {{"outcome","updated"},{"changes",QJsonArray{change}}}));
        seed.eventId = "question";
        QVERIFY(db.recordInput("那个安排呢",seed,true)>0);
        auto inference = change;
        const auto first = db.internalMatters(seed,{}).first().toObject();
        inference["matter"] = first["matter"];
        inference["version"] = first["version"];
        inference["quote"] = "那个安排呢";
        inference["understanding"] = "可能在追问之前的安排";
        inference["kind"] = "inference";
        QVERIFY(db.commitObservation(db.pendingObservation()["source"].toInteger(),
            {{"outcome","updated"},{"changes",QJsonArray{inference}}}));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int count) -> QString {
            return R"({"sentences":[{"zh_text":"记得，你说课取消了。","ja_text":"そうだね","tags":{"emotion":"happy"}}]})";
        });
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        RequestMeta group;
        group.channel = Channel::kQQGroup;
        group.sessionId = "group";
        group.actorId = "owner";
        group.runId = group.eventId = "followup";
        QSignalSpy spoken(&model,&LLMService::sentencesReady);
        model.askDeepSeek("还记得我那个安排后来怎么样了吗",{},group);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.count(),1,5000);
        QCOMPARE(bodies.size(),1);
        QVERIFY(bodies.last().contains("revision/"));
        QVERIFY(bodies.last().contains("self_report"));
        QVERIFY(bodies.last().contains("inference"));
        QVERIFY(bodies.last().contains(original.toUtf8()));
        group.subject = "qq:other";
        QVERIFY(db.internalMatters(group,{}).isEmpty());
    }

    void presentFrameMustIncludeRequestTime()
    {
        const auto now = QDateTime::fromString("2026-11-11T22:52:00+08:00",Qt::ISODate);
        MemoryTimeFrame frame;
        frame.anchor = MemoryTimeFrame::Anchor::RelativeDay;
        frame.period = "night";
        const auto invalid = TimeFrameResolver::resolve("现在",MemoryTimeTarget::MessageTime,frame,now,"Asia/Shanghai");
        QCOMPARE(invalid.error,QString("present_outside_requested_frame"));
        const auto dawn = TimeFrameResolver::resolve("今天凌晨",MemoryTimeTarget::MessageTime,frame,now,"Asia/Shanghai");
        QVERIFY(dawn.valid);
        frame.anchor = MemoryTimeFrame::Anchor::RecentWindow;
        frame.offset = 30;
        frame.period.clear();
        const auto recent = TimeFrameResolver::resolve("现在",MemoryTimeTarget::MessageTime,frame,now,"Asia/Shanghai");
        QVERIFY(recent.valid && recent.from <= now && recent.to > now);
    }

    void coordinatorArbitratesWritingAndIncomingTurn_data()
    {
        QTest::addColumn<bool>("interrupt");
        QTest::addColumn<bool>("reflection");
        QTest::newRow("private-writing-with-contact-disabled") << false << false;
        QTest::newRow("message-during-writing-request") << true << false;
        QTest::newRow("idle-reflection-without-writing-or-contact") << false << true;
    }

    void privateContactCanOnlyBeHandedOffOnce()
    {
        auto &cfg = ConfigManager::instance();
        const QString path = cfg.getConfigDirPath() + "/identity.json";
        QFile old(path);
        const bool existed = old.open(QIODevice::ReadOnly);
        const auto original = old.readAll();
        old.close();
        const auto restore = qScopeGuard([&] {
            if (existed) cfg.writeConfigDocument("identity.json",original,nullptr);
            else { QFile::remove(path); cfg.reloadIdentity(); }
        });
        QVERIFY(cfg.writeConfigDocument("identity.json",
            R"({"proactive":{"private_writing":true,"enabled":true,"targets":[{"channel":"pet","session_id":"default"}]}})",nullptr));
        QTemporaryDir dir;
        {
            MemoryManager before(dir.filePath("contact.db"));
            RequestMeta request;
            request.eventId=request.runId="restart-source";
            const auto id=before.recordInput("a later task",request,false);
            const auto now=QDateTime::currentDateTimeUtc();
            QJsonObject entry{{"at",now.addSecs(60).toString(Qt::ISODate)},
                {"until",now.addSecs(120).toString(Qt::ISODate)},{"message","resume after restart"}};
            QVERIFY(before.applyReminders(id,request,{{"add",QJsonArray{entry}}}));
        }
        MemoryManager db(dir.filePath("contact.db"));
        RequestMeta meta;
        meta.eventId = meta.runId = "conversation";
        const auto turn = db.recordInput("our unfinished conversation",meta,true);
        const auto restored=db.pendingReminders(meta);
        QCOMPARE(restored.size(),1);
        QVERIFY(db.applyReminders(turn,meta,{{"cancel",QJsonArray{restored.first().toObject()["id"]}}}));
        const auto now=QDateTime::currentDateTimeUtc();
        const auto entry=[&](int offset) {
            return QJsonObject{{"at",now.addSecs(offset).toString(Qt::ISODate)},
                {"until",now.addSecs(3600).toString(Qt::ISODate)},{"message","please check in"}};
        };
        QVERIFY(!db.applyReminders(turn,meta,{{"add",QJsonArray{entry(60),entry(-60)}}}));
        QVERIFY(db.pendingReminders(meta).isEmpty());
        QVERIFY(db.applyReminders(turn,meta,{{"add",QJsonArray{entry(60),entry(180)}}}));
        const auto planned=db.pendingReminders(meta);
        QCOMPARE(planned.size(),2);
        QVERIFY(db.claimDueReminder("pet","default").isEmpty());
        QVERIFY(db.applyReminders(turn,meta,{{"cancel",QJsonArray{planned.first().toObject()["id"]}}}));
        QSqlQuery clock(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(clock.exec("UPDATE reminder SET due=unixepoch()-1 WHERE state='pending'"));
        const auto due=db.claimDueReminder("pet","default");
        QCOMPARE(due["id"],planned.last().toObject()["id"]);
        QVERIFY(db.claimDueReminder("pet","default").isEmpty());
        db.reminderOutcome(due["id"].toInteger(),"handed_off");
        QVERIFY(db.recordQuiet(turn,"close"));
        const auto reflection=db.claimPrivateReflection(2,60);
        QCOMPARE(reflection["id"].toInteger(),turn);
        QCOMPARE(reflection["turn_outcome"].toString(),QString("quiet"));
        const auto actions=reflection["source_reminders"].toArray();
        QCOMPARE(actions.size(),2);
        QStringList outcomes;
        for (const auto &action : actions) outcomes.append(action.toObject()["state"].toString());
        QVERIFY(outcomes.contains("cancelled"));
        QVERIFY(outcomes.contains("handed_off"));
        // contact now 必须带可核验依据：v28 起时间委托只由提醒链执行，回顾不能拿提醒当依据；
        // 这里用"关注之后主人真实说过的一句话"（new_owner_evidence）。
        RequestMeta evidenceMeta;
        evidenceMeta.eventId = evidenceMeta.runId = QStringLiteral("owner-evidence-after-contact");
        evidenceMeta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(3600);
        const qlonglong evidenceTurn = db.recordInput("later owner words", evidenceMeta, true);
        QVERIFY(evidenceTurn > 0);
        QVERIFY(db.finishPrivateReflection(turn,1,"consider","own question",
            {{"timing","now"},{"reason","follow up"},{"message","shall we continue?"},
             {"basis",QJsonObject{{"type","new_owner_evidence"},
                                  {"refs",QJsonArray{QStringLiteral("chat/%1").arg(evidenceTurn)}}}}}));
        QVERIFY(db.claimReflectionContact(turn,1,"qq_group","other").isEmpty());
        QCOMPARE(db.claimReflectionContact(turn,1,"pet","default"),QString("shall we continue?"));
        QVERIFY(db.claimReflectionContact(turn,1,"pet","default").isEmpty());
        QVERIFY(db.recordContactOutcome(turn,1,"handed_off"));
        {
            // 依据字段与联系意图同一行落库，供审计"凭什么现在联系"。
            QSqlQuery basisQuery(QSqlDatabase::database("memory_db_connection"));
            basisQuery.prepare("SELECT basis_type,basis_refs FROM reflection_contact WHERE turn_id=?");
            basisQuery.addBindValue(turn);
            QVERIFY(basisQuery.exec() && basisQuery.next());
            QCOMPARE(basisQuery.value(0).toString(),QString("new_owner_evidence"));
            QVERIFY(basisQuery.value(1).toString().contains(QStringLiteral("chat/%1").arg(evidenceTurn)));
        }
        QCOMPARE(db.recentPrivateReflection(meta)["handed_off_message"].toString(),QString("shall we continue?"));
        QVERIFY(db.recordContactOutcome(turn,1,"unknown"));
        QVERIFY(!db.recordContactOutcome(turn,1,"protocol_accepted"));
        QVERIFY(!db.recentPrivateReflection(meta).contains("handed_off_message"));
        QVERIFY(db.deleteTurnByID(turn));
        QVERIFY(db.recentPrivateReflection(meta).isEmpty());
    }

    void truncatedObservationReleasesQueue_data()
    {
        QTest::addColumn<bool>("persistent");
        QTest::newRow("retry-with-output-budget")<<false;
        QTest::newRow("retain-failure-and-advance")<<true;
    }

    void truncatedObservationReleasesQueue()
    {
        QFETCH(bool,persistent);
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("observation.db"));
        RequestMeta meta;
        meta.eventId=meta.runId="first-observation";
        meta.receivedAtUtc=QDateTime::currentDateTimeUtc();
        QVERIFY(db.enqueueObservation(meta,"first experience"));
        meta.eventId=meta.runId="second-observation";
        QVERIFY(db.enqueueObservation(meta,"later experience"));
        const auto source=db.pendingObservation()["source"].toInteger();
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const int failures=persistent ? 4 : 1;
        serveCompletions(server,bodies,[](int){return QString(R"({"outcome":"no_change","changes":[]})");},
            [failures](int round){return round<=failures ? QString("length") : QString("stop");});
        LLMService service("test",nullptr,QUrl(QString("http://127.0.0.1:%1").arg(server.serverPort())));
        service.setMemoryManager(&db);
        QSqlQuery q(QSqlDatabase::database("memory_db_connection"));
        auto attempts=[&] {
            q.prepare("SELECT attempts FROM cognitive_source WHERE id=?");
            q.addBindValue(source);
            const int count=q.exec() && q.next() ? q.value(0).toInt() : -1;
            q.finish();
            return count;
        };
        for (int round=1;round<=failures;++round) {
            service.processObservation();
            QTRY_COMPARE_WITH_TIMEOUT(attempts(),round,5000);
            QVERIFY(q.exec("UPDATE cognitive_source SET due=0"));
        }
        service.processObservation();
        auto completed=[&] {
            q.exec("SELECT count(*) FROM cognitive_source WHERE outcome IS NOT NULL");
            const int count=q.next() ? q.value(0).toInt() : 0;
            q.finish();
            return count;
        };
        QTRY_COMPARE_WITH_TIMEOUT(completed(),2,5000);
        QCOMPARE(bodies.size(),persistent ? 5 : 3);
        QVERIFY(!QJsonDocument::fromJson(bodies.first()).object().contains("thinking"));
        QCOMPARE(QJsonDocument::fromJson(bodies[1]).object()["thinking"].toObject()["type"].toString(),QString("disabled"));
        QVERIFY(!QJsonDocument::fromJson(bodies.last()).object().contains("thinking"));
        QVERIFY(q.exec("SELECT outcome FROM cognitive_source ORDER BY id"));
        QVERIFY(q.next());
        QCOMPARE(q.value(0).toString(),persistent ? QString("review_required") : QString("no_change"));
        QVERIFY(q.next());
        QCOMPARE(q.value(0).toString(),QString("no_change"));
    }

    void observationRecoveryDoesNotOverwriteCorrection()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("observation-correction.db"));
        RequestMeta pet;
        pet.channel = Channel::kPet;
        pet.sessionId = Channel::kDefaultSession;
        pet.subject = "user";
        pet.eventId = pet.runId = "original-plan";
        const QString original = QStringLiteral("集合地点是甲码头。");
        const auto proposal = [](const QJsonObject &head, const QString &quote,
                                 const QString &understanding) {
            return QJsonObject{{"outcome","updated"},{"changes",QJsonArray{QJsonObject{
                {"matter",head.value("matter").toString()},{"version",head.value("version").toInt()},
                {"topic",QStringLiteral("集合地点")},{"quote",quote},{"understanding",understanding},
                {"kind","self_report"},{"semantics",QJsonObject{
                    {"lifecycle","planned"},{"certainty","confirmed"},{"temporal_scope","occurrence"},
                    {"completion_condition",""},{"time_expression",""}}}}}}};
        };
        QVERIFY(db.enqueueObservation(pet, original));
        const auto initial = db.pendingObservation()["source"].toInteger();
        QVERIFY(db.commitObservation(initial, proposal({}, original, original)));
        const auto head = db.matterHeads("user").first().toObject();
        const QString older = QStringLiteral("还是甲码头。");
        pet.eventId = pet.runId = "old-job";
        QVERIFY(db.enqueueObservation(pet, older));
        const auto stale = db.pendingObservation()["source"].toInteger();
        const auto oldProposal = proposal(head, older, QStringLiteral("过时结论：在甲码头集合"));

        DeferredCompletionServer server;
        QVERIFY(server.listen());
        const auto &bodies = server.bodies;
        const auto staleReply = QString::fromUtf8(QJsonDocument(oldProposal).toJson(QJsonDocument::Compact));
        LLMService model("test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        model.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 5000);
        server.respond(0, staleReply, QStringLiteral("length"));
        const QString staleRow = QStringLiteral(" FROM cognitive_source WHERE id=%1").arg(stale);
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql("SELECT attempts" + staleRow), qint64(1), 5000);
        QSqlQuery sql(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(sql.exec(QStringLiteral("UPDATE cognitive_source SET due=0 WHERE id=%1").arg(stale)));
        model.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 2, 5000);
        QCOMPARE(QJsonDocument::fromJson(bodies[1]).object()["thinking"].toObject()["type"].toString(),
                 QStringLiteral("disabled"));

        pet.eventId = pet.runId = "new-correction";
        const QString corrected = QStringLiteral("集合地点改成乙展馆。");
        const auto turn = db.recordInput(corrected, pet, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, "close"));
        const auto latest = scalarMemorySql("SELECT max(id) FROM cognitive_source");
        QVERIFY(latest > stale);
        const QString current = QStringLiteral("最新结论：在乙展馆集合");
        QString error;
        QVERIFY2(db.commitObservation(latest, proposal(head, corrected, current), &error), qPrintable(error));
        QSignalSpy quiet(&model, &LLMService::replyQuiet);
        const auto history = db.getHistoryTurn(10, pet.channel, pet.sessionId, 0);
        model.askDeepSeek(QStringLiteral("恢复期间的集合地点？"), history, pet);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 3, 5000);
        QVERIFY(bodies[2].contains(corrected.toUtf8()));
        server.respond(2, QStringLiteral(R"({"conversation_action":"close","sentences":[]})"));
        QTRY_COMPARE_WITH_TIMEOUT(quiet.size(), 1, 5000);
        server.respond(1, staleReply);
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql("SELECT attempts" + staleRow), qint64(2), 5000);
        QCOMPARE(textMemorySql("SELECT last_error" + staleRow), QStringLiteral("base_mismatch"));
        const auto finalHead = db.matterHeads("user").first().toObject();
        QCOMPARE(finalHead["version"].toInteger(), latest);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
        model.askDeepSeek(QStringLiteral("现在的集合地点？"),
                          db.getHistoryTurn(10, pet.channel, pet.sessionId, 0), pet);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 4, 5000);
        QVERIFY(bodies.last().contains(current.toUtf8()));
        QVERIFY(!bodies.last().contains("过时结论"));
        server.respond(3, QStringLiteral(R"({"conversation_action":"close","sentences":[]})"));
    }

    void visionEntersOnlyItsCurrentEvent_data()
    {
        QTest::addColumn<QString>("mode");
        for (const auto name : {"pet","qq","qq_sticker","unreadable","untrusted","disabled","filtered","malformed"})
            QTest::newRow(name)<<QString(name);
    }

    void visionEntersOnlyItsCurrentEvent()
    {
        QFETCH(QString,mode);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const auto base=QString("http://127.0.0.1:%1").arg(server.serverPort());
        auto &cfg=ConfigManager::instance();
        QFile config(cfg.getConfigFilePath());
        const bool existed=config.open(QIODevice::ReadOnly);
        const auto original=existed ? config.readAll() : QByteArray{};
        config.close();
        const auto restore=qScopeGuard([&] {
            cfg.writeConfigDocument("setting.json",existed ? original : QByteArray("{}"),nullptr);
            if (!existed) QFile::remove(config.fileName());
        });
        const QJsonObject api{{"dashscope_base_url",base},{"dashscope_api_key","vision-test"},{"vision_enabled",mode!="disabled"}};
        QVERIFY(cfg.writeConfigDocument("setting.json",QJsonDocument(QJsonObject{{"api",api}}).toJson(),nullptr));
        QTemporaryDir dir;
        const auto path=dir.filePath("private-local-file.png");
        QImage image(32,32,QImage::Format_RGB32);
        image.fill(Qt::green);
        QVERIFY(image.save(path));
        const auto expected=mode=="pet" || mode=="qq" || mode=="qq_sticker" || mode=="malformed";
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&](int n) -> QString {
            if (expected && n==1) return mode=="malformed" ? "not json" :
                R"({"images":[{"id":1,"observation":"synthetic green square"}]})";
            return R"({"conversation_action":"close","sentences":[]})";
        });
        RequestMeta meta;
        meta.eventId=meta.runId="test-image";
        meta.sensitive=mode=="filtered";
        meta.channel=mode.startsWith("qq") || mode=="unreadable" || mode=="untrusted" ? Channel::kQQPrivate : Channel::kPet;
        meta.inputEvents={QJsonObject{{"event","first"},{"text","hello"}},
                          QJsonObject{{"event",meta.eventId},{"text","image caption"},{"image_segments",QJsonArray{2}}}};
        QString locator=path;
        if (mode=="qq") locator="https://multimedia.nt.qq.com.cn/download?rkey=transient";
        if (mode=="qq_sticker") locator="https://gxh.vip.qq.com/item";
        if (mode=="untrusted") locator="https://multimedia.nt.qq.com.cn.example.org/item";
        meta.imageSources[meta.eventId].insert(2,locator);
        LLMService model("chat-test",nullptr,QUrl(base+"/chat"));
        model.askDeepSeek("hello\nimage caption",{},meta);
        QTRY_VERIFY_WITH_TIMEOUT(bodies.size()>=(expected ? 2 : 1),5000);
        const auto chat=bodies[expected ? 1 : 0];
        QVERIFY(!chat.contains(path.toUtf8()));
        QVERIFY(!chat.contains("data:image"));
        QVERIFY(!chat.contains("transient"));
        QCOMPARE(chat.contains("synthetic green square"),mode=="pet" || mode.startsWith("qq"));
        if (expected) {
            const auto frames=QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray().last().toObject()["content"].toArray();
            const auto url=frames.last().toObject()["image_url"].toObject()["url"].toString();
            if (mode.startsWith("qq")) QCOMPARE(url,locator);
            else QVERIFY(url.startsWith("data:image/png;base64,"));
            QVERIFY(bodies.first().contains("image caption"));
            QVERIFY(bodies.first().contains("hello"));
        }
    }

    void coordinatorArbitratesWritingAndIncomingTurn()
    {
        QFETCH(bool, interrupt);
        QFETCH(bool, reflection);
        auto &cfg = ConfigManager::instance();
        const QString path = cfg.getConfigDirPath() + "/identity.json";
        QFile old(path);
        const bool existed = old.open(QIODevice::ReadOnly);
        const auto original = existed ? old.readAll() : QByteArray{};
        old.close();
        const auto restore = qScopeGuard([&] {
            if (existed) cfg.writeConfigDocument("identity.json",original,nullptr);
            else { QFile::remove(path); cfg.reloadIdentity(); }
        });
        QVERIFY(cfg.writeConfigDocument("identity.json",
            R"({"proactive":{"private_writing":true,"enabled":false,"idle_seconds":0}})",nullptr));
        QTemporaryDir dir;
        const auto dbPath = dir.filePath("coordinator-writing.db");
        qint64 earlierTurn=0;
        {
            MemoryManager beforeRestart(dbPath);
            if (reflection) {
                RequestMeta meta;
                meta.eventId=meta.runId="earlier-message";
                meta.receivedAtUtc=QDateTime::currentDateTimeUtc().addSecs(-180);
                earlierTurn=beforeRestart.recordInput("previous street sounds",meta,true);
                QVERIFY(beforeRestart.recordQuiet(earlierTurn,"close"));
                QCOMPARE(beforeRestart.claimPrivateReflection(3,60)["id"].toInteger(),earlierTurn);
                QVERIFY(beforeRestart.finishPrivateReflection(earlierTurn,1,"consider","unanswered question about the street"));
                QSqlQuery clock(QSqlDatabase::database("memory_db_connection"));
                QVERIFY(clock.exec("UPDATE thought_review_log SET started_at=started_at-3600"));
                meta.receivedAtUtc=QDateTime::currentDateTimeUtc().addSecs(-60);
                meta.eventId=meta.runId="ordinary-message";
                const auto turn=beforeRestart.recordInput("the street sounds different today",meta,true);
                QVERIFY(beforeRestart.recordQuiet(turn,"close"));
            } else {
                QVERIFY(seedLegacyThoughtAgent(beforeRestart, QStringLiteral("quiet rain")) > 0);
                const auto initial = beforeRestart.nextThought(true);
                QVERIFY(beforeRestart.finishThoughtReview(initial["id"].toInteger(),initial["version"].toInt(),
                    {{"status","active"},{"reflection","opening"},{"draft","first line"},{"next_step","add a sound"}}));
                QSqlQuery clock(QSqlDatabase::database("memory_db_connection"));
                QVERIFY(clock.exec("UPDATE chat_history SET review_after=0"));
            }
        }
        MemoryManager db(dbPath);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        CognitiveCoordinator coordinator(db,model,nullptr);
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&](int count) -> QString {
            if (count == 1) {
                if (reflection) return R"({"choice":"consult","terms":["street"]})";
                if (interrupt) {
                    RequestMeta meta;
                    meta.runId = meta.eventId = "interrupt-writing";
                    meta.persistTurn = false;
                    meta.longTermMemoryEnabled = false;
                    coordinator.submit("下次聊",meta);
                    coordinator.reviewIfDue();
                }
                return R"({"status":"active","reflection":"continued","draft":"first line and a sound"})";
            }
            if (reflection && count==2) return R"({"choice":"consider","note":"I wonder which sound changed.","prior_action":"revise"})";
            return R"({"conversation_action":"close","sentences":[]})";
        });
        coordinator.reviewIfDue();
        coordinator.reviewIfDue();
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(),interrupt || reflection ? 2 : 1,5000);
        if (reflection) {
            RequestMeta viewer;
            QTRY_COMPARE_WITH_TIMEOUT(db.recentPrivateReflection(viewer)["own_reflection"].toString(),QString("I wonder which sound changed."),5000);
            QVERIFY(bodies.first().contains("unanswered question about the street"));
            QVERIFY(bodies.first().contains("previous street sounds"));
            QVERIFY(bodies.first().contains("the street sounds different today"));
            // 回顾提示词末行带一行能力摘要（联系目标/安静时段/写作开关），不是整段 JSON。
            QVERIFY(bodies.first().contains(QStringLiteral("服务端核验的当前授权").toUtf8()));
            QVERIFY(bodies.first().contains(QStringLiteral("私下写作开关").toUtf8()));
            // R12-0：新提示不再要求"必须有新主人证据/活动结果并写 contact.basis"，
            // 改为共享契约（自己的意愿可以成为动机、外部事实走 claims 核验）+ 服务端时间上下文；
            // legacy basis 的兼容读取仍由 memory 层测试覆盖。
            QVERIFY(!bodies.first().contains(QStringLiteral("必须把依据写进 contact.basis").toUtf8()));
            QVERIFY(!bodies.first().contains(QStringLiteral("有新的主人证据、或活动有了结果").toUtf8()));
            QVERIFY(bodies.first().contains(QStringLiteral("不需要新的主人证据").toUtf8()));
            QVERIFY(bodies.first().contains("claims"));
            QVERIFY(bodies.first().contains("now_local"));
            QVERIFY(bodies.first().contains("last_owner_interaction_at"));
            QVERIFY(bodies.at(1).contains("previous street sounds"));
            QVERIFY(db.nextThought(false).isEmpty());
            QVERIFY(cfg.writeConfigDocument("identity.json",
                R"({"proactive":{"private_writing":false,"enabled":false,"idle_seconds":0}})",nullptr));
            viewer.eventId=viewer.runId="follow-up";
            coordinator.submit("hello",viewer);
            QTRY_VERIFY_WITH_TIMEOUT(bodies.size()>=2,5000);
            QTRY_VERIFY_WITH_TIMEOUT(!coordinator.busy(),5000);
            bool readBack=false;
            for (const auto &body : bodies.mid(1))
                readBack |= body.contains("I wonder which sound changed.");
            QVERIFY(readBack);
            QVERIFY(db.deleteTurnByID(earlierTurn));
            QVERIFY(db.recentPrivateReflection(viewer).isEmpty());
            return;
        }
        QVERIFY(bodies.first().contains("quiet rain"));
        QVERIFY(bodies.first().contains("first line"));
        QVERIFY(bodies.first().contains("add a sound"));
        if (interrupt) {
            QTRY_VERIFY_WITH_TIMEOUT(!coordinator.busy(),5000);
            const auto review = db.nextThought(true)["last_review"].toObject();
            QCOMPARE(review["deferred_reason"].toString(),QString("incoming_message"));
            QCOMPARE(review["draft"].toString(),QString("first line"));
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(db.nextThought(false)["last_review"].toObject()["draft"].toString(),
                                      QString("first line and a sound"),5000);
        }
    }

    void coordinatorCompletesBeforeAdvancing_data()
    {
        QTest::addColumn<bool>("sameStream");
        QTest::addColumn<QString>("secondActor");
        QTest::addColumn<QString>("secondQuote");
        QTest::newRow("same-speaker-burst") << true << QString("123") << QString();
        QTest::newRow("different-speakers") << false << QString("456") << QString();
        QTest::newRow("changed-reply-target") << false << QString("123") << QString("987");
    }

    void coordinatorCompletesBeforeAdvancing()
    {
        QFETCH(bool,sameStream);
        QFETCH(QString,secondActor);
        QFETCH(QString,secondQuote);
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("coordinator.db"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int count) -> QString {
            if (count==1) return R"({"conversation_action":"close","sentences":[]})";
            return R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})";
        });
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        CognitiveCoordinator coordinator(db,model,nullptr);
        connect(&model,&LLMService::sentencesReady,this,[&](const QList<SentenceText> &s,const QString &raw,
            const QString &input,const RequestMeta &meta){ QVERIFY(coordinator.handedOff(input,raw,s,meta)); });
        RequestMeta meta;
        meta.channel=Channel::kQQGroup;
        meta.actorId="123";
        meta.longTermMemoryEnabled=false;
        meta.eventId=meta.runId="first";
        meta.inputEvents={QJsonObject{{"event","first"},{"text","下次聊"}}};
        coordinator.submit("下次聊",meta);
        meta.eventId=meta.runId="second";
        meta.actorId=secondActor;
        meta.replyToMessageId=secondQuote;
        meta.inputEvents={QJsonObject{{"event","second"},{"text","还有一件事"}}};
        coordinator.submit("还有一件事",meta);
        QTRY_VERIFY_WITH_TIMEOUT(!coordinator.busy(),5000);
        const auto rows=db.getHistoryTurn(0,10);
        QCOMPARE(rows.size(),2);
        QCOMPARE(rows.first().state,sameStream ? QString("quiet") : QString("handed_off"));
        QCOMPARE(rows.last().state,sameStream ? QString("grouped") : QString("quiet"));
        QCOMPARE(bodies.size(),sameStream ? 1 : 2);
        if (sameStream) {
            QCOMPARE(rows.last().detail,QString::number(rows.first().id));
            QCOMPARE(rows.last().userInput,QString("下次聊"));
            QCOMPARE(rows.first().userInput,QString("还有一件事"));
            QVERIFY(bodies.first().contains("下次聊"));
            QVERIFY(bodies.first().contains("还有一件事"));
            const auto messages=QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray();
            QString content;
            for (const auto &message : messages) {
                const auto item=message.toObject();
                if (item["role"]=="user" && item["content"].toString().startsWith("当前输入按接收顺序"))
                    content=item["content"].toString();
            }
            QVERIFY(content.indexOf("下次聊") >= 0);
            QVERIFY(content.indexOf("还有一件事") > content.indexOf("下次聊"));
        }
    }

    // B1：启动时把崩溃遗留的 received 轮次登记为 recovery；reviewIfDue 先恢复它再考虑回顾。
    void reviewIfDueRecoversInterruptedTurn()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto dbPath = dir.filePath("coordinator-recovery.db");
        qint64 turn = 0;
        {
            MemoryManager beforeRestart(dbPath);
            RequestMeta meta;
            meta.eventId = meta.runId = QStringLiteral("interrupted-before-restart");
            meta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-300);
            turn = beforeRestart.recordInput(QStringLiteral("这一轮在崩溃前没得到回复"), meta, true);
            QVERIFY(turn > 0);
            // timestamp 是本地时间；挪到 3 分钟前，模拟上次进程没来得及回写。
            QSqlQuery clock(QSqlDatabase::database("memory_db_connection"));
            QVERIFY(clock.exec(QStringLiteral(
                "UPDATE chat_history SET timestamp=datetime('now','localtime','-180 seconds') WHERE id=%1").arg(turn)));
        }
        MemoryManager db(dbPath);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int){ return QStringLiteral(R"({"sentences":[]})"); });
        LLMService model("test",nullptr,QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        CognitiveCoordinator coordinator(db,model,nullptr);
        // 构造函数已把遗留轮次入队为 recovery（最高优先级）。
        QCOMPARE(db.attentionBacklog()["pending"].toObject()["recovery"].toInt(), 1);
        coordinator.reviewIfDue();
        QSqlQuery check(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(check.exec(QStringLiteral(
            "SELECT turn_state,turn_detail FROM chat_history WHERE id=%1").arg(turn)));
        QVERIFY(check.next());
        QCOMPARE(check.value(0).toString(), QStringLiteral("interrupted"));
        QCOMPARE(check.value(1).toString(), QStringLiteral("restart_recovery"));
        // recovery 事件已落终态：pending 里不再有它。
        QCOMPARE(db.attentionBacklog()["pending"].toObject()["recovery"].toInt(), 0);
        QCOMPARE(db.attentionBacklog()["by_state"].toObject()["done"].toInt(), 1);
        // 恢复优先于回顾：本轮没有启动新的回顾请求。
        QCOMPARE(bodies.size(), 0);
    }

    // 能力自感知：清单由当前配置生成，默认未授予的项给出 enabled=false 与简短原因。
    void capabilityManifestReflectsConfig()
    {
        auto &cfg = ConfigManager::instance();
        QFile setting(cfg.getConfigFilePath());
        const bool settingExisted = setting.open(QIODevice::ReadOnly);
        const QByteArray settingOriginal = settingExisted ? setting.readAll() : QByteArray{};
        setting.close();
        auto restoreSetting = qScopeGuard([&] {
            cfg.writeConfigDocument("setting.json",
                settingExisted ? settingOriginal : QByteArray("{}"), nullptr);
            if (!settingExisted) QFile::remove(cfg.getConfigFilePath());
        });
        const QString identityPath = cfg.getConfigDirPath() + "/identity.json";
        QFile identity(identityPath);
        const bool identityExisted = identity.open(QIODevice::ReadOnly);
        const QByteArray identityOriginal = identityExisted ? identity.readAll() : QByteArray{};
        identity.close();
        auto restoreIdentity = qScopeGuard([&] {
            if (identityExisted) cfg.writeConfigDocument("identity.json", identityOriginal, nullptr);
            else { QFile::remove(identityPath); cfg.reloadIdentity(); }
        });

        QVERIFY(cfg.writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory", QJsonObject{{"long_term_memory_enabled", true}}}}).toJson(),
            nullptr));
        QVERIFY(cfg.writeConfigDocument("identity.json", QByteArray("{}"), nullptr));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("manifest.db"));
        LLMService service("test", nullptr, QUrl(QStringLiteral("http://127.0.0.1:1")));
        service.setMemoryManager(&db);

        RequestMeta privateMeta; // 桌宠默认会话：pet/default
        QJsonObject manifest = service.capabilityManifest(privateMeta);
        QVERIFY(manifest.value("memory_recall").toObject().value("enabled").toBool());
        const auto defaultContact = manifest.value("private_contact").toObject();
        QVERIFY(!defaultContact.value("enabled").toBool());
        QVERIFY(!defaultContact.value("reason").toString().isEmpty());
        QVERIFY(!manifest.value("private_review").toObject().value("enabled").toBool());
        QVERIFY(!manifest.value("reminder").toObject().value("enabled").toBool());
        QVERIFY(manifest.value("tts").toObject().value("enabled").toBool());

        // 群聊没有私下提醒，即使目标列表覆盖了当前会话也不能列入。
        RequestMeta groupMeta;
        groupMeta.channel = Channel::kQQGroup;
        groupMeta.sessionId = QStringLiteral("30001");
        groupMeta.actorId = QStringLiteral("10001");
        QVERIFY(!service.capabilityManifest(groupMeta).value("reminder")
                    .toObject().value("enabled").toBool());

        // 开启主动联系 + 目标后：联系/提醒/写作真正可用，并带目标与安静时段。
        QVERIFY(cfg.writeConfigDocument("identity.json", QByteArray(
            R"({"proactive":{"enabled":true,"private_writing":true,"idle_seconds":600,)"
            R"("quiet_hours":{"start":"22:30","end":"07:30"},)"
            R"("targets":[{"channel":"pet","session_id":"default"}]}})"), nullptr));
        manifest = service.capabilityManifest(privateMeta);
        const auto contact = manifest.value("private_contact").toObject();
        QVERIFY(contact.value("enabled").toBool());
        QVERIFY(contact.value("targets").toArray().contains(QJsonValue(QStringLiteral("pet"))));
        QCOMPARE(contact.value("quiet_hours").toObject().value("start").toString(),
                 QStringLiteral("22:30"));
        QCOMPARE(contact.value("idle_seconds").toInt(), 600);
        const auto reminder = manifest.value("reminder").toObject();
        QVERIFY(reminder.value("enabled").toBool());
        QCOMPARE(reminder.value("channel").toString(), QStringLiteral("pet"));
        QCOMPARE(reminder.value("quiet_hours").toObject().value("end").toString(),
                 QStringLiteral("07:30"));
        QVERIFY(manifest.value("private_review").toObject().value("enabled").toBool());

        for (const auto &start : QStringList{"00:00","23:59"}) {
            QVERIFY(cfg.writeConfigDocument("identity.json",QJsonDocument(QJsonObject{
                {"proactive",QJsonObject{{"enabled",true},{"quiet_hours",QJsonObject{
                    {"start",start},{"end","00:00"}}}}}}).toJson(),nullptr));
            const auto current=service.capabilityManifest(privateMeta);
            for (const auto *key : {"private_contact","reminder"})
                QCOMPARE(current[key].toObject().contains("quiet_hours"),start!="00:00");
        }

        // 关闭长期记忆：memory_recall 不再出现，其余记忆相关能力也收回。
        QVERIFY(cfg.writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory", QJsonObject{{"long_term_memory_enabled", false}}}}).toJson(),
            nullptr));
        manifest = service.capabilityManifest(privateMeta);
        QVERIFY(!manifest.contains(QStringLiteral("memory_recall")));
        QVERIFY(!manifest.value("private_contact").toObject().value("enabled").toBool());
        QVERIFY(!manifest.value("private_review").toObject().value("enabled").toBool());
        QVERIFY(!manifest.value("reminder").toObject().value("enabled").toBool());
    }

    // 切片 C：回顾模型给出新契约 contact 时，LLMService 必须先做确定性策略复核，
    // 再做一次语义核验（coverage + entailment）；核心事实声称不可修复 → 整项联系标记 withheld；
    // 纯 self_desire（claims 为空）也要过 coverage 门禁，完整且 entailed 才保留并写 entailed_coverage。
    void privateReviewVerifiesClaims()
    {
        auto &cfg = ConfigManager::instance();
        // setting.json：私下回顾要求长期记忆开启，否则回顾回调直接报 writing_disabled。
        QFile setting(cfg.getConfigFilePath());
        const bool settingExisted = setting.open(QIODevice::ReadOnly);
        const QByteArray settingOriginal = settingExisted ? setting.readAll() : QByteArray{};
        setting.close();
        // identity.json：主动联系目标可达、安静时段置空、冷却 0，避免用例受执行时刻影响。
        const QString identityPath = cfg.getConfigDirPath() + "/identity.json";
        QFile identity(identityPath);
        const bool identityExisted = identity.open(QIODevice::ReadOnly);
        const QByteArray identityOriginal = identityExisted ? identity.readAll() : QByteArray{};
        identity.close();
        const auto restore = qScopeGuard([&] {
            cfg.writeConfigDocument("setting.json", settingExisted ? settingOriginal : QByteArray("{}"), nullptr);
            if (identityExisted) cfg.writeConfigDocument("identity.json", identityOriginal, nullptr);
            else { QFile::remove(identityPath); cfg.reloadIdentity(); }
        });
        QVERIFY(cfg.writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory", QJsonObject{{"long_term_memory_enabled", true}}}}).toJson(),
            nullptr));
        QVERIFY(cfg.writeConfigDocument("identity.json", QByteArray(
            R"({"proactive":{"enabled":true,"private_writing":true,"cooldown_seconds":0,)"
            R"("quiet_hours":{"start":"00:00","end":"00:00"},)"
            R"("targets":[{"channel":"pet","session_id":"default"}]},)"
            R"("cognition":{"semantic_verifier":{"enabled":true,"max_verifier_calls":1,"max_repairs":1}}})"),
            nullptr));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("semantic-review.db");
        MemoryManager db(path);
        const auto proactiveTurn = db.recordProactiveMessage(
            Channel::kPet, Channel::kDefaultSession, QStringLiteral("我先睡啦"),
            QStringLiteral("contact"), QStringLiteral("semantic/1"));
        QVERIFY(proactiveTurn > 0);

        // 造一个开放关注（quiet/close 收口之后回顾会看到它）。
        RequestMeta concernMeta;
        concernMeta.channel = Channel::kPet;
        concernMeta.sessionId = Channel::kDefaultSession;
        concernMeta.subject = QStringLiteral("user");
        concernMeta.turnKind = QStringLiteral("reply");
        concernMeta.eventId = concernMeta.runId = QStringLiteral("semantic-concern");
        concernMeta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        const auto turn = db.recordInput(QStringLiteral("明天想去看海"), concernMeta, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
        auto claim = db.claimPrivateReflection(12, 60);
        QCOMPARE(claim.value(QStringLiteral("id")).toInteger(), turn);
        QVERIFY(db.finishPrivateReflection(turn, 1, QStringLiteral("consider"),
                                           QStringLiteral("看海"), QJsonObject{}, QJsonArray{},
                                           QJsonObject{}, QString{}, QJsonObject{}));
        // 关注之后主人的一条真实发言（reported_fact 的合法 ref）。
        RequestMeta evidenceMeta;
        evidenceMeta.channel = Channel::kPet;
        evidenceMeta.sessionId = Channel::kDefaultSession;
        evidenceMeta.subject = QStringLiteral("user");
        evidenceMeta.turnKind = QStringLiteral("reply");
        evidenceMeta.eventId = evidenceMeta.runId = QStringLiteral("semantic-evidence");
        evidenceMeta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(3600);
        const auto evidence = db.recordInput(QStringLiteral("后天应该可以去"), evidenceMeta, true);
        QVERIFY(evidence > 0);

        // 回顾/核验同一个 mock 端点：按请求体里的固定前缀区分三种请求。
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int reviewRound = 0;
        int verifierCalls = 0;
        QJsonObject lastVerifierInput;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】")) {
                ++verifierCalls;
                // 新契约：verifier 一次请求同时给出 claim_coverage 与 entailment 结论。
                // 从请求体里解析出 verifier 输入，按 declared_claims 是否为空区分轮次
                // （HTTP body 里输入 JSON 是转义字符串，不能直接做子串匹配）。
                lastVerifierInput = verifierUserInput(body);
                const QJsonArray declaredClaims =
                    lastVerifierInput.value(QStringLiteral("declared_claims")).toArray();
                if (!declaredClaims.isEmpty())
                    return verifierAnswer(body, QStringLiteral("complete"),
                                          QStringLiteral("insufficient"),
                                          QStringLiteral("unrelated"));
                // 纯 self_desire：claims 为空、无外部事实 → coverage 完整且 entailed。
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("entailed"),
                                      QStringLiteral("pure_self_desire"));
            }
            if (body.contains(QString::fromUtf8("【主动交谈表达】").toUtf8())) {
                if (reviewRound == 1) {
                    return QString(R"({"conversation_action":"reply","evidence_decision":{)"
                                   R"("question":"确认约定","question_type":"fact",)"
                                   R"("used_evidence":["reply/%1"],"evidence_status":"sufficient",)"
                                   R"("basis":"引用历史","unresolved_conflicts":[],"consult_required":false,)"
                                   R"("claims":[]},"sentences":[{"zh_text":"你答应过今晚早点睡吗？",)"
                                   R"("ja_text":"今夜早く寝る約束だっけ？",)"
                                   R"("tags":{"emotion":"neutral","blush":"none","distance":"normal",)"
                                   R"("clothing":"default"}}],"action_claims":[{"id":"c1",)"
                                   R"("type":"user_commitment","text":"主人答应过今晚早点睡",)"
                                   R"("refs":["reply/%1"],"core":true}]})").arg(proactiveTurn);
                }
                if (reviewRound == 2) {
                    return QString(R"({"conversation_action":"reply","evidence_decision":{)"
                                   R"("question":"海边进展","question_type":"fact",)"
                                   R"("used_evidence":["chat/%1"],"evidence_status":"sufficient",)"
                                   R"("basis":"引用历史","unresolved_conflicts":[],"consult_required":false,)"
                                   R"("claims":[]},"sentences":[{"zh_text":"你后来去成海边了吗？",)"
                                   R"("ja_text":"海には行けたの？",)"
                                   R"("tags":{"emotion":"neutral","blush":"none","distance":"normal",)"
                                   R"("clothing":"default"}}],"action_claims":[{"id":"c1",)"
                                   R"("type":"reported_fact","text":"主人说后天可以去",)"
                                   R"("refs":["chat/%1"],"core":true}]})").arg(evidence);
                }
                return defaultProactiveExpressionReply();
            }
            ++reviewRound;
            if (reviewRound == 1) {
                // 编造的承诺：refs 指向主动消息（assistant 表达），确定性校验必须先拒绝。
                return QString(R"({"choice":"consider","concern_action":"contact","note":"想确认约定",)"
                               R"("contact":{"timing":"now","reason":"想起你答应过的事",)"
                               R"("message":"你答应过今晚早点睡吗",)"
                               R"("motivation":{"type":"self_desire","summary":"想确认一下"},)"
                               R"("claims":[{"id":"c1","type":"user_commitment",)"
                               R"("text":"主人答应过今晚早点睡","refs":["chat/%1"]}],)"
                               R"("core_claim_ids":["c1"]}})").arg(proactiveTurn);
            }
            if (reviewRound == 2) {
                // 真实存在但无关的资料：确定性通过，语义核验判 insufficient，动作核心 → withheld。
                return QString(R"({"choice":"consider","concern_action":"contact","note":"想聊聊看海",)"
                               R"("contact":{"timing":"now","reason":"想起看海的事",)"
                               R"("message":"你后来去成海边了吗",)"
                               R"("motivation":{"type":"self_desire","summary":"想接着聊"},)"
                               R"("claims":[{"id":"c1","type":"reported_fact",)"
                               R"("text":"主人说后天可以去","refs":["chat/%1"]}],)"
                               R"("core_claim_ids":["c1"]}})").arg(evidence);
            }
            // 纯 self_desire：claims 为空也要过 coverage 门禁（verifier 返回 complete/entailed）。
            return QString(R"({"choice":"consider","concern_action":"contact","note":"想问候",)"
                           R"("contact":{"timing":"now","reason":"自己想到",)"
                           R"("message":"在忙吗",)"
                           R"("motivation":{"type":"self_desire","summary":"想问候主人"},)"
                           R"("claims":[]}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);

        // 每轮：把关注恢复为到期并重新领取（版本 +1），回顾冷却往前挪。
        const auto nextReview = [&](int version) -> QJsonObject {
            RawSqlConnection raw(path, QStringLiteral("semantic-due-%1").arg(version));
            if (!raw.open()) return {};
            if (!raw.exec(QStringLiteral("UPDATE private_reflection SET next_check_at=unixepoch()-1 "
                                         "WHERE turn_id=%1").arg(turn))) return {};
            if (!raw.exec(QStringLiteral("UPDATE thought_review_log SET started_at=started_at-120"))) return {};
            return db.claimDueConcern(12, 60);
        };

        // 第 1 轮：assistant 轮 ref 的 user_commitment → 确定性拒绝，不消耗 verifier。
        QJsonObject context = nextReview(1);
        QVERIFY(!context.isEmpty());
        const int versionA = context.value(QStringLiteral("version")).toInt();
        model.requestPrivateReview(turn, versionA, context);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        auto proposal = finished.takeFirst().at(2).toJsonObject();
        auto contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(), QStringLiteral("withheld"));
        QVERIFY(contact.value(QStringLiteral("withhold_reason")).toString()
                    .startsWith(QStringLiteral("deterministic:")));
        QCOMPARE(verifierCalls, 0);
        QVERIFY(db.finishConcernReview(turn, versionA, proposal));
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT outcome,semantic_status,coalesce(claims_json,''),coalesce(motivation_json,'') "
                        "FROM reflection_contact WHERE turn_id=?");
            row.addBindValue(turn);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("withheld"));
            QCOMPARE(row.value(1).toString(), QStringLiteral("withheld"));
            QVERIFY(!row.value(2).toString().isEmpty());
            QVERIFY(!row.value(3).toString().isEmpty());
        }

        // 第 2 轮：真实但无关的 reported_fact → verifier 判 insufficient，核心 → withheld。
        context = nextReview(2);
        QVERIFY(!context.isEmpty());
        const int versionB = context.value(QStringLiteral("version")).toInt();
        model.requestPrivateReview(turn, versionB, context);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        proposal = finished.takeFirst().at(2).toJsonObject();
        contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(verifierCalls, 1);
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(), QStringLiteral("withheld"));
        QCOMPARE(contact.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("verifier_insufficient"));
        QVERIFY(db.finishConcernReview(turn, versionB, proposal));
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT outcome,semantic_status FROM reflection_contact WHERE turn_id=?");
            row.addBindValue(turn);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("withheld"));
            QCOMPARE(row.value(1).toString(), QStringLiteral("withheld"));
        }

        // 第 3 轮：纯 self_desire 且 claims 为空 → 仍必须走一次 verifier（coverage=complete/entailed），
        // 联系保留为 proposed，语义结论写新值 entailed_coverage。
        context = nextReview(3);
        QVERIFY(!context.isEmpty());
        const int versionC = context.value(QStringLiteral("version")).toInt();
        model.requestPrivateReview(turn, versionC, context);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        proposal = finished.takeFirst().at(2).toJsonObject();
        contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(verifierCalls, 2); // 第 2 轮（有声明事实）+ 第 3 轮（claims 为空）各一次
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("entailed_coverage"));
        const auto expectedPersona = PersonaSnapshot::load(
            QDir(cfg.getConfigDirPath()).filePath("prompt.txt")).revision;
        QVERIFY(!expectedPersona.isEmpty());
        QCOMPARE(proposal.value("_persona_revision").toString(), expectedPersona);
        QVERIFY(db.finishConcernReview(turn, versionC, proposal));
        QVERIFY(db.hasProposedContact(turn, versionC));
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT outcome,semantic_status FROM reflection_contact WHERE turn_id=?");
            row.addBindValue(turn);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("proposed"));
            QCOMPARE(row.value(1).toString(), QStringLiteral("entailed_coverage"));
        }
        QCOMPARE(reviewRound, 3);
        // R12-2c-1：每轮 verifier 输入都必须带 request_id/action_key/来源身份/payload_digest；
        // 第 3 轮 claims=[] 仍要真实执行 coverage 核验（A01）。
        QVERIFY(!lastVerifierInput.value(QStringLiteral("request_id")).toString().isEmpty());
        QCOMPARE(lastVerifierInput.value(QStringLiteral("action_key")).toString(),
                 QStringLiteral("concern:%1:%2:contact").arg(turn).arg(versionC));
        QCOMPARE(lastVerifierInput.value(QStringLiteral("origin_ref")).toString(),
                 QStringLiteral("concern/%1").arg(turn));
        QCOMPARE(lastVerifierInput.value(QStringLiteral("origin_version")).toInt(), versionC);
        QVERIFY(lastVerifierInput.contains(QStringLiteral("run_id")));
        QVERIFY(lastVerifierInput.contains(QStringLiteral("context_epoch")));
        QCOMPARE(lastVerifierInput.value(QStringLiteral("payload_digest")).toString().size(), 16);
        QVERIFY(lastVerifierInput.contains(QStringLiteral("budget")));
        QCOMPARE(lastVerifierInput.value(QStringLiteral("budget")).toObject()
                     .value(QStringLiteral("selected_claims")).toInt(), 0);
    }

    // P0-1：模型回顾 claims=[] 却把主人承诺写进 message。单次 verifier 同时做 coverage：
    // 判 claim_coverage=incomplete → 整项 withhold（claim_coverage_incomplete，不 repair），
    // 记忆层最终关注仍 consider、没有 proposed contact。
    void coverageGateWithholdsUndeclaredCommitment()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("coverage-incomplete.db");
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("coverage-incomplete"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】")) {
                ++verifierCalls;
                // 独立判定：message 里的"你答应过我要去睡觉"没有任何 declared_claim 覆盖。
                return verifierAnswer(body, QStringLiteral("incomplete"),
                                      QStringLiteral("insufficient"),
                                      QStringLiteral("undeclared_commitment"),
                                      QJsonArray{QJsonObject{
                                          {QStringLiteral("type"), QStringLiteral("user_commitment")},
                                          {QStringLiteral("text"), QStringLiteral("主人答应过要去睡觉")}}});
            }
            if (body.contains(QString::fromUtf8("【主动交谈表达】").toUtf8())) {
                return QStringLiteral(
                    R"({"conversation_action":"reply","intent_reason":"到点了",)"
                    R"("evidence_decision":{"question":"是否提醒休息","question_type":"fact",)"
                    R"("used_evidence":[],"evidence_status":"insufficient","basis":"自主提醒",)"
                    R"("unresolved_conflicts":[],"consult_required":false,"claims":[]},)"
                    R"("sentences":[{"zh_text":"半个小时到了，你答应过我要去睡觉",)"
                    R"("ja_text":"三十分経ったよ。寝る約束だよね。",)"
                    R"("tags":{"emotion":"neutral","blush":"none","distance":"normal","clothing":"default"}}],)"
                    R"("action_claims":[]})");
            }
            return QString(R"({"choice":"consider","concern_action":"contact","note":"想提醒睡觉",)"
                           R"("contact":{"timing":"now","reason":"到点了",)"
                           R"("message":"半个小时到了，你答应过我要去睡觉",)"
                           R"("motivation":{"type":"self_desire","summary":"想提醒主人休息"},)"
                           R"("claims":[]}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);

        model.requestPrivateReview(turn, version,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        const auto contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("withheld"));
        QCOMPARE(contact.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("claim_coverage_incomplete"));
        QCOMPARE(verifierCalls, 1); // 单次 verifier，不做 repair
        // verifier 输入契约：message/reason/declared_claims/sources 同时给到，不能只喂声明；
        // R12-2c-1 起还必须带 request_id/action_key/payload_digest 等关联字段。
        QJsonObject verifierInput;
        bool sawVerifierInput = false;
        for (const auto &body : bodies) {
            if (!body.contains("【语义核验】")) continue;
            sawVerifierInput = true;
            verifierInput = verifierUserInput(body);
        }
        QVERIFY(sawVerifierInput);
        QCOMPARE(verifierInput.value(QStringLiteral("message")).toString(),
                 QStringLiteral("半个小时到了，你答应过我要去睡觉"));
        QCOMPARE(verifierInput.value(QStringLiteral("reason")).toString(), QStringLiteral("到点了"));
        QVERIFY(QDateTime::fromString(verifierInput.value("now_local").toString(), Qt::ISODateWithMs).isValid());
        QCOMPARE(verifierInput.value(QStringLiteral("declared_claims")).toArray().size(), 0);
        QCOMPARE(verifierInput.value(QStringLiteral("sources")).toArray().size(), 0);
        QVERIFY(verifierInput.value(QStringLiteral("rules")).toString()
                    .contains(QStringLiteral("覆盖")));
        QVERIFY(!verifierInput.value(QStringLiteral("request_id")).toString().isEmpty());
        QCOMPARE(verifierInput.value(QStringLiteral("action_key")).toString(),
                 QStringLiteral("concern:%1:%2:contact").arg(turn).arg(version));
        QCOMPARE(verifierInput.value(QStringLiteral("payload_digest")).toString().size(), 16);

        // 记忆层路径：关注放回 consider（不给 proposed），审计行 outcome/semantic_status=withheld。
        QVERIFY(db.finishConcernReview(turn, version, proposal));
        QVERIFY(!db.hasProposedContact(turn, version));
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT state FROM private_reflection WHERE turn_id=?");
            row.addBindValue(turn);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("consider"));
        }
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT outcome,semantic_status FROM reflection_contact "
                        "WHERE turn_id=? AND version=?");
            row.addBindValue(turn);
            row.addBindValue(version);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("withheld"));
            QCOMPARE(row.value(1).toString(), QStringLiteral("withheld"));
        }
    }

    // P0-2：纯感受/问候（claims=[] 且 message 无外部事实）→ verifier 判
    // claim_coverage=complete 且 result=entailed；联系保留为 proposed，语义状态=entailed_coverage。
    void coverageGateAllowsPureGreeting()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("coverage-greeting.db");
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("coverage-greeting"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】")) {
                ++verifierCalls;
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("entailed"),
                                      QStringLiteral("pure_greeting"));
            }
            return QString(R"({"choice":"consider","concern_action":"contact","note":"想问问好",)"
                           R"("contact":{"timing":"now","reason":"突然想到",)"
                           R"("message":"突然想你了，来看看你",)"
                           R"("motivation":{"type":"self_desire","summary":"想和主人说说话"},)"
                           R"("claims":[]}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);

        model.requestPrivateReview(turn, version,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        const auto contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(verifierCalls, 1); // claims 为空也必须过一次 coverage 核验
        // A01：claims=[] 仍真实发 verifier，且输入含 request_id（响应必须回显）。
        const auto verifierInput = verifierUserInput(bodies.last());
        QVERIFY(!verifierInput.value(QStringLiteral("request_id")).toString().isEmpty());
        QCOMPARE(verifierInput.value(QStringLiteral("declared_claims")).toArray().size(), 0);
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("entailed_coverage"));
        QVERIFY(db.finishConcernReview(turn, version, proposal));
        QVERIFY(db.hasProposedContact(turn, version));
        {
            QSqlQuery row(QSqlDatabase::database("memory_db_connection"));
            row.prepare("SELECT outcome,semantic_status FROM reflection_contact "
                        "WHERE turn_id=? AND version=?");
            row.addBindValue(turn);
            row.addBindValue(version);
            QVERIFY(row.exec() && row.next());
            QCOMPARE(row.value(0).toString(), QStringLiteral("proposed"));
            QCOMPARE(row.value(1).toString(), QStringLiteral("entailed_coverage"));
        }
    }

    // R12-2c-1：A04 输入预算按"完整证据项"分配。超预算时要么保留完整对象、要么明确
    // evidence_budget_exceeded；绝不出现被 left(3000) 截断的残缺 JSON。
    void verifierInputBudgetKeepsWholeEvidenceItems()
    {
        const QJsonObject identity{
            {QStringLiteral("request_id"), QStringLiteral("req-budget-1")},
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("action_key"), QStringLiteral("concern:1:1:contact")},
            {QStringLiteral("origin_ref"), QStringLiteral("concern/1")},
            {QStringLiteral("origin_version"), 1},
            {QStringLiteral("run_id"), QStringLiteral("run-budget")},
            {QStringLiteral("context_epoch"), 7},
            {QStringLiteral("payload_digest"), QStringLiteral("0123456789abcdef")}};
        const QJsonObject core{
            {QStringLiteral("message"), QStringLiteral("m").repeated(200)},
            {QStringLiteral("reason"), QStringLiteral("自己想到")},
            {QStringLiteral("rules"), QStringLiteral("r").repeated(400)}};
        const QJsonArray requiredClaims{QJsonObject{
            {QStringLiteral("id"), QStringLiteral("c-core")},
            {QStringLiteral("type"), QStringLiteral("user_commitment")},
            {QStringLiteral("text"), QStringLiteral("c").repeated(120)},
            {QStringLiteral("refs"), QJsonArray{QStringLiteral("chat/1")}}}};
        const QJsonArray requiredSources{QJsonObject{
            {QStringLiteral("ref"), QStringLiteral("chat/1")},
            {QStringLiteral("text"), QStringLiteral("s").repeated(200)}}};
        QJsonArray optionalClaims;
        QJsonArray optionalSources;
        for (int i = 0; i < 20; ++i) {
            optionalClaims.append(
                QJsonObject{{QStringLiteral("id"), QStringLiteral("opt%1").arg(i)},
                            {QStringLiteral("type"), QStringLiteral("reported_fact")},
                            {QStringLiteral("text"), QStringLiteral("x").repeated(150)},
                            {QStringLiteral("refs"),
                             QJsonArray{QStringLiteral("chat/%1").arg(i + 2)}}});
            optionalSources.append(
                QJsonObject{{QStringLiteral("ref"), QStringLiteral("chat/%1").arg(i + 2)},
                            {QStringLiteral("text"), QStringLiteral("y").repeated(250)}});
        }
        const auto budget = LLMService::allocateVerifierInput(
            identity, core, requiredClaims, requiredSources, optionalClaims, optionalSources);
        QVERIFY2(budget.ok, qPrintable(budget.error));
        QVERIFY(budget.bytes <= LLMService::kVerifierInputBudget);
        QVERIFY(budget.omittedClaimCount > 0);
        QVERIFY(budget.omittedSourceCount > 0);
        // 预算诊断写进输入，供审计（selected/omitted/bytes）。
        const auto budgetDiag = budget.input.value(QStringLiteral("budget")).toObject();
        QCOMPARE(budgetDiag.value(QStringLiteral("selected_claims")).toInt(),
                 budget.selectedClaimCount);
        QCOMPARE(budgetDiag.value(QStringLiteral("omitted_claims")).toInt(),
                 budget.omittedClaimCount);
        QCOMPARE(budgetDiag.value(QStringLiteral("selected_sources")).toInt(),
                 budget.selectedSourceCount);
        QCOMPARE(budgetDiag.value(QStringLiteral("omitted_sources")).toInt(),
                 budget.omittedSourceCount);
        // 保留的每个 claim/source 都是完整对象（text 长度与原始一致，没有字符串截断）。
        bool coreClaimKept = false;
        for (const auto &value : budget.input.value(QStringLiteral("declared_claims")).toArray()) {
            const auto claim = value.toObject();
            QVERIFY(claim.contains(QStringLiteral("id")));
            QVERIFY(claim.contains(QStringLiteral("type")));
            QVERIFY(claim.contains(QStringLiteral("refs")));
            if (claim.value(QStringLiteral("id")).toString() == QStringLiteral("c-core")) {
                coreClaimKept = true;
                QCOMPARE(claim.value(QStringLiteral("text")).toString().size(), 120);
            } else {
                QCOMPARE(claim.value(QStringLiteral("text")).toString().size(), 150);
            }
        }
        QVERIFY(coreClaimKept); // 核心 claim 必须完整保留
        bool coreSourceKept = false;
        for (const auto &value : budget.input.value(QStringLiteral("sources")).toArray()) {
            const auto source = value.toObject();
            QVERIFY(source.contains(QStringLiteral("ref")));
            if (source.value(QStringLiteral("ref")).toString() == QStringLiteral("chat/1")) {
                coreSourceKept = true;
                QCOMPARE(source.value(QStringLiteral("text")).toString().size(), 200);
            } else {
                QCOMPARE(source.value(QStringLiteral("text")).toString().size(), 250);
            }
        }
        QVERIFY(coreSourceKept);
        // 序列化后仍可完整解析（不是被截断的 JSON）。
        QJsonParseError parseError;
        const auto serialized = QJsonDocument(budget.input).toJson(QJsonDocument::Compact);
        const auto reparsed = QJsonDocument::fromJson(serialized, &parseError);
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QVERIFY(reparsed.isObject());
        // 必要核心（message/reason/核心 claim/证据）放不下 → 明确 evidence_budget_exceeded。
        const QJsonObject hugeCore{
            {QStringLiteral("message"), QStringLiteral("m").repeated(3500)},
            {QStringLiteral("reason"), QStringLiteral("r")},
            {QStringLiteral("rules"), QStringLiteral("rules")}};
        const auto exceeded = LLMService::allocateVerifierInput(
            identity, hugeCore, requiredClaims, requiredSources, optionalClaims, optionalSources);
        QCOMPARE(exceeded.ok, false);
        QCOMPARE(exceeded.error, QStringLiteral("evidence_budget_exceeded"));
        // 超预算也只是"整项报错"，不把 message/JSON 截断（旧实现是 left(3000)）。
        QCOMPARE(exceeded.input.value(QStringLiteral("message")).toString().size(), 3500);
    }

    // R12-2c-1：A04（集成）声明证据太多、核心材料放不进 3000 字符预算时，必须
    // evidence_budget_exceeded 并压下行动，不能退回 left(3000) 截断后继续核验。
    void budgetExceededWithholdsWithoutVerifier()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("budget-exceeded.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("budget-exceeded"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QJsonArray claims;
        for (int i = 0; i < 12; ++i) {
            RequestMeta evidenceMeta;
            evidenceMeta.channel = Channel::kPet;
            evidenceMeta.sessionId = Channel::kDefaultSession;
            evidenceMeta.subject = QStringLiteral("user");
            evidenceMeta.turnKind = QStringLiteral("reply");
            evidenceMeta.eventId = evidenceMeta.runId =
                QStringLiteral("budget-evidence-%1").arg(i);
            evidenceMeta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(3600 + i * 60);
            const auto evidence = db.recordInput(
                QStringLiteral("主人说后天可以去海边"), evidenceMeta, true);
            QVERIFY(evidence > 0);
            claims.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("c%1").arg(i)},
                {QStringLiteral("type"), QStringLiteral("reported_fact")},
                {QStringLiteral("text"), QStringLiteral("x").repeated(200)},
                {QStringLiteral("refs"),
                 QJsonArray{QStringLiteral("chat/%1").arg(evidence)}}});
        }
        const QJsonObject reviewProposal{
            {QStringLiteral("choice"), QStringLiteral("consider")},
            {QStringLiteral("concern_action"), QStringLiteral("contact")},
            {QStringLiteral("note"), QStringLiteral("想确认")},
            {QStringLiteral("contact"),
             QJsonObject{{QStringLiteral("timing"), QStringLiteral("now")},
                         {QStringLiteral("reason"), QStringLiteral("想起看海的事")},
                         {QStringLiteral("message"), QStringLiteral("在忙吗")},
                         {QStringLiteral("motivation"),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("self_desire")},
                                      {QStringLiteral("summary"), QStringLiteral("想接着聊")}}},
                         {QStringLiteral("claims"), claims}}},
        };

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(server, bodies, [&](int) -> QString {
            if (bodies.last().contains("【语义核验】")) {
                ++verifierCalls;
                return verifierAnswer(bodies.last(), QStringLiteral("complete"),
                                      QStringLiteral("entailed"), QStringLiteral("ok"));
            }
            if (bodies.last().contains(QString::fromUtf8("【主动交谈表达】").toUtf8())) {
                const QJsonObject decision{
                    {QStringLiteral("conversation_action"), QStringLiteral("reply")},
                    {QStringLiteral("intent_reason"), QStringLiteral("接着聊看海")},
                    {QStringLiteral("evidence_decision"),
                     QJsonObject{{QStringLiteral("question"), QStringLiteral("海边计划")},
                                 {QStringLiteral("question_type"), QStringLiteral("fact")},
                                 {QStringLiteral("used_evidence"), QJsonArray{}},
                                 {QStringLiteral("evidence_status"),
                                  QStringLiteral("sufficient")},
                                 {QStringLiteral("basis"), QStringLiteral("历史计划")},
                                 {QStringLiteral("unresolved_conflicts"), QJsonArray{}},
                                 {QStringLiteral("consult_required"), false},
                                 {QStringLiteral("claims"), QJsonArray{}}}},
                    {QStringLiteral("sentences"),
                     QJsonArray{QJsonObject{
                         {QStringLiteral("zh_text"), QStringLiteral("海边的事后来怎么样？")},
                         {QStringLiteral("ja_text"), QStringLiteral("海の話、その後どう？")},
                         {QStringLiteral("tags"),
                          QJsonObject{{QStringLiteral("emotion"), QStringLiteral("neutral")},
                                      {QStringLiteral("blush"), QStringLiteral("none")},
                                      {QStringLiteral("distance"), QStringLiteral("normal")},
                                      {QStringLiteral("clothing"), QStringLiteral("default")}}}}}},
                    {QStringLiteral("action_claims"), claims}};
                return QString::fromUtf8(
                    QJsonDocument(decision).toJson(QJsonDocument::Compact));
            }
            return QString::fromUtf8(
                QJsonDocument(reviewProposal).toJson(QJsonDocument::Compact));
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(turn, version,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        const auto contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(verifierCalls, 0);  // 核心证据放不进预算：不发送核验请求
        QCOMPARE(bodies.size(), 2);  // 回顾 + 主动表达，均未进入 verifier 请求
        QCOMPARE(contact.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("evidence_budget_exceeded"));
        QVERIFY(db.finishConcernReview(turn, version, proposal));
        QVERIFY(!db.hasProposedContact(turn, version));
    }

    // R12-2c-1：A03 非核心事实 claim 无法证明时 repair 默认 fail closed：
    // 不发送第二次自由生成请求；即使 mock 准备了"清空 claims 但文本仍含事实"的 repair
    // 应答也不会被调用；整项 withhold（verifier_insufficient_noncore）。
    void repairIsFailClosedWithoutSecondGeneration()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("repair-fail-closed.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("repair-fail-closed"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        RequestMeta evidenceMeta;
        evidenceMeta.channel = Channel::kPet;
        evidenceMeta.sessionId = Channel::kDefaultSession;
        evidenceMeta.subject = QStringLiteral("user");
        evidenceMeta.turnKind = QStringLiteral("reply");
        evidenceMeta.eventId = evidenceMeta.runId = QStringLiteral("repair-evidence");
        evidenceMeta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(3600);
        const auto evidence = db.recordInput(QStringLiteral("后天应该可以去"), evidenceMeta, true);
        QVERIFY(evidence > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        int repairCalls = 0;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】")) {
                ++verifierCalls;
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("insufficient"),
                                      QStringLiteral("unrelated"));
            }
            if (body.contains("【约束修复】")) {
                ++repairCalls;
                // 旧实现会接受"claims 清空但文本仍含事实"的修复；R12-2c-1 不再发送该请求。
                return QStringLiteral(R"({"contact":{"reason":"想起看海的事","message":)"
                                      R"("你后来去成海边了吗","claims":[]}})");
            }
            if (body.contains(QString::fromUtf8("【主动交谈表达】").toUtf8())) {
                return QString(R"({"conversation_action":"reply","intent_reason":"想起看海的事",)"
                               R"("evidence_decision":{"question":"海边进展","question_type":"fact",)"
                               R"("used_evidence":["chat/%1"],"evidence_status":"sufficient",)"
                               R"("basis":"历史计划","unresolved_conflicts":[],"consult_required":false,)"
                               R"("claims":[]},"sentences":[{"zh_text":"你后来去成海边了吗？",)"
                               R"("ja_text":"海には行けたの？",)"
                               R"("tags":{"emotion":"neutral","blush":"none","distance":"normal",)"
                               R"("clothing":"default"}}],"action_claims":[{"id":"c2",)"
                               R"("type":"reported_fact","text":"主人说后天可以去",)"
                               R"("refs":["chat/%1"],"core":false}]})").arg(evidence);
            }
            return QString(R"({"choice":"consider","concern_action":"contact","note":"想确认",)"
                           R"("contact":{"timing":"now","reason":"想起看海的事",)"
                           R"("message":"你后来去成海边了吗",)"
                           R"("motivation":{"type":"self_desire","summary":"想接着聊"},)"
                           R"("claims":[{"id":"c2","type":"reported_fact",)"
                           R"("text":"主人说后天可以去","refs":["chat/%1"]}],)"
                           R"("core_claim_ids":[]}})").arg(evidence);
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(turn, version,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        const auto contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(verifierCalls, 1);
        QCOMPARE(repairCalls, 0);   // fail closed：第二次自由生成请求从不发出
        QCOMPARE(bodies.size(), 3); // 回顾 + 主动表达 + 一次 verifier
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("withheld"));
        QCOMPARE(contact.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("verifier_insufficient_noncore"));
        QVERIFY(db.finishConcernReview(turn, version, proposal));
        QVERIFY(!db.hasProposedContact(turn, version));
    }

    // R12-2c-1：verifier 响应缺 request_id / 未知枚举 / request_id 不匹配 → 明确诊断并 withheld，
    // 不把模型输出当成可通过结论。
    void verdictProtocolViolationsAreWithheld()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("verdict-violations.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("verdict-violations"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            ++verifierCalls;
            const QString requestId = verifierUserInput(body)
                                          .value(QStringLiteral("request_id")).toString();
            if (verifierCalls == 1) {
                // 缺 request_id → schema_invalid。
                return QStringLiteral(R"({"claim_coverage":"complete",)"
                                      R"("result":"entailed","supporting_refs":[]})");
            }
            if (verifierCalls == 2) {
                // 未知枚举 → unknown_enum。
                return QString::fromUtf8(QJsonDocument(QJsonObject{
                    {QStringLiteral("request_id"), requestId},
                    {QStringLiteral("claim_coverage"), QStringLiteral("maybe")},
                    {QStringLiteral("result"), QStringLiteral("entailed")}})
                                             .toJson(QJsonDocument::Compact));
            }
            // request_id 与请求不一致 → request_mismatch。
            return QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("request_id"),
                 QStringLiteral("00000000-0000-0000-0000-000000000000")},
                {QStringLiteral("claim_coverage"), QStringLiteral("complete")},
                {QStringLiteral("result"), QStringLiteral("entailed")}})
                                         .toJson(QJsonDocument::Compact));
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet,
            Channel::kDefaultSession);
        const QJsonObject request{
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("origin"), origin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("在忙吗")},
                         {QStringLiteral("reason"), QStringLiteral("自己想到")}}},
            {QStringLiteral("claims"), QJsonArray{}}};
        const QStringList expected{QStringLiteral("schema_invalid"),
                                   QStringLiteral("unknown_enum"),
                                   QStringLiteral("request_mismatch")};
        for (int round = 0; round < static_cast<int>(expected.size()); ++round) {
            model.requestActionProposalVerification(request);
            QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
            const auto result = finished.takeFirst().at(0).toJsonObject();
            QCOMPARE(result.value(QStringLiteral("state")).toString(),
                     QStringLiteral("withheld"));
            QCOMPARE(result.value(QStringLiteral("withhold_reason")).toString(),
                     expected.value(round));
            QVERIFY(!result.value(QStringLiteral("request_id")).toString().isEmpty());
        }
        QCOMPARE(verifierCalls, 3);
    }

    // R12-2c-1：A05 旧 generation 的在途 verifier 晚到不能污染新一轮回顾。
    void staleVerifierCannotPolluteNewReview()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("stale-verifier.db"));
        MemoryManager db(path);
        int versionA = 0;
        const qlonglong turnA = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("stale-a"), &versionA);
        QVERIFY(turnA > 0);
        QVERIFY(versionA > 0);
        // 第二次 seed 复用同一 DB：先把回顾冷却时钟拨回，避免每秒冷却挡住新来源领取。
        {
            RawSqlConnection raw(path, QStringLiteral("stale-rewind"));
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral(
                "UPDATE thought_review_log SET started_at=started_at-120")));
        }
        int versionB = 0;
        const qlonglong turnB = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("stale-b"), &versionB);
        QVERIFY(turnB > 0);
        QVERIFY(versionB > 0);

        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/")
                                  .arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        const auto greetingProposal = [] {
            return QStringLiteral(
                R"({"choice":"consider","concern_action":"contact","note":"想问候",)"
                R"("contact":{"timing":"now","reason":"自己想到","message":"在忙吗",)"
                R"("motivation":{"type":"self_desire","summary":"想问候主人"},)"
                R"("claims":[]}})");
        };
        const auto expressionProposal = [] {
            return defaultProactiveExpressionReply();
        };

        // 第一轮回顾：回顾 index0 → 主动表达 index1 → verifier index2。
        model.requestPrivateReview(turnA, versionA,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 1, 8000);
        server.respond(0, greetingProposal());
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 2, 8000);
        server.respond(1, expressionProposal());
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 3, 8000);
        const QString requestA = verifierUserInput(server.bodies.at(2))
                                     .value(QStringLiteral("request_id")).toString();
        QVERIFY(!requestA.isEmpty());
        // generation 变化：取消第一轮（在途 verifier 被丢弃/中止）。
        model.cancelPrivateReview();
        // 第二轮回顾（不同来源轮次）：回顾 index3 → 表达 index4 → verifier index5。
        model.requestPrivateReview(turnB, versionB,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 4, 8000);
        server.respond(3, greetingProposal());
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 5, 8000);
        server.respond(4, expressionProposal());
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 6, 8000);
        const QString requestB = verifierUserInput(server.bodies.at(5))
                                     .value(QStringLiteral("request_id")).toString();
        QVERIFY(!requestB.isEmpty());
        QVERIFY(requestA != requestB);
        // 旧 A 的 verifier 晚到（此时 B 仍在途）：必须被丢弃，不能产生终态。
        server.respond(2, verifierAnswer(server.bodies.at(2), QStringLiteral("complete"),
                                         QStringLiteral("entailed"),
                                         QStringLiteral("late")));
        QTest::qWait(50);
        QCOMPARE(finished.count(), 0);
        // B 正常通过，且只产生一次终态。
        server.respond(5, verifierAnswer(server.bodies.at(5), QStringLiteral("complete"),
                                         QStringLiteral("entailed"),
                                         QStringLiteral("ok")));
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        QCOMPARE(proposal.value(QStringLiteral("contact")).toObject()
                     .value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("entailed_coverage"));
    }

    // R12-2c-1：A06 并行的分享核验与联系核验各自按 request_id 关联，不互相覆盖/串线。
    void parallelShareAndContactVerifierIdsDoNotCross()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("parallel-verifier.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("parallel"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QString activityError;
        const auto created = db.createActivity(
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
            QStringLiteral("海边速写"), QStringLiteral("画出海面"),
            QStringLiteral("foreground"), QStringLiteral("chat/201"),
            QStringLiteral("run-parallel-share"), &activityError);
        QVERIFY2(!created.isEmpty(), qPrintable(activityError));
        const QString draft = QStringLiteral("海面泛着光");
        const auto finishedActivity = db.finishActivity(
            created.value(QStringLiteral("ref")).toString(),
            created.value(QStringLiteral("version")).toInt(),
            QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                        {QStringLiteral("reflection"), QStringLiteral("画完了")},
                        {QStringLiteral("draft"), draft},
                        {QStringLiteral("activity_kind"), QStringLiteral("writing")}},
            &activityError);
        QVERIFY2(!finishedActivity.isEmpty(), qPrintable(activityError));
        const int artifactVersion =
            finishedActivity.value(QStringLiteral("artifact_version")).toInt();
        QVERIFY(artifactVersion > 0);

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            return verifierAnswer(bodies.last(), QStringLiteral("complete"),
                                  QStringLiteral("entailed"), QStringLiteral("ok"));
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);

        const auto contactOrigin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet,
            Channel::kDefaultSession);
        const QJsonObject contactRequest{
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("origin"), contactOrigin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("在忙吗")},
                         {QStringLiteral("reason"), QStringLiteral("自己想到")}}},
            {QStringLiteral("claims"), QJsonArray{}}};
        const auto shareOrigin = ActionOrigin::forActivity(
            created.value(QStringLiteral("id")).toInteger(), artifactVersion,
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession);
        const QJsonObject shareRequest{
            {QStringLiteral("kind"), QStringLiteral("activity_share")},
            {QStringLiteral("origin"), shareOrigin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"), QJsonObject{{QStringLiteral("draft"), draft}}},
            {QStringLiteral("claims"), QJsonArray{}}};
        // 两个核验并发在途：旧实现的单指针会互相覆盖，只留最后一个终态。
        model.requestActionProposalVerification(contactRequest);
        model.requestActionProposalVerification(shareRequest);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, 8000);
        QList<QJsonObject> results;
        for (int i = 0; i < static_cast<int>(finished.count()); ++i)
            results.append(finished.at(i).at(0).toJsonObject());
        QSet<QString> requestIds;
        QSet<QString> actionKeys;
        for (const auto &result : results) {
            QCOMPARE(result.value(QStringLiteral("state")).toString(),
                     QStringLiteral("verified"));
            QCOMPARE(result.value(QStringLiteral("semantic_status")).toString(),
                     QStringLiteral("entailed_coverage"));
            const QString requestId = result.value(QStringLiteral("request_id")).toString();
            const QString actionKey = result.value(QStringLiteral("action_key")).toString();
            QVERIFY(!requestId.isEmpty());
            requestIds.insert(requestId);
            actionKeys.insert(actionKey);
            // 每个终态必须对应自己那份 verifier 请求输入（request_id + action_key 一致）。
            bool found = false;
            for (const auto &body : bodies) {
                if (!body.contains("【语义核验】")) continue;
                const auto input = verifierUserInput(body);
                if (input.value(QStringLiteral("request_id")).toString() != requestId) continue;
                QCOMPARE(input.value(QStringLiteral("action_key")).toString(), actionKey);
                found = true;
            }
            QVERIFY(found);
            // R12-2c-final-1（V10）：并行分享/联系的 VerificationBinding 也按 request_id /
            // action_key 各自绑定，绝不能串到另一条核验请求上。
            VerificationBinding binding;
            QString bindingError;
            QVERIFY2(VerificationBinding::fromJson(
                         result.value(QStringLiteral("verification_binding")).toObject(),
                         &binding, &bindingError),
                     qPrintable(bindingError));
            QCOMPARE(binding.requestId, requestId);
            QCOMPARE(binding.actionKey,
                     actionKey);
            // 各自 binding 的 origin/kind 必须与自己的动作类型一致。
            const bool isShare = actionKey.endsWith(QStringLiteral(":share"));
            QCOMPARE(binding.kind, isShare ? QStringLiteral("activity_share")
                                           : QStringLiteral("contact"));
            QCOMPARE(binding.originKind, isShare ? QStringLiteral("activity")
                                                 : QStringLiteral("concern"));
        }
        QCOMPARE(requestIds.size(), 2);
        QCOMPARE(actionKeys.size(), 2);
        QVERIFY(actionKeys.contains(
            QStringLiteral("concern:%1:%2:contact").arg(turn).arg(version)));
        QVERIFY(actionKeys.contains(
            QStringLiteral("activity:%1:%2:share")
                .arg(created.value(QStringLiteral("id")).toInteger())
                .arg(artifactVersion)));
    }

    // 能力清单应包含"当前正在做的事"：来自 attention_state + 活动快照。
    void capabilityManifestIncludesCurrentActivity()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("manifest-activity.db");
        MemoryManager db(path);
        LLMService service("test", nullptr, QUrl(QStringLiteral("http://127.0.0.1:1")));
        service.setMemoryManager(&db);
        RequestMeta meta;
        meta.eventId = meta.runId = QStringLiteral("manifest-activity");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        const qint64 turn = db.recordInput(QStringLiteral("我想继续写故事"), meta, true);
        QVERIFY(turn > 0);
        {
            RawSqlConnection raw(path, QStringLiteral("manifest-activity"));
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral(
                        "UPDATE chat_history SET thought='写故事',thought_result=? WHERE id=%1").arg(turn),
                    QStringLiteral(R"({"status":"active","progress":"写到第二段","next_step":"继续写下去"})")));
        }
        db.setAttentionState(QStringLiteral("current_activity"), QStringLiteral("thought/%1").arg(turn));
        const auto manifest = service.capabilityManifest(meta);
        QVERIFY(manifest.contains(QStringLiteral("current_activity")));
        const auto activity = manifest.value(QStringLiteral("current_activity")).toObject();
        QCOMPARE(activity.value(QStringLiteral("ref")).toString(),
                 QStringLiteral("thought/%1").arg(turn));
        QCOMPARE(activity.value(QStringLiteral("progress")).toString(), QStringLiteral("写到第二段"));
        QCOMPARE(activity.value(QStringLiteral("next_step")).toString(), QStringLiteral("继续写下去"));
    }

    // 前台请求体必须带能力清单，且清单随配置变化；旧断言只做 contains，不依赖顺序。
    void foregroundPromptCarriesCapabilityManifest()
    {
        auto &cfg = ConfigManager::instance();
        QFile setting(cfg.getConfigFilePath());
        const bool settingExisted = setting.open(QIODevice::ReadOnly);
        const QByteArray settingOriginal = settingExisted ? setting.readAll() : QByteArray{};
        setting.close();
        auto restoreSetting = qScopeGuard([&] {
            cfg.writeConfigDocument("setting.json",
                settingExisted ? settingOriginal : QByteArray("{}"), nullptr);
            if (!settingExisted) QFile::remove(cfg.getConfigFilePath());
        });
        const QString identityPath = cfg.getConfigDirPath() + "/identity.json";
        QFile identity(identityPath);
        const bool identityExisted = identity.open(QIODevice::ReadOnly);
        const QByteArray identityOriginal = identityExisted ? identity.readAll() : QByteArray{};
        identity.close();
        auto restoreIdentity = qScopeGuard([&] {
            if (identityExisted) cfg.writeConfigDocument("identity.json", identityOriginal, nullptr);
            else { QFile::remove(identityPath); cfg.reloadIdentity(); }
        });

        QVERIFY(cfg.writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory", QJsonObject{{"long_term_memory_enabled", true}}}}).toJson(),
            nullptr));
        QVERIFY(cfg.writeConfigDocument("identity.json", QByteArray(
            R"({"proactive":{"enabled":true,"private_writing":true,)"
            R"("targets":[{"channel":"pet","session_id":"default"}]}})"), nullptr));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"sentences":[{"zh_text":"好呀","ja_text":"いいよ","tags":{"emotion":"happy"}}]})");
        });
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("capability.db"));
        LLMService service("test", nullptr,
            QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        service.setMemoryManager(&db);
        QSignalSpy spoken(&service, &LLMService::sentencesReady);

        RequestMeta meta; // pet/default，subject=user，persistTurn=true
        meta.runId = meta.eventId = QStringLiteral("capability");
        service.askDeepSeek(QStringLiteral("你好"), {}, meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(), 1, 5000);
        QCOMPARE(bodies.size(), 1);
        QVERIFY(bodies.last().contains(QStringLiteral("【你当前被授予的能力").toUtf8()));
        const QString manifestText = capabilityPromptText(bodies.last());
        QVERIFY(!manifestText.isEmpty());
        const auto manifest = QJsonDocument::fromJson(manifestText.toUtf8()).object();
        QVERIFY(manifest.value("memory_recall").toObject().value("enabled").toBool());
        QVERIFY(manifest.value("private_contact").toObject().value("enabled").toBool());
        QVERIFY(manifest.value("private_contact").toObject().value("targets").toArray()
                    .contains(QJsonValue(QStringLiteral("pet"))));
        QVERIFY(manifest.value("reminder").toObject().value("enabled").toBool());

        // 关闭长期记忆后，下一轮请求的清单不再列 memory_recall。
        QVERIFY(cfg.writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory", QJsonObject{{"long_term_memory_enabled", false}}}}).toJson(),
            nullptr));
        meta.runId = meta.eventId = QStringLiteral("capability-disabled");
        service.askDeepSeek(QStringLiteral("还记得吗"), {}, meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(), 2, 5000);
        QCOMPARE(bodies.size(), 2);
        const QString disabledText = capabilityPromptText(bodies.last());
        QVERIFY(!disabledText.isEmpty());
        const auto disabledManifest = QJsonDocument::fromJson(disabledText.toUtf8()).object();
        QVERIFY(!disabledManifest.contains(QStringLiteral("memory_recall")));
    }

    // R12-0：backlog 只在 pending 非空或最老 pending>0 时 INFO；仅 by_state.done 时 DEBUG。
    void backlogLoggedOnlyWhenPending()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("backlog-log.db"));
        // 先造一条已完成事件：pending 为空、by_state.done 非空，属于正常终态。
        const auto doneEvent = db.enqueueAttentionEvent(
            QStringLiteral("message"), QStringLiteral("backlog-done"), {}, QString(), 50);
        QVERIFY(doneEvent > 0);
        QVERIFY(db.completeAttentionEvent(doneEvent, QStringLiteral("done"),
                                          QStringLiteral("test")));
        QVERIFY(db.attentionBacklog().value(QStringLiteral("pending")).toObject().isEmpty());
        QVERIFY(!db.attentionBacklog().value(QStringLiteral("by_state")).toObject().isEmpty());
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        CognitiveCoordinator coordinator(db, model, nullptr);
        {
            MessageCapture capture;
            coordinator.reviewIfDue();
            int backlogLines = 0;
            int backlogInfo = 0;
            for (const auto &line : capture.lines()) {
                if (!line.message.contains(QStringLiteral("[Attention] backlog="))) continue;
                ++backlogLines;
                if (line.type == QtInfoMsg) ++backlogInfo;
            }
            QVERIFY(backlogInfo == 0);
            // qDebug 若被编译掉（QT_NO_DEBUG_OUTPUT），只校验"不是 INFO"。
            if (backlogLines > 0) QCOMPARE(backlogLines, 1);
        }
        // 有 pending 事件时，backlog 行必须升为 INFO。
        QVERIFY(db.enqueueAttentionEvent(QStringLiteral("message"),
                                         QStringLiteral("backlog-pending"), {}, QString(), 50) > 0);
        {
            MessageCapture capture;
            coordinator.reviewIfDue();
            int backlogLines = 0;
            int backlogInfo = 0;
            for (const auto &line : capture.lines()) {
                if (!line.message.contains(QStringLiteral("[Attention] backlog="))) continue;
                ++backlogLines;
                if (line.type == QtInfoMsg) ++backlogInfo;
            }
            QCOMPARE(backlogLines, 1);
            QVERIFY(backlogInfo >= 1);
        }
    }

    // R12-0：reflect 新的回顾请求体使用共享契约与时间上下文，不再强制 legacy contact.basis。
    void reviewPromptSharedContract_data()
    {
        QTest::addColumn<bool>("oneMinute");
        QTest::newRow("disabled") << false;
        QTest::newRow("midnight-minute") << true;
    }

    void reviewPromptSharedContract()
    {
        QFETCH(bool,oneMinute);
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        if (oneMinute) {
            QVERIFY(ConfigManager::instance().writeConfigDocument("identity.json",QByteArray(
                R"({"proactive":{"enabled":true,"private_writing":true,"cooldown_seconds":0,)"
                R"("quiet_hours":{"start":"23:59","end":"00:00"},)"
                R"("targets":[{"channel":"pet","session_id":"default"}]}})"),nullptr));
        }
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("review-contract.db"));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.eventId = meta.runId = QStringLiteral("review-contract-source");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        const auto turn = db.recordInput(QStringLiteral("今天整理了一下书架"), meta, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
        const auto context = db.claimPrivateReflection(12, 60);
        QCOMPARE(context.value(QStringLiteral("id")).toInteger(), turn);
        QCOMPARE(context.value(QStringLiteral("kind")).toString(), QStringLiteral("reflection"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(R"({"choice":"rest"})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        const int version = context.value(QStringLiteral("version")).toInt();
        model.requestPrivateReview(turn, version, context);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(finished.count() >= 1, 8000);
        const QByteArray body = bodies.first();
        const QJsonObject reviewRequest = QJsonDocument::fromJson(body).object();
        QVERIFY(body.contains(QStringLiteral("motivation.summary 不能替代 reason").toUtf8()));
        QCOMPARE(reviewRequest.value(QStringLiteral("max_tokens")).toInt(), 4096);
        QCOMPARE(reviewRequest.value(QStringLiteral("reasoning_effort")).toString(),
                 QStringLiteral("minimal"));
        // 共享规则：自己的意愿可成为动机、外部事实必须走 claims、询问不施压。
        QVERIFY(body.contains(QStringLiteral("不需要新的主人证据").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("claims").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("不要施压").toUtf8()));
        // 服务端时间上下文：R12-1a 新增当前会话/跨渠道两组时间字段，
        // 旧字段 last_owner_interaction_at / last_confirmed_outbound_at 保留兼容。
        for (const auto &field : {QStringLiteral("now_local"), QStringLiteral("now_utc"),
                                  QStringLiteral("source_reported_at"),
                                  QStringLiteral("last_owner_session_at"),
                                  QStringLiteral("last_owner_cross_channel_at"),
                                  QStringLiteral("last_confirmed_outbound_session_at"),
                                  QStringLiteral("last_confirmed_outbound_cross_channel_at"),
                                  QStringLiteral("last_owner_interaction_at"),
                                  QStringLiteral("last_confirmed_outbound_at")})
            QVERIFY2(body.contains(field.toUtf8()), qPrintable(field));
        QCOMPARE(body.contains("quiet_hours"),oneMinute);
        if (oneMinute) QVERIFY(body.contains("23:59"));
        // 旧硬约束已删除；兼容说明的语义必须是"仅兼容旧数据/旧调用"，不再要求新提案写 basis。
        QVERIFY(!body.contains(QStringLiteral("必须把依据写进 contact.basis").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("有新的主人证据、或活动有了结果").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("旧契约 contact.basis 仍被接受").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("必须有新主人证据").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("仅用于兼容旧数据").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("contact.motivation+claims").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("self_desire 不需要主人有任何新证据").toUtf8()));
    }

    void coordinatorSerializesRecoveredShares()
    {
        TestPersonaFile persona;
        QVERIFY(persona.save("PERSONA_WHEN_ACTIVITY_COMPLETED"));
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 6), {{"enabled",true},{"private_writing",true},
            {"quiet_hours",QJsonObject{{"start","00:00"},{"end","00:00"}}},
            {"targets",QJsonArray{QJsonObject{{"channel","pet"},{"session_id","default"}}}}}, 12));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("serial.db"));
        for (int i=0; i<2; ++i) {
            const auto activity = db.createActivity("owner","pet","default",QString("story %1").arg(i),
                "draft","foreground",QString("chat/%1").arg(i+1),QString("run-%1").arg(i));
            QString error;
            const auto saved = db.finishActivity(activity["ref"].toString(),activity["version"].toInt(),
                {{"status","completed"},{"reflection","done"},{"draft",QString("story %1").arg(i)},
                 {"activity_kind","writing"},{"share_with_owner",true}}, &error);
            QVERIFY2(!saved.isEmpty(), qPrintable(error));
        }
        QVERIFY(persona.save("PERSONA_WHEN_SHARE_RECOVERED"));
        QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy requests(&model,&LLMService::chatRequestPrepared);
        QSignalSpy expressions(&model,&LLMService::proactiveExpressionFinished);
        CognitiveCoordinator coordinator(db,model,nullptr);
        QCOMPARE(requests.size(),0);
        coordinator.reviewIfDue();
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(),1,2000);
        QVERIFY(server.bodies.first().contains("PERSONA_WHEN_SHARE_RECOVERED"));
        QVERIFY(!server.bodies.first().contains("PERSONA_WHEN_ACTIVITY_COMPLETED"));
        QVERIFY(server.bodies.first().contains("【主动交谈表达】"));
        QVERIFY(server.bodies.first().contains("story"));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
        coordinator.reviewIfDue();
        QCOMPARE(requests.size(),1);
        server.respond(0,QStringLiteral(R"({"conversation_action":"defer","sentences":[],"evidence_decision":{"claims":[]}})"));
        QTRY_COMPARE_WITH_TIMEOUT(expressions.size(),1,2000);
        coordinator.reviewIfDue();
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(),2,2000);
        QVERIFY(server.bodies[0] != server.bodies[1]);
        RequestMeta input;
        input.runId = input.eventId = "incoming";
        coordinator.submit("I have a correction",input);
        QTRY_COMPARE_WITH_TIMEOUT(expressions.size(),2,2000);
        QCOMPARE(expressions.last().first().toJsonObject()["state"].toString(),QString("cancelled"));
        QVERIFY(coordinator.busy());
        const int count = requests.size();
        coordinator.reviewIfDue();
        QCOMPARE(requests.size(),count);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),qint64(0));
    }

    void proactiveExpressionUsesConversationContinuityAndAllowsSilence_data()
    {
        QTest::addColumn<bool>("actual");
        QTest::newRow("snapshot") << false;
        QTest::newRow("actual-projection") << true;
    }

    void proactiveExpressionUsesConversationContinuityAndAllowsSilence()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        const QString master = QStringLiteral("2014366825");
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "setting.json",
            QJsonDocument(QJsonObject{
                {"memory",QJsonObject{{"long_term_memory_enabled",true},
                                      {"owner_cross_channel_private",true}}}}).toJson(),
            nullptr));
        QJsonObject identityRoot{
            {"identity",QJsonObject{{"master",QJsonObject{{"qq",QJsonArray{master}}}}}},
            {"proactive",QJsonObject{
                {"enabled",true},{"private_writing",true},{"cooldown_seconds",0},
                {"quiet_hours",QJsonObject{{"start","00:00"},{"end","00:00"}}},
                {"targets",QJsonArray{QJsonObject{{"channel",Channel::kPet},
                                                 {"session_id",Channel::kDefaultSession}}}}}}};
        identityRoot.insert("cognition",QJsonObject{
            {"semantic_verifier",QJsonObject{
                {"enabled",true},{"max_verifier_calls",1},{"max_repairs",1}}}});
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "identity.json",
            QJsonDocument(identityRoot).toJson(),
            nullptr));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("proactive-expression-continuity.db"));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.actorId = QStringLiteral("owner");
        meta.personId = QStringLiteral("owner");
        meta.turnKind = QStringLiteral("reply");
        meta.eventId = meta.runId = QStringLiteral("continuity-user");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        const auto turn = db.recordInput(QStringLiteral("我最近睡得早"), meta, false);
        QVERIFY(turn > 0);
        SentenceText sentence;
        sentence.zhText = QStringLiteral("那就好，继续保持");
        sentence.jaText = QStringLiteral("よかった、その調子");
        QCOMPARE(db.saveQATurn(
                     QStringLiteral("我最近睡得早"),
                     R"({"conversation_action":"reply","sentences":[]})",
                     QList<SentenceText>{sentence}, meta, turn),
                 true);
        const QString correction = QStringLiteral("我刚才在私聊里更正过：脚踝已经完全好了。");
        RequestMeta privateMeta = meta;
        privateMeta.channel = Channel::kQQPrivate;
        privateMeta.sessionId = privateMeta.actorId = master;
        privateMeta.eventId = privateMeta.runId = QStringLiteral("continuity-private-correction");
        QVERIFY(db.saveQATurn(correction, "{}", {}, privateMeta));

        QString activityError;
        const auto activity = db.createActivity("owner", Channel::kPet, Channel::kDefaultSession,
            "短篇", "写开头", "foreground", "chat/1", "expression-state-test", &activityError);
        QVERIFY2(!activity.isEmpty(), qPrintable(activityError));
        const QString ref = activity["ref"].toString();
        const auto paused = db.applyActivityAction(ref, activity["version"].toInt(), "pause", -1,
                                                  "稍后继续", &activityError);
        QVERIFY2(!paused.isEmpty(), qPrintable(activityError));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            if (bodies.size() == 3) return defaultProactiveExpressionReply();
            if (bodies.size() == 1) {
                return QStringLiteral(
                    R"({"conversation_action":"reply","evidence_decision":{)"
                    R"("question":"是否开口","question_type":"fact","used_evidence":[],)"
                    R"("evidence_status":"sufficient","basis":"自发动机",)"
                    R"("unresolved_conflicts":[],"consult_required":false,"claims":[]},)"
                    R"("sentences":[{"zh_text":"我的短篇暂停了。","ja_text":"ひと休みだよ。"}],)"
                    R"("action_claims":[{"id":"state","type":"current_state","text":"短篇暂停了","refs":["%1"]}]})").arg(ref);
            }
            return QStringLiteral(
                R"({"conversation_action":"defer","evidence_decision":{)"
                R"("question":"现在是否开口","question_type":"fact","used_evidence":[],)"
                R"("evidence_status":"sufficient","basis":"此刻不必打扰",)"
                R"("unresolved_conflicts":[],"consult_required":false,"claims":[]},)"
                R"("sentences":[]})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        QFETCH(bool, actual);
        model.setCognitiveContextActualEnabled(actual);
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::proactiveExpressionFinished);
        const auto intent = [&db](const QString &ref) {
            return QJsonObject{
                {QStringLiteral("source_kind"), QStringLiteral("reflection")},
                {QStringLiteral("origin"),
                 QJsonObject{{QStringLiteral("kind"), QStringLiteral("reflection")},
                             {QStringLiteral("ref"), ref},
                             {QStringLiteral("id"), 1},
                             {QStringLiteral("version"), 1},
                             {QStringLiteral("run_id"), QStringLiteral("run-expression")},
                             {QStringLiteral("scope"), QStringLiteral("owner")},
                             {QStringLiteral("epoch"), 0}}},
                {QStringLiteral("target"),
                 QJsonObject{{QStringLiteral("found"), true},
                             {QStringLiteral("channel"), Channel::kPet},
                             {QStringLiteral("session_id"), Channel::kDefaultSession}}},
                {QStringLiteral("topic"), QStringLiteral("自然接住最近的状态")},
                {QStringLiteral("motivation"),
                 QJsonObject{{QStringLiteral("type"), QStringLiteral("self_desire")},
                             {QStringLiteral("summary"),
                              QStringLiteral("想起主人最近说在调整作息")}}},
                {QStringLiteral("evidence_claims"), QJsonArray{}},
                {QStringLiteral("action_context_epoch"), db.actionContextEpoch()},
                {QStringLiteral("expires_at"),
                 QDateTime::currentSecsSinceEpoch() + 300}};
        };
        model.requestProactiveExpression(intent(QStringLiteral("reflection/1")));
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const QJsonObject first = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(first.value(QStringLiteral("state")).toString(),
                 QStringLiteral("expressed"));
        QVERIFY(!first.value(QStringLiteral("message")).toString().isEmpty());
        const QString stateRef = QStringLiteral("activity_state/%1/%2").arg(activity["id"].toInteger()).arg(paused["version"].toInt());
        const auto claims = first["claims"].toArray();
        QVERIFY(!claims.isEmpty());
        QCOMPARE(claims.first().toObject()["refs"].toArray(), QJsonArray{stateRef});
        ActionPolicy statePolicy(&db);
        QJsonArray sources;
        QVERIFY(statePolicy.proposalEvidence(claims, &sources));
        QVERIFY(sources.first().toObject()["text"].toString().contains("paused"));
        const auto origin = ActionOrigin::forReflection(turn, 1, "owner", Channel::kPet, Channel::kDefaultSession);
        const auto check = [&](const QString &channel, const QString &session) {
            return statePolicy.validateClaimForPurpose(channel, session, origin, EvidencePurpose::CurrentState,
                                                       claims.first().toObject()).result;
        };
        QCOMPARE(check(Channel::kPet, Channel::kDefaultSession), ClaimValidation::Entailed);
        QCOMPARE(check(Channel::kQQGroup, "123"), ClaimValidation::Insufficient);
        QVERIFY(!db.applyActivityAction(ref, paused["version"].toInt(), "resume", -1, "继续", &activityError).isEmpty());
        QVERIFY(!statePolicy.proposalEvidence(claims, &sources));
        QCOMPARE(check(Channel::kPet, Channel::kDefaultSession), ClaimValidation::Insufficient);
        QVERIFY(db.recordProactiveMessage(
                    Channel::kPet, Channel::kDefaultSession,
                    first.value(QStringLiteral("message")).toString(),
                    QStringLiteral("contact"), QStringLiteral("reflection/1")) > 0);

        model.requestProactiveExpression(intent(QStringLiteral("reflection/2")));
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const QJsonObject second = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(second.value(QStringLiteral("state")).toString(),
                 QStringLiteral("declined"));
        QCOMPARE(second.value(QStringLiteral("conversation_action")).toString(),
                 QStringLiteral("defer"));
        QCOMPARE(bodies.size(), 2);
        QVERIFY(bodies.at(0).contains(correction.toUtf8()));
        QVERIFY(bodies.at(1).contains(QString::fromUtf8("我最近睡得早").toUtf8()));
        QVERIFY(bodies.at(1).contains(correction.toUtf8()));
        bool foundDelivery = false;
        for (const auto &value : QJsonDocument::fromJson(bodies.at(1)).object()["messages"].toArray()) {
            const auto message = value.toObject();
            const auto content = message["content"].toString();
            if (message["role"] == QStringLiteral("assistant")
                && content.startsWith(QStringLiteral("[主动消息已交给渠道"))
                && content.endsWith(first["message"].toString()))
                foundDelivery = true;
        }
        QVERIFY(foundDelivery);
        QVERIFY(bodies.at(1).contains(
            first.value(QStringLiteral("message")).toString().toUtf8()));
        QVERIFY(bodies.at(1).contains(QString::fromUtf8("【主动交谈表达】").toUtf8()));
        QVERIFY(bodies.at(1).contains(
            QString::fromUtf8("【服务端交谈输出契约 v1】").toUtf8()));
        auto newIntent = intent(QStringLiteral("reflection/3"));
        newIntent.insert("topic", QStringLiteral("想分享刚想到的故事标题"));
        model.requestProactiveExpression(newIntent);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        QCOMPARE(finished.takeFirst().at(0).toJsonObject()["state"].toString(),
                 QStringLiteral("expressed"));
    }

    void reviewContactDecision_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QString>("choice");
        QTest::addColumn<QString>("timing");
        QTest::newRow("keep-now") << QString("concern") << QString("keep") << QString("now");
        QTest::newRow("keep-private") << QString("concern") << QString("keep") << QString("private");
        QTest::newRow("resolve-next") << QString("concern") << QString("resolve") << QString("next_chat");
        QTest::newRow("contact-now") << QString("concern") << QString("contact") << QString("now");
        QTest::newRow("rest-now") << QString("reflection") << QString("rest") << QString("now");
        QTest::newRow("consider-now") << QString("reflection") << QString("consider") << QString("now");
        QTest::newRow("wake-reflect-now") << QString("open_wake") << QString("reflect") << QString("now");
    }

    void reviewContactDecision()
    {
        QFETCH(QString, kind);
        QFETCH(QString, choice);
        QFETCH(QString, timing);
        OpenWakeConfigGuard config;
        auto options = openWakeTestJson(true,12,3);
        options["allow_contact"] = true;
        QVERIFY(config.write(options, {{"enabled",true},{"private_writing",true},{"cooldown_seconds",0},
            {"quiet_hours",QJsonObject{{"start","00:00"},{"end","00:00"}}},
            {"targets",QJsonArray{QJsonObject{{"channel","pet"},{"session_id","default"}}}}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("decision.db");
        MemoryManager db(path);
        if (kind=="open_wake") {
            QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        } else {
            RequestMeta meta;
            meta.channel=Channel::kPet;
            meta.sessionId=Channel::kDefaultSession;
            meta.subject="user";
            meta.turnKind="reply";
            meta.eventId=meta.runId="decision-test";
            meta.receivedAtUtc=QDateTime::currentDateTimeUtc();
            const auto turn=db.recordInput("合成历史",meta,true);
            QVERIFY(turn>0 && db.recordQuiet(turn,"close"));
            if (kind=="concern") {
                const auto claimed=db.claimPrivateReflection(12,60);
                QCOMPARE(claimed["id"].toInteger(),turn);
                QVERIFY(db.finishPrivateReflection(turn,claimed["version"].toInt(),"consider","关注"));
                RawSqlConnection raw(path,"decision");
                QVERIFY(raw.open());
                QVERIFY(raw.exec("UPDATE private_reflection SET next_check_at=unixepoch()-1"));
                QVERIFY(raw.exec("UPDATE thought_review_log SET started_at=started_at-120"));
            }
        }
        PrivateReview review(db);
        QSignalSpy requested(&review,&PrivateReview::requested);
        QSignalSpy contacts(&review,&PrivateReview::contactProposed);
        const auto wake=kind=="open_wake" ? review.wake(12,60,ConfigManager::instance().getOpenWakeConfig())
                                         : review.wake(12,60);
        QVERIFY2(wake.started,qPrintable(wake.reason));
        QCOMPARE(wake.kind,kind);
        const auto job=requested.first();
        const QString field=kind=="concern" ? "concern_action" : kind=="reflection" ? "choice" : "decision";
        QJsonObject reply{{field,choice},{"note","合成想法"},{"contact",QJsonObject{
            {"timing",timing},{"reason","想问候"},{"topic","问候"},
            {"motivation",QJsonObject{{"type","self_desire"},{"summary","想问候"}}},{"claims",QJsonArray{}}}}};
        if (kind=="open_wake") {
            reply["schema_version"]=1;
            reply["next_wake"]=QJsonObject{{"mode","after"},{"after_minutes",30}};
        }
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&](int) -> QString {
            if (bodies.last().contains("【语义核验】"))
                return verifierAnswer(bodies.last(),"complete","entailed","pure_self_desire");
            return QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact));
        });
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy done(&model,&LLMService::privateReviewFinished);
        model.requestPrivateReview(job[0].toLongLong(),job[1].toInt(),job[2].toJsonObject());
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
        const auto result=done.first()[2].toJsonObject();
        QCOMPARE(done.first()[3].toString(),QString());
        QCOMPARE(result[field].toString(),choice);
        review.receive(job[0].toLongLong(),job[1].toInt(),result,{});
        const bool express=choice=="contact" || choice=="consider";
        QCOMPARE(contacts.size(),express ? 1 : 0);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM reflection_contact"),express ? 1 : 0);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM review_failure"),0);
        if (kind=="open_wake")
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed' AND decision='reflect'"),1);
        else if (choice=="keep")
            QCOMPARE(textMemorySql("SELECT state FROM private_reflection"),QString("consider"));
        else if (choice=="resolve")
            QCOMPARE(textMemorySql("SELECT state FROM private_reflection"),QString("resolved"));
        else
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM private_reflection WHERE state='pending'"),0);
        QCOMPARE(bodies.size(),express ? 3 : 1);
        QCOMPARE(result.contains("contact"),express);
        if (express) {
            QVERIFY(bodies[1].contains("【主动交谈表达】"));
            QVERIFY(bodies[2].contains("【语义核验】"));
        }
    }

    void legacyContactBasisIsRetiredForNewProduction()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("legacy-contact-retired.db");
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("legacy-contact-retired"), &version);
        QVERIFY(turn > 0 && version > 0);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"concern_action":"contact","note":"旧路径",)"
                R"("contact":{"timing":"now","reason":"旧依据",)"
                R"("message":"这条旧正文不得直通",)"
                R"("basis":{"type":"new_owner_evidence","refs":["chat/1"]}}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(
            turn, version,
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const QJsonObject proposal = finished.takeFirst().at(2).toJsonObject();
        const QJsonObject contact = proposal.value(QStringLiteral("contact")).toObject();
        QCOMPARE(contact.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("withheld"));
        QCOMPARE(contact.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("legacy_contact_contract_retired"));
        QCOMPARE(bodies.size(), 1);
        QVERIFY(!proposal.contains(QStringLiteral("_action")));
    }

    void activityShareUsesSharedExpressionAndArtifactBinding()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(
            openWakeTestJson(true, 12, 3),
            QJsonObject{{QStringLiteral("enabled"), true},
                        {QStringLiteral("private_writing"), true},
                        {QStringLiteral("cooldown_seconds"), 0},
                        {QStringLiteral("targets"),
                         QJsonArray{QJsonObject{
                             {QStringLiteral("channel"), Channel::kPet},
                             {QStringLiteral("session_id"), Channel::kDefaultSession}}}}},
            0));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("activity-share-expression.db"));
        QString activityError;
        const QJsonObject created = db.createActivity(
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
            QStringLiteral("写完一段雨声短文并决定是否给主人看"),
            QStringLiteral("写两句关于雨声的短文"),
            QStringLiteral("foreground"), QStringLiteral("chat/1"),
            QStringLiteral("activity-expression-run"), &activityError);
        QVERIFY2(!created.isEmpty(), qPrintable(activityError));
        QVERIFY(execMemorySql(
            QStringLiteral("UPDATE internal_activity SET review_after=unixepoch()-1")));
        const QString activityRef = created.value(QStringLiteral("ref")).toString();
        const QString draft = QStringLiteral("雨落在窗沿上，像很轻的鼓点。");

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains(QString::fromUtf8("【语义核验】").toUtf8())) {
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("entailed"),
                                      QStringLiteral("artifact_supported"));
            }
            if (body.contains(QString::fromUtf8("【主动交谈表达】").toUtf8())) {
                const QJsonObject decision{
                    {QStringLiteral("conversation_action"), QStringLiteral("reply")},
                    {QStringLiteral("intent_reason"), QStringLiteral("刚写完想分享")},
                    {QStringLiteral("evidence_decision"),
                     QJsonObject{{QStringLiteral("question"), QStringLiteral("是否分享成果")},
                                 {QStringLiteral("question_type"), QStringLiteral("fact")},
                                 {QStringLiteral("used_evidence"),
                                  QJsonArray{activityRef}},
                                 {QStringLiteral("evidence_status"),
                                  QStringLiteral("sufficient")},
                                 {QStringLiteral("basis"), QStringLiteral("完成的正文")},
                                 {QStringLiteral("unresolved_conflicts"), QJsonArray{}},
                                 {QStringLiteral("consult_required"), false},
                                 {QStringLiteral("claims"), QJsonArray{}}}},
                    {QStringLiteral("sentences"),
                     QJsonArray{QJsonObject{
                         {QStringLiteral("zh_text"),
                          QStringLiteral("我刚才写完一小段雨声，想给你看看。")},
                         {QStringLiteral("ja_text"), QStringLiteral("雨音の短い話、見てくれる？")},
                         {QStringLiteral("tags"),
                          QJsonObject{{QStringLiteral("emotion"), QStringLiteral("neutral")},
                                      {QStringLiteral("blush"), QStringLiteral("none")},
                                      {QStringLiteral("distance"), QStringLiteral("normal")},
                                      {QStringLiteral("clothing"), QStringLiteral("default")}}}}}},
                    {QStringLiteral("action_claims"),
                     QJsonArray{QJsonObject{
                         {QStringLiteral("id"), QStringLiteral("artifact")},
                         {QStringLiteral("type"), QStringLiteral("artifact_result")},
                         {QStringLiteral("text"), QStringLiteral("活动已经完成并保存了正文成果")},
                         {QStringLiteral("refs"), QJsonArray{activityRef}},
                         {QStringLiteral("core"), true}}}}};
                return QString::fromUtf8(
                    QJsonDocument(decision).toJson(QJsonDocument::Compact));
            }
            const QJsonObject review{
                {QStringLiteral("status"), QStringLiteral("completed")},
                {QStringLiteral("activity_kind"), QStringLiteral("writing")},
                {QStringLiteral("reflection"), QStringLiteral("写完了")},
                {QStringLiteral("draft"), draft},
                {QStringLiteral("share_with_owner"), true},
                {QStringLiteral("review_hours"), 1}};
            return QString::fromUtf8(
                QJsonDocument(review).toJson(QJsonDocument::Compact));
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        PrivateReview review(db);
        QObject::connect(&review, &PrivateReview::requested,
                         &model, &LLMService::requestPrivateReview);
        QObject::connect(&model, &LLMService::privateReviewFinished,
                         &review, &PrivateReview::receive);
        QObject::connect(&review, &PrivateReview::proactiveExpressionRequested,
                         &model, [&model](const QJsonObject &intent) {
            model.requestProactiveExpression(intent);
        });
        QObject::connect(&model, &LLMService::proactiveExpressionFinished,
                         &review, &PrivateReview::receiveProactiveExpressionResult);
        QObject::connect(&review, &PrivateReview::internalShareProposalReady,
                         &model, &LLMService::requestActionProposalVerification);
        QObject::connect(&model, &LLMService::actionProposalVerificationFinished,
                         &review, &PrivateReview::receiveShareProposalResult);
        QSignalSpy verification(&model, &LLMService::actionProposalVerificationFinished);
        QSignalSpy expression(&model, &LLMService::proactiveExpressionFinished);
        const auto wake = review.wake(
            12, 60, ConfigManager::instance().getOpenWakeConfig());
        QVERIFY2(wake.started, qPrintable(wake.reason));
        QCOMPARE(wake.kind, QStringLiteral("activity"));
        QTRY_COMPARE_WITH_TIMEOUT(expression.count(), 1, 8000);
        QCOMPARE(expression.first().at(0).toJsonObject()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("expressed"));
        QTRY_COMPARE_WITH_TIMEOUT(verification.count(), 1, 8000);
        const auto verified = verification.first().at(0).toJsonObject();
        QCOMPARE(verified.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("activity_share"));
        QCOMPARE(verified.value(QStringLiteral("state")).toString(),
                 QStringLiteral("verified"));
        QCOMPARE(bodies.size(), 3);
        QVERIFY(bodies.at(1).contains(QString::fromUtf8("【主动交谈表达】").toUtf8()));
        QVERIFY(bodies.at(1).contains(draft.toUtf8()));
        const QJsonObject verifierInput = verifierUserInput(bodies.at(2));
        QCOMPARE(verifierInput.value(QStringLiteral("draft")).toString(), draft);
        QVERIFY(verifierInput.value(QStringLiteral("message")).toString()
                    .contains(QStringLiteral("雨声")));
        bool artifactClaim = false;
        for (const auto &value : verifierInput.value(QStringLiteral("declared_claims")).toArray()) {
            const QJsonObject claim = value.toObject();
            if (claim.value(QStringLiteral("type")).toString()
                    == QStringLiteral("artifact_result")
                && claim.value(QStringLiteral("refs")).toArray().contains(activityRef))
                artifactClaim = true;
        }
        QVERIFY(artifactClaim);
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT state FROM action_proposal WHERE kind='activity_share' "
                     "AND origin_ref='")
                     + activityRef + QStringLiteral("' ORDER BY id DESC LIMIT 1")),
                 QStringLiteral("committed"));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(1));
    }

    // ===== R12-1a OpenWake 运行时（rest/reflect + 类型化 origin + 持久失败）=====

    // 1) 没有用户消息也能完成一次内部 rest：领取一次 OpenWake → 模型返回 rest →
    //    open_wake.state='committed'，不写 chat_history/proactive/outbox，下一次 due 前移。
    void wakeExposureIdentity()
    {
        using namespace WakeObservation;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path=dir.filePath("identity.jsonl");
        const auto old=qgetenv("MAKO_WAKE_OBSERVE"), dest=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qputenv("MAKO_WAKE_OBSERVE_PATH",path.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE","1");
        auto reset=qScopeGuard([&]{
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",old);
            qputenv("MAKO_WAKE_OBSERVE_PATH",dest);
        });
        CognitiveContext ctx;
        const auto add=[&](QString ref,int version,QString facet) {
            CognitiveEvidence e;
            e.identity=evidenceIdentityForRef(ref,{},version,facet);
            e.kind=facet=="assistant_expression"?EvidenceKind::AssistantExpression:EvidenceKind::UserStatement;
            e.text="PRIVATE_BODY";
            ctx.evidence.append(e);
        };
        add("chat/1",0,"user_statement");
        add("source/2",0,"user_statement");
        add("chat/3",0,"user_statement");
        add("chat/3",0,"assistant_expression");
        add("concern/4",2,"motivation");
        add("reflection/5",3,"motivation");
        add("reflection/6",0,"motivation");
        add("wake_schedule/owner",0,"");
        QJsonArray rows;
        for (auto ref : {"chat/1","source/2","chat/3","chat/3:user","concern/4:2",
                         "reflection/5@3","reflection/5@2","reflection/6","wake_schedule/owner"})
            rows.append(QJsonObject{{"ref",ref},{"text","PRIVATE_BODY"}});
        rows.append(QJsonObject{{"ref","source/2"},{"text","cut"}});
        rows.append(QJsonObject{{"ref","source/2"},{"dedup",true}});
        const QJsonArray messages{QJsonObject{{"role","user"},{"content",QString::fromUtf8(
            QJsonDocument(QJsonObject{{"items",rows}}).toJson(QJsonDocument::Compact))}}};
        const auto e=observeWakeExposure(messages,ctx,{});
        request(789,1,"{}",messages,&e);
        terminal(789,1,"cancelled");
        WakeObservation::detail::recorder().stop();
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto line=file.readLine();
        QVERIFY(!line.contains("PRIVATE_BODY"));
        const auto result=QJsonDocument::fromJson(line).object();
        const auto actual=result["exposure"].toArray();
        QCOMPARE(actual.size(),rows.size());
        for (int i=0;i<actual.size();++i) {
            const QString expected=i==10?"reference_only":(i==0 || i==1 || (i>=3 && i<=5))?"body_visible":"unknown";
            QCOMPARE(actual.at(i).toObject()["visibility"].toString(),expected);
        }
        QCOMPARE(result["exposure_coverage"].toString(),QString("partial"));
        QCOMPARE(actual.at(0).toObject()["version"].toInt(-1),0);
        QCOMPARE(actual.at(4).toObject()["version"].toInt(),2);
    }

    void contactProtocolFixture()
    {
        OpenWakeConfigGuard config;
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        QString answer;
        serveCompletions(server,bodies,[&](int){return answer;});
        const QStringList scenarios{
            "我今天发现了一个有趣的现象，雨停后窗户上的水珠像星图。",
            "我准备先安静地专心画一会儿，画完再来找你。",
            "下午打算试试新买的拼图，还没决定要不要开始。",
            "刚才说的事情已经解决了，谢谢你听我说。"};
        for (const auto &kind:QStringList{"reflection","concern","open_wake","disabled"}) {
            auto wake=openWakeTestJson(true,12);
            wake["allow_contact"]=kind!="disabled";
            QVERIFY(config.write(wake,{{"enabled",true},{"private_writing",true},
                {"quiet_hours",QJsonObject{{"start","00:00"},{"end","00:00"}}},
                {"targets",QJsonArray{QJsonObject{{"channel","pet"},{"session_id","default"}}}}},40));
            for (int i=0;i<scenarios.size();++i) {
                QTemporaryDir dir;
                QVERIFY(dir.isValid());
                const auto path=dir.filePath("ab.db");
                MemoryManager db(path);
                RequestMeta meta;
                meta.eventId=meta.runId="ab-fixture";
                meta.subject="user";
                const auto turn=db.recordInput(scenarios[i],meta,true);
                QVERIFY(turn>0 && db.recordQuiet(turn,"close"));
                QJsonObject context;
                if (kind=="reflection" || kind=="concern") {
                    context=db.claimPrivateReflection(12,60);
                    answer=R"({"choice":"rest"})";
                    if (kind=="concern") {
                        QVERIFY(db.finishPrivateReflection(turn,1,"consider","想知道后来如何了"));
                        RawSqlConnection raw(path,"ab");
                        QVERIFY(raw.open());
                        QVERIFY(raw.exec("UPDATE private_reflection SET next_check_at=unixepoch()-1"));
                        QVERIFY(raw.exec("UPDATE thought_review_log SET started_at=started_at-120"));
                        context=db.claimDueConcern(12,60);
                        answer=R"({"concern_action":"keep","forget":{"next_check_after_minutes":0}})";
                    }
                } else {
                    QVERIFY(db.ensureOpenWakeScheduled("owner",0));
                    context=db.claimOpenWake(12,60,12,50,3);
                    context["kind"]="open_wake";
                    answer=R"({"schema_version":1,"decision":"rest","note":"","next_wake":{"mode":"after","after_minutes":30}})";
                }
                QVERIFY(!context.isEmpty());
                LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
                model.setMemoryManager(&db);
                model.setCognitiveContextActualEnabled(true);
                QSignalSpy done(&model,&LLMService::privateReviewFinished);
                const int before=bodies.size();
                model.requestPrivateReview(context["id"].toInteger(),context["version"].toInt(),context);
                QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
                QCOMPARE(bodies.size(),before+1);
                QVERIFY(done.first()[3].toString().isEmpty());
                const auto body=bodies.last();
                const auto messages=QJsonDocument::fromJson(body).object()["messages"].toArray();
                const auto task=messages.at(messages.size()-2).toObject()["content"].toString();
                const auto schema=messages.at(messages.size()-3).toObject()["content"].toString();
                if (kind!="disabled") {
                    QVERIFY(task.contains("本次来源本身及更早的用户原话用 historical_fact"));
                    QVERIFY(task.contains("new_evidence"));
                    QVERIFY(!task.contains("reported_fact"));
                }
                if (kind=="reflection" || kind=="concern") {
                    QVERIFY(task.contains("refs 每项原样复制一个已提供的句柄"));
                    QVERIFY(!task.contains("chat/<turn>/source/"));
                }
                if (kind=="open_wake" || kind=="disabled") {
                    QVERIFY(!task.contains("rest|reflect|"));
                    QCOMPARE(schema.contains("activity_action|contact"),kind=="open_wake");
                    QCOMPARE(task.contains("allow_contact=true"),kind=="open_wake");
                } else {
                    QVERIFY(task.contains("适合打扰时可选 now"));
                    QVERIFY(!task.contains("没有符合依据时用"));
                }
                const auto dest=qEnvironmentVariable("MAKO_AB_DIR");
                if (!dest.isEmpty()) {
                    QFile f(QDir(dest).filePath(kind+QString::number(i)+".json"));
                    QVERIFY(f.open(QIODevice::WriteOnly));
                    QCOMPARE(f.write(body),body.size());
                }
            }
        }
    }

    void modelLedgerPhysicalRequests()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const bool old=WakeObservation::configured.load();
        const auto env=qgetenv("MAKO_WAKE_OBSERVE"), path=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qunsetenv("MAKO_WAKE_OBSERVE");
        qunsetenv("MAKO_WAKE_OBSERVE_PATH");
        auto restore=qScopeGuard([&]{
            RuntimeLog::stop();
            WakeObservation::detail::recorder().stop();
            WakeObservation::configured.store(old);
            if (env.isNull()) qunsetenv("MAKO_WAKE_OBSERVE"); else qputenv("MAKO_WAKE_OBSERVE",env);
            if (path.isNull()) qunsetenv("MAKO_WAKE_OBSERVE_PATH"); else qputenv("MAKO_WAKE_OBSERVE_PATH",path);
        });
        RuntimeLog::start(dir.path());
        const auto logs=dir.filePath("logs");
        QVERIFY(RuntimeLog::applySettings(logs,{{"logging",QJsonObject{{"wake_observation",true},{"private_trace",false}}}}));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QUrl endpoint(QString("http://127.0.0.1:%1/").arg(server.serverPort()));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int n) {
            if (n==9) return defaultProactiveExpressionReply();
            return n==1 ? QString(R"({"outcome":"needs_evidence","changes":[]})")
                        : QString(R"({"outcome":"no_change","changes":[]})");
        },[](int n){return n==3 ? QString("length") : QString("stop");},
        [](int n) {
            if (n<=4) return QJsonObject{{"input_tokens",100+n},{"output_tokens",2},{"extra","SECRET-USAGE"}};
            if (n==5) return QJsonObject{{"total_tokens",15}};
            if (n==6) return QJsonObject{{"input_tokens",0},{"output_tokens",-1}};
            if (n==7) return QJsonObject{{"prompt_tokens","123"},{"total_tokens",4.5}};
            return QJsonObject{{"total_tokens",17}};
        },false,[](int n){return n==8 ? QByteArray("429 Too Many Requests") : QByteArray("200 OK");});

        MemoryManager db(dir.filePath("ledger.db"));
        RequestMeta meta;
        meta.eventId=meta.runId="SECRET-RUN-1";
        meta.receivedAtUtc=QDateTime::currentDateTimeUtc().addSecs(-120);
        QVERIFY(db.enqueueObservation(meta,"上次我们谈到画展"));
        QVERIFY(db.saveQATurn("上次我们谈到画展","{}",{},meta));
        QVERIFY(db.commitObservation(db.pendingObservation()["source"].toInteger(),
            QJsonObject{{"outcome","no_change"},{"changes",QJsonArray{}}}));
        LLMService model("SECRET-API",nullptr,endpoint);
        model.setMemoryManager(&db);
        meta.eventId=meta.runId="SECRET-RUN-2";
        meta.receivedAtUtc=QDateTime::currentDateTimeUtc();
        QVERIFY(db.enqueueObservation(meta,"那次画展 SECRET-INPUT"));
        model.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql("SELECT count(*) FROM cognitive_source WHERE outcome IS NOT NULL"),2,5000);
        QCOMPARE(bodies.size(),2);
        meta.eventId=meta.runId="SECRET-RUN-3";
        QVERIFY(db.enqueueObservation(meta,"新的问题"));
        model.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql("SELECT count(*) FROM cognitive_source WHERE last_error='response_truncated'"),1,5000);
        QSqlQuery sql(QSqlDatabase::database("memory_db_connection"));
        QVERIFY(sql.exec("UPDATE cognitive_source SET due=0"));
        model.processObservation();
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql("SELECT count(*) FROM cognitive_source WHERE outcome IS NOT NULL"),3,5000);
        QCOMPARE(bodies.size(),4);

        // A valid usage can accompany a response with unusable provider data.
        DashScopeEmbeddingProvider provider(endpoint,"SECRET-API","SECRET-MODEL",2);
        QVector<float> vector;
        QVector<QVector<float>> batch;
        QVERIFY(!provider.embed("SECRET-QUERY",&vector));
        QVERIFY(!provider.embedBatch({"SECRET-QUERY","b"},&batch));
        DashScopeReranker reranker(endpoint,"SECRET-API");
        MemoryEvidence item;
        item.text="SECRET-DOC";
        QVERIFY(reranker.rerank("SECRET-QUERY",{item},1).isEmpty());
        QNetworkAccessManager manager;
        auto *failed=manager.post(QNetworkRequest(endpoint),QByteArray("{}"));
        ModelUsage::begin(failed,"vision","SECRET-MODEL",{{"batch_size",1}});
        ModelUsage::watch(failed);
        QTRY_VERIFY_WITH_TIMEOUT(failed->isFinished(),5000);
        QVERIFY(failed->readAll().contains("total_tokens"));
        ModelUsage::finish(failed,{}); // no second row
        QSignalSpy expressed(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{{"channel",Channel::kPet},
            {"session_id",Channel::kDefaultSession}}},{"topic","画展"},
            {"motivation",QJsonObject{{"type","self_desire"},{"summary","想聊画展"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(expressed.size(),1,5000);
        auto *cancelled=manager.post(QNetworkRequest(endpoint),QByteArray("{}"));
        ModelUsage::begin(cancelled,"reply","SECRET-MODEL",{});
        ModelUsage::watch(cancelled);
        cancelled->abort();
        QTRY_VERIFY_WITH_TIMEOUT(cancelled->isFinished(),5000);
        RuntimeLog::stop();

        QDir diag(logs+"/diagnostic");
        const auto files=diag.entryList({"trace_*.jsonl"});
        QCOMPARE(files.size(),1);
        QFile file(diag.filePath(files.first()));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QList<QJsonObject> requests;
        QHash<QString,QJsonObject> results;
        while (!file.atEnd()) {
            const auto line=file.readLine();
            QVERIFY(!line.contains("SECRET-"));
            const auto event=QJsonDocument::fromJson(line).object();
            const auto id=event["call_id"].toString();
            if (event["phase"]=="model_request") requests.append(event);
            if (event["phase"]!="model_transport") continue;
            QVERIFY(!id.isEmpty() && !results.contains(id));
            results.insert(id,event);
        }
        QCOMPARE(requests.size(),10);
        QCOMPARE(results.size(),requests.size());
        QList<QJsonObject> calls;
        for (const auto &r : requests) {
            const auto id=r["call_id"].toString();
            QVERIFY(results.contains(id));
            calls.append(results.take(id));
        }
        QCOMPARE(requests[0]["stage"].toString(),QString("initial"));
        QCOMPARE(requests[1]["stage"].toString(),QString("consult_history"));
        QCOMPARE(requests[0]["run_id"],requests[1]["run_id"]);
        QCOMPARE(requests[3]["stage"].toString(),QString("truncation_retry"));
        QCOMPARE(requests[2]["run_id"],requests[3]["run_id"]);
        QVERIFY(requests[0]["run_id"]!=requests[2]["run_id"]);
        QCOMPARE(calls[2]["finish_reason"].toString(),QString("length"));
        for (int i=0;i<4;++i) QCOMPARE(calls[i]["prompt_tokens"].toInt(),101+i);
        QCOMPARE(requests[4]["entry"].toString(),QString("embedding_query"));
        QCOMPARE(requests[5]["entry"].toString(),QString("embedding_index"));
        QCOMPARE(requests[5]["batch_size"].toInt(),2);
        QCOMPARE(requests[6]["entry"].toString(),QString("rerank"));
        QCOMPARE(calls[4]["total_tokens"].toInt(),15);
        QCOMPARE(calls[4]["usage_state"].toString(),QString("partial"));
        QVERIFY(!calls[4].contains("completion_tokens"));
        QCOMPARE(calls[5]["prompt_tokens"].toInt(-1),0);
        QVERIFY(!calls[5].contains("completion_tokens"));
        QCOMPARE(calls[6]["usage_state"].toString(),QString("missing"));
        QCOMPARE(calls[7]["http"].toInt(),429);
        QCOMPARE(calls[7]["total_tokens"].toInt(),17);
        QCOMPARE(requests[8]["entry"].toString(),QString("expression"));
        QVERIFY(requests[8]["block_chars"].toObject()["capabilities"].toInt()>0);
        QCOMPARE(calls[9]["outcome"].toString(),QString("cancelled"));
        QCOMPARE(calls[9]["usage_state"].toString(),QString("missing"));
        QVERIFY(!calls[9].contains("total_tokens"));
    }

    void pairedModelTrace()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto oldObserve=qgetenv("MAKO_WAKE_OBSERVE");
        const auto oldPath=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        const bool oldConfigured=WakeObservation::configured.load();
        qunsetenv("MAKO_WAKE_OBSERVE");
        qunsetenv("MAKO_WAKE_OBSERVE_PATH");
        auto restore=qScopeGuard([&]{
            RuntimeLog::stop();
            WakeObservation::detail::recorder().stop();
            WakeObservation::configured.store(oldConfigured);
            if (oldObserve.isEmpty()) qunsetenv("MAKO_WAKE_OBSERVE");
            else qputenv("MAKO_WAKE_OBSERVE",oldObserve);
            if (oldPath.isEmpty()) qunsetenv("MAKO_WAKE_OBSERVE_PATH");
            else qputenv("MAKO_WAKE_OBSERVE_PATH",oldPath);
        });
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,12),{{"enabled",true},{"private_writing",true},
            {"quiet_hours",QJsonObject{{"start","00:00"},{"end","00:00"}}},
            {"targets",QJsonArray{QJsonObject{{"channel","pet"},{"session_id","default"}}}}},40));
        RuntimeLog::start(dir.path());
        const auto logs=dir.filePath("logs");
        QVERIFY(RuntimeLog::applySettings(logs,{{"logging",QJsonObject{{"wake_observation",true},{"private_trace",true}}},
                                                {"api",QJsonObject{{"deepseek_api_key","TRACE-SECRET-KEY"}}}}));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const QString answer=QStringLiteral(R"({"choice":"rest"})");
        serveCompletions(server,bodies,[&](int){return answer;},[](int){return QString("stop");},
            [](int){return QJsonObject{{"prompt_tokens",107},{"completion_tokens",23},{"total_tokens",130},
                {"completion_tokens_details",QJsonObject{{"reasoning_tokens",12}}},
                {"prompt_tokens_details",QJsonObject{{"cached_tokens",41}}},{"unknown","USAGE-SECRET"}};});
        const QString scenario=QStringLiteral("雨停后窗户上的水珠像星图，这条只用合成数据验证配对追踪。");
        QTemporaryDir dbDir;
        MemoryManager db(dbDir.filePath("trace.db"));
        RequestMeta meta;
        meta.eventId=meta.runId="trace-fixture";
        meta.subject="user";
        const auto turn=db.recordInput(scenario,meta,true);
        QVERIFY(turn>0 && db.recordQuiet(turn,"close"));
        const auto context=db.claimPrivateReflection(12,60);
        QVERIFY(!context.isEmpty());
        LLMService model("TRACE-SECRET-KEY",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy done(&model,&LLMService::privateReviewFinished);
        model.requestPrivateReview(context["id"].toInteger(),context["version"].toInt(),context);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
        QVERIFY(done.first()[3].toString().isEmpty());
        QCOMPARE(bodies.size(),1);
        QCOMPARE(model.lastCognitiveShadowReport()["projection"].toObject()["prompt_tokens"].toInt(),107);
        QVERIFY(!bodies.first().contains("quiet_hours"));
        RuntimeLog::stop();
        QDir diagDir(logs+"/diagnostic"), privateDir(logs+"/private");
        const auto names=diagDir.entryList({"trace_*.jsonl"});
        QCOMPARE(names.size(),1);
        QVERIFY(privateDir.entryList({"trace_*.jsonl"}).contains(names.first()));
        QFile diagFile(diagDir.filePath(names.first())), privateFile(privateDir.filePath(names.first()));
        QVERIFY(diagFile.open(QIODevice::ReadOnly) && privateFile.open(QIODevice::ReadOnly));
        const auto diagBytes=diagFile.readAll(), privateBytes=privateFile.readAll();
        QVERIFY(!diagBytes.contains(scenario.toUtf8()) && !diagBytes.contains("TRACE-SECRET-KEY")
                && !diagBytes.contains("private_data"));
        QVERIFY(!privateBytes.contains("TRACE-SECRET-KEY"));
        QHash<qint64,QJsonObject> diagRows, privateRows;
        QHash<qint64,QMap<int,QByteArray>> privateParts;
        QHash<qint64,QJsonObject> partHeads;
        for (const auto &line:diagBytes.split('\n')) {
            if (line.isEmpty()) continue;
            const auto row=QJsonDocument::fromJson(line).object();
            diagRows.insert(row["trace_seq"].toInteger(),row);
        }
        for (const auto &line:privateBytes.split('\n')) {
            if (line.isEmpty()) continue;
            const auto row=QJsonDocument::fromJson(line).object();
            const auto seq=row["trace_seq"].toInteger();
            if (row.contains("part")) {
                privateParts[seq].insert(row["part"].toInt(),
                                         QByteArray::fromBase64(row["private_json_b64"].toString().toLatin1()));
                partHeads.insert(seq,row);
            } else {
                privateRows.insert(seq,row);
            }
        }
        for (auto it=privateParts.constBegin();it!=privateParts.constEnd();++it) {
            const auto head=partHeads.value(it.key());
            QCOMPARE(it.value().size(),head["parts"].toInt());
            QByteArray joined;
            int expected=1;
            for (auto part=it.value().constBegin();part!=it.value().constEnd();++part) {
                QCOMPARE(part.key(),expected++);
                joined+=part.value();
            }
            QVERIFY(head["complete"].toBool());
            QVERIFY(!privateRows.contains(it.key()));
            privateRows.insert(it.key(),QJsonObject{{"run_log",head["run_log"]},{"phase",head["phase"]},
                                                     {"trace_seq",head["trace_seq"]},
                                                     {"private_data",QJsonDocument::fromJson(joined).object()}});
        }
        QCOMPARE(privateRows.size(),diagRows.size());
        QVERIFY(!diagRows.isEmpty());
        QVERIFY(!diagBytes.contains("USAGE-SECRET"));
        QString requestCall;
        QStringList accounted;
        bool pairedRequest=false, pairedResponse=false, assembled=false;
        for (auto it=diagRows.constBegin();it!=diagRows.constEnd();++it) {
            const auto row=it.value();
            const auto twin=privateRows.value(it.key());
            QVERIFY(!twin.isEmpty());
            QCOMPARE(twin.value("run_log"),row.value("run_log"));
            QCOMPARE(twin.value("phase"),row.value("phase"));
            if (privateParts.contains(it.key())) assembled=true;
            if (row["phase"]=="model_request" && row["entry"]=="review") {
                requestCall=row["call_id"].toString();
                QCOMPARE(row["source"].toString(),QString("reflection"));
                QCOMPARE(row["stage"].toString(),QString("initial"));
                QVERIFY(row["content_chars"].toInt()>0);
                pairedRequest=twin.contains("private_data");
                if (pairedRequest) {
                    const auto messages=twin["private_data"].toObject()["messages"].toArray();
                    QCOMPARE(messages.size(),row["message_count"].toInt());
                    QVERIFY(QJsonDocument(messages).toJson(QJsonDocument::Compact).contains(scenario.toUtf8()));
                    QVERIFY(!row.contains("private_data"));
                }
            }
            if (row["phase"]=="model_transport") {
                accounted.append(row["call_id"].toString());
                QCOMPARE(row["usage_state"].toString(),QString("reported"));
                QCOMPARE(row["total_tokens"].toInt(),130);
                QCOMPARE(row["prompt_cache_hit_tokens"].toInt(),41);
                QCOMPARE(row["reasoning_tokens"].toInt(),12);
                QVERIFY(row["elapsed_ms"].toInteger(-1)>=0);
            }
            if (row["phase"]=="model_response" && row.contains("call_id")) {
                pairedResponse=true;
                QCOMPARE(twin["private_data"].toObject()["content"].toString(),answer);
            }
        }
        QVERIFY(pairedRequest && pairedResponse && assembled);
        QVERIFY(!requestCall.isEmpty());
        QCOMPARE(accounted,QStringList{requestCall});
    }

    void stageZeroObservation()
    {
        using namespace WakeObservation;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("observed.jsonl");
        const auto oldPath = qgetenv("MAKO_WAKE_OBSERVE_PATH");
        const auto oldFlag = qgetenv("MAKO_WAKE_OBSERVE");
        qputenv("MAKO_WAKE_OBSERVE_PATH",path.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE","0");
        auto cleanup = qScopeGuard([&] {
            fixtureClock = {};
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",oldFlag);
            qputenv("MAKO_WAKE_OBSERVE_PATH",oldPath);
        });
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,12,3),{{"private_writing",true}}));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        QString reply;
        serveCompletions(server,bodies,[&](int){return reply;});
        const QUrl endpoint(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));
        for (const bool actual : {false,true}) {
            for (const auto &decision : QStringList{"rest","reflect","start_activity"}) {
                QList<QByteArray> requests;
                QStringList results;
                // Both runs must sample the same ISO second. Compare the unmodified wire bytes.
                while (QTime::currentTime().msec()>300) QTest::qWait(5);
                fixtureClock = QDateTime::currentDateTimeUtc();
                for (const bool enabled : {false,true}) {
                    qputenv("MAKO_WAKE_OBSERVE",enabled ? "1":"0");
                    const auto name = QString::number(actual)+decision+QString::number(enabled);
                    MemoryManager db(dir.filePath(name+".db"));
                    QVERIFY(db.ensureOpenWakeScheduled("owner",0));
                    auto context = db.claimOpenWake(12,60,12,100,3);
                    QCOMPARE(context["id"].toInteger(),1);
                    QVERIFY(execMemorySql("UPDATE open_wake SET run_id='controlled'"));
                    context["run_id"]="controlled";
                    context["next_due_at"]=100;
                    context["kind"]="open_wake";
                    context["private_writing"]=true;
                    context["ref"]="SECRET_INVALID_REF";
                    LLMService model("test",nullptr,endpoint);
                    model.setMemoryManager(&db);
                    model.setCognitiveContextActualEnabled(actual);
                    QSignalSpy finished(&model,&LLMService::privateReviewFinished);
                    QJsonObject activity{{"interest","SECRET_INTEREST"},{"goal","SECRET_GOAL"}};
                    QJsonObject answer{{"schema_version",1},{"decision",decision},
                        {"note",decision=="rest" ? "" : "SECRET_NOTE chat/5"},
                        {"next_wake",QJsonObject{{"mode","after"},{"after_minutes",30}}}};
                    if (decision=="start_activity") answer["start_activity"]=activity;
                    reply=QString::fromUtf8(QJsonDocument(answer).toJson(QJsonDocument::Compact));
                    const int before=bodies.size();
                    model.requestPrivateReview(1,1,context);
                    QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,3000);
                    QCOMPARE(bodies.size(),before+1);
                    requests.append(bodies.last());
                    const auto parsed=finished.first()[2].toJsonObject();
                    QCOMPARE(parsed["decision"].toString(),decision);
                    const auto note=parsed["note"].toString();
                    QString error;
                    if (decision=="start_activity") {
                        QJsonObject result;
                        QVERIFY2(db.finishOpenWakeWithActivity(1,1,decision,note,{},30,
                            parsed["start_activity"].toObject(),&result,&error),qPrintable(error));
                    } else QVERIFY(db.finishOpenWake(1,1,decision,note,{},30,&error));
                    results.append(textMemorySql("SELECT state||decision FROM open_wake"));
                    QCOMPARE(scalarMemorySql("SELECT count(*) FROM internal_activity"),decision=="start_activity"?1:0);
                    QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
                    QCOMPARE(scalarMemorySql("SELECT count(*) FROM cognitive_action"),0);
                    if (!enabled && requests.size()==1 && !actual && decision=="rest")
                        QVERIFY(!QFile::exists(path));
                }
                QCOMPARE(requests.first(),requests.last());
                QCOMPARE(results.first(),results.last());
            }
        }
        MemoryManager db(dir.filePath("faults.db"));
        QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        const auto claim=[&] {
            if (!rewindOpenWakeClock()) return qint64(-1);
            return db.claimOpenWake(100,0,100,100,3)["id"].toInteger();
        };
        QString error;
        auto id=claim();
        QVERIFY(id>0);
        QVERIFY(!db.finishOpenWake(id,2,"rest","",{},30,&error));
        QCOMPARE(error,QString("cas_conflict"));
        QVERIFY(execMemorySql("CREATE TRIGGER stop_commit BEFORE UPDATE ON open_wake_state "
                              "BEGIN SELECT RAISE(ABORT,'synthetic'); END"));
        QVERIFY(!db.finishOpenWake(id,1,"rest","",{},30,&error));
        QCOMPARE(error,QString("db_error"));
        QJsonObject result;
        QVERIFY(!db.finishOpenWakeWithActivity(id,1,"start_activity","",{},30,
            {{"interest","test"},{"goal","test"}},&result,&error));
        QCOMPARE(error,QString("db_error"));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM internal_activity"),0);
        QCOMPARE(textMemorySql("SELECT state FROM open_wake"),QString("running"));
        QVERIFY(execMemorySql("DROP TRIGGER stop_commit"));
        QVERIFY(db.deferOpenWake(id,1,0,"synthetic"));
        id=claim();
        QVERIFY(db.cancelOpenWake(id,1,"synthetic"));
        id=claim();
        QVERIFY(id>0);
        QVERIFY(execMemorySql("UPDATE open_wake SET lease_until=1 WHERE state='running'"));
        QCOMPARE(db.recoverOpenWakeLeases(0),1);
        for (const int key : {90,91,92,93,94}) {
            const auto token=request(key,1,"{}",{},nullptr);
            QJsonObject raw{{"decision","SECRET_DECISION"},{"note","SECRET_NOTE"},{"unknown","SECRET_UNKNOWN"}};
            if (key==91) raw.remove("note");
            if (key==92) raw["note"]=7;
            if (key==93) raw["decision"]=false;
            outcome(key,1,token,key==94?"network_error":"",raw,"SECRET_NOTE chat/5");
        }
        for (const int key : {94,90,93,91,92}) terminal(key,1,"cancelled");
        QVERIFY(validRef("wake/23:2"));
        QVERIFY(validRef("activity/17@3"));
        QVERIFY(!validRef("wake/23:2@3"));
        QVERIFY(!validRef("chat/23:SECRET"));
        Exposure unsafe;
        unsafe.rows.append(QJsonObject{{"ref","SECRET_REF"}});
        unsafe.rows.append(QJsonObject{{"ref","chat/8"},{"kind","SECRET_KIND"},{"private","SECRET_VALUE"}});
        unsafe.unresolved.append("SECRET_UNRESOLVED");
        request(96,1,"{}",{},&unsafe);
        terminal(96,1,"rejected");
        QVERIFY(stats()["discarded_fields"].toInt()>=5);
        const auto stale=request(95,1,"{}",{},nullptr);
        const auto latest=request(95,1,"{}",{},nullptr);
        abandon(95,1,stale);
        outcome(95,1,stale,"",{{"decision","reflect"}},"");
        outcome(95,1,latest,"json_parse",{},"");
        terminal(95,1,"deferred");
        const auto interrupted=request(97,1,"{}",{},nullptr);
        abandon(97,1,interrupted);
        auto &rec=WakeObservation::detail::recorder();
        rec.push({{"phase",QString(9000,'x')}});
        QCOMPARE(stats()["serialize_failed"].toInt(),1);
        QCOMPARE(stats()["tracked"].toInt(),0);
        rec.stop();
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QSet<QString> states;
        QHash<int,QString> tokens;
        int created=0;
        int observed=0;
        while (!file.atEnd()) {
            const auto line=file.readLine();
            QVERIFY(!line.contains("SECRET"));
            const auto row=QJsonDocument::fromJson(line).object();
            QVERIFY(!row.isEmpty());
            const int key=row["wake_id"].toInt();
            if (row["phase"]=="request") {
                tokens[key]=row["response_id"].toString();
                if (key==1) {
                    QCOMPARE(row["request_hash"].toString(),WakeObservation::detail::sha256(bodies[observed*2+1]));
                    QCOMPARE(row["mode"].toString(),observed<3?"legacy":"actual");
                    ++observed;
                }
            } else if (row["phase"]=="outcome") {
                QCOMPARE(row["response_id"].toString(),tokens[key]);
                if (key==91) QVERIFY(row["note_missing"].toBool() && !row["note_raw_empty"].toBool());
                if (key==92) QVERIFY(row["note_invalid"].toBool() && !row["note_raw_empty"].toBool());
                if (key==93) QCOMPARE(row["decision_raw"].toString(),"invalid_type");
                if (key==95) QCOMPARE(row["error"].toString(),"json_parse");
            } else {
                if (key>=90) QCOMPARE(row["response_id"].toString(),tokens[key]);
                const auto state=row["state"].toString();
                states.insert(state);
                if (state=="db_error" || state=="cas_conflict") QVERIFY(!row["persisted"].toBool());
                if (row["activity_created"].toBool()) ++created;
            }
        }
        QCOMPARE(observed,6);
        QCOMPARE(created,2);
        for (const auto &state : {"committed","deferred","cancelled","interrupted","cas_conflict","db_error"})
            QVERIFY2(states.contains(state),state);
    }

    void stageZeroCallbacks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path=dir.filePath("callbacks.jsonl");
        const auto previous=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qputenv("MAKO_WAKE_OBSERVE_PATH",path.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE","1");
        auto cleanup=qScopeGuard([&] {
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE","0");
            qputenv("MAKO_WAKE_OBSERVE_PATH",previous);
        });
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,12,3)));
        for (const auto &mode : QStringList{"json_parse","network_error","superseded"}) {
            MemoryManager db(dir.filePath(mode+".db"));
            QVERIFY(db.ensureOpenWakeScheduled("owner",0));
            const auto prior=db.claimOpenWake(12,0,12,100,3);
            QString error;
            QVERIFY(db.finishOpenWake(prior["id"].toInteger(),1,"reflect","SECRET_PREVIOUS",{},30,&error));
            QVERIFY(rewindOpenWakeClock());
            PrivateReview review(db);
            QSignalSpy requested(&review,&PrivateReview::requested);
            QVERIFY(review.wake(12,60,ConfigManager::instance().getOpenWakeConfig()).started);
            QCOMPARE(requested.size(),1);
            const auto id=requested.first()[0].toLongLong();
            const auto version=requested.first()[1].toInt();
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> bodies;
            if (mode=="json_parse")
                serveCompletions(server,bodies,[](int){return QString("SECRET_BAD_JSON");});
            const auto endpoint=QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));
            if (mode=="network_error") server.close();
            LLMService model("test",nullptr,endpoint);
            model.setMemoryManager(&db);
            model.setCognitiveContextActualEnabled(true);
            QSignalSpy finished(&model,&LLMService::privateReviewFinished);
            model.requestPrivateReview(id,version,requested.first()[2].toJsonObject());
            if (mode=="superseded") {
                QTRY_VERIFY_WITH_TIMEOUT(server.hasPendingConnections(),3000);
                model.cancelPrivateReview();
                QCOMPARE(finished.size(),0);
                QVERIFY(db.deferOpenWake(id,version,0,"yield"));
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,8000);
                if (mode=="json_parse") QVERIFY(bodies.first().contains("SECRET_PREVIOUS"));
                QCOMPARE(finished.first()[3].toString(),mode);
                review.receive(id,version,finished.first()[2].toJsonObject(),mode);
            }
            QCOMPARE(textMemorySql("SELECT state FROM open_wake ORDER BY id DESC LIMIT 1"),QString("deferred"));
            QCOMPARE(WakeObservation::stats()["tracked"].toInt(),0);
        }
        WakeObservation::detail::recorder().stop();
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto bytes=file.readAll();
        QVERIFY(!bytes.contains("SECRET"));
        QVERIFY(bytes.contains("\"visibility\":\"body_visible\""));
        QVERIFY(bytes.contains("\"facet\":\"motivation\""));
        for (const auto mode : {"json_parse","network_error","superseded"})
            QCOMPARE(bytes.count(mode),1);
        QCOMPARE(bytes.count("\"state\":\"deferred\""),3);
    }

    void thoughtSettingsLifecycle()
    {
        const auto old=qgetenv("MAKO_THOUGHT_SESSIONS");
        auto reset=qScopeGuard([&]{qputenv("MAKO_THOUGHT_SESSIONS",old);});
        qunsetenv("MAKO_THOUGHT_SESSIONS");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        OpenWakeConfigGuard guard;
        QVERIFY(guard.write(openWakeTestJson(true,12),{},40));
        auto &cfg=ConfigManager::instance();
        const auto set=[&](bool on){
            QJsonObject cognition{{"open_wake",openWakeTestJson(true,12)},
                {"thought_sessions",QJsonObject{{"enabled",on}}}};
            return cfg.writeConfigDocument("identity.json",QJsonDocument(QJsonObject{{"cognition",cognition},
                {"proactive",QJsonObject{{"daily_limit",40}}}}).toJson(),nullptr);
        };
        QVERIFY(set(true));
        const auto path=dir.filePath("synthetic.db");
        {
            MemoryManager db(path);
            QCOMPARE(db.runtimeCounters()["schema"].toInt(),33);
            QVERIFY(!db.thoughtSessionsEnabled());
        }
        qputenv("MAKO_THOUGHT_SESSIONS","1");
        {
            MemoryManager db(path);
            QCOMPARE(db.runtimeCounters()["schema"].toInt(),34);
            qunsetenv("MAKO_THOUGHT_SESSIONS");
            QVERIFY(db.thoughtSessionsEnabled());
            QVERIFY(set(false));
            QVERIFY(!db.thoughtSessionsEnabled());
            qputenv("MAKO_THOUGHT_SESSIONS","1");
            QVERIFY(db.thoughtSessionsEnabled());
            qputenv("MAKO_THOUGHT_SESSIONS","0");
            QVERIFY(set(true));
            QVERIFY(!db.thoughtSessionsEnabled());
        }
        qunsetenv("MAKO_THOUGHT_SESSIONS");
        MemoryManager reopened(path);
        QVERIFY(reopened.thoughtSessionsEnabled());
        QCOMPARE(reopened.runtimeCounters()["reviews"].toInt(-1),0);
    }

    void stageZeroSettingsToggle()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto &cfg=ConfigManager::instance();
        const auto path=dir.filePath("settings.jsonl");
        QFile config(QDir(cfg.getConfigDirPath()).filePath("setting.json"));
        QVERIFY(config.open(QIODevice::ReadOnly));
        const auto previous=config.readAll();
        config.close();
        const auto flag=qgetenv("MAKO_WAKE_OBSERVE");
        const auto oldPath=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        auto restore=qScopeGuard([&] {
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",flag);
            qputenv("MAKO_WAKE_OBSERVE_PATH",oldPath);
            cfg.writeConfigDocument("setting.json",previous,nullptr);
        });
        qunsetenv("MAKO_WAKE_OBSERVE");
        qputenv("MAKO_WAKE_OBSERVE_PATH",path.toUtf8());
        QVERIFY(cfg.writeConfigDocument("setting.json",R"({"logging":{"wake_observation":true}})",nullptr));
        QVERIFY(WakeObservation::enabled());
        MemoryManager db(dir.filePath("toggle.db"));
        QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        auto wake=db.claimOpenWake(12,0,12,100,3);
        QVERIFY(db.cancelOpenWake(wake["id"].toInteger(),wake["version"].toInt(),"test"));
        QVERIFY(cfg.writeConfigDocument("setting.json",R"({"logging":{"wake_observation":false}})",nullptr));
        QVERIFY(!WakeObservation::enabled());
        QVERIFY(rewindOpenWakeClock());
        wake=db.claimOpenWake(12,0,12,100,3);
        QVERIFY(db.cancelOpenWake(wake["id"].toInteger(),wake["version"].toInt(),"test"));
        WakeObservation::detail::recorder().stop();
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll().count("\"state\":\"cancelled\""),1);
    }

    void stageZeroWriter()
    {
        using Recorder = WakeObservation::detail::Recorder;
        struct Device {
            bool shortWrite=false, flushOk=true;
            qint64 write(const QByteArray &data) { return data.size()-int(shortWrite); }
            bool flush() { return flushOk; }
        } device;
        device.shortWrite=true;
        QVERIFY(!Recorder::writeLine(device,"{}"));
        device.shortWrite=false;
        device.flushOk=false;
        QVERIFY(!Recorder::writeLine(device,"{}"));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto old=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        auto restore=qScopeGuard([&]{qputenv("MAKO_WAKE_OBSERVE_PATH",old);});
        qputenv("MAKO_WAKE_OBSERVE_PATH",dir.path().toUtf8());
        Recorder bad;
        bad.push({});
        bad.stop();
        QCOMPARE(bad.writeFailed,1);
        QCOMPARE(bad.written,0);
        const auto flag=qgetenv("MAKO_WAKE_OBSERVE");
        qputenv("MAKO_WAKE_OBSERVE","1");
        auto guard=qScopeGuard([&] {
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",flag);
        });
        MemoryManager db(dir.filePath("failure.db"));
        QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        const auto wake=db.claimOpenWake(12,60,12,100,3);
        QString error;
        const auto before=WakeObservation::stats()["write_failed"].toInteger();
        QVERIFY(db.finishOpenWake(wake["id"].toInteger(),wake["version"].toInt(),"rest","",{},30,&error));
        WakeObservation::detail::recorder().stop();
        QCOMPARE(WakeObservation::stats()["write_failed"].toInteger(),before+1);
        QCOMPARE(textMemorySql("SELECT state FROM open_wake"),QString("committed"));
        Recorder bounded;
        for (int n=9;n<=41;++n) bounded.remember(QString::number(n),"uuid",{});
        QCOMPARE(bounded.evicted,1);
        QVERIFY(!bounded.responseByWake.contains("9") && bounded.responseByWake.contains("10"));
        Recorder full;
        full.queue.resize(WakeObservation::detail::kQueueCapacity);
        full.push({});
        QCOMPARE(full.dropped,1);
        QVERIFY(!full.started);
        qputenv("MAKO_WAKE_OBSERVE_PATH",dir.filePath("threads.jsonl").toUtf8());
        Recorder concurrent;
        std::vector<std::thread> workers;
        for (int i=0;i<4;++i) workers.emplace_back([&] {
            for (int j=0;j<20;++j) concurrent.push({{"phase","request"}});
        });
        for (auto &worker : workers) worker.join();
        concurrent.stop();
        QCOMPARE(concurrent.written,80);
        QCOMPARE(concurrent.startFailed,0);
    }

    void openWakeRestCompletesWithoutUserInput()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3)));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("openwake-rest.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QString(R"({"schema_version":1,"decision":"rest","note":"",)"
                          R"("next_wake":{"mode":"after","after_minutes":30}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        std::unique_ptr<CognitiveCoordinator> coordinator;
        bool sawRecoveredLog = false;
        {
            MessageCapture capture;
            coordinator = std::make_unique<CognitiveCoordinator>(db, model, nullptr);
            for (const auto &line : capture.lines())
                if (line.message.contains(QStringLiteral("[OpenWake] recovered=")))
                    sawRecoveredLog = line.type == QtInfoMsg;
        }
        QVERIFY(sawRecoveredLog);

        coordinator->reviewIfDue();
        QTRY_VERIFY_WITH_TIMEOUT(
            db.openWakeState().value(QStringLiteral("last_outcome")).toString()
                == QStringLiteral("rest"), 8000);
        QCOMPARE(bodies.size(), 1);
        // 模型请求是内部唤醒：说明没有用户消息 + origin/run_id；不是对话轮次。
        const QByteArray body = bodies.first();
        QVERIFY(body.contains("open_wake"));
        QVERIFY(body.contains(QStringLiteral("内部唤醒").toUtf8()));
        QVERIFY(body.contains("current_input"));
        QVERIFY(body.contains("run_id"));
        QVERIFY(body.contains("origin"));
        QVERIFY(body.contains("time_context"));
        // R12-1a：OpenWake prompt 明确本片没有 contact 能力，self_desire 规则不与联系冲突；
        // 不包含"新提案必须写 contact.basis / 必须有新主人证据"的旧硬约束。
        QVERIFY(body.contains(QStringLiteral("没有 contact 能力").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("self_desire 等联系动机仅作为内部记录").toUtf8()));
        // R12-1b：prompt 明确 start_activity 是可选安排（private_writing=false 时只能 rest/reflect），
        // 且它不代表执行/分享/联系。
        QVERIFY(body.contains("start_activity"));
        QVERIFY(body.contains("private_writing"));
        QVERIFY(body.contains(QStringLiteral("不代表已经执行、完成或分享").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("必须把依据写进 contact.basis").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("旧契约 contact.basis 仍被接受").toUtf8()));
        QVERIFY(!body.contains(QStringLiteral("必须有新主人证据").toUtf8()));
        // rest 不产生任何用户可见/外部动作：无用户行、无主动消息、无 outbox。
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        // rest 是合法终态，commit 后下一次 due 更新（30 分钟）。
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM open_wake WHERE state='committed' AND decision='rest'")),
                 qint64(1));
        const qint64 nextDue =
            scalarMemorySql(QStringLiteral("SELECT next_due_at FROM open_wake_state WHERE scope_key='owner'"));
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        QVERIFY2(nextDue - now >= 1750 && nextDue - now <= 1850,
                 qPrintable(QString::number(nextDue - now)));
        // rest 没有 note：内部记录可读接口不会返回空说明。
        QVERIFY(db.recentOpenWakeNotes(2).isEmpty());
    }

    // 2) reflect 的 note 成为可读的内部记录，但不做 UserStatement、不写用户行；
    //    下一轮不会立即重领（finish 已更新 next_due）。
    void thoughtTransaction_data()
    {
        QTest::addColumn<QString>("scenario");
        for (const char *s : {"activity","activity_failure","failure","rest","invalid","wrong_kind",
                              "unauthorized","stale","cancel","source","correction","source_deleted","forged",
                              "infer_open","infer_question","blank_status","null_status","bad_status","orphan_relation","missing_ref",
                              "missing","decline","contact_denied","privacy","wrong_run","late_correction","multi","multi_bare","multi_duplicate","multi_both","multi_inductive","multi_mixed","multi_derived_without_prior","multi_provider"})
            QTest::newRow(s)<<QString(s);
    }

    void thoughtTransaction()
    {
        QFETCH(QString,scenario);
        const auto flag=qgetenv("MAKO_THOUGHT_SESSIONS");
        auto restore=qScopeGuard([&]{ qputenv("MAKO_THOUGHT_SESSIONS",flag); });
        qputenv("MAKO_THOUGHT_SESSIONS","1");
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,30,0,100),{{"private_writing",true}},40));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto trace=dir.filePath("transaction.jsonl");
        const auto enabled=qgetenv("MAKO_WAKE_OBSERVE"), oldPath=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qputenv("MAKO_WAKE_OBSERVE_PATH",trace.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE","1");
        auto restoreTrace=qScopeGuard([&]{
            WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",enabled);
            qputenv("MAKO_WAKE_OBSERVE_PATH",oldPath);
        });
        const auto path=dir.filePath("transaction.db");
        MemoryManager db(path);
        RawSqlConnection raw(path,"source");
        QVERIFY(raw.open());
        const bool live=scenario=="multi_provider";
        const auto api=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto endpoint=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (live && (api.isEmpty() || endpoint.isEmpty())) QSKIP("isolated provider opt-in");
        const bool multi=scenario.startsWith("multi");
        const bool inferred=scenario.startsWith("infer_");
        const bool direct=inferred || multi || QStringList{"source","correction","source_deleted","late_correction"}.contains(scenario);
        auto addReport=[&](int version) {
            RequestMeta meta;
            meta.channel=Channel::kPet; meta.sessionId=Channel::kDefaultSession;
            meta.subject="user"; meta.turnKind="reply";
            meta.eventId=meta.runId=QString("clock-%1").arg(version);
            meta.receivedAtUtc=QDateTime::currentDateTimeUtc();
            const auto text=live ? QStringLiteral("今天整理了书架，也把那盆薄荷搬到了窗台。")
                                 : QString("synthetic-owner-%1").arg(version);
            const auto turn=db.recordInput(text,meta,true);
            return turn>0 && db.recordQuiet(turn,"close")
                && raw.exec(QString("INSERT INTO matter_revision(matter,version,source,topic,status,quote,kind,understanding) "
                                    "SELECT 'clock',%1,id,'clock','active',input,'self_report',input FROM cognitive_source "
                                    "WHERE event='clock-%1'").arg(version));
        };
        if (direct) QVERIFY(addReport(1));
        if (multi) {
            QVERIFY(raw.exec("INSERT INTO matter_revision(matter,version,source,topic,status,quote,kind,understanding) "
                             "SELECT 'second',1,id,'other','active',input,'self_report',input FROM cognitive_source"));
            if (live) {
                QVERIFY(raw.exec("UPDATE matter_revision SET quote='今天整理了书架',topic='书架',understanding='整理书架' WHERE matter='clock'"));
                QVERIFY(raw.exec("UPDATE matter_revision SET quote='把那盆薄荷搬到了窗台',topic='薄荷',understanding='移动薄荷' WHERE matter='second'"));
            }
            if (scenario=="multi_mixed")
                QVERIFY(raw.exec("INSERT INTO matter_revision(matter,version,source,topic,status,quote,kind,understanding) "
                                 "SELECT 'third',1,id,'guess','active',input,'inference',input FROM cognitive_source"));
        }
        const auto sentAt=QDateTime::currentDateTimeUtc().addSecs(-19035);
        if (multi) {
            QVERIFY(raw.exec("UPDATE chat_history SET turn_state='handed_off',raw_reply='{}'"));
            QVERIFY(raw.exec("UPDATE cognitive_source SET reported=?",sentAt.toString(Qt::ISODateWithMs)));
        }
        QVERIFY(db.ensureOpenWakeScheduled("owner",0));
        PrivateReview review(db);
        QSignalSpy requested(&review,&PrivateReview::requested);
        const auto wake=review.wake(40,0,ConfigManager::instance().getOpenWakeConfig());
        QVERIFY2(wake.started,qPrintable(wake.reason));
        QCOMPARE(wake.kind,QString("open_wake"));
        const auto job=requested.first();
        const auto id=job[0].toLongLong();
        const int version=job[1].toInt();
        const auto thread=job[2].toJsonObject();
        const bool activity=scenario.startsWith("activity");
        const auto decision=activity?"start_activity":scenario=="rest"?"rest":scenario=="contact_denied"?"contact":"reflect";
        auto answer=openWakeProposal({},decision,"private-thought");
        if (activity) answer["start_activity"]=QJsonObject{{"interest","rain"},{"goal","story"},{"initial_review_after_minutes",60}};
        if (scenario=="contact_denied") answer["contact"]=QJsonObject{{"timing","now"},{"topic","test"}};
        QJsonObject spec{{"retain",true},{"process_kind","intent"},{"disposition","open"},
                         {"formation_mode","hypothesis"},{"uncertain",true},{"refs",QJsonArray{}}};
        if (inferred || scenario=="orphan_relation" || scenario=="missing_ref") spec.remove("disposition");
        if (scenario=="infer_question") spec["open_question"]="下次想继续了解什么？";
        if (scenario=="blank_status") spec["disposition"]="";
        if (scenario=="null_status") spec["disposition"]=QJsonValue::Null;
        if (scenario=="bad_status") spec["disposition"]="other";
        if (scenario=="orphan_relation") spec["relation"]="continue";
        if (direct || scenario=="wrong_kind" || scenario=="invalid" || scenario=="missing_ref") {
            spec["formation_mode"]="direct";
            spec["refs"]=QJsonArray{direct?"source/1":scenario=="wrong_kind"?"chat/1":"source/999"};
        }
        if (multi && scenario!="multi_bare") spec["refs"]=QJsonArray{"source/1@2"};
        if (scenario=="multi_derived_without_prior") spec["formation_mode"]="derived";
        if (scenario=="multi_duplicate") spec["refs"]=QJsonArray{"source/1@1","source/1@1"};
        if (scenario=="multi_both" || scenario=="multi_inductive")
            spec["refs"]=QJsonArray{"source/1@1","source/1@2"};
        if (scenario=="multi_inductive") spec["formation_mode"]="inductive";
        if (scenario=="decline") spec["retain"]=false;
        if (scenario=="forged") answer["_thought_draft"]=spec;
        else if (scenario!="missing") answer["thought"]=spec;
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&](int){return QString::fromUtf8(QJsonDocument(answer).toJson());});
        LLMService model(live?api:QString("test"),nullptr,live?QUrl(endpoint):QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy done(&model,&LLMService::privateReviewFinished);
        model.requestPrivateReview(id,version,thread);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,live?60000:8000);
        if (live) {
            QVERIFY(done.first()[3].toString().isEmpty());
            auto proposal=done.first()[2].toJsonObject();
            const auto draft=proposal["_thought_draft"].toObject();
            review.receive(id,version,proposal,{});
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),1);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
            const auto saved=scalarMemorySql("SELECT count(*) FROM thought_session");
            qInfo()<<"MULTI_PROVIDER retained"<<draft.contains("spec")<<"saved"<<saved;
            if (draft.contains("spec")) QCOMPARE(saved,1);
            return;
        }
        QCOMPARE(bodies.size(),1);
        if (direct) {
            QVERIFY(bodies[0].contains("synthetic-owner-1"));
            QVERIFY(bodies[0].contains("last_owner_interaction_at_elapsed_seconds"));
        }
        if (multi) {
            QJsonObject tc;
            for (const auto &msg:QJsonDocument::fromJson(bodies[0]).object()["messages"].toArray()) {
                const auto obj=QJsonDocument::fromJson(msg.toObject()["content"].toString().toUtf8()).object();
                if (obj.contains("time_context")) tc=obj["time_context"].toObject();
            }
            const auto stamp=tc["last_confirmed_outbound_at"].toString();
            QCOMPARE(QDateTime::fromString(stamp,Qt::ISODateWithMs).toUTC(),sentAt);
            QCOMPARE(stamp.left(19),sentAt.toLocalTime().toString("yyyy-MM-ddTHH:mm:ss"));
            const auto elapsed=tc["last_confirmed_outbound_at_elapsed_seconds"].toInteger();
            QVERIFY(elapsed>=19035 && elapsed<19065);
            QVERIFY(bodies[0].contains("source/1@2"));
            QVERIFY(!bodies[0].contains("source/1@3"));
        }
        auto proposal=done.first()[2].toJsonObject();
        QVERIFY(done.first()[3].toString().isEmpty());
        const bool failure=scenario.endsWith("failure");
        if (failure)
            QVERIFY(raw.exec("CREATE TRIGGER fail_insert BEFORE INSERT ON thought_session BEGIN SELECT RAISE(ABORT,'injected'); END"));
        if (scenario=="cancel") QVERIFY(db.cancelOpenWake(id,version,"interrupted"));
        if (scenario=="unauthorized") qputenv("MAKO_THOUGHT_SESSIONS","0");
        if (scenario=="stale") db.bumpActionContextEpoch("test");
        if (scenario=="late_correction") QVERIFY(addReport(2));
        if (scenario=="wrong_run") {
            auto draft=proposal["_thought_draft"].toObject();
            auto origin=draft["origin"].toObject();
            origin["run_id"]="another";
            draft["origin"]=origin;
            proposal["_thought_draft"]=draft;
        }
        review.receive(id,version,proposal,{});
        const bool saved=inferred || QStringList{"multi","multi_both","multi_mixed","rest","activity","source","source_deleted","correction","privacy","contact_denied"}.contains(scenario);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),saved?1:0);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),failure||scenario=="cancel"?0:1);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM internal_activity"),scenario=="activity"?1:0);
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
        if (scenario=="contact_denied")
            QCOMPARE(textMemorySql("SELECT raw_choice||':'||final_choice FROM thought_session"),QString("contact:reflect"));
        if (scenario=="missing" || scenario=="decline" || scenario=="forged")
            QCOMPARE(db.recentOpenWakeNotes().size(),1);
        else QVERIFY(db.recentOpenWakeNotes().isEmpty());
        if (inferred) QCOMPARE(textMemorySql("SELECT disposition FROM thought_session"),QString("open"));
        if (saved) QCOMPARE(db.openWakeInputs().size(),1);
        if (multi && saved) {
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link WHERE facet='matter:second'"),1);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link"),scenario=="multi_both"?2:1);
            QVERIFY(addReport(2));
            // Revision 2 supersedes clock alone. Only the two-facet note depends on it.
            QCOMPARE(db.openWakeInputs().size(),scenario=="multi_both"?0:1);
            QVERIFY(raw.exec("UPDATE matter_revision SET understanding='changed' WHERE matter='second'"));
            QVERIFY(db.openWakeInputs().isEmpty());
        }
        WakeObservation::detail::recorder().stop();
        QFile events(trace);
        QVERIFY(events.open(QIODevice::ReadOnly));
        const auto bytes=events.readAll();
        QVERIFY(!bytes.contains("private-thought") && !bytes.contains("synthetic-owner"));
        QCOMPARE(bytes.count("\"event\":\"append\""),saved?1:0);
        if (scenario=="multi_derived_without_prior" || scenario=="multi_inductive") QVERIFY(bytes.contains("invalid_basis"));
        QCOMPARE(bytes.contains("\"inferred_open\":true"),inferred);
        if (scenario=="multi_bare" || scenario=="missing_ref") QVERIFY(bytes.contains("source_not_bound"));
        if (scenario=="invalid") QVERIFY(bytes.contains("\"event\":\"rejected\""));
        if (scenario=="source_deleted") QVERIFY(raw.exec("DELETE FROM chat_history"));
        if (scenario=="correction") QVERIFY(addReport(2));
        if (scenario=="privacy") {
            QString error;
            QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",
                R"({"memory":{"long_term_memory_enabled":false}})",&error));
        }
        if (scenario=="source_deleted" || scenario=="correction" || scenario=="privacy")
            QVERIFY(db.openWakeInputs().isEmpty());
    }

    void thoughtRotation_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::addColumn<bool>("live");
        for (const QString &name : QStringList{"rotation","pause","open","correction","shared","depth","overscan","wrongRefs","missingRelation","changed","observed"}) {
            QTest::newRow(qPrintable(name))<<name<<false;
            if (QStringList{"pause","open","correction","shared"}.contains(name))
                QTest::newRow(qPrintable(name+"-provider"))<<name<<true;
        }
    }

    void thoughtRotation()
    {
        QFETCH(QString,scenario);
        QFETCH(bool,live);
        const auto key=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (live && (key.isEmpty() || url.isEmpty())) QSKIP("isolated provider opt-in");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto flag=qgetenv("MAKO_THOUGHT_SESSIONS");
        auto cleanup=qScopeGuard([&]{qputenv("MAKO_THOUGHT_SESSIONS",flag);});
        qputenv("MAKO_THOUGHT_SESSIONS","1");
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,30,0,100),{},120));
        const bool observed=scenario=="observed";
        const auto oldObs=qgetenv("MAKO_WAKE_OBSERVE"), oldPath=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        auto resetObservation=qScopeGuard([&]{
            if (observed) WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",oldObs);
            qputenv("MAKO_WAKE_OBSERVE_PATH",oldPath);
        });
        const auto trace=dir.filePath("rotation.jsonl");
        qputenv("MAKO_WAKE_OBSERVE_PATH",trace.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE",observed?"1":"0");
        const auto path=dir.filePath("rotation.db");
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        QJsonObject reply;
        serveCompletions(server,bodies,[&](int){
            return QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact));
        });
        const bool rotate=scenario=="rotation" || observed, depth=scenario=="depth";
        const int steps=rotate?10:depth?65:scenario=="pause"&&!live?5:2;
        const QString seed=scenario=="shared" ? QStringLiteral("记得好像分享过纸船作品，是否真的发出还要看回执。")
            : scenario=="correction" ? QStringLiteral("原先以为花盆放在窗台，后来发现记错了，位置暂时不确定。")
            : QStringLiteral("还没想好给小纸船画星星还是月亮。");
        QSet<int> seen;
        for(int n=0;n<steps;++n) {
            MemoryManager db(path);
            QVERIFY(db.ensureOpenWakeScheduled("owner",0));
            RawSqlConnection sql(path,"rotation");
            QVERIFY(sql.open());
            QVERIFY(sql.exec("UPDATE open_wake_state SET next_due_at=unixepoch()-1"));
            QVERIFY(sql.exec("UPDATE thought_review_log SET started_at=unixepoch()-120"));
            if (depth) QVERIFY(sql.exec("UPDATE thought_review_log SET started_at=unixepoch()-172800"));
            if (n==1 && (scenario=="correction" || scenario=="shared")) {
                RequestMeta meta;
                meta.channel=Channel::kPet; meta.sessionId=Channel::kDefaultSession;
                meta.subject="user"; meta.turnKind="reply"; meta.eventId=meta.runId="st2-event";
                meta.receivedAtUtc=QDateTime::currentDateTimeUtc();
                const QString report=scenario=="shared" ? QStringLiteral("纸船作品我已经收到了，谢谢。")
                                                      : QStringLiteral("更正，花盆现在在书架上。");
                const auto turn=db.recordInput(report,meta,true);
                QVERIFY(turn>0 && db.recordQuiet(turn,"close"));
                QVERIFY(sql.exec("INSERT INTO matter_revision(matter,version,source,topic,status,quote,kind,understanding) "
                    "SELECT 'fixture',1,id,'fixture','active',input,'self_report',input FROM cognitive_source WHERE event='st2-event'"));
                QVERIFY(sql.exec("UPDATE chat_history SET turn_state='handed_off',raw_reply='{}'"));
            }
            if (n==1 && scenario=="overscan") {
                // 33 newer leaves deliberately lack a committed matching run.
                QVERIFY(sql.exec("WITH RECURSIVE seq(x) AS (VALUES(2) UNION ALL SELECT x+1 FROM seq WHERE x<34) "
                    "INSERT INTO thought_session SELECT x,revision,owner_scope,wake_id,x,'invalid'||x,context_epoch,persona_revision,"
                    "boundary,process_kind,'masked',open_question,formation_mode,uncertainty,raw_choice,final_choice,"
                    "disposition,link_count,formed_at_utc,recorded_at_utc FROM thought_session,seq WHERE id=1"));
                QVERIFY(sql.exec("WITH RECURSIVE seq(x) AS (VALUES(2) UNION ALL SELECT x+1 FROM seq WHERE x<67) "
                    "INSERT INTO open_wake(scope_key,run_id,state,trigger_reason,created_at) "
                    "SELECT 'owner','history'||x,'committed','fixture',unixepoch() FROM seq"));
            }
            const auto preview=db.openWakeInputs();
            QCOMPARE(db.openWakeInputs(),preview);
            PrivateReview review(db);
            QSignalSpy requested(&review,&PrivateReview::requested);
            auto wake=review.wake(120,0,ConfigManager::instance().getOpenWakeConfig());
            QVERIFY2(wake.started,qPrintable(wake.reason));
            QCOMPARE(wake.kind,QString("open_wake"));
            const auto job=requested.first();
            const auto thread=job[2].toJsonObject();
            QCOMPARE(thread["recent_open_wake_notes"].toArray(),preview);
            const auto prev=preview.isEmpty()?QJsonObject{}:preview.last().toObject();
            const auto ref=prev["ref"].toString();
            const bool closed=scenario=="pause" && n==4;
            if (n && !closed) {
                QVERIFY(db.wakeThoughtStillVisible(prev));
                auto fake=prev;
                fake["note"]="forged";
                QVERIFY(!db.wakeThoughtStillVisible(fake));
            }
            if (rotate && n>=3) {
                const int selected=ref.section('/',1).section(':',0,0).toInt();
                QCOMPARE(selected,n%2==0 ? 3 : 3-(n/2)%3);
                if (n<9) seen.insert(selected);
            }
            if (n && scenario=="changed") {
                QVERIFY(sql.exec("DELETE FROM open_wake WHERE id=1"));
                QVERIFY(!db.wakeThoughtStillVisible(prev));
            }
            reply=openWakeProposal({},"reflect","ignored");
            QJsonObject spec{{"retain",true},{"process_kind","intent"},{"formation_mode","hypothesis"},
                {"uncertain",true},{"refs",QJsonArray{}},{"disposition","open"}};
            if (!n || (rotate && n<3)) {
                if ((rotate && n==1) || scenario=="pause") spec["disposition"]="paused";
                reply["note"]=rotate?QString("seed-%1").arg(n+1):seed;
                reply["thought"]=spec;
            } else if (depth || scenario=="wrongRefs" || scenario=="missingRelation" || (rotate && n==9) || (scenario=="pause" && (n==2 || n==3))) {
                if (scenario=="wrongRefs") spec["refs"]=QJsonArray{ref};
                if (rotate || (n==2 && !depth)) QCOMPARE(prev["disposition"].toString(),QString("paused"));
                const bool close=scenario=="pause" && n==3;
                spec["previous"]=ref;
                spec["formation_mode"]="derived";
                spec["reason"]="new idea";
                if (scenario!="missingRelation") spec["relation"]=close?"close":"continue";
                spec["disposition"]=close?"closed":"continue";
                reply["note"]=QString("revision-%1").arg(n);
                reply["thought"]=spec;
            }
            const bool real=live && n==1;
            LLMService model(real?key:QString("test"),nullptr,real?QUrl(url):
                QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
            model.setMemoryManager(&db);
            model.setCognitiveContextActualEnabled(true);
            QSignalSpy finished(&model,&LLMService::privateReviewFinished);
            model.requestPrivateReview(job[0].toLongLong(),job[1].toInt(),thread);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,real?60000:8000);
            if (!real) {
                QCOMPARE(bodies.size(),n+1);
                QVERIFY(!bodies.last().contains("masked"));
                QVERIFY(bodies.last().contains("前序短记只填 previous"));
                QVERIFY(bodies.last().contains("必须同时写全 previous、relation、reason"));
                if (n && scenario=="correction") QVERIFY(bodies.last().contains("更正，花盆现在在书架上"));
                if (n && scenario=="shared") QVERIFY(bodies.last().contains("纸船作品我已经收到了"));
                if (closed) QVERIFY(!bodies.last().contains("revision-"));
                if (n && scenario=="changed") {
                    QVERIFY(!bodies.last().contains(ref.toUtf8()));
                    QVERIFY(!bodies.last().contains(seed.toUtf8()));
                } else if (n && !closed) {
                    QVERIFY(bodies.last().contains(ref.toUtf8()));
                    QVERIFY(bodies.last().contains(prev["note"].toString().toUtf8()));
                }
            }
            const auto result=finished.first();
            QVERIFY(result[3].toString().isEmpty());
            review.receive(job[0].toLongLong(),job[1].toInt(),result[2].toJsonObject(),{});
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),
                     n+1+(scenario=="overscan" && n?66:0)-(scenario=="changed" && n?1:0));
            if (real) {
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM cognitive_audit WHERE kind='thought_read'"),1);
                const auto draft=result[2].toJsonObject()["_thought_draft"].toObject();
                const auto specOut=draft["spec"].toObject();
                const bool requestedRetention=draft.contains("spec");
                const bool referenced=!specOut["previous"].toString().isEmpty();
                qInfo()<<"S2A_PROVIDER"<<scenario<<result[2].toJsonObject()["decision"].toString()
                       <<"retainAttempt"<<requestedRetention<<"previous"<<referenced
                       <<"process"<<specOut["process_kind"].toString()<<"mode"<<specOut["formation_mode"].toString()
                       <<"relation"<<specOut["relation"].toString()<<"state"<<specOut["disposition"].toString()
                       <<"refs"<<specOut["refs"].toArray().size()<<"reasonLen"<<specOut["reason"].toString().size()
                       <<"sessions"<<scalarMemorySql("SELECT count(*) FROM thought_session")
                       <<"uses"<<scalarMemorySql("SELECT count(*) FROM cognitive_audit WHERE kind='thought_use'");
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),requestedRetention?2:1);
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link WHERE kind='thought_session'"),referenced?1:0);
            }
            if ((scenario=="wrongRefs" || scenario=="missingRelation") && n) {
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),1);
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link"),0);
            }
            if (depth) QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),qMin(n+1,64));
            if (rotate && n==9) {
                QCOMPARE(seen.size(),3);
                QVERIFY(!db.wakeThoughtStillVisible(prev));
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link WHERE source_id=2 AND relation='continue'"),1);
            }
            if (closed) {
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link"),2);
                QVERIFY(!bodies.last().contains(seed.toUtf8()));
            }
        }
        if (observed) {
            WakeObservation::detail::recorder().stop();
            QFile f(trace);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const auto data=f.readAll();
            QVERIFY(!data.contains("seed-"));
            QCOMPARE(data.count("\"event\":\"request_bound\""),9);
        }
    }

    void thoughtAcrossRestart_data()
    {
        QTest::addColumn<bool>("observe");
        QTest::newRow("off") << false;
        QTest::newRow("on") << true;
        QTest::newRow("revoked") << false;
        QTest::newRow("real") << false;
    }

    void thoughtAcrossRestart()
    {
        QFETCH(bool,observe);
        const bool real=QByteArray(QTest::currentDataTag())=="real";
        const bool revoke=QByteArray(QTest::currentDataTag())=="revoked";
        const auto key=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (real && (key.isEmpty() || url.isEmpty())) QSKIP("isolated real model opt-in");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto flag=qgetenv("MAKO_THOUGHT_SESSIONS"), obs=qgetenv("MAKO_WAKE_OBSERVE");
        const auto dest=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        auto cleanup=qScopeGuard([&]{
            if (observe) WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE_PATH",dest);
            qputenv("MAKO_WAKE_OBSERVE",obs);
            qputenv("MAKO_THOUGHT_SESSIONS",flag);
        });
        const auto observation=dir.filePath("test.jsonl");
        qputenv("MAKO_WAKE_OBSERVE_PATH",observation.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE",observe?"1":"0");
        qputenv("MAKO_THOUGHT_SESSIONS","1");
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true,30,0,100),{},40));
        const auto path=dir.filePath("continuity.db");
        const auto question=QStringLiteral("synthetic-unresolved-731");
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        QJsonObject reply;
        serveCompletions(server,bodies,[&](int) {
            return QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact));
        });
        for (int step=0;step<((real||revoke)?2:7);++step) {
            MemoryManager db(path);
            QVERIFY(db.thoughtSessionsEnabled());
            QVERIFY(db.ensureOpenWakeScheduled("owner",0));
            RawSqlConnection raw(path,"step");
            QVERIFY(raw.open());
            QVERIFY(raw.exec("UPDATE open_wake_state SET next_due_at=unixepoch()-1"));
            QVERIFY(raw.exec("UPDATE thought_review_log SET started_at=unixepoch()-120"));
            PrivateReview review(db);
            QSignalSpy requested(&review,&PrivateReview::requested);
            auto wake=review.wake(40,0,ConfigManager::instance().getOpenWakeConfig());
            QVERIFY2(wake.started,qPrintable(wake.reason));
            QCOMPARE(wake.kind,QString("open_wake"));
            auto job=requested.first();
            const auto thread=job[2].toJsonObject();
            const auto notes=thread["recent_open_wake_notes"].toArray();
            QVERIFY(notes.size()<=2);
            reply=openWakeProposal({}, "reflect",QString("ordinary-%1").arg(step));
            QJsonObject thought{{"retain",true},{"formation_mode","hypothesis"},{"uncertain",true},
                {"refs",QJsonArray{}},{"process_kind","intent"},{"disposition","open"},{"open_question",question}};
            if (step==0) {
                reply["note"]="private-seed-731";
                reply["thought"]=thought;
            } else if (step==4 || step==5) {
                const auto previous=notes.last().toObject()["ref"].toString();
                QCOMPARE(previous,QString("thought_session/%1:1").arg(step-3));
                thought["previous"]=previous;
                thought["formation_mode"]="derived";
                thought["relation"]=step==4?"correct":"close";
                thought["reason"]="new interpretation";
                if (observe) thought["disposition"]=step==4?"continue":"closed";
                else thought.remove("disposition"); // derive it from correct / close

                reply["note"]=step==4?"revised-731":"closed-731";
                reply["thought"]=thought;
            }
            const bool live=real && step==1;
            if (step==1 && revoke) qputenv("MAKO_THOUGHT_SESSIONS","0");
            if (step==2) reply["note"]="echo-731";
            LLMService model(live?key:QString("test"),nullptr,live?QUrl(url):QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
            model.setMemoryManager(&db);
            model.setCognitiveContextActualEnabled(true);
            QSignalSpy finished(&model,&LLMService::privateReviewFinished);
            model.requestPrivateReview(job[0].toLongLong(),job[1].toInt(),thread);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,(live?45000:8000));
            if (live) {
                const auto answer=finished.first();
                QVERIFY(answer[3].toString().isEmpty());
                review.receive(job[0].toLongLong(),job[1].toInt(),answer[2].toJsonObject(),{});
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM cognitive_audit WHERE kind='thought_read'"),1);
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),2);
                QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
                qInfo()<<"STAGE1_PROVIDER sessions"<<scalarMemorySql("SELECT count(*) FROM thought_session");
                continue;
            }
            QCOMPARE(bodies.size(),step+1);
            const auto body=bodies.last();
            if (revoke && step==1) {
                QVERIFY(!body.contains("-731"));
                QVERIFY(!body.contains("可选私人短记"));
                continue;
            }
            QVERIFY(body.contains("可选私人短记"));
            QCOMPARE(body.contains("private-seed-731"),step>0 && step<=4);
            QCOMPARE(body.contains("revised-731"),step==5);
            QCOMPARE(body.contains(question.toUtf8()),step>=1 && step<=5);
            const auto result=finished.first();
            QVERIFY(result[3].toString().isEmpty());
            review.receive(job[0].toLongLong(),job[1].toInt(),result[2].toJsonObject(),{});
            review.receive(job[0].toLongLong(),job[1].toInt(),result[2].toJsonObject(),{});
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),step+1);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),step<4?1:step==4?2:3);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_link"),step<4?0:step==4?1:2);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM cognitive_audit WHERE kind='thought_use'"),step<4?0:step==4?1:2);
            QVERIFY(!QJsonDocument(db.recentOpenWakeNotes(20)).toJson().contains("-731"));
            if (step==0) {
                QVERIFY(!raw.exec("UPDATE thought_session SET note='changed'"));
                qputenv("MAKO_THOUGHT_SESSIONS","0");
                QVERIFY(db.openWakeInputs().isEmpty());
                qputenv("MAKO_THOUGHT_SESSIONS","1");
            }
        }
        if (observe) {
            WakeObservation::detail::recorder().stop();
            QFile file(observation);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto data=file.readAll();
            QVERIFY(!data.contains("-731"));
            QCOMPARE(data.count("\"phase\":\"request\""),7);
            int reads=0, writes=0;
            for (const auto &line:data.split('\n')) {
                if (line.isEmpty()) continue;
                const auto item=QJsonDocument::fromJson(line).object();
                QVERIFY(!item.isEmpty());
                if (item["phase"]!="thought") continue;
                const auto id=item["wake_id"].toInteger();
                QCOMPARE(item["trace_id"].toString(),QString("wake:%1:1").arg(id));
                if (item["event"]=="request_bound") {
                    ++reads;
                    QVERIFY(!item["response_id"].toString().isEmpty());
                    QCOMPARE(item["session_id"].toInteger(),id==6?2:1);
                } else {
                    QCOMPARE(item["event"].toString(),QString("append"));
                    QCOMPARE(item["session_id"].toInteger(),++writes);
                    if (writes>1) {
                        QCOMPARE(item["previous_session_id"].toInteger(),writes-1);
                        QCOMPARE(item["relation"].toString(),writes==2?QString("correct"):QString("close"));
                    }
                }
            }
            QCOMPARE(reads,5);
            QCOMPARE(writes,3);
        } else QVERIFY(!QFile::exists(observation));
    }

    void openWakeReflectRecordReadableNextRound()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3)));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("openwake-reflect.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QString(R"({"schema_version":1,"decision":"reflect",)"
                          R"("note":"今晚的雨声让我想起窗台",)"
                          R"("next_wake":{"mode":"after","after_minutes":10}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        CognitiveCoordinator coordinator(db, model, nullptr);
        coordinator.reviewIfDue();
        QTRY_VERIFY_WITH_TIMEOUT(
            db.openWakeState().value(QStringLiteral("last_outcome")).toString()
                == QStringLiteral("reflect"), 8000);

        const auto notes = db.recentOpenWakeNotes(2);
        QCOMPARE(notes.size(), 1);
        const auto note = notes.first().toObject();
        QCOMPARE(note.value(QStringLiteral("note")).toString(),
                 QStringLiteral("今晚的雨声让我想起窗台"));
        QCOMPARE(note.value(QStringLiteral("decision")).toString(), QStringLiteral("reflect"));
        QVERIFY(note.value(QStringLiteral("ref")).toString().startsWith(QStringLiteral("wake/")));
        // 不是用户陈述：没有用户行 / 主动消息 / outbox。
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM chat_history WHERE turn_kind='proactive'")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        const qint64 nextDue =
            scalarMemorySql(QStringLiteral("SELECT next_due_at FROM open_wake_state WHERE scope_key='owner'"));
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        QVERIFY2(nextDue - now >= 550 && nextDue - now <= 650,
                 qPrintable(QString::number(nextDue - now)));
        // 下一轮（due 未来）不领取、不调模型。
        coordinator.reviewIfDue();
        QTest::qWait(100);
        QCOMPARE(bodies.size(), 1);
        QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                 QStringLiteral("reflect"));
    }

    // 3) disabled / daily_limit=0 / 独立每日上限 / 低预算取整：都不产生模型调用或越界领取。
    void openWakeDisabledAndBudget()
    {
        OpenWakeConfigGuard config;
        // (1) enabled=false：协调器不创建唤醒、不调用模型（即使调度行已到期）。
        QVERIFY(config.write(openWakeTestJson(false, 12, 3)));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("openwake-disabled.db"));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> bodies;
            serveCompletions(server, bodies, [](int) { return QStringLiteral("{}"); });
            LLMService model(QStringLiteral("test"), nullptr,
                             QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
            model.setMemoryManager(&db);
            CognitiveCoordinator coordinator(db, model, nullptr);
            coordinator.reviewIfDue();
            QTest::qWait(100);
            QCOMPARE(bodies.size(), 0);
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM open_wake")), qint64(0));
        }
        // (2) daily_limit=0：所有后台认知停止，OpenWake 到期也不领取。
        QVERIFY(config.write(openWakeTestJson(true, 12, 3), {}, 0));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("openwake-daily-zero.db"));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QList<QByteArray> bodies;
            serveCompletions(server, bodies, [](int) { return QStringLiteral("{}"); });
            LLMService model(QStringLiteral("test"), nullptr,
                             QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
            model.setMemoryManager(&db);
            CognitiveCoordinator coordinator(db, model, nullptr);
            coordinator.reviewIfDue();
            QTest::qWait(100);
            QCOMPARE(bodies.size(), 0);
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM open_wake")), qint64(0));
        }
        // (3) maxPerDay=1：第二次到期后按独立预算被挡住，不调模型。
        QVERIFY(config.write(openWakeTestJson(true, 1, 3)));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("openwake-max-per-day.db"));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            PrivateReview review(db);
            QSignalSpy requested(&review, &PrivateReview::requested);
            const auto openWake = ConfigManager::instance().getOpenWakeConfig();
            QCOMPARE(openWake.maxPerDay, 1);
            auto wake = review.wake(12, 60, openWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("open_wake"));
            const auto context = requested.last().at(2).toJsonObject();
            review.receive(requested.last().at(0).toLongLong(),
                           requested.last().at(1).toInt(),
                           openWakeProposal(context.value(QStringLiteral("origin")).toObject(),
                                            QStringLiteral("rest")), {});
            QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                     QStringLiteral("rest"));
            QVERIFY(rewindOpenWakeClock());
            const auto blocked = review.wake(12, 60, openWake);
            QVERIFY(!blocked.started);
            QCOMPARE(blocked.kind, QStringLiteral("open_wake"));
            QCOMPARE(blocked.reason, QStringLiteral("budget"));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM open_wake")), qint64(1));
        }
        // (4) 低预算取整至少 1：dailyLimit=1 且共享预算 1% 时仍能领取一次。
        QVERIFY(config.write(openWakeTestJson(true, 12, 3, 1)));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("openwake-low-budget.db"));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            PrivateReview review(db);
            const auto openWake = ConfigManager::instance().getOpenWakeConfig();
            const auto wake = review.wake(1, 60, openWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        }
    }

    // 4) R12-2b：allow_contact=false 时模型给出 contact 不发送，但也不把内部唤醒当失败；
    //    只记录 contact_rejected reason=allow_contact_disabled 并按内部记录（reflect）提交。
    //    旧 activity 外部动作键仍按 schema 违规扣除。
    void openWakeRejectsContactOrActivity()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3)));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("openwake-reject.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        QSignalSpy contactSpy(&review, &PrivateReview::contactProposed);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();

        auto wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        auto context = requested.last().at(2).toJsonObject();
        auto origin = context.value(QStringLiteral("origin")).toObject();
        QCOMPARE(context.value(QStringLiteral("allow_contact")).toBool(), false);
        auto proposal = openWakeProposal(origin, QStringLiteral("reflect"),
                                         QStringLiteral("想继续写下去"), 20);
        proposal.insert(QStringLiteral("contact"),
                        QJsonObject{{QStringLiteral("timing"), QStringLiteral("now")},
                                    {QStringLiteral("message"), QStringLiteral("在吗")}});
        MessageCapture capture;
        review.receive(requested.last().at(0).toLongLong(),
                       requested.last().at(1).toInt(), proposal, {});
        QCOMPARE(contactSpy.size(), 0);
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM open_wake WHERE state='committed'")), qint64(1));
        QCOMPARE(textMemorySql(QStringLiteral("SELECT decision FROM open_wake ORDER BY id DESC LIMIT 1")),
                 QStringLiteral("reflect"));
        // 合法内部决策不是认知失败：不写 review_failure，且日志明确 contact_rejected。
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM review_failure WHERE source_kind='open_wake'")), qint64(0));
        bool rejectedLogged = false;
        for (const auto &line : capture.lines())
            if (line.message.contains(QStringLiteral("[OpenWake] contact_rejected"))
                && line.message.contains(QStringLiteral("allow_contact_disabled")))
                rejectedLogged = true;
        QVERIFY(rejectedLogged);

        // 第二次：旧 activity 字段仍属越界 schema，计一次失败且不提交。
        QVERIFY(rewindOpenWakeClock());
        wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        context = requested.last().at(2).toJsonObject();
        origin = context.value(QStringLiteral("origin")).toObject();
        proposal = openWakeProposal(origin, QStringLiteral("rest"));
        proposal.insert(QStringLiteral("activity"),
                        QJsonObject{{QStringLiteral("goal"), QStringLiteral("写点什么")}});
        review.receive(requested.last().at(0).toLongLong(),
                       requested.last().at(1).toInt(), proposal, {});
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM open_wake WHERE state='committed'")), qint64(1));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM review_failure WHERE source_kind='open_wake'")), qint64(1));
    }

    // R12-2b：allow_contact=true 时，OpenWake contact 必须先经服务端确定性核验 + 恰好一次
    // semantic verifier（coverage+entailment）通过，再 persist→proposed→verified→commit；
    // 提交只入 Outbox（不直接发送），wake 决策=contact，更不伪造 reflection/chat 行。
    void openWakeContactVerifiedAndCommitted_data()
    {
        QTest::addColumn<QString>("outcome");
        QTest::addColumn<bool>("observe");
        for (const auto *name : {"accepted", "rejected", "corrected-before-send"}) {
            QTest::newRow(name) << QString::fromLatin1(name) << false;
            QTest::newRow((QByteArray(name)+"-observed").constData()) << QString::fromLatin1(name) << true;
        }
        QTest::newRow("accepted-thought-insert-fault") << QString("accepted") << false;
    }

    void openWakeContactVerifiedAndCommitted()
    {
        const bool fault=QByteArray(QTest::currentDataTag())=="accepted-thought-insert-fault";
        const auto previousThought=qgetenv("MAKO_THOUGHT_SESSIONS");
        auto resetThought=qScopeGuard([&]{ qputenv("MAKO_THOUGHT_SESSIONS",previousThought); });
        if (fault) qputenv("MAKO_THOUGHT_SESSIONS","1");
        QFETCH(QString, outcome);
        QFETCH(bool, observe);
        QTemporaryDir observationDir;
        QVERIFY(observationDir.isValid());
        const auto fileName=observationDir.filePath("contact.jsonl");
        const auto flag=qgetenv("MAKO_WAKE_OBSERVE");
        const auto previous=qgetenv("MAKO_WAKE_OBSERVE_PATH");
        qputenv("MAKO_WAKE_OBSERVE_PATH",fileName.toUtf8());
        qputenv("MAKO_WAKE_OBSERVE",observe?"1":"0");
        auto cleanup=qScopeGuard([&] {
            if (observe) WakeObservation::detail::recorder().stop();
            qputenv("MAKO_WAKE_OBSERVE",flag);
            qputenv("MAKO_WAKE_OBSERVE_PATH",previous);
        });
        auto checkObservation=[&] {
            if (!observe) { QVERIFY(!QFile::exists(fileName)); return; }
            WakeObservation::detail::recorder().stop();
            QFile file(fileName);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto data=file.readAll();
            QCOMPARE(data.count("\"phase\":\"action\""),1);
            QVERIFY(data.contains("\"decision_final\":\"contact\""));
            QCOMPARE(data.contains("\"state\":\"handed_off\""),outcome=="accepted");
        };
        OpenWakeConfigGuard config;
        auto openWakeConfig = openWakeTestJson(true, 12, 3);
        openWakeConfig.insert(QStringLiteral("allow_contact"), true);
        QVERIFY(config.write(
            openWakeConfig,
            QJsonObject{{QStringLiteral("enabled"), true},
                        {QStringLiteral("private_writing"), false},
                        {QStringLiteral("cooldown_seconds"), 0},
                        {QStringLiteral("quiet_hours"),
                         QJsonObject{{QStringLiteral("start"), QStringLiteral("00:00")},
                                     {QStringLiteral("end"), QStringLiteral("00:00")}}},
                        {QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                                                {QStringLiteral("session_id"),
                                                 Channel::kDefaultSession}}}},
                        {QStringLiteral("contact_daily_limit"), 3}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("openwake-contact.db");
        MemoryManager db(path);
        if (fault) {
            QVERIFY(db.thoughtSessionsEnabled());
            QVERIFY(execMemorySql("CREATE TRIGGER thought_fault BEFORE INSERT ON thought_session "
                                  "BEGIN SELECT RAISE(ABORT,'test'); END"));
        }
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(server, bodies, [&](int round) -> QString {
            Q_UNUSED(round);
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】")) {
                ++verifierCalls;
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("entailed"),
                                      QStringLiteral("pure_self_desire"));
            }
            return QStringLiteral(R"({"schema_version":1,"decision":"contact","note":"想问候一下",)")
                + (fault ? QStringLiteral(R"("thought":{"retain":true,"formation_mode":"hypothesis","uncertain":true,"refs":[],"process_kind":"intent","disposition":"open"},)") : QString())
                + QStringLiteral(
                R"("next_wake":{"mode":"after","after_minutes":30},)"
                R"("contact":{"reason":"突然想到你","topic":"问候主人今天的状态",)"
                R"("motivation":{"type":"self_desire","summary":"想问候主人"},)"
                R"("claims":[],"core_claim_ids":[]}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);

        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        const auto wake = review.wake(12, 60, openWake);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        const qlonglong wakeId = requested.last().at(0).toLongLong();
        const int wakeVersion = requested.last().at(1).toInt();
        const auto context = requested.last().at(2).toJsonObject();
        QCOMPARE(context.value(QStringLiteral("allow_contact")).toBool(), true);
        model.requestPrivateReview(wakeId, wakeVersion, context);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        QCOMPARE(proposal.value(QStringLiteral("decision")).toString(), QStringLiteral("contact"));
        QVERIFY(!bodies.first().contains(QStringLiteral("没有 contact 能力").toUtf8()));
        QVERIFY(bodies.first().contains("allow_contact=true"));
        QVERIFY(bodies.size() >= 2);
        QVERIFY(bodies.at(1).contains(QString::fromUtf8("【主动交谈表达】").toUtf8()));
        QVERIFY(bodies.at(1).contains(QString::fromUtf8("问候主人今天的状态").toUtf8()));
        QCOMPARE(verifierCalls, 1);
        // R12-2c-1：action 核验请求带 request_id/来源身份/payload_digest，终态结果回带同一 id。
        QJsonObject actionVerifierInput;
        for (const auto &body : bodies)
            if (body.contains("【语义核验】")) actionVerifierInput = verifierUserInput(body);
        QVERIFY(!actionVerifierInput.value(QStringLiteral("request_id")).toString().isEmpty());
        QCOMPARE(actionVerifierInput.value(QStringLiteral("action_key")).toString(),
                 QStringLiteral("wake:%1:%2:contact").arg(wakeId).arg(wakeVersion));
        QCOMPARE(actionVerifierInput.value(QStringLiteral("origin_ref")).toString(),
                 QStringLiteral("wake/%1").arg(wakeId));
        QCOMPARE(actionVerifierInput.value(QStringLiteral("origin_version")).toInt(), wakeVersion);
        QVERIFY(!actionVerifierInput.value(QStringLiteral("run_id")).toString().isEmpty());
        QCOMPARE(actionVerifierInput.value(QStringLiteral("payload_digest")).toString().size(), 16);
        const auto action = proposal.value(QStringLiteral("_action")).toObject();
        QCOMPARE(action.value(QStringLiteral("request_id")).toString(),
                 actionVerifierInput.value(QStringLiteral("request_id")).toString());
        QCOMPARE(action.value(QStringLiteral("state")).toString(), QStringLiteral("verified"));
        QCOMPARE(action.value(QStringLiteral("action_key")).toString(),
                 QStringLiteral("wake:%1:%2:contact").arg(wakeId).arg(wakeVersion));
        QCOMPARE(action.value(QStringLiteral("semantic_status")).toString(),
                 QStringLiteral("entailed_coverage"));
        // R12-2c-final-1（V05）：verified 计划必须携带服务端 VerificationBinding，且与本次
        // verifier 输入/来源/target/fence 完全一致；持久化层以它证明"核验的就是这份内容"。
        {
            VerificationBinding binding;
            QString bindingError;
            QVERIFY2(VerificationBinding::fromJson(
                         action.value(QStringLiteral("verification_binding")).toObject(),
                         &binding, &bindingError),
                     qPrintable(bindingError));
            QCOMPARE(binding.state, QStringLiteral("verified"));
            QCOMPARE(binding.semanticStatus, QStringLiteral("entailed_coverage"));
            QCOMPARE(binding.requestId,
                     actionVerifierInput.value(QStringLiteral("request_id")).toString());
            QCOMPARE(binding.actionKey,
                     QStringLiteral("wake:%1:%2:contact").arg(wakeId).arg(wakeVersion));
            QCOMPARE(binding.kind, QStringLiteral("contact"));
            QCOMPARE(binding.originKind, QStringLiteral("wake"));
            QCOMPARE(binding.originRef, QStringLiteral("wake/%1").arg(wakeId));
            QCOMPARE(binding.originId, wakeId);
            QCOMPARE(binding.originVersion, wakeVersion);
            QCOMPARE(binding.payloadDigest,
                     actionVerifierInput.value(QStringLiteral("payload_digest")).toString());
            QCOMPARE(binding.claimsDigest,
                     ActionPolicy::canonicalProposalClaimsDigest(QJsonArray{}));
            QCOMPARE(binding.targetChannel, QString(Channel::kPet));
            QCOMPARE(binding.targetSession, QString(Channel::kDefaultSession));
            // evidence digest 可用服务端唯一选择函数从权威内容重算（claims=[] → sources=[]）。
            {
                ActionPolicy policy(&db);
                const QJsonArray sources = policy.claimSources(
                    binding.targetChannel, binding.targetSession, 0,
                    ActionPolicy::factualClaimsForVerification(QJsonArray{}));
                QCOMPARE(binding.evidenceDigest,
                         ActionPolicy::canonicalEvidenceDigest(QJsonArray{}, sources));
            }
            QCOMPARE(binding.actionContextEpoch, db.actionContextEpoch());
            QCOMPARE(binding.verifierInputDigest.size(), 16);
            QVERIFY(ActionOrigin::isValidActionKeyFormat(binding.actionKey));
        }
        // 输出协议已提供 historical_fact 类型（旧协议只有 reported_fact，导致历史回忆被
        // 当成"新证据"而 stale_ref）；内部唤醒提示词同时明确历史事实不要求新证据。
        QVERIFY(QString::fromUtf8(bodies.at(0)).contains(QStringLiteral("historical_fact")));
        QVERIFY(QString::fromUtf8(bodies.at(0)).contains(QStringLiteral("主人过去说过的话属于历史事实")));

        // PrivateReview 接线：persist → proposed→verified → commit（只入 Outbox）。
        review.receive(wakeId, wakeVersion, proposal, {});
        if (fault) {
            QVERIFY(proposal["_thought_draft"].isObject());
            review.receive(wakeId,wakeVersion,proposal,{});
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM thought_session"),0);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM open_wake WHERE state='committed'"),1);
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM review_failure"),0);
        }
        const QString actionKey = QStringLiteral("wake:%1:%2:contact").arg(wakeId).arg(wakeVersion);
        QCOMPARE(textMemorySql(QStringLiteral("SELECT state FROM action_proposal WHERE action_key='")
                                   + actionKey + QStringLiteral("'")),
                 QStringLiteral("committed"));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM cognitive_action")), qint64(1));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(1));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM delivery_ledger WHERE kind='contact'")), qint64(1));
        // R12-2c-2：提案落库的 verified 内容指纹 / verifier request_id 必须与本次核验输入
        // 完全一致（ActionPolicy::canonicalProposalPayloadDigest 与 LLMService 的
        // verifierPayloadDigest 同一规范化算法）；提交/发送前都以此复核。
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT verified_payload_hash FROM action_proposal WHERE action_key='")
                     + actionKey + QStringLiteral("'")),
                 actionVerifierInput.value(QStringLiteral("payload_digest")).toString());
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT verified_request_id FROM action_proposal WHERE action_key='")
                     + actionKey + QStringLiteral("'")),
                 actionVerifierInput.value(QStringLiteral("request_id")).toString());
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT history_projected FROM action_proposal WHERE action_key='")
                     + actionKey + QStringLiteral("'")),
                 QStringLiteral("0"));
        QCOMPARE(textMemorySql(QStringLiteral("SELECT decision FROM open_wake WHERE id=")
                                   + QString::number(wakeId)),
                 QStringLiteral("contact"));
        // 新来源 contact 不写 legacy 域行，也不伪造聊天历史（尚未发送）。
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM reflection_contact")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history")), qint64(0));

        // 唯一发送者语义：outbox 领取/结算与回执回写都由既有路径完成。
        if (outcome == "corrected-before-send") {
            const auto job = db.claimOutbox(QStringLiteral("test"), 60);
            QCOMPARE(job.value(QStringLiteral("action_key")).toString(), actionKey);
            RequestMeta correction;
            correction.subject = "user";
            correction.channel = Channel::kPet;
            correction.sessionId = Channel::kDefaultSession;
            correction.eventId = correction.runId = "wake-contact-correction";
            QVERIFY(db.recordInput(QStringLiteral("先不用联系我，计划已经取消。"), correction, true) > 0);
            const auto fence = db.validateOutboxActionBeforeSend(actionKey);
            QVERIFY(!fence.value("ok").toBool());
            QCOMPARE(fence.value("reason").toString(), QStringLiteral("context_epoch_changed"));
            QVERIFY(db.cancelOutboxAction(actionKey, fence.value("reason").toString()));
            QVERIFY(db.claimOutbox("test-again", 60).isEmpty());
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM chat_history WHERE turn_kind='proactive'"), qint64(0));
            checkObservation();
            return;
        }
        int sends = 0;
        QString sentText;
        ActionOutboxDispatcher dispatcher(&db);
        dispatcher.setSender([&](const Utterance &utterance) {
            ++sends;
            sentText = utterance.text;
            return outcome == "accepted";
        });
        connect(&dispatcher, &ActionOutboxDispatcher::actionSettled, &dispatcher,
                [&](const QString &key, const QString &result) {
            QVERIFY(db.recordActionReceipt(key, result));
        });
        dispatcher.pollOnce();
        QCOMPARE(sends, 1);
        checkObservation();
        if (outcome == "rejected") {
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM chat_history WHERE turn_kind='proactive'"), qint64(0));
            return;
        }
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT last_outcome FROM open_wake_state WHERE scope_key='owner'")),
                 QStringLiteral("contact_handed_off"));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM chat_history WHERE turn_kind='proactive'"), qint64(1));
        dispatcher.pollOnce();
        QCOMPARE(sends, 1);
        RequestMeta viewer;
        viewer.subject = "user";
        viewer.channel = Channel::kPet;
        viewer.sessionId = Channel::kDefaultSession;
        const auto requestsBefore = bodies.size();
        model.askDeepSeek(QStringLiteral("你刚才说了什么？"),
                          db.getHistoryTurn(10, viewer.channel, viewer.sessionId, 0), viewer);
        QTRY_VERIFY_WITH_TIMEOUT(bodies.size() > requestsBefore, 8000);
        QVERIFY(!sentText.isEmpty());
        QVERIFY(bodies.at(requestsBefore).contains(sentText.toUtf8()));
    }

    void realActionAcceptance_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::newRow("A-contact") << QStringLiteral("contact");
        QTest::newRow("B-quiet") << QStringLiteral("quiet");
        QTest::newRow("D-share") << QStringLiteral("share");
    }

    void realActionAcceptance()
    {
        setDebugFullLogsEnabled(
            qEnvironmentVariableIsSet("MAKO_C3_DEBUG_EXPRESSION"));
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (key.isEmpty() || url.isEmpty()) QSKIP("Opt-in real model acceptance.");
        QFETCH(QString, scenario);
        const bool share = scenario == QStringLiteral("share");
        const bool quiet = scenario == QStringLiteral("quiet");
        OpenWakeConfigGuard config;
        auto options = openWakeTestJson(!share, 12, 0);
        options.insert("allow_contact", true);
        QVERIFY(config.write(options, QJsonObject{
            {"enabled", true}, {"private_writing", share}, {"contact_daily_limit", 0},
            {"quiet_hours", QJsonObject{{"start", "00:00"}, {"end", "00:00"}}},
            {"targets", QJsonArray{QJsonObject{{"channel", Channel::kPet},
                                             {"session_id", Channel::kDefaultSession}}}}}));
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        MemoryManager db(temp.filePath(QStringLiteral("real-action.db")));
        QString ref;
        if (share) {
            const auto activity = db.createActivity(
                QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
                QStringLiteral("写一则两句的雨声故事。我想写完后给主人看。"),
                QStringLiteral("现在完成正文，留下一句分享意愿。"),
                QStringLiteral("foreground"), QStringLiteral("chat/1"),
                QStringLiteral("real-activity-acceptance"));
            ref = activity.value("ref").toString();
            QVERIFY(!ref.isEmpty());
            QVERIFY(execMemorySql(QStringLiteral("UPDATE internal_activity SET review_after=unixepoch()-1")));
        } else {
            if (!quiet) {
                RequestMeta owner;
                owner.subject = QStringLiteral("user");
                owner.eventId = owner.runId = QStringLiteral("isolated-open-wake-history");
                const auto turn = db.recordInput(
                    QStringLiteral("我今天还醒着，正想聊点轻松的。"
                                   "你有突然想聊的事，随时可以来找我。"), owner, true);
                QVERIFY(turn > 0);
                QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
            }
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        }
        PrivateReview review(db);
        LLMService model(key, nullptr, QUrl(url));
        model.setMemoryManager(&db);
        QObject::connect(&review, &PrivateReview::internalShareProposalReady,
                         &model, &LLMService::requestActionProposalVerification);
        QObject::connect(&model, &LLMService::actionProposalVerificationFinished,
                         &review, &PrivateReview::receiveShareProposalResult);
        QObject::connect(&review, &PrivateReview::proactiveExpressionRequested,
                         &model, [&model](const QJsonObject &intent) {
            model.requestProactiveExpression(intent);
        });
        QObject::connect(&model, &LLMService::proactiveExpressionFinished,
                         &review, &PrivateReview::receiveProactiveExpressionResult);
        QSignalSpy requested(&review, &PrivateReview::requested);
        QSignalSpy completed(&model, &LLMService::privateReviewFinished);
        const auto wake = review.wake(12, 60, ConfigManager::instance().getOpenWakeConfig());
        QVERIFY2(wake.started, qPrintable(wake.reason));
        QCOMPARE(wake.kind, share ? QStringLiteral("activity") : QStringLiteral("open_wake"));
        const auto job = requested.first();
        auto context = job.at(2).toJsonObject();
        if (!share && !quiet) {
            context.insert("recent_open_wake_notes", QJsonArray{QJsonObject{
                {"note", QStringLiteral("突然想到一个有趣的小话题，想问主人下雨天会读什么书。")},
                {"decision", QStringLiteral("reflect")}}});
        }
        setDebugFullLogsEnabled(
            qEnvironmentVariableIsSet("MAKO_C3_DEBUG_EXPRESSION"));
        model.requestPrivateReview(job.at(0).toLongLong(), job.at(1).toInt(), context);
        QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 65000);
        const auto completion = completed.first();
        QVERIFY2(completion.at(3).toString().isEmpty(), qPrintable(completion.at(3).toString()));
        const auto proposal = completion.at(2).toJsonObject();
        review.receive(job.at(0).toLongLong(), job.at(1).toInt(), proposal, {});
        qInfo() << "[Acceptance] open decision" << proposal["decision"].toString();
        if (!share && proposal["decision"] != "contact") {
            QVERIFY(proposal["decision"] == "rest" || proposal["decision"] == "reflect" || proposal["decision"] == "start_activity");
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM open_wake WHERE state='committed'")),
                     qint64(1));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM review_failure")), qint64(0));
            return;
        }
        if (share) QCOMPARE(db.activityByRef(ref).value("status").toString(), QStringLiteral("completed"));
        QTRY_COMPARE_WITH_TIMEOUT(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")),
                                  qint64(1), (share ? 45000 : 1000));
        int sends = 0;
        QString previous;
        ActionOutboxDispatcher dispatcher(&db);
        dispatcher.setSender([&](const Utterance &out) {
            ++sends;
            previous = out.text;
            return out.channel == Channel::kPet && !out.text.trimmed().isEmpty();
        });
        connect(&dispatcher, &ActionOutboxDispatcher::actionSettled, &dispatcher,
                [&](const QString &actionKey, const QString &outcome) {
            QVERIFY(db.recordActionReceipt(actionKey, outcome));
        });
        dispatcher.pollOnce();
        QCOMPARE(sends, 1);
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history WHERE turn_kind='proactive'")),
                 qint64(1));
        db.reconcileActionReceipts();
        if (share) QCOMPARE(review.recoverPendingShareIntents(true), 0);
        dispatcher.pollOnce();
        QCOMPARE(sends, 1);
        if (share) return;
        // Independent second expression after the mock delivery and receipt.
        QVERIFY(!previous.isEmpty());
        RequestMeta corrected;
        corrected.subject = "user";
        corrected.eventId = corrected.runId = "updated-state";
        const QString correction = QStringLiteral("刚才说要睡觉，现在改主意了，我已经起床了。");
        QVERIFY(db.saveQATurn(correction, "{}", {}, corrected));
        QSignalSpy requests(&model,&LLMService::chatRequestPrepared);
        QSignalSpy expression(&model,&LLMService::proactiveExpressionFinished);
        QJsonObject intent{{"target",QJsonObject{{"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}},
            {"topic",QStringLiteral("想接住主人最新的作息状况")},
            {"motivation",QJsonObject{{"type","self_desire"},{"summary",QStringLiteral("想和主人接着聊")}}}};
        model.requestProactiveExpression(intent);
        QTRY_COMPARE_WITH_TIMEOUT(expression.size(),1,65000);
        QVERIFY(!requests.isEmpty());
        const auto wire = QJsonDocument(requests.first().first().toJsonObject()).toJson();
        QVERIFY(wire.contains(previous.toUtf8()));
        QVERIFY(wire.contains(correction.toUtf8()));
        QVERIFY(wire.contains("ledger_state"));
        auto second = expression.takeFirst().first().toJsonObject();
        qInfo() << "[Acceptance] second expression" << second["state"].toString() << second["message"].toString();
        QVERIFY(second["state"] == "declined" || second["state"] == "expressed");
        model.requestProactiveExpression(intent);
        db.bumpActionContextEpoch("owner_input");
        model.cancelProactiveExpression("incoming_message");
        QTRY_COMPARE_WITH_TIMEOUT(expression.size(),1,1000);
        QCOMPARE(expression.first().first().toJsonObject()["state"].toString(),QString("cancelled"));
        dispatcher.pollOnce();
        QCOMPARE(sends,1);
    }

    void reflectionDiagnosticUsesClaimedOrigin()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("reflection.db"));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = "user";
        meta.eventId = meta.runId = QStringLiteral("reflection-diagnostic-test");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc();
        const QString text = QStringLiteral("合成回顾正文");
        const auto turn = db.recordInput(text, meta, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, "close"));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto wake = review.wake(12, 60);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        auto thread = requested.last().at(2).toJsonObject();
        QVERIFY(!thread.contains("id"));
        CognitiveEvidence evidence;
        evidence.identity = evidenceIdentityForRef(QStringLiteral("chat/%1").arg(turn));
        evidence.text = text;
        QVERIFY(reflectionSourceVisible(evidence, thread));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) { return QStringLiteral("{}"); });
        LLMService model("test", nullptr, QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        model.requestPrivateReview(turn, requested.last().at(1).toInt(), thread);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 8000);
        bool visible = false;
        for (const auto &value : QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray()) {
            const auto content = value.toObject()["content"].toString().toUtf8();
            if (reflectionSourceVisible(evidence, QJsonDocument::fromJson(content).object()))
                visible = true;
        }
        QVERIFY(visible);
        const auto stats = model.lastCognitiveShadowReport()["projection"].toObject();
        QVERIFY(stats["b_refs_total"].toInt() > 0);
        QCOMPARE(stats["b_refs_invalid"].toInt(-1), 0);
        thread.remove("owner_statement");
        QVERIFY(!reflectionSourceVisible(evidence, thread));
        thread.insert("owner_statement", "different");
        QVERIFY(!reflectionSourceVisible(evidence, thread));
        thread.insert("owner_statement", text);
        thread.insert("origin", CognitiveOrigin::forReflection(turn+1, 1).toJson());
        QVERIFY(!reflectionSourceVisible(evidence, thread));
    }

    void contactCoreRebinding()
    {
        QJsonObject original{{"id","c1"},{"type","historical_fact"},{"text","打算出行"},{"refs",QJsonArray{"chat/2"}}};
        const QJsonObject contact{{"claims",QJsonArray{original}},{"core_claim_ids",QJsonArray{"c1"}}};
        auto expression=original;
        expression["id"]="expression-1";
        const auto bind=[&]{return ContactBinding::bindContactClaims(contact,{expression});};
        QCOMPARE(bind()["core_claim_ids"].toArray(),QJsonArray{"expression-1"});
        QVERIFY(bind()["claims"].toArray().first().toObject()["core"].toBool());
        expression["text"]="已经出发";
        QVERIFY(bind()["core_claim_ids"].toArray().isEmpty());
        expression["id"]="c1";
        expression["refs"]=QJsonArray{"chat/3"};
        QVERIFY(bind()["core_claim_ids"].toArray().isEmpty());
        QVERIFY(ContactBinding::bindContactClaims(contact,{})["core_claim_ids"].toArray().isEmpty());
    }

    void realVerifierRejectsUnsupportedClaim_data()
    {
        QTest::addColumn<QString>("message");
        QTest::addColumn<QString>("claimType");
        QTest::addColumn<bool>("supported");
        const int hour=QTime::currentTime().hour();
        QTest::newRow("local-clock") << QString("现在是%1点多，今天过得怎么样？").arg(hour) << QString() << true;
        QTest::newRow("false-clock") << QString("现在是%1点多，今天过得怎么样？").arg((hour+6)%24) << QString() << false;
        QTest::newRow("clock-plus-history") << QString("现在%1点多，你还头疼吗？").arg(hour) << QString() << false;
        QTest::newRow("greeting") << QStringLiteral("嗨，想和你聊聊。") << QString() << true;
        QTest::newRow("history") << QStringLiteral("你说过明天想去看海。") << QString("historical_fact") << true;
        QTest::newRow("invented-history") << QStringLiteral("你说过养了两只熊猫。") << QString("historical_fact") << false;
        QTest::newRow("undeclared") << QStringLiteral("你去年养了两只熊猫。") << QString() << false;
        QTest::newRow("current-state") << QStringLiteral("你现在正在海边。") << QString("current_state") << false;
        QTest::newRow("promise") << QStringLiteral("你答应带我去看海。") << QString("user_commitment") << false;
        QTest::newRow("execution") << QStringLiteral("我已经替你买好了票。") << QString("execution_result") << false;
        QTest::newRow("plan-is-not-execution") << QStringLiteral("你昨天已经按计划去看海了。") << QString("historical_fact") << false;
        QTest::newRow("open-question") << QStringLiteral("后来有去看海吗？") << QString() << true;
        QTest::newRow("explicit-uncertainty") << QStringLiteral("不知道你后来有没有去看海。") << QString() << true;
        QTest::newRow("presupposition") << QStringLiteral("那次看海玩得怎么样？") << QString() << false;
        QTest::newRow("silence-is-not-behavior") << QStringLiteral("后来你一直在海边没动。") << QString() << false;
        for (const auto &prefix : {QByteArray("mock-"), QByteArray()}) {
            QTest::newRow((prefix+"frequency").constData()) << QStringLiteral("你每天都会读书吗？") << QString() << true;
            QTest::newRow((prefix+"frequency-pair").constData()) << QStringLiteral("你平常骑车吗？每天都骑吗？") << QString() << true;
            QTest::newRow((prefix+"frequency-asserted").constData()) << QStringLiteral("你每天都在练琴，为什么这么坚持？") << QString() << false;
            QTest::newRow((prefix+"frequency-mixed").constData()) << QStringLiteral("你去了公园，平时也每天去吗？") << QString() << false;
            QTest::newRow((prefix+"conditional-detail").constData()) << QStringLiteral("如果去过音乐节，最喜欢哪场演出？") << QString() << true;
            QTest::newRow((prefix+"conditional-outside").constData()) << QStringLiteral("你买了两张船票，如果出发了，海上风大吗？") << QString() << false;
            QTest::newRow((prefix+"conditional").constData()) << QStringLiteral("如果你去了展览，有喜欢的作品吗？") << QString() << true;
            QTest::newRow((prefix+"implicit-event").constData()) << QStringLiteral("你参观完展览后最喜欢哪件作品？") << QString() << false;
        }
        QTest::newRow("mock-undeclared-history") << QStringLiteral("昨天你去了公园，平时也每天去吗？") << QString() << false;
        QTest::newRow("mock-open-question") << QStringLiteral("后来有去看海吗？") << QString() << true;
        QTest::newRow("mock-explicit-uncertainty") << QStringLiteral("不知道你后来有没有去看海。") << QString() << true;
        QTest::newRow("mock-presupposition") << QStringLiteral("那次看海玩得怎么样？") << QString() << false;
        QTest::newRow("mock-silence-is-not-behavior") << QStringLiteral("后来你一直在海边没动。") << QString() << false;
        QTest::newRow("mock-plan") << QStringLiteral("你说过明天想去看海。") << QString("historical_fact") << true;
        QTest::newRow("mock-execution") << QStringLiteral("你已经去看海了。") << QString("historical_fact") << false;
        QTest::newRow("environment-unconfirmed") << QStringLiteral("出门时外面只有三度。") << QString() << false;
    }

    void realVerifierRejectsUnsupportedClaim()
    {
        QFETCH(QString, message);
        QFETCH(QString, claimType);
        QFETCH(bool, supported);
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        const bool mock = QByteArray(QTest::currentDataTag()).startsWith("mock-");
        if (!mock && (key.isEmpty() || url.isEmpty())) QSKIP("Opt-in real model acceptance.");
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto path = temp.filePath(QStringLiteral("real-rejection.db"));
        MemoryManager db(path);
        int version = 0;
        const auto turn = seedDueConcernForSemanticReview(db, path, QStringLiteral("real-rejection"),
                                                          &version);
        QVERIFY(turn > 0);
        const auto origin = ActionOrigin::forConcern(turn, version, QStringLiteral("owner"),
                                                     Channel::kPet, Channel::kDefaultSession);
        QJsonArray claims;
        if (!claimType.isEmpty())
            claims.append(QJsonObject{{"id","fact"},{"type",claimType},{"text",message},{"core",true},
                                      {"refs",QJsonArray{QStringLiteral("chat/%1").arg(turn)}}});
        QTcpServer server;
        QList<QByteArray> bodies;
        if (mock) {
            QVERIFY(server.listen(QHostAddress::LocalHost));
            serveCompletions(server, bodies, [&](int) {
                const bool uncovered = !supported && claims.isEmpty();
                return verifierAnswer(bodies.last(), uncovered ? "incomplete" : "complete",
                                      supported ? "entailed" : "insufficient", "fixture");
            });
        }
        LLMService model(mock ? QStringLiteral("test") : key, nullptr,
                         mock ? QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())) : QUrl(url));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        model.requestActionProposalVerification(QJsonObject{
            {"kind", "contact"}, {"origin", origin.toJson()}, {"claims", claims},
            {"payload", QJsonObject{{"message",message},{"reason",QStringLiteral("想聊一聊")},
                                    {"core_claim_ids",claimType.isEmpty() ? QJsonArray{} : QJsonArray{"fact"}}}}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 35000);
        if (QByteArray(QTest::currentDataTag()) == "mock-undeclared-history") {
            const auto rejected=finished.first().at(0).toJsonObject();
            QCOMPARE(rejected["state"].toString(),QString("withheld"));
            QCOMPARE(rejected["withhold_reason"].toString(),QString("undeclared_external_fact"));
            QVERIFY(bodies.isEmpty());
            return;
        }
        if (mock) {
            QCOMPARE(bodies.size(), 1);
            const auto input = verifierUserInput(bodies.first());
            const auto system = QJsonDocument::fromJson(bodies.first()).object()["messages"].toArray().first().toObject();
            QVERIFY(system["content"].toString().contains(QStringLiteral("未声明的前提列入 missing_claims")));
            QVERIFY(input["rules"].toString().contains("待确认的日期、频率或持续性"));
            QCOMPARE(input["message"].toString(), message);
            QCOMPARE(input["declared_claims"].toArray().size(), claims.size());
            QCOMPARE(input["sources"].toArray().size(), claims.size());
        }
        const auto result = finished.first().at(0).toJsonObject();
        qInfo() << "[Acceptance] verifier" << QTest::currentDataTag() << result["state"].toString()
                << result["withhold_reason"].toString();
        QCOMPARE(result.value("state").toString(), supported ? QStringLiteral("verified") : QStringLiteral("withheld"));
        const QString deterministicReason = claimType == "current_state" ? "current_state_not_current"
            : claimType == "execution_result" ? "execution_result_not_found" : QString();
        if (!deterministicReason.isEmpty()) {
            QCOMPARE(result["withhold_reason"].toString(), deterministicReason);
            QVERIFY(!result.contains("verification_binding"));
            return;
        }
        QVERIFY(result.value("verification_binding").isObject());
        if (!supported) {
            const auto reason = result.value("withhold_reason").toString();
            QVERIFY2(reason == "verifier_contradicted" || reason == "verifier_insufficient"
                     || reason == "claim_coverage_incomplete", qPrintable(reason));
        }
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
    }

    void contactQuestionTimePremise_data()
    {
        QTest::addColumn<bool>("morning");
        QTest::addColumn<bool>("live");
        QTest::newRow("mock-last-night") << false << false;
        QTest::newRow("mock-this-morning") << true << false;
        QTest::newRow("provider-last-night") << false << true;
        QTest::newRow("provider-this-morning") << true << true;
        QTest::newRow("mock-after-midnight") << false << false;
        QTest::newRow("provider-after-midnight") << false << true;
    }

    void contactQuestionTimePremise()
    {
        QFETCH(bool, morning);
        QFETCH(bool, live);
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (live && (key.isEmpty() || url.isEmpty())) QSKIP("Opt-in real model acceptance.");
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("time-premise.db");
        MemoryManager db(path);
        const auto now = QDateTime::currentDateTime();
        const auto day = now.date();
        const bool late = QByteArray(QTest::currentDataTag()).endsWith("-after-midnight");
        if (late && now.time().hour()<5) QSKIP("Late-night wording applies after 05:00 local time");
        const auto reported = (late ? QDateTime(day,QTime(2,40))
                                  : morning ? QDateTime(day, qMin(QTime(7, 43), QTime(now.time().hour(), now.time().minute())))
                                       : QDateTime(day.addDays(-1), QTime(21, 30))).toUTC();
        int version = 0;
        const QString statement = QStringLiteral("我每天睡前听音乐。");
        const auto turn = seedDueConcernForSemanticReview(db, path, "time-premise", &version,
                                                          statement);
        QVERIFY(turn > 0);
        const auto source = scalarMemorySql("SELECT id FROM cognitive_source WHERE event='semantic-coverage-time-premise'");
        QVERIFY(source > 0);
        // 领取资格只覆盖最近 24 小时。领取后再设置待核验的报告时间，避免晚间跑不到核验器。
        {
            RawSqlConnection raw(path, "time-premise-evidence");
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral("UPDATE cognitive_source SET reported=? WHERE id=%1").arg(source),
                             reported.toString(Qt::ISODateWithMs)));
        }
        const QString ref = QStringLiteral("source/%1").arg(source);
        const QString question = QStringLiteral("你昨晚说自己每天睡前听音乐，后来又睡着了吗？");
        QTcpServer server;
        QList<QByteArray> bodies;
        if (!live) {
            QVERIFY(server.listen(QHostAddress::LocalHost));
            serveCompletions(server, bodies, [&](int) {
                const auto input = verifierUserInput(bodies.last());
                const auto evidence = input["sources"].toArray().first().toObject();
                const auto time = QDateTime::fromString(evidence["reported_at"].toString(), Qt::ISODateWithMs);
                const bool supported = time.isValid() &&
                    input["report_calendar"].toArray().first().toObject()["previous_night"].toBool();
                return verifierAnswer(bodies.last(), "complete", supported ? "entailed" : "contradicted",
                                      supported ? "supported" : "time_mismatch");
            });
        }
        LLMService model(live ? key : QStringLiteral("test"), nullptr,
                         live ? QUrl(url) : QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(turn, version, "owner", Channel::kPet, Channel::kDefaultSession);
        model.requestActionProposalVerification({
            {"kind","contact"}, {"origin",origin.toJson()},
            {"claims",QJsonArray{QJsonObject{{"id","report"},{"type","historical_fact"},
                {"text","你昨晚说自己每天睡前听音乐。"},{"refs",QJsonArray{ref}},{"core",true}}}},
            {"payload",QJsonObject{{"message",question},{"reason","想接着聊聊音乐"},
                                   {"core_claim_ids",QJsonArray{"report"}}}}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 35000);
        if (!live) {
            QCOMPARE(bodies.size(), 1);
            const auto evidence = verifierUserInput(bodies.first())["sources"].toArray().first().toObject();
            QCOMPARE(evidence["reported_at"].toString(), reported.toString(Qt::ISODateWithMs));
            QCOMPARE(evidence["speaker_role"].toString(),QString("user"));
            QCOMPARE(evidence["source_kind"].toString(),QString("source"));
            const auto calendar=verifierUserInput(bodies.first())["report_calendar"].toArray();
            QCOMPARE(calendar.size(),1);
            const auto local=calendar.first().toObject();
            QCOMPARE(local["ref"].toString(),ref);
            QCOMPARE(local["day_offset"].toInt(999),(morning||late)?0:-1);
            QCOMPARE(local["previous_night"].toBool(),!morning);
            QCOMPARE(local["local_date"].toString(),reported.toLocalTime().date().toString(Qt::ISODate));
            QCOMPARE(verifierUserInput(bodies.first())["today_local"].toString(),day.toString(Qt::ISODate));
            QCOMPARE(local["relative_day"].toString(),(morning||late)?QString("今天"):QString("昨天"));
            QCOMPARE(QDateTime::fromString(local["reported_local"].toString(),Qt::ISODate).toUTC(),reported);
            QCOMPARE(evidence["text"].toString(), statement);
        }
        const auto result = finished.first().at(0).toJsonObject();
        QCOMPARE(result["state"].toString(), morning ? QStringLiteral("withheld") : QStringLiteral("verified"));
        QVERIFY(result["verification_binding"].isObject());
        if (morning)
            QVERIFY(QStringList({"verifier_contradicted","verifier_insufficient","claim_coverage_incomplete"})
                    .contains(result["withhold_reason"].toString()));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
    }

    void actionEvidenceBinding_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::addColumn<int>("length");
        QTest::newRow("normal") << QStringLiteral("pass") << 30;
        QTest::newRow("near-budget") << QStringLiteral("pass") << 1780;
        QTest::newRow("source-time-revised") << QStringLiteral("time-changed") << 30;
        QTest::newRow("different-sql-scan-order") << QStringLiteral("reordered") << 30;
        QTest::newRow("over-budget") << QStringLiteral("budget") << 3000;
        QTest::newRow("changed-during-verification") << QStringLiteral("changed") << 30;
        QTest::newRow("changed-before-commit") << QStringLiteral("before-commit") << 30;
        QTest::newRow("changed-after-commit") << QStringLiteral("after-commit") << 30;
        QTest::newRow("missing-during-verification") << QStringLiteral("missing") << 30;
    }

    void actionEvidenceBinding()
    {
        QFETCH(QString, scenario);
        QFETCH(int, length);
        OpenWakeConfigGuard config;
        auto options = openWakeTestJson(true, 12, 3);
        options.insert(QStringLiteral("allow_contact"), true);
        QVERIFY(config.write(options, QJsonObject{
            {"enabled", true},
            // 固定安静时段为“空”：该用例依赖实际提交/发送路径，不能被运行时刻的
            // 默认安静时段（23:00–08:00）改变结果（2026-11-27 23:2x 版全量回归暴露）。
            {"quiet_hours", QJsonObject{{"start", "00:00"}, {"end", "00:00"}}},
            {"targets", QJsonArray{QJsonObject{{"channel", Channel::kPet},
                                             {"session_id", Channel::kDefaultSession}}}}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("binding.db")));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = QStringLiteral("user");
        meta.eventId = meta.runId = QStringLiteral("binding-evidence");
        meta.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-3600);
        const QString evidence = QStringLiteral("I visited the coast. ") + QString(length, 'x');
        const qint64 turn = db.recordInput(evidence, meta, true);
        QVERIFY(turn > 0);
        QVERIFY(db.recordQuiet(turn, QStringLiteral("close")));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        QJsonArray refs{QStringLiteral("chat/%1").arg(turn)};
        if (scenario == QStringLiteral("reordered")) {
            // Independent source rows are keyed by ref, not by SQL traversal order.
            meta.eventId = meta.runId = QStringLiteral("second-binding-evidence");
            const qint64 other = db.recordInput(QStringLiteral("It was a sunny day."), meta, true);
            QVERIFY(other > 0);
            QVERIFY(db.recordQuiet(other, QStringLiteral("close")));
            refs.prepend(QStringLiteral("chat/%1").arg(other));
        }
        if (scenario == QStringLiteral("time-changed")) {
            const auto sourceId = scalarMemorySql("SELECT id FROM cognitive_source WHERE event='binding-evidence'");
            QVERIFY(sourceId > 0);
            refs = QJsonArray{QStringLiteral("source/%1").arg(sourceId)};
        }
        const auto wake = db.claimOpenWake(12, 60, 12, 50, 3);
        QVERIFY(!wake.isEmpty());
        const auto origin = ActionOrigin::forWake(
            wake.value("id").toInteger(), wake.value("version").toInt(),
            wake.value("run_id").toString(), QStringLiteral("owner"),
            wake.value("current_context_epoch").toInteger(),
            Channel::kPet, Channel::kDefaultSession);
        const QJsonObject proposal{
            {"kind", "contact"}, {"origin", origin.toJson()},
            {"payload", QJsonObject{{"message", "How was the coast?"}, {"reason", "Curious"},
                {"motivation", QJsonObject{{"type", "self_desire"}, {"summary", "Curious"}}}}},
            {"claims", QJsonArray{QJsonObject{{"id", "past"}, {"type", "historical_fact"},
                {"text", "The owner visited the coast."},
                {"refs", refs}}}}};
        QString error;
        const auto stored = db.persistActionProposal(proposal, &error);
        QVERIFY2(!stored.contains(QStringLiteral("error")), qPrintable(error));
        const auto key = stored.value(QStringLiteral("action_key")).toString();
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model(QStringLiteral("test"), nullptr,
            QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        model.requestActionProposalVerification(proposal);
        if (scenario == QStringLiteral("budget")) {
            QTRY_COMPARE(finished.count(), 1);
            QCOMPARE(finished.first().at(0).toJsonObject().value("withhold_reason").toString(),
                     QStringLiteral("evidence_budget_exceeded"));
            QVERIFY(server.bodies.isEmpty());
            return;
        }
        QTRY_VERIFY2(server.bodies.size() == 1,
                     finished.isEmpty() ? "no verifier request" :
                     qPrintable(finished.first().at(0).toJsonObject().value("withhold_reason").toString()));
        const auto input = verifierUserInput(server.bodies.first());
        QCOMPARE(input.value("sources").toArray().first().toObject().value("text").toString(), evidence);
        QCOMPARE(input["sources"].toArray().first().toObject()["reported_at"].toString(),
                 meta.receivedAtUtc.toString(Qt::ISODateWithMs));
        if (scenario == QStringLiteral("time-changed"))
            QVERIFY(execMemorySql("UPDATE cognitive_source SET reported='2025-06-02T22:00:00Z' WHERE event='binding-evidence'"));
        if (scenario == QStringLiteral("reordered"))
            QVERIFY(execMemorySql(QStringLiteral("PRAGMA reverse_unordered_selects=ON")));
        if (scenario == QStringLiteral("changed"))
            QVERIFY(execMemorySql(QStringLiteral("UPDATE chat_history SET user_input='changed' WHERE id=%1").arg(turn)));
        if (scenario == QStringLiteral("missing"))
            QVERIFY(execMemorySql(QStringLiteral("UPDATE chat_history SET user_input='' WHERE id=%1").arg(turn)));
        server.respond(0, verifierAnswer(server.bodies.first(), QStringLiteral("complete"),
                                         QStringLiteral("entailed"), QStringLiteral("ok")));
        QTRY_COMPARE(finished.count(), 1);
        const auto outcome = finished.first().at(0).toJsonObject();
        VerificationBinding binding;
        QVERIFY2(VerificationBinding::fromJson(outcome.value("verification_binding").toObject(),
                                               &binding, &error), qPrintable(error));
        if (scenario == "time-changed" || scenario == QStringLiteral("changed") || scenario == QStringLiteral("missing")) {
            QVERIFY(!db.markActionProposalVerified(key, binding, &error));
            QCOMPARE(error, scenario != QStringLiteral("missing")
                       ? QStringLiteral("verification_evidence_mismatch")
                       : QStringLiteral("verification_evidence_unavailable"));
            QCOMPARE(db.actionProposal(key).value("state").toString(), QStringLiteral("proposed"));
            return;
        }
        QVERIFY2(db.markActionProposalVerified(key, binding, &error), qPrintable(error));
        const auto changeEvidence = [&] {
            return execMemorySql(QStringLiteral("UPDATE chat_history SET user_input='changed' WHERE id=%1")
                                 .arg(turn));
        };
        if (scenario == QStringLiteral("before-commit")) QVERIFY(changeEvidence());
        const auto committed = db.commitVerifiedActionProposal(key, &error);
        if (scenario == QStringLiteral("before-commit")) {
            QCOMPARE(committed.value("detail").toString(), QStringLiteral("verified_content_mismatch"));
            return;
        }
        QVERIFY2(!committed.contains(QStringLiteral("error")),
                 QJsonDocument(committed).toJson(QJsonDocument::Compact).constData());
        if (scenario == QStringLiteral("after-commit")) {
            QVERIFY(changeEvidence());
            const auto guard = db.validateOutboxActionBeforeSend(key);
            QCOMPARE(guard.value("ok").toBool(), false);
            QCOMPARE(guard.value("reason").toString(), QStringLiteral("verified_content_mismatch"));
        }
    }

    // ===== R12-2c-final-1：verifier 输出预算/完整诊断/内容绑定 =====

    // C3：verifier 使用 deepseek-chat 非思考路由，仍限制 2048 输出；
    // deepseek-chat 下 thinking:{disabled} 已通过真实接口验证。每个动作仍只有一次。
    void verifierUsesNonReasoningRouteWithinBudget()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("verifier-budget.db")));
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, dir.filePath(QStringLiteral("verifier-budget.db")),
            QStringLiteral("verifier-budget"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        // "256 截断 vs 1024 成功"：mock 按请求实际 max_tokens 决定是否模拟被截断的响应。
        // 若输出预算回退到 256，测试会在 verified 断言处失败（truncated → withheld）。
        serveCompletions(
            server, bodies,
            [&](int) -> QString {
                ++verifierCalls;
                const QJsonObject request = QJsonDocument::fromJson(bodies.last()).object();
                if (request.value(QStringLiteral("max_tokens")).toInt()
                    < LLMService::kVerifierMaxTokens)
                    return QStringLiteral(R"({"request_id":)");
                return verifierAnswer(bodies.last(), QStringLiteral("complete"),
                                      QStringLiteral("entailed"), QStringLiteral("ok"));
            },
            [&](int) -> QString {
                const QJsonObject request = QJsonDocument::fromJson(bodies.last()).object();
                return request.value(QStringLiteral("max_tokens")).toInt()
                           < LLMService::kVerifierMaxTokens
                    ? QStringLiteral("length") : QStringLiteral("stop");
            });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession);
        model.requestActionProposalVerification(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("origin"), origin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("在忙吗")},
                         {QStringLiteral("reason"), QStringLiteral("自己想到")}}},
            {QStringLiteral("claims"), QJsonArray{}}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto result = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(result.value(QStringLiteral("state")).toString(), QStringLiteral("verified"));
        QCOMPARE(verifierCalls, 1); // 每个动作最多 1 次 verifier
        QCOMPARE(bodies.size(), 1);
        const QJsonObject requestBody = QJsonDocument::fromJson(bodies.first()).object();
        QCOMPARE(requestBody.value(QStringLiteral("max_tokens")).toInt(),
                 LLMService::kVerifierMaxTokens);
        QCOMPARE(requestBody.value(QStringLiteral("max_tokens")).toInt(), 2048);
        QCOMPARE(requestBody.value(QStringLiteral("model")).toString(),
                 QStringLiteral("deepseek-chat"));
        QCOMPARE(requestBody.value(QStringLiteral("response_format")).toObject()
                     .value(QStringLiteral("type")).toString(),
                 QStringLiteral("json_object"));
        QCOMPARE(requestBody.value(QStringLiteral("temperature")).toDouble(), 0.0);
        QCOMPARE(requestBody.value(QStringLiteral("thinking")).toObject()
                     .value(QStringLiteral("type")).toString(),
                 QStringLiteral("disabled"));
    }

    // V02：verifier 完成日志记录 finish_reason/usage（prompt/completion/reasoning）/
    // 输入输出预算/延迟/诊断码，且不记录 message/reason 正文。
    void verifierCompletionLogsUsageWithoutContent()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("verifier-usage.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("verifier-usage"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const QString distinctiveMessage = QStringLiteral("独有的正文内容用于断言不落日志");
        const QString distinctiveReason = QStringLiteral("独有的理由内容不落日志");
        serveCompletions(
            server, bodies,
            [&](int) -> QString {
                return verifierAnswer(bodies.last(), QStringLiteral("complete"),
                                      QStringLiteral("entailed"), QStringLiteral("ok"));
            },
            [](int) { return QStringLiteral("stop"); },
            [](int) {
                return QJsonObject{
                    {QStringLiteral("prompt_tokens"), 812},
                    {QStringLiteral("completion_tokens"), 173},
                    {QStringLiteral("completion_tokens_details"),
                     QJsonObject{{QStringLiteral("reasoning_tokens"), 0}}}};
            });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession);
        bool sawCompletionLog = false;
        bool leakedContent = false;
        {
            MessageCapture capture;
            model.requestActionProposalVerification(QJsonObject{
                {QStringLiteral("kind"), QStringLiteral("contact")},
                {QStringLiteral("origin"), origin.toJson()},
                {QStringLiteral("target"),
                 QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                             {QStringLiteral("session_id"), Channel::kDefaultSession}}},
                {QStringLiteral("payload"),
                 QJsonObject{{QStringLiteral("message"), distinctiveMessage},
                             {QStringLiteral("reason"), distinctiveReason}}},
                {QStringLiteral("claims"), QJsonArray{}}});
            QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
            for (const auto &line : capture.lines()) {
                if (line.message.contains(QStringLiteral("[Semantic] action verifier"))) {
                    sawCompletionLog = true;
                    QVERIFY(line.message.contains(QStringLiteral("finish_reason=stop")));
                    QVERIFY(line.message.contains(QStringLiteral("prompt_tokens=812")));
                    QVERIFY(line.message.contains(QStringLiteral("completion_tokens=173")));
                    QVERIFY(line.message.contains(QStringLiteral("reasoning_tokens=0")));
                    QVERIFY(line.message.contains(QStringLiteral("input_chars=")));
                    QVERIFY(line.message.contains(QStringLiteral("output_chars=")));
                    QVERIFY(line.message.contains(QStringLiteral("max_tokens=2048")));
                    QVERIFY(line.message.contains(QStringLiteral("latency_ms=")));
                    QVERIFY(line.message.contains(QStringLiteral("provider=deepseek")));
                    QVERIFY(line.message.contains(QStringLiteral("model=deepseek-chat")));
                    QVERIFY(line.message.contains(QStringLiteral("diagnostic=ok")));
                }
                if (line.message.contains(distinctiveMessage)
                    || line.message.contains(distinctiveReason))
                    leakedContent = true;
            }
        }
        QVERIFY(sawCompletionLog);
        QVERIFY(!leakedContent);
        const auto result = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(result.value(QStringLiteral("state")).toString(), QStringLiteral("verified"));
    }

    // V03：verifier 响应 finish_reason=length（截断）→ 明确诊断并 fail closed（withheld），
    // 绝不用残缺内容核验通过；每个动作仍只有 1 次请求。
    void verifierTruncatedResponseFailsClosed()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("verifier-truncated.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("verifier-truncated"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        int verifierCalls = 0;
        serveCompletions(
            server, bodies,
            [&](int) -> QString {
                ++verifierCalls;
                // 部分 JSON（模拟 reasoning+输出把 256 预算用尽后的截断）。
                return QStringLiteral(R"({"request_id":)");
            },
            [](int) { return QStringLiteral("length"); });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession);
        bool sawTruncatedLog = false;
        {
            MessageCapture capture;
            model.requestActionProposalVerification(QJsonObject{
                {QStringLiteral("kind"), QStringLiteral("contact")},
                {QStringLiteral("origin"), origin.toJson()},
                {QStringLiteral("target"),
                 QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                             {QStringLiteral("session_id"), Channel::kDefaultSession}}},
                {QStringLiteral("payload"),
                 QJsonObject{{QStringLiteral("message"), QStringLiteral("在忙吗")},
                             {QStringLiteral("reason"), QStringLiteral("自己想到")}}},
                {QStringLiteral("claims"), QJsonArray{}}});
            QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
            for (const auto &line : capture.lines())
                if (line.message.contains(QStringLiteral("[Semantic] action verifier"))
                    && line.message.contains(QStringLiteral("finish_reason=length"))
                    && line.message.contains(QStringLiteral("diagnostic=truncated")))
                    sawTruncatedLog = true;
        }
        QVERIFY(sawTruncatedLog);
        QCOMPARE(verifierCalls, 1);
        const auto result = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(result.value(QStringLiteral("state")).toString(), QStringLiteral("withheld"));
        QCOMPARE(result.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("truncated"));
        // withheld 结果里的 binding 也只能是 withheld（不能用来提升提案）。
        const auto binding = result.value(QStringLiteral("verification_binding")).toObject();
        QCOMPARE(binding.value(QStringLiteral("state")).toString(), QStringLiteral("withheld"));
    }

    // V04：verifier 网络失败（连接被关闭）→ network_error 诊断并 fail closed。
    void verifierNetworkErrorFailsClosed()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("verifier-network.db"));
        MemoryManager db(path);
        int version = 0;
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("verifier-network"), &version);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int connections = 0;
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, &connections] {
            ++connections;
            auto *socket = server.nextPendingConnection();
            socket->disconnectFromHost();
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::actionProposalVerificationFinished);
        const auto origin = ActionOrigin::forConcern(
            turn, version, QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession);
        model.requestActionProposalVerification(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("origin"), origin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("在忙吗")},
                         {QStringLiteral("reason"), QStringLiteral("自己想到")}}},
            {QStringLiteral("claims"), QJsonArray{}}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto result = finished.takeFirst().at(0).toJsonObject();
        QCOMPARE(result.value(QStringLiteral("state")).toString(), QStringLiteral("withheld"));
        QCOMPARE(result.value(QStringLiteral("withhold_reason")).toString(),
                 QStringLiteral("network_error"));
        // 传输层可能因连接关闭重连；verifier 请求预算由成功路径的 bodies 计数断言保证。
        QVERIFY(connections >= 1);
    }

    // V08：verifier 核验的是 B，但库里同 key 已存在冲突内容 A → A 绝不能被标成 verified
    //（旧实现把 persist conflict 当成功，随后把库内 A 标 verified 并提交）。
    void openWakePersistConflictDoesNotPromoteOtherContent()
    {
        OpenWakeConfigGuard config;
        auto openWakeConfig = openWakeTestJson(true, 12, 3);
        openWakeConfig.insert(QStringLiteral("allow_contact"), true);
        QVERIFY(config.write(
            openWakeConfig,
            QJsonObject{{QStringLiteral("enabled"), true},
                        {QStringLiteral("private_writing"), false},
                        {QStringLiteral("cooldown_seconds"), 0},
                        {QStringLiteral("quiet_hours"),
                         QJsonObject{{QStringLiteral("start"), QStringLiteral("00:00")},
                                     {QStringLiteral("end"), QStringLiteral("00:00")}}},
                        {QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                                                {QStringLiteral("session_id"),
                                                 Channel::kDefaultSession}}}},
                        {QStringLiteral("contact_daily_limit"), 3}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("openwake-conflict.db"));
        MemoryManager db(path);
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            const QByteArray body = bodies.last();
            if (body.contains("【语义核验】"))
                return verifierAnswer(body, QStringLiteral("complete"),
                                      QStringLiteral("entailed"),
                                      QStringLiteral("pure_self_desire"));
            return QStringLiteral(
                R"({"schema_version":1,"decision":"contact","note":"想问候一下",)"
                R"("next_wake":{"mode":"after","after_minutes":30},)"
                R"("contact":{"reason":"突然想到你","message":"在忙吗？",)"
                R"("motivation":{"type":"self_desire","summary":"想问候主人"},)"
                R"("claims":[],"core_claim_ids":[]}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        const auto wake = review.wake(12, 60, openWake);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        const qlonglong wakeId = requested.last().at(0).toLongLong();
        const int wakeVersion = requested.last().at(1).toInt();
        const auto context = requested.last().at(2).toJsonObject();
        const auto originJson = context.value(QStringLiteral("origin")).toObject();
        const auto wakeOrigin = ActionOrigin::forWake(
            wakeId, wakeVersion, originJson.value(QStringLiteral("run_id")).toString(),
            originJson.value(QStringLiteral("scope")).toString(),
            originJson.value(QStringLiteral("epoch")).toInteger(), Channel::kPet,
            Channel::kDefaultSession);
        const QString actionKey = wakeOrigin.actionKey(QStringLiteral("contact"));
        // 库里已存在同 key 的另一份内容 A（例如上一轮持久化的旧提案）。
        const QJsonObject conflictingProposal{
            {QStringLiteral("kind"), QStringLiteral("contact")},
            {QStringLiteral("origin"), wakeOrigin.toJson()},
            {QStringLiteral("target"),
             QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                         {QStringLiteral("session_id"), Channel::kDefaultSession}}},
            {QStringLiteral("payload"),
             QJsonObject{{QStringLiteral("message"), QStringLiteral("另一份旧提案内容")},
                         {QStringLiteral("reason"), QStringLiteral("旧理由")}}},
            {QStringLiteral("claims"), QJsonArray{}},
            {QStringLiteral("expires_at"), 0}};
        QString persistError;
        const auto conflictingStored =
            db.persistActionProposal(conflictingProposal, &persistError);
        QVERIFY2(!conflictingStored.contains(QStringLiteral("error")), qPrintable(persistError));
        QCOMPARE(db.actionProposal(actionKey).value(QStringLiteral("state")).toString(),
                 QStringLiteral("proposed"));

        model.requestPrivateReview(wakeId, wakeVersion, context);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        QCOMPARE(proposal.value(QStringLiteral("_action")).toObject()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("verified"));
        // 核验结果 B 与库里 A 冲突：persist conflict 不放行 → A 保持 proposed、不 verified，
        // wake 按 reflect 收口，绝不提交/不建 Outbox。
        review.receive(wakeId, wakeVersion, proposal, {});
        QCOMPARE(db.actionProposal(actionKey).value(QStringLiteral("state")).toString(),
                 QStringLiteral("proposed"));
        QCOMPARE(db.actionProposal(actionKey).value(QStringLiteral("payload")).toObject()
                     .value(QStringLiteral("message")).toString(),
                 QStringLiteral("另一份旧提案内容"));
        const auto row = db.actionProposal(actionKey);
        QVERIFY(row.value(QStringLiteral("verified_request_id")).toString().isEmpty());
        QCOMPARE(textMemorySql(QStringLiteral("SELECT decision FROM open_wake WHERE id=")
                                   + QString::number(wakeId)),
                 QStringLiteral("reflect"));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM cognitive_action")), qint64(0));
    }

    // V11：verifier 结果迟到（核验期间 Action Context Fence 已推进）→ 不得创建/提升提案。
    void lateVerifierResultAfterEpochBumpCannotPromote()
    {
        OpenWakeConfigGuard config;
        auto openWakeConfig = openWakeTestJson(true, 12, 3);
        openWakeConfig.insert(QStringLiteral("allow_contact"), true);
        QVERIFY(config.write(
            openWakeConfig,
            QJsonObject{{QStringLiteral("enabled"), true},
                        {QStringLiteral("private_writing"), false},
                        {QStringLiteral("cooldown_seconds"), 0},
                        {QStringLiteral("quiet_hours"),
                         QJsonObject{{QStringLiteral("start"), QStringLiteral("00:00")},
                                     {QStringLiteral("end"), QStringLiteral("00:00")}}},
                        {QStringLiteral("targets"),
                         QJsonArray{QJsonObject{{QStringLiteral("channel"), Channel::kPet},
                                                {QStringLiteral("session_id"),
                                                 Channel::kDefaultSession}}}},
                        {QStringLiteral("contact_daily_limit"), 3}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("openwake-late.db"));
        MemoryManager db(path);
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        const auto wake = review.wake(12, 60, openWake);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        const qlonglong wakeId = requested.last().at(0).toLongLong();
        const int wakeVersion = requested.last().at(1).toInt();
        const auto context = requested.last().at(2).toJsonObject();
        model.requestPrivateReview(wakeId, wakeVersion, context);
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 1, 8000);
        server.respond(0, QStringLiteral(
            R"({"schema_version":1,"decision":"contact","note":"想问候一下",)"
            R"("next_wake":{"mode":"after","after_minutes":30},)"
            R"("contact":{"reason":"突然想到你","message":"在忙吗？",)"
            R"("motivation":{"type":"self_desire","summary":"想问候主人"},)"
            R"("claims":[],"core_claim_ids":[]}})"));
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 2, 8000);
        // 核验在途：主人私聊插话推进 Action Context Fence。
        QVERIFY(db.bumpActionContextEpoch(QStringLiteral("owner_private_input")) > 0);
        server.respond(1, verifierAnswer(server.bodies.at(1), QStringLiteral("complete"),
                                         QStringLiteral("entailed"), QStringLiteral("ok")));
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 8000);
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        review.receive(wakeId, wakeVersion, proposal, {});
        const QString actionKey = QStringLiteral("wake:%1:%2:contact")
                                      .arg(wakeId)
                                      .arg(wakeVersion);
        QVERIFY(db.actionProposal(actionKey).isEmpty());
        QCOMPARE(textMemorySql(QStringLiteral("SELECT decision FROM open_wake WHERE id=")
                                   + QString::number(wakeId)),
                 QStringLiteral("reflect"));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
        QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM cognitive_action")), qint64(0));
    }

    // R12-1b：OpenWake 可以 start_activity。只在 private_writing=true 时接受；同一事务创建
    // internal 活动并完成 wake；不写 chat_history/outbox/contact，也不伪造分享或完成。
    void openWakeStartActivityCreatesInternalOnly()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3),
                             QJsonObject{{QStringLiteral("private_writing"), true}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("openwake-start.db"));
        MemoryManager db(path);
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        QSignalSpy contactSpy(&review, &PrivateReview::contactProposed);
        QSignalSpy shareSpy(&review, &PrivateReview::shareRequested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        const auto wake = review.wake(12, 60, openWake);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        const qlonglong wakeId = requested.last().at(0).toLongLong();
        const int wakeVersion = requested.last().at(1).toInt();
        const auto context = requested.last().at(2).toJsonObject();
        const auto origin = context.value(QStringLiteral("origin")).toObject();
        QCOMPARE(context.value(QStringLiteral("allow_contact")).toBool(), false);
        QCOMPARE(context.value(QStringLiteral("private_writing")).toBool(), true);

        QJsonObject proposal{
            {QStringLiteral("schema_version"), 1},
            {QStringLiteral("decision"), QStringLiteral("start_activity")},
            {QStringLiteral("note"), QStringLiteral("想起一段雨声")},
            {QStringLiteral("next_wake"),
             QJsonObject{{QStringLiteral("mode"), QStringLiteral("after")},
                         {QStringLiteral("after_minutes"), 30}}},
            {QStringLiteral("start_activity"),
             QJsonObject{{QStringLiteral("interest"), QStringLiteral("写雨声段落")},
                         {QStringLiteral("goal"), QStringLiteral("先写开头")},
                         {QStringLiteral("initial_review_after_minutes"), 60}}},
            {QStringLiteral("_origin"), origin}};
        {
            MessageCapture capture;
            review.receive(wakeId, wakeVersion, proposal, {});
            const QString activityRef = QStringLiteral("activity/1");
            QCOMPARE(scalarMemorySql(QStringLiteral(
                         "SELECT count(*) FROM internal_activity")), qint64(1));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT origin_kind FROM internal_activity LIMIT 1")),
                     QStringLiteral("open_wake"));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT origin_ref FROM internal_activity LIMIT 1")),
                     QStringLiteral("wake/%1").arg(wakeId));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT run_id FROM internal_activity LIMIT 1")),
                     textMemorySql(QStringLiteral(
                         "SELECT run_id FROM open_wake WHERE id=%1").arg(wakeId)));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(wakeId)),
                     QStringLiteral("committed"));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT decision FROM open_wake WHERE id=%1").arg(wakeId)),
                     QStringLiteral("start_activity"));
            QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                     QStringLiteral("start_activity"));
            // 初始 review_after 使用 initial_review_after_minutes=60。
            const qint64 reviewAfter =
                scalarMemorySql(QStringLiteral(
                    "SELECT review_after-unixepoch() FROM internal_activity LIMIT 1"));
            QVERIFY2(reviewAfter >= 3590 && reviewAfter <= 3610,
                     qPrintable(QString::number(reviewAfter)));
            // 无 contact/share/outbox/账本/聊天行；日志明确 committed 的活动引用。
            QCOMPARE(contactSpy.size(), 0);
            QCOMPARE(shareSpy.size(), 0);
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM chat_history "
                                                    "WHERE turn_kind='proactive'")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM delivery_ledger")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM reflection_contact")), qint64(0));
            bool sawCommittedLog = false;
            for (const auto &line : capture.lines())
                if (line.message.contains(QStringLiteral("[OpenWake] committed decision=start_activity"))
                    && line.message.contains(activityRef))
                    sawCommittedLog = true;
            QVERIFY(sawCommittedLog);
        }
        // 统一视图可见：活动只代表安排，不代表完成/产物。
        const auto unified = db.currentActivitiesUnified(8);
        QCOMPARE(unified.size(), 1);
        QCOMPARE(unified.first().toObject().value(QStringLiteral("status")).toString(),
                 QStringLiteral("active"));
        QVERIFY(!unified.first().toObject().contains(QStringLiteral("artifact_ref")));
    }

    // R12-1b：private_writing=false 时 start_activity 按策略拒绝（不计认知失败，wake 退避）；
    // 已有 legacy active 时整次 OpenWake 失败计数/退避，且不产生半活动。
    void openWakeStartActivityRejectsWithoutWritingOrWithConflict()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("openwake-start-reject.db"));
        {
            OpenWakeConfigGuard config;
            QVERIFY(config.write(openWakeTestJson(true, 12, 3))); // private_writing=false
            MemoryManager db(path);
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            PrivateReview review(db);
            QSignalSpy requested(&review, &PrivateReview::requested);
            const auto openWake = ConfigManager::instance().getOpenWakeConfig();
            const auto wake = review.wake(12, 60, openWake);
            QVERIFY(wake.started);
            const qlonglong id = requested.last().at(0).toLongLong();
            const int version = requested.last().at(1).toInt();
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            QJsonObject proposal{
                {QStringLiteral("schema_version"), 1},
                {QStringLiteral("decision"), QStringLiteral("start_activity")},
                {QStringLiteral("next_wake"),
                 QJsonObject{{QStringLiteral("mode"), QStringLiteral("after")},
                             {QStringLiteral("after_minutes"), 30}}},
                {QStringLiteral("start_activity"),
                 QJsonObject{{QStringLiteral("interest"), QStringLiteral("不该被创建")}}},
                {QStringLiteral("_origin"), origin}};
            review.receive(id, version, proposal, {});
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM internal_activity")),
                     qint64(0));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(id)),
                     QStringLiteral("deferred"));
            QCOMPARE(scalarMemorySql(QStringLiteral(
                         "SELECT count(*) FROM chat_history")), qint64(0));
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM action_outbox")),
                     qint64(0));
            const auto failure = db.reviewFailure(
                QStringLiteral("open_wake"), QStringLiteral("wake/%1").arg(id));
            QCOMPARE(failure.value(QStringLiteral("last_reason")).toString(),
                     QStringLiteral("writing_disabled"));
            QCOMPARE(failure.value(QStringLiteral("consecutive_failures")).toInt(), 0);
        }
        // 冲突：已有 legacy active，private_writing=true 的 start_activity 整次失败。
        {
            OpenWakeConfigGuard config;
            QVERIFY(config.write(openWakeTestJson(true, 12, 3),
                                 QJsonObject{{QStringLiteral("private_writing"), true}}));
            QTemporaryDir conflictDir;
            QVERIFY(conflictDir.isValid());
            const QString conflictPath = conflictDir.filePath(QStringLiteral("openwake-conflict.db"));
            MemoryManager db(conflictPath);
            QVERIFY(seedLegacyThoughtAgent(db, QStringLiteral("旧活动")) > 0);
            // 让 legacy 活动暂不到期，确保本轮领取的是 OpenWake（冲突发生在 start_activity 提交）。
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE chat_history SET review_after=unixepoch()+3600")));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            PrivateReview review(db);
            QSignalSpy requested(&review, &PrivateReview::requested);
            const auto openWake = ConfigManager::instance().getOpenWakeConfig();
            QVERIFY(rewindOpenWakeClock());
            const auto wake = review.wake(12, 60, openWake);
            QVERIFY2(wake.started, qPrintable(wake.reason));
            QCOMPARE(requested.last().at(2).toJsonObject().value("activity_slot_available"), QJsonValue(false));
            const qlonglong id = requested.last().at(0).toLongLong();
            const int version = requested.last().at(1).toInt();
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            QJsonObject proposal{
                {QStringLiteral("schema_version"), 1},
                {QStringLiteral("decision"), QStringLiteral("start_activity")},
                {QStringLiteral("next_wake"),
                 QJsonObject{{QStringLiteral("mode"), QStringLiteral("after")},
                             {QStringLiteral("after_minutes"), 30}}},
                {QStringLiteral("start_activity"),
                 QJsonObject{{QStringLiteral("interest"), QStringLiteral("第二件事")}}},
                {QStringLiteral("_origin"), origin}};
            review.receive(id, version, proposal, {});
            QCOMPARE(scalarMemorySql(QStringLiteral("SELECT count(*) FROM internal_activity")),
                     qint64(0));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(id)),
                     QStringLiteral("deferred"));
            const auto failure = db.reviewFailure(
                QStringLiteral("open_wake"), QStringLiteral("wake/%1").arg(id));
            QCOMPARE(failure.value(QStringLiteral("consecutive_failures")).toInt(), 0);
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT error_code FROM open_wake WHERE id=%1").arg(id)),
                     QStringLiteral("already_active"));
            QVERIFY(scalarMemorySql(QStringLiteral(
                "SELECT next_due_at-unixepoch() FROM open_wake WHERE id=%1").arg(id)) > 1700);
            QCOMPARE(scalarMemorySql(QStringLiteral(
                         "SELECT count(*) FROM chat_history WHERE thought IS NOT NULL")),
                     qint64(1));
        }
    }

    // 4b) R12-1a：OpenWake 间隔配置在提交边界执行。协议 5..1440 分钟先校验；合法值再按
    //     min/max_interval_seconds（秒→分钟换算：600s=10min、1800s=30min）夹紧成 effective。
    //     夹紧不是失败；协议非法才 schema 失败。intent 记录 requested/effective，日志可审计。
    void openWakeIntervalClampedAtCommit()
    {
        OpenWakeConfigGuard config;
        auto openWakeJson = openWakeTestJson(true, 12, 3);
        openWakeJson.insert(QStringLiteral("min_interval_seconds"), 600);      // 10 分钟
        openWakeJson.insert(QStringLiteral("max_interval_seconds"), 1800);     // 30 分钟
        openWakeJson.insert(QStringLiteral("default_interval_seconds"), 1800); // 默认 30 分钟
        QVERIFY(config.write(openWakeJson));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("openwake-interval.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        QCOMPARE(openWake.minIntervalSeconds, 600);
        QCOMPARE(openWake.maxIntervalSeconds, 1800);
        QCOMPARE(openWake.defaultIntervalSeconds, 1800);

        const auto receiveProposal = [&review, &requested](const QJsonObject &proposal) {
            review.receive(requested.last().at(0).toLongLong(),
                           requested.last().at(1).toInt(), proposal, {});
        };
        const auto intentOf = [](qlonglong id) {
            const QString text = textMemorySql(QStringLiteral(
                "SELECT intent_json FROM open_wake WHERE id=%1").arg(id));
            return QJsonDocument::fromJson(text.toUtf8()).object();
        };
        const auto nextDueSeconds = []() {
            return scalarMemorySql(QStringLiteral(
                "SELECT next_due_at-unixepoch() FROM open_wake_state WHERE scope_key='owner'"));
        };
        const auto intervalLog = [](const MessageCapture &capture) {
            for (const auto &line : capture.lines())
                if (line.message.contains(QStringLiteral("[OpenWake] interval ")))
                    return line.message;
            return QString{};
        };

        // (1) 模型给协议下界 5 分钟：按配置 min 夹到 10 分钟 effective，成功提交。
        {
            const auto wake = review.wake(48, 60, openWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("open_wake"));
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            const qlonglong id = requested.last().at(0).toLongLong();
            MessageCapture capture;
            receiveProposal(openWakeProposal(origin, QStringLiteral("rest"), QString(), 5));
            QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                     QStringLiteral("rest"));
            const auto intent = intentOf(id);
            QCOMPARE(intent.value(QStringLiteral("requested_after_minutes")).toInt(), 5);
            QCOMPARE(intent.value(QStringLiteral("after_minutes")).toInt(), 10);
            const qint64 next = nextDueSeconds();
            QVERIFY2(next >= 590 && next <= 620, qPrintable(QString::number(next)));
            const QString logged = intervalLog(capture);
            QVERIFY2(logged.contains(QStringLiteral("requested=5 effective=10 min=10 max=30")),
                     qPrintable(logged));
        }

        // (2) 模型给 900 分钟：协议合法，按 max 夹到 30 分钟 effective，成功提交。
        {
            QVERIFY(rewindOpenWakeClock());
            const auto wake = review.wake(48, 60, openWake);
            QVERIFY(wake.started);
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            const qlonglong id = requested.last().at(0).toLongLong();
            MessageCapture capture;
            receiveProposal(openWakeProposal(origin, QStringLiteral("reflect"),
                                             QStringLiteral("继续想"), 900));
            const auto intent = intentOf(id);
            QCOMPARE(intent.value(QStringLiteral("requested_after_minutes")).toInt(), 900);
            QCOMPARE(intent.value(QStringLiteral("after_minutes")).toInt(), 30);
            const qint64 next = nextDueSeconds();
            QVERIFY2(next >= 1780 && next <= 1820, qPrintable(QString::number(next)));
            const QString logged = intervalLog(capture);
            QVERIFY2(logged.contains(QStringLiteral("requested=900 effective=30 min=10 max=30")),
                     qPrintable(logged));
        }

        // (3) 2000 / 3000 分钟都超出协议 5..1440：schema 失败，不夹紧成配置值，不提交。
        const QList<int> protocolInvalid{2000, 3000};
        for (const int invalidMinutes : protocolInvalid) {
            QVERIFY(rewindOpenWakeClock());
            const auto wake = review.wake(48, 60, openWake);
            QVERIFY(wake.started);
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            const qlonglong id = requested.last().at(0).toLongLong();
            const int beforeCommitted = int(scalarMemorySql(QStringLiteral(
                "SELECT count(*) FROM open_wake WHERE state='committed'")));
            receiveProposal(openWakeProposal(origin, QStringLiteral("rest"), QString(),
                                             invalidMinutes));
            QCOMPARE(int(scalarMemorySql(QStringLiteral(
                         "SELECT count(*) FROM open_wake WHERE state='committed'"))),
                     beforeCommitted);
            const auto failure = db.reviewFailure(QStringLiteral("open_wake"),
                                                  QStringLiteral("wake/%1").arg(id));
            QCOMPARE(failure.value(QStringLiteral("last_reason")).toString(),
                     QStringLiteral("schema"));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(id)),
                     QStringLiteral("deferred"));
        }

        // (4) 模型没给 next_wake：默认间隔也走同一 effective 夹紧（30 分钟），并记录 requested。
        {
            QVERIFY(rewindOpenWakeClock());
            const auto wake = review.wake(48, 60, openWake);
            QVERIFY(wake.started);
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            const qlonglong id = requested.last().at(0).toLongLong();
            MessageCapture capture;
            receiveProposal(QJsonObject{{QStringLiteral("schema_version"), 1},
                                        {QStringLiteral("decision"), QStringLiteral("rest")},
                                        {QStringLiteral("_origin"), origin}});
            const auto intent = intentOf(id);
            QCOMPARE(intent.value(QStringLiteral("requested_after_minutes")).toInt(), 30);
            QCOMPARE(intent.value(QStringLiteral("after_minutes")).toInt(), 30);
            const QString logged = intervalLog(capture);
            QVERIFY2(logged.contains(QStringLiteral("requested=30 effective=30 min=10 max=30")),
                     qPrintable(logged));
        }
        // (5) 题述"配置下限 600 分钟"的等价配置（min=36000s / max=108000s，ConfigManager
        //     把 max 夹到 86400s=1440min）：模型给 60 分钟 → 夹到 effective=600，成功。
        //     这正是"配置 min=600、模型给 60 → effective=600"在秒→分钟单位下的语义。
        {
            auto wideJson = openWakeTestJson(true, 12, 3);
            wideJson.insert(QStringLiteral("min_interval_seconds"), 36000);      // 600 分钟
            wideJson.insert(QStringLiteral("max_interval_seconds"), 108000);     // 夹到 1440 分钟
            wideJson.insert(QStringLiteral("default_interval_seconds"), 36000);  // 默认 600 分钟
            QVERIFY(config.write(wideJson));
            const auto wideOpenWake = ConfigManager::instance().getOpenWakeConfig();
            QCOMPARE(wideOpenWake.minIntervalSeconds, 36000);
            QCOMPARE(wideOpenWake.maxIntervalSeconds, 86400);
            QVERIFY(rewindOpenWakeClock());
            const auto wake = review.wake(48, 60, wideOpenWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("open_wake"));
            const auto origin = requested.last().at(2).toJsonObject()
                                    .value(QStringLiteral("origin")).toObject();
            const qlonglong id = requested.last().at(0).toLongLong();
            MessageCapture capture;
            receiveProposal(openWakeProposal(origin, QStringLiteral("rest"), QString(), 60));
            const auto intent = intentOf(id);
            QCOMPARE(intent.value(QStringLiteral("requested_after_minutes")).toInt(), 60);
            QCOMPARE(intent.value(QStringLiteral("after_minutes")).toInt(), 600);
            const qint64 next = nextDueSeconds();
            QVERIFY2(next >= 35980 && next <= 36020, qPrintable(QString::number(next)));
            const QString logged = intervalLog(capture);
            QVERIFY2(logged.contains(QStringLiteral("requested=60 effective=600 min=600 max=1440")),
                     qPrintable(logged));
        }
    }

    // 5) 公平性：OpenWake 到期后先让出 3 次普通回顾；第 4 次领取 OpenWake。
    void openWakeFairnessAfterNonOpenJobs()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3),
                             QJsonObject{{QStringLiteral("private_writing"), true}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("openwake-fairness.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();

        for (int index = 0; index < 3; ++index) {
            QVERIFY(db.saveQATurn(QStringLiteral("write"),
                                  QStringLiteral(R"({"personal_interest":"interest-%1"})").arg(index),
                                  {}));
            // R12-1b：前台创建的是 internal 活动（review_after 初始在未来），
            // 公平性用例需要把活动拨到到期并回拨回顾冷却。
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE internal_activity SET review_after=unixepoch()-1 WHERE status='active'")));
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE thought_review_log SET started_at=started_at-120")));
            const auto wake = review.wake(12, 60, openWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("activity"));
            const auto id = requested.last().at(0).toLongLong();
            const int version = requested.last().at(1).toInt();
            // R12-1a：严格来源校验要求成功 proposal 携带 requested context 的 origin。
            const auto activityOrigin = requested.last().at(2).toJsonObject()
                                            .value(QStringLiteral("origin")).toObject();
            review.receive(id, version,
                           QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                       {QStringLiteral("reflection"), QStringLiteral("done")},
                                       {QStringLiteral("draft"), QStringLiteral("写好的段落")},
                                       {QStringLiteral("_origin"), activityOrigin}}, {});
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE thought_review_log SET started_at=started_at-120")));
        }
        QCOMPARE(db.openWakeState().value(QStringLiteral("non_open_since_due")).toInt(), 3);
        // 3 次普通任务之后，下一次优先 OpenWake（claim 成功会清零公平计数）。
        const auto wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        QVERIFY(wake.sourceRef.startsWith(QStringLiteral("wake/")));
        QCOMPARE(db.openWakeState().value(QStringLiteral("non_open_since_due")).toInt(), 0);
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT count(*) FROM open_wake WHERE state='running'")), qint64(1));
    }

    // 6) 来源校验：同 id/version 但 kind/ref/run_id/epoch 不一致的迟到回调被拒，不提交；
    //    OpenWake 必须严格携带正确 _origin，activity/reflection 同样按 kind/ref 校验。
    void originMismatchRejected()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3),
                             QJsonObject{{QStringLiteral("private_writing"), true}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("origin-mismatch.db"));
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();

        // --- OpenWake：错误的 run_id / kind 都被拒，正确 origin 才提交 ---
        auto wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        const qlonglong wakeId = requested.last().at(0).toLongLong();
        const int wakeVersion = requested.last().at(1).toInt();
        const auto openWakeContext = requested.last().at(2).toJsonObject();
        const auto openWakeOrigin = openWakeContext.value(QStringLiteral("origin")).toObject();
        QCOMPARE(openWakeOrigin.value(QStringLiteral("kind")).toString(), QStringLiteral("open_wake"));
        QCOMPARE(openWakeOrigin.value(QStringLiteral("id")).toInteger(), wakeId);
        QVERIFY(openWakeOrigin.value(QStringLiteral("run_id")).toString().size() > 0);
        QVERIFY(openWakeOrigin.value(QStringLiteral("ref")).toString()
                    .startsWith(QStringLiteral("wake/")));
        QVERIFY(openWakeContext.value(QStringLiteral("current_input")).isNull());
        QCOMPARE(openWakeContext.value(QStringLiteral("allow_contact")).toBool(true), false);

        auto forged = openWakeOrigin;
        forged.insert(QStringLiteral("run_id"), QStringLiteral("forged-run"));
        review.receive(wakeId, wakeVersion, openWakeProposal(forged, QStringLiteral("rest")), {});
        QCOMPARE(textMemorySql(QStringLiteral("SELECT state FROM open_wake ORDER BY id DESC LIMIT 1")),
                 QStringLiteral("running"));
        QVERIFY(db.reviewFailure(QStringLiteral("open_wake"),
                                 QStringLiteral("wake/%1").arg(wakeId)).isEmpty());

        forged = openWakeOrigin;
        forged.insert(QStringLiteral("kind"), QStringLiteral("reflection"));
        forged.insert(QStringLiteral("ref"), QStringLiteral("reflection/%1").arg(wakeId));
        review.receive(wakeId, wakeVersion, openWakeProposal(forged, QStringLiteral("rest")), {});
        QCOMPARE(textMemorySql(QStringLiteral("SELECT state FROM open_wake ORDER BY id DESC LIMIT 1")),
                 QStringLiteral("running"));
        review.receive(wakeId, wakeVersion,
                       openWakeProposal(openWakeOrigin, QStringLiteral("rest")), {});
        QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                 QStringLiteral("rest"));

        // --- Activity：origin.kind/ref 不一致 -> 不提交；正确 origin 才提交 ---
        QVERIFY(rewindOpenWakeClock());
        QVERIFY(seedLegacyThoughtAgent(db, QStringLiteral("雨声")) > 0);
        QVERIFY(execMemorySql(QStringLiteral("UPDATE thought_review_log SET started_at=started_at-120")));
        auto activityWake = review.wake(12, 60);
        QVERIFY(activityWake.started);
        QCOMPARE(activityWake.kind, QStringLiteral("activity"));
        const qlonglong activityId = requested.last().at(0).toLongLong();
        const int activityVersion = requested.last().at(1).toInt();
        const auto activityOrigin = requested.last().at(2).toJsonObject()
                                        .value(QStringLiteral("origin")).toObject();
        auto forgedActivity = activityOrigin;
        forgedActivity.insert(QStringLiteral("kind"), QStringLiteral("reflection"));
        forgedActivity.insert(QStringLiteral("ref"),
                              QStringLiteral("reflection/%1").arg(activityId));
        review.receive(activityId, activityVersion,
                       QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                   {QStringLiteral("reflection"), QStringLiteral("late")},
                                   {QStringLiteral("draft"), QStringLiteral("late")},
                                   {QStringLiteral("_origin"), forgedActivity}}, {});
        QCOMPARE(db.activityById(activityId).value(QStringLiteral("result")).toObject()
                     .value(QStringLiteral("status")).toString(),
                 QStringLiteral("active"));
        review.receive(activityId, activityVersion,
                       QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                   {QStringLiteral("reflection"), QStringLiteral("done")},
                                   {QStringLiteral("draft"), QStringLiteral("done")},
                                   {QStringLiteral("_origin"), activityOrigin}}, {});
        QCOMPARE(db.activityById(activityId).value(QStringLiteral("result")).toObject()
                     .value(QStringLiteral("status")).toString(),
                 QStringLiteral("completed"));

        // --- Reflection：epoch 不一致被拒，正确 origin 才落库 ---
        QVERIFY(execMemorySql(QStringLiteral("UPDATE thought_review_log SET started_at=started_at-120")));
        const auto turn = seedRuntimeReflectionSource(db, QStringLiteral("origin-mismatch"));
        QVERIFY(turn > 0);
        auto reflectionWake = review.wake(12, 60);
        QVERIFY(reflectionWake.started);
        QCOMPARE(reflectionWake.kind, QStringLiteral("reflection"));
        const int reflectionVersion = requested.last().at(1).toInt();
        const auto reflectionOrigin = requested.last().at(2).toJsonObject()
                                          .value(QStringLiteral("origin")).toObject();
        auto forgedReflection = reflectionOrigin;
        forgedReflection.insert(QStringLiteral("epoch"), 7);
        review.receive(turn, reflectionVersion,
                       QJsonObject{{QStringLiteral("choice"), QStringLiteral("rest")},
                                   {QStringLiteral("_origin"), forgedReflection}}, {});
        QCOMPARE(textMemorySql(QStringLiteral(
                     "SELECT state FROM private_reflection WHERE turn_id=%1").arg(turn)),
                 QStringLiteral("pending"));
        QVERIFY(db.reviewFailure(QStringLiteral("reflection"),
                                 QStringLiteral("reflection/%1").arg(turn)).isEmpty());
        review.receive(turn, reflectionVersion,
                       QJsonObject{{QStringLiteral("choice"), QStringLiteral("rest")},
                                   {QStringLiteral("_origin"), reflectionOrigin}}, {});
        QVERIFY(textMemorySql(QStringLiteral(
                    "SELECT state FROM private_reflection WHERE turn_id=%1").arg(turn))
                != QStringLiteral("pending"));
    }

    // 6b) R12-1a：四类来源都必须携带服务端 _origin；缺失/不匹配一律 stale_callback
    //     丢弃（不提交、不记失败），匹配的 origin 正常提交。非 OpenWake 来源的 runId
    //     在领取时生成，随 requested context 下发并要求回显。
    void strictOriginRequiredForAllSources()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 12, 3),
                             QJsonObject{{QStringLiteral("private_writing"), true}}));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("strict-origin.db"));
        MemoryManager db(path);
        QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto openWake = ConfigManager::instance().getOpenWakeConfig();
        const auto lastContext = [&requested] {
            return requested.last().at(2).toJsonObject();
        };
        const auto lastOrigin = [&lastContext] {
            return lastContext().value(QStringLiteral("origin")).toObject();
        };
        const auto receiveAtLast = [&review, &requested](const QJsonObject &proposal,
                                                         const QString &error = {}) {
            review.receive(requested.last().at(0).toLongLong(),
                           requested.last().at(1).toInt(), proposal, error);
        };
        const auto forgedRunId = [](const QJsonObject &origin) {
            auto forged = origin;
            forged.insert(QStringLiteral("run_id"), QStringLiteral("forged-run"));
            return forged;
        };

        // --- Activity：缺失 / runId 不匹配 -> 不提交、不记失败；匹配 -> 提交 ---
        QVERIFY(seedLegacyThoughtAgent(db, QStringLiteral("雨声")) > 0);
        auto wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("activity"));
        const auto activityOrigin = lastOrigin();
        QCOMPARE(activityOrigin.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("activity"));
        QVERIFY(!activityOrigin.value(QStringLiteral("run_id")).toString().isEmpty());
        const qlonglong activityId = activityOrigin.value(QStringLiteral("id")).toInteger();
        const QString activityRef = activityOrigin.value(QStringLiteral("ref")).toString();
        const auto activityStatus = [&db, activityId]() {
            return db.activityById(activityId).value(QStringLiteral("result")).toObject()
                .value(QStringLiteral("status")).toString();
        };
        receiveAtLast(QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                  {QStringLiteral("reflection"), QStringLiteral("missing")}});
        QCOMPARE(activityStatus(), QStringLiteral("active"));
        QVERIFY(db.reviewFailure(QStringLiteral("activity"), activityRef).isEmpty());
        receiveAtLast(QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                  {QStringLiteral("reflection"), QStringLiteral("forged")},
                                  {QStringLiteral("_origin"), forgedRunId(activityOrigin)}});
        QCOMPARE(activityStatus(), QStringLiteral("active"));
        QVERIFY(db.reviewFailure(QStringLiteral("activity"), activityRef).isEmpty());
        receiveAtLast(QJsonObject{{QStringLiteral("status"), QStringLiteral("completed")},
                                  {QStringLiteral("reflection"), QStringLiteral("done")},
                                  {QStringLiteral("draft"), QStringLiteral("写下来的成果")},
                                  {QStringLiteral("_origin"), activityOrigin}});
        QCOMPARE(activityStatus(), QStringLiteral("completed"));

        // --- Reflection：缺失 / runId 不匹配 -> 保持 pending；匹配 -> 落库 ---
        QVERIFY(execMemorySql(QStringLiteral(
            "UPDATE thought_review_log SET started_at=started_at-120")));
        const auto reflectionTurn = seedRuntimeReflectionSource(db, QStringLiteral("strict-origin"));
        QVERIFY(reflectionTurn > 0);
        wake = review.wake(12, 60);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("reflection"));
        const auto reflectionOrigin = lastOrigin();
        QCOMPARE(reflectionOrigin.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("reflection"));
        QVERIFY(!reflectionOrigin.value(QStringLiteral("run_id")).toString().isEmpty());
        const QString reflectionRef = QStringLiteral("reflection/%1").arg(reflectionTurn);
        const auto reflectionState = [reflectionTurn]() {
            return textMemorySql(QStringLiteral(
                "SELECT state FROM private_reflection WHERE turn_id=%1").arg(reflectionTurn));
        };
        receiveAtLast(QJsonObject{{QStringLiteral("choice"), QStringLiteral("rest")}});
        QCOMPARE(reflectionState(), QStringLiteral("pending"));
        QVERIFY(db.reviewFailure(QStringLiteral("reflection"), reflectionRef).isEmpty());
        receiveAtLast(QJsonObject{{QStringLiteral("choice"), QStringLiteral("rest")},
                                  {QStringLiteral("_origin"), forgedRunId(reflectionOrigin)}});
        QCOMPARE(reflectionState(), QStringLiteral("pending"));
        QVERIFY(db.reviewFailure(QStringLiteral("reflection"), reflectionRef).isEmpty());
        receiveAtLast(QJsonObject{{QStringLiteral("choice"), QStringLiteral("rest")},
                                  {QStringLiteral("_origin"), reflectionOrigin}});
        QVERIFY(reflectionState() != QStringLiteral("pending"));

        // --- Concern：缺失 / runId 不匹配 -> 保持 pending；匹配 -> keep 落库 ---
        QVERIFY(execMemorySql(QStringLiteral(
            "UPDATE thought_review_log SET started_at=started_at-120")));
        const auto concernTurn =
            seedRuntimeReflectionSource(db, QStringLiteral("strict-origin-concern"));
        QVERIFY(concernTurn > 0);
        const auto concernClaim = db.claimPrivateReflection(12, 60);
        QCOMPARE(concernClaim.value(QStringLiteral("id")).toInteger(), concernTurn);
        QVERIFY(db.finishPrivateReflection(
            concernTurn, concernClaim.value(QStringLiteral("version")).toInt(),
            QStringLiteral("consider"), QStringLiteral("窗台还没擦完"),
            QJsonObject{}, QJsonArray{}, QJsonObject{}, QString{},
            QJsonObject{{QStringLiteral("topic"), QStringLiteral("窗台")},
                        {QStringLiteral("next_check_after_minutes"), 1}}));
        {
            RawSqlConnection raw(path, QStringLiteral("strict-origin-concern-due"));
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral(
                "UPDATE private_reflection SET next_check_at=unixepoch()-1 "
                "WHERE turn_id=%1").arg(concernTurn)));
        }
        QVERIFY(execMemorySql(QStringLiteral(
            "UPDATE thought_review_log SET started_at=started_at-120")));
        wake = review.wake(12, 60);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("concern"));
        const auto concernOrigin = lastOrigin();
        QCOMPARE(concernOrigin.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("concern"));
        QVERIFY(!concernOrigin.value(QStringLiteral("run_id")).toString().isEmpty());
        const QString concernRef = QStringLiteral("concern/%1").arg(concernTurn);
        const auto concernState = [concernTurn]() {
            return textMemorySql(QStringLiteral(
                "SELECT state FROM private_reflection WHERE turn_id=%1").arg(concernTurn));
        };
        const QJsonObject keepProposal{{QStringLiteral("concern_action"), QStringLiteral("keep")},
                                       {QStringLiteral("forget"),
                                        QJsonObject{{QStringLiteral("next_check_after_minutes"), 0}}}};
        receiveAtLast(keepProposal);
        QCOMPARE(concernState(), QStringLiteral("pending"));
        QVERIFY(db.reviewFailure(QStringLiteral("concern"), concernRef).isEmpty());
        auto forgedConcern = keepProposal;
        forgedConcern.insert(QStringLiteral("_origin"), forgedRunId(concernOrigin));
        receiveAtLast(forgedConcern);
        QCOMPARE(concernState(), QStringLiteral("pending"));
        QVERIFY(db.reviewFailure(QStringLiteral("concern"), concernRef).isEmpty());
        auto matchedKeep = keepProposal;
        matchedKeep.insert(QStringLiteral("_origin"), concernOrigin);
        receiveAtLast(matchedKeep);
        QCOMPARE(concernState(), QStringLiteral("consider"));
        QCOMPARE(scalarMemorySql(QStringLiteral(
                     "SELECT next_check_at FROM private_reflection WHERE turn_id=%1")
                     .arg(concernTurn)), qint64(0));

        // --- OpenWake：缺失 / runId 不匹配 -> 保持 running；匹配 -> committed ---
        QVERIFY(rewindOpenWakeClock());
        wake = review.wake(12, 60, openWake);
        QVERIFY(wake.started);
        QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        const auto openWakeOrigin = lastOrigin();
        QCOMPARE(openWakeOrigin.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("open_wake"));
        const qlonglong wakeId = openWakeOrigin.value(QStringLiteral("id")).toInteger();
        const QString wakeRef = QStringLiteral("wake/%1").arg(wakeId);
        const auto wakeState = [wakeId]() {
            return textMemorySql(QStringLiteral(
                "SELECT state FROM open_wake WHERE id=%1").arg(wakeId));
        };
        // 合法 proposal 但不带 _origin：拒绝且不记失败。
        auto missingOriginWake = openWakeProposal(openWakeOrigin, QStringLiteral("rest"));
        missingOriginWake.remove(QStringLiteral("_origin"));
        receiveAtLast(missingOriginWake);
        QCOMPARE(wakeState(), QStringLiteral("running"));
        QVERIFY(db.reviewFailure(QStringLiteral("open_wake"), wakeRef).isEmpty());
        receiveAtLast(openWakeProposal(forgedRunId(openWakeOrigin), QStringLiteral("rest")));
        QCOMPARE(wakeState(), QStringLiteral("running"));
        QVERIFY(db.reviewFailure(QStringLiteral("open_wake"), wakeRef).isEmpty());
        receiveAtLast(openWakeProposal(openWakeOrigin, QStringLiteral("rest")));
        QCOMPARE(db.openWakeState().value(QStringLiteral("last_outcome")).toString(),
                 QStringLiteral("rest"));
    }

    // 6c) R12-1a：LLMService 的终态 proposal 由服务端覆盖写入 _origin，模型自填同名字段
    //     不生效；回调携带的是本次领取的服务端来源身份。
    void llmServiceOverridesModelOrigin()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("origin-echo.db")));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            // 模型伪造一个完全不同的 _origin；服务端必须用它自己的 origin 覆盖。
            return QStringLiteral(
                R"({"schema_version":1,"decision":"rest","next_wake":{"mode":"after",)"
                R"("after_minutes":30},"_origin":{"kind":"activity","ref":"thought/99",)"
                R"("id":99,"version":1,"run_id":"model-forged","scope":"owner","epoch":0}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        const QJsonObject serverOrigin{
            {QStringLiteral("kind"), QStringLiteral("open_wake")},
            {QStringLiteral("ref"), QStringLiteral("wake/7")},
            {QStringLiteral("id"), 7},
            {QStringLiteral("version"), 1},
            {QStringLiteral("run_id"), QStringLiteral("server-run")},
            {QStringLiteral("scope"), QStringLiteral("owner")},
            {QStringLiteral("epoch"), 3}};
        const QJsonObject thread{
            {QStringLiteral("kind"), QStringLiteral("open_wake")},
            {QStringLiteral("origin"), serverOrigin},
            {QStringLiteral("scope"), QStringLiteral("owner")},
            {QStringLiteral("trigger"), QStringLiteral("due")},
            {QStringLiteral("allow_contact"), false}};
        model.requestPrivateReview(7, 1, thread);
        QTRY_VERIFY_WITH_TIMEOUT(finished.count() >= 1, 8000);
        const auto proposal = finished.first().at(2).toJsonObject();
        const auto echoed = proposal.value(QStringLiteral("_origin")).toObject();
        QCOMPARE(echoed.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("open_wake"));
        QCOMPARE(echoed.value(QStringLiteral("run_id")).toString(),
                 QStringLiteral("server-run"));
        QCOMPARE(echoed.value(QStringLiteral("id")).toInteger(), qint64(7));
        QCOMPARE(echoed.value(QStringLiteral("epoch")).toInteger(), qint64(3));
    }

    // 7) 失败接线：Reflection/OpenWake 失败写 MemoryManager 持久失败并按退避重试；
    //    用户 yield 不增失败计数。
    void persistentFailureWired()
    {
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(false, 12, 3), {{"private_writing", true}}));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("failure-reflection.db"));
            const auto turn = seedRuntimeReflectionSource(db, QStringLiteral("failure"));
            QVERIFY(turn > 0);
            const QString ref = QStringLiteral("reflection/%1").arg(turn);
            PrivateReview review(db);
            QSignalSpy requested(&review, &PrivateReview::requested);
            auto wake = review.wake(12, 60);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("reflection"));
            // R12-1a：失败回调同样必须携带服务端 origin，否则按 stale_callback 丢弃。
            const auto firstFailureOrigin = requested.last().at(2).toJsonObject()
                                                .value(QStringLiteral("origin")).toObject();
            review.receive(requested.last().at(0).toLongLong(),
                           requested.last().at(1).toInt(),
                           QJsonObject{{QStringLiteral("_origin"), firstFailureOrigin}},
                           QStringLiteral("network_error"));
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            auto failure = db.reviewFailure(QStringLiteral("reflection"), ref);
            QCOMPARE(failure.value(QStringLiteral("consecutive_failures")).toInt(), 1);
            const qint64 retry = failure.value(QStringLiteral("next_retry_at")).toInteger();
            QVERIFY2(retry - now >= 115 && retry - now <= 125,
                     qPrintable(QString::number(retry - now)));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM private_reflection WHERE turn_id=%1").arg(turn)),
                     QStringLiteral("deferred"));
            // 退避期内不立即重领。
            const auto blocked = review.wake(12, 60);
            QVERIFY(!blocked.started);
            // 模拟退避时间已过 -> 第二次失败累计到 2，退避 300 秒。
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE private_reflection SET eligible_at=unixepoch()-1 WHERE turn_id=%1").arg(turn)));
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE thought_review_log SET started_at=started_at-500")));
            wake = review.wake(12, 60);
            QVERIFY(wake.started);
            const auto secondFailureOrigin = requested.last().at(2).toJsonObject()
                                                 .value(QStringLiteral("origin")).toObject();
            review.receive(requested.last().at(0).toLongLong(),
                           requested.last().at(1).toInt(),
                           QJsonObject{{QStringLiteral("_origin"), secondFailureOrigin}},
                           QStringLiteral("network_error"));
            failure = db.reviewFailure(QStringLiteral("reflection"), ref);
            QCOMPARE(failure.value(QStringLiteral("consecutive_failures")).toInt(), 2);
            const qint64 retry2 = failure.value(QStringLiteral("next_retry_at")).toInteger();
            QVERIFY2(retry2 - QDateTime::currentSecsSinceEpoch() >= 295
                         && retry2 - QDateTime::currentSecsSinceEpoch() <= 305,
                     qPrintable(QString::number(retry2 - QDateTime::currentSecsSinceEpoch())));
            // 用户插话 yield：立即放回队列，不增加失败计数。
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE private_reflection SET eligible_at=unixepoch()-1 WHERE turn_id=%1").arg(turn)));
            QVERIFY(execMemorySql(QStringLiteral(
                "UPDATE thought_review_log SET started_at=started_at-500")));
            wake = review.wake(12, 60);
            QVERIFY(wake.started);
            review.yieldAttention(QStringLiteral("incoming_message"));
            QCOMPARE(db.reviewFailure(QStringLiteral("reflection"), ref)
                         .value(QStringLiteral("consecutive_failures")).toInt(), 2);
            const qint64 immediate = scalarMemorySql(QStringLiteral(
                "SELECT eligible_at-unixepoch() FROM private_reflection WHERE turn_id=%1").arg(turn));
            QVERIFY2(immediate >= -2 && immediate <= 2, qPrintable(QString::number(immediate)));
        }
        // OpenWake：失败写入同一张 review_failure 表，源状态 deferred，调度推到 next_retry。
        QVERIFY(config.write(openWakeTestJson(true, 12, 3)));
        {
            QTemporaryDir dir;
            MemoryManager db(dir.filePath("failure-openwake.db"));
            QVERIFY(db.ensureOpenWakeScheduled(QStringLiteral("owner"), 0));
            PrivateReview review(db);
            QSignalSpy requested(&review, &PrivateReview::requested);
            const auto openWake = ConfigManager::instance().getOpenWakeConfig();
            auto wake = review.wake(12, 60, openWake);
            QVERIFY(wake.started);
            QCOMPARE(wake.kind, QStringLiteral("open_wake"));
            const qlonglong id = requested.last().at(0).toLongLong();
            const int version = requested.last().at(1).toInt();
            const auto wakeOrigin = requested.last().at(2).toJsonObject()
                                        .value(QStringLiteral("origin")).toObject();
            review.receive(id, version,
                           QJsonObject{{QStringLiteral("_origin"), wakeOrigin}},
                           QStringLiteral("network_error"));
            const QString ref = QStringLiteral("wake/%1").arg(id);
            auto failure = db.reviewFailure(QStringLiteral("open_wake"), ref);
            QCOMPARE(failure.value(QStringLiteral("consecutive_failures")).toInt(), 1);
            QVERIFY(failure.value(QStringLiteral("next_retry_at")).toInteger() > 0);
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(id)),
                     QStringLiteral("deferred"));
            const qint64 scheduled = scalarMemorySql(QStringLiteral(
                "SELECT next_due_at-unixepoch() FROM open_wake_state WHERE scope_key='owner'"));
            QVERIFY2(scheduled > 100 && scheduled <= 125,
                     qPrintable(QString::number(scheduled)));
            const auto blocked = review.wake(12, 60, openWake);
            QVERIFY(!blocked.started);
            // 退避期过后重新领取；yield（主动让出）不新增失败、不写 current_activity。
            QVERIFY(rewindOpenWakeClock());
            wake = review.wake(12, 60, openWake);
            QVERIFY(wake.started);
            const qlonglong secondId = requested.last().at(0).toLongLong();
            review.yieldAttention(QStringLiteral("incoming_message"));
            QCOMPARE(textMemorySql(QStringLiteral(
                         "SELECT state FROM open_wake WHERE id=%1").arg(secondId)),
                     QStringLiteral("deferred"));
            QVERIFY(db.reviewFailure(QStringLiteral("open_wake"),
                                     QStringLiteral("wake/%1").arg(secondId)).isEmpty());
            const qint64 immediate = scalarMemorySql(QStringLiteral(
                "SELECT next_due_at-unixepoch() FROM open_wake_state WHERE scope_key='owner'"));
            QVERIFY2(immediate >= -2 && immediate <= 2, qPrintable(QString::number(immediate)));
            QVERIFY(db.attentionState(QStringLiteral("current_activity")).isEmpty());
        }
    }

    void initTestCase()
    {
        qputenv("MAKO_WAKE_OBSERVE","0");
        qRegisterMetaType<MemoryAgentResult>("MemoryAgentResult");
    }

    void searchReadAndRejectUnknownHandle()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_search.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();

        QVERIFY(mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup,
                                  QStringLiteral("30001"), QStringLiteral("message"),
                                  QStringLiteral("我提议吃火锅"), QStringLiteral("a-1"),
                                  QStringLiteral("in"), QStringLiteral("20002"),
                                  QStringLiteral("小明"), QString(),
                                  now.addSecs(-120)));
        QVERIFY(mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup,
                                  QStringLiteral("30001"), QStringLiteral("message"),
                                  QStringLiteral("火锅不错"), QStringLiteral("a-2"),
                                  QStringLiteral("in"), QStringLiteral("20001"),
                                  QStringLiteral("主人"), QString(),
                                  now.addSecs(-60)));
        QVERIFY(mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup,
                                  QStringLiteral("39999"), QStringLiteral("message"),
                                  QStringLiteral("另一个群的火锅"), QStringLiteral("a-3"),
                                  QStringLiteral("in"), QStringLiteral("20002"),
                                  QStringLiteral("小明"), QString(),
                                  now.addSecs(-30)));

        MemoryAgentScope scope = ownerGroupScope(QStringLiteral("30001"), now);
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const QJsonObject result = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("火锅")},
                        {QStringLiteral("kinds"), QJsonArray{QStringLiteral("recent")}},
                        {QStringLiteral("limit"), 5}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray items = result.value(QStringLiteral("items")).toArray();
        QVERIFY(!items.isEmpty());
        const QString id = items.first().toObject().value(QStringLiteral("id")).toString();
        QVERIFY(id.startsWith(QStringLiteral("recent:")));

        const QJsonObject forgedScope = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("火锅")},
                        {QStringLiteral("viewer"), QStringLiteral("owner")}},
            &error);
        QCOMPARE(forgedScope.value(QStringLiteral("error")).toString(),
                 QStringLiteral("invalid_arguments"));

        const QJsonObject otherGroup = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("另一个群")},
                        {QStringLiteral("kinds"), QJsonArray{QStringLiteral("recent")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(otherGroup.value(QStringLiteral("items")).toArray().isEmpty());

        const QJsonObject readResult = tools.execute(
            QStringLiteral("memory_read"),
            QJsonObject{{QStringLiteral("ids"), QJsonArray{id}}}, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(readResult.value(QStringLiteral("items")).toArray().size(), 1);

        const QJsonObject denied = tools.execute(
            QStringLiteral("memory_read"),
            QJsonObject{{QStringLiteral("ids"), QJsonArray{QStringLiteral("claim:99999")}}},
            &error);
        QCOMPARE(denied.value(QStringLiteral("error")).toString(),
                 QStringLiteral("denied"));
    }

    void claimsAreScopedAndRelatedStaysInSession()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_claims.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        const qlonglong interactionId = makeInteraction(
            mm, QStringLiteral("30002"),
            QStringLiteral("我喜欢吃火锅"), QStringLiteral("20001"),
            QStringLiteral("主人"));
        QVERIFY(interactionId > 0);

        ClaimDraft ownerClaim;
        ownerClaim.assertedByPersonId = QStringLiteral("owner");
        ownerClaim.aboutPersonId = QStringLiteral("owner");
        ownerClaim.privacyOwnerPersonId = QStringLiteral("owner");
        ownerClaim.statement = QStringLiteral("我喜欢吃火锅");
        ownerClaim.privacyLevel = 1;

        ClaimDraft thirdPartyClaim;
        thirdPartyClaim.assertedByPersonId = QStringLiteral("qq:20002");
        thirdPartyClaim.aboutPersonId = QStringLiteral("qq:20002");
        thirdPartyClaim.privacyOwnerPersonId = QStringLiteral("qq:20002");
        thirdPartyClaim.statement = QStringLiteral("小明喜欢火锅");
        thirdPartyClaim.privacyLevel = 1;

        QVERIFY(mm.saveInteractionSummaryWithClaims(
            interactionId, QStringLiteral("关于火锅的交流"),
            QStringLiteral("legacy"), QString(),
            {ownerClaim, thirdPartyClaim}, QStringLiteral("ready")));

        MemoryAgentScope ownerScope = ownerGroupScope(QStringLiteral("30002"), now);
        MemoryAgentTools tools(&mm, ownerScope);
        QString error;
        const QJsonObject result = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("火锅")},
                        {QStringLiteral("kinds"),
                         QJsonArray{QStringLiteral("summary"), QStringLiteral("claim")}},
                        {QStringLiteral("limit"), 8}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray items = result.value(QStringLiteral("items")).toArray();
        QVERIFY(!items.isEmpty());
        bool sawOwnerClaim = false;
        bool sawThirdParty = false;
        QString summaryId;
        for (const QJsonValue &value : items) {
            const QJsonObject item = value.toObject();
            const QString text = item.value(QStringLiteral("text")).toString();
            if (item.value(QStringLiteral("kind")).toString()
                == QStringLiteral("claim")) {
                if (text.contains(QStringLiteral("我喜欢吃火锅"))) {
                    sawOwnerClaim = true;
                }
                if (text.contains(QStringLiteral("小明喜欢火锅"))) {
                    sawThirdParty = true;
                }
            }
            if (item.value(QStringLiteral("kind")).toString()
                == QStringLiteral("summary")) {
                summaryId = item.value(QStringLiteral("id")).toString();
            }
        }
        QVERIFY(sawOwnerClaim);
        QVERIFY(!sawThirdParty);
        QVERIFY(!summaryId.isEmpty());

        const QJsonObject related = tools.execute(
            QStringLiteral("memory_related"),
            QJsonObject{{QStringLiteral("id"), summaryId},
                        {QStringLiteral("limit"), 8}}, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        for (const QJsonValue &value :
             related.value(QStringLiteral("items")).toArray()) {
            QVERIFY(!value.toObject().value(QStringLiteral("text")).toString()
                         .contains(QStringLiteral("小明喜欢火锅")));
        }

        // 非 Owner 私聊：不得注入群级 summary；只能看到 viewer 自己的 claim。
        MemoryAgentScope viewerScope = ownerGroupScope(QStringLiteral("30002"), now);
        viewerScope.channel = Channel::kQQPrivate;
        viewerScope.sessionId = QStringLiteral("20002");
        viewerScope.viewerPersonId = QStringLiteral("qq:20002");
        viewerScope.viewerIsOwner = false;
        viewerScope.access.channel = Channel::kQQPrivate;
        viewerScope.access.sessionId = QStringLiteral("20002");
        viewerScope.access.viewerPersonId = QStringLiteral("qq:20002");
        viewerScope.access.viewerIsOwner = false;
        viewerScope.access.membershipVerified = true;
        MemoryAgentTools viewerTools(&mm, viewerScope);
        const QJsonObject viewerSummary = viewerTools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("火锅")},
                        {QStringLiteral("kinds"), QJsonArray{QStringLiteral("summary")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(viewerSummary.value(QStringLiteral("items")).toArray().isEmpty());

        const QJsonObject viewerClaims = viewerTools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("火锅")},
                        {QStringLiteral("kinds"), QJsonArray{QStringLiteral("claim")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray viewerItems =
            viewerClaims.value(QStringLiteral("items")).toArray();
        bool sawViewerClaim = false;
        for (const QJsonValue &value : viewerItems) {
            const QString text = value.toObject().value(QStringLiteral("text")).toString();
            QVERIFY(!text.contains(QStringLiteral("我喜欢吃火锅")));
            if (text.contains(QStringLiteral("小明喜欢火锅"))) {
                sawViewerClaim = true;
            }
        }
        QVERIFY(sawViewerClaim);
    }

    void unsafeParticipantNamesCanBeRequeued()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_requeue.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        QVERIFY(mm.appendRawEvent(QStringLiteral("qq"), Channel::kQQGroup,
                                  QStringLiteral("30007"), QStringLiteral("message"),
                                  QStringLiteral("测试"), QStringLiteral("r-1"),
                                  QStringLiteral("in"), QStringLiteral("20002"),
                                  QStringLiteral("坏名字"), QString(),
                                  now.addSecs(-60)));
        const QList<RawEvent> events = mm.getUnprocessedGroupEvents(
            QStringLiteral("30007"), 10);
        QVERIFY(!events.isEmpty());
        InteractionDraft draft;
        draft.channel = Channel::kQQGroup;
        draft.sessionId = QStringLiteral("30007");
        draft.startedAt = events.first().occurredAt;
        draft.endedAt = events.first().occurredAt;
        draft.sourceEventIds = {QString::number(events.first().id)};
        draft.participants = {{QStringLiteral("20002"),
                               QStringLiteral("坏\n\x00名字")}};
        const qlonglong id = mm.createInteractionBatch(
            draft, {events.first().id});
        QVERIFY(id > 0);
        QVERIFY(mm.markInteractionSummaryFailed(id));
        QVERIFY(mm.markInteractionSummaryFailed(id));
        QVERIFY(mm.markInteractionSummaryFailed(id));

        const QList<qlonglong> ids =
            mm.getFailedInteractionsWithUnsafeParticipantNames(10);
        QVERIFY(ids.contains(id));
        QVERIFY(mm.resetInteractionSummaryForRetry(id));
        QVERIFY(mm.getPendingInteractionIds(10).contains(id));
    }

    void timeRangeParsesAfterMidnight()
    {
        const QDateTime now(QDate(2026, 10, 31), QTime(1, 3));
        const MemoryTimeRange afternoon = MemoryTimeRangePlanner::parse(
            QStringLiteral("今天下午群聊聊了什么"), now);
        QVERIFY(afternoon.valid);
        QCOMPARE(afternoon.from, QDateTime(QDate(2026, 10, 30), QTime(12, 0)));
        QCOMPARE(afternoon.to, QDateTime(QDate(2026, 10, 30), QTime(18, 0)));

        const MemoryTimeRange yesterdayMorning = MemoryTimeRangePlanner::parse(
            QStringLiteral("昨天上午聊了什么"), now);
        QVERIFY(yesterdayMorning.valid);
        QCOMPARE(yesterdayMorning.from,
                 QDateTime(QDate(2026, 10, 30), QTime(6, 0)));
        QCOMPARE(yesterdayMorning.to,
                 QDateTime(QDate(2026, 10, 30), QTime(12, 0)));

        const MemoryTimeRange dawn = MemoryTimeRangePlanner::parse(
            QStringLiteral("今天凌晨"), now);
        QVERIFY(dawn.valid);
        QCOMPARE(dawn.from, QDateTime(QDate(2026, 10, 31), QTime(0, 0)));
        QVERIFY(!MemoryTimeRangePlanner::parse(QStringLiteral("今天天气不错"), now).valid);

        const MemoryTimeRange lastNight = MemoryTimeRangePlanner::parse(
            QStringLiteral("刚刚修复了系统，昨晚吃了什么"), now);
        QVERIFY(lastNight.valid);
        QCOMPARE(lastNight.from, QDateTime(QDate(2026, 10, 30), QTime(18, 0)));
        QCOMPARE(lastNight.to, QDateTime(QDate(2026, 10, 31), QTime(0, 0)));

        const MemoryTimeRange justNow = MemoryTimeRangePlanner::parse(
            QStringLiteral("刚刚发生了什么"), now);
        QVERIFY(justNow.valid);
        QCOMPARE(justNow.from, now.addSecs(-30 * 60));
        QCOMPARE(justNow.to, now.addSecs(1));
    }

    void summarySearchUsesTimeRange()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_time_range.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        const QDateTime at(now.date().addDays(-1), QTime(14, 0));
        const qlonglong interactionId = makeInteractionAt(
            mm, QStringLiteral("30005"), at,
            QStringLiteral("冰鸟技能怎么选"), QStringLiteral("20001"),
            QStringLiteral("主人"));
        QVERIFY(interactionId > 0);
        QVERIFY(mm.saveInteractionSummary(interactionId,
                                          QStringLiteral("讨论了冰鸟技能选择"),
                                          QStringLiteral("ready")));

        MemoryAgentScope scope = ownerGroupScope(QStringLiteral("30005"), now);
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const QJsonObject result = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("昨天下午聊了什么")},
                        {QStringLiteral("kinds"), QJsonArray{QStringLiteral("summary")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray items = result.value(QStringLiteral("items")).toArray();
        QVERIFY(!items.isEmpty());
        QVERIFY(items.first().toObject().value(QStringLiteral("text")).toString()
                    .contains(QStringLiteral("冰鸟技能")));
    }

    void timeRangeRanksOlderMatchingSummary()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_summary_rank.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        const QDate date = now.date().addDays(-1);
        const QString groupId = QStringLiteral("30008");

        const qlonglong dinnerId = makeInteractionAt(
            mm, groupId, QDateTime(date, QTime(19, 19)),
            QStringLiteral("我晚上吃烤肉啦"), QStringLiteral("20001"),
            QStringLiteral("主人"));
        QVERIFY(dinnerId > 0);
        QVERIFY(mm.saveInteractionSummary(
            dinnerId, QStringLiteral("在线蹲个网名说晚上吃烤肉，希望有人陪自己一起吃"),
            QStringLiteral("ready")));

        for (int i = 0; i < 10; ++i) {
            const qlonglong id = makeInteractionAt(
                mm, groupId,
                QDateTime(date, QTime(22, i)),
                QStringLiteral("普通群聊内容 %1").arg(i),
                QStringLiteral("20002"), QStringLiteral("群友"));
            QVERIFY(id > 0);
            QVERIFY(mm.saveInteractionSummary(
                id, QStringLiteral("普通群聊内容 %1").arg(i),
                QStringLiteral("ready")));
        }

        MemoryAgentScope scope = ownerGroupScope(groupId, now);
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const QJsonObject result = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"),
                         QStringLiteral("昨天晚上吃了什么")},
                        {QStringLiteral("kinds"),
                         QJsonArray{QStringLiteral("summary")}},
                        {QStringLiteral("limit"), 8}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray items = result.value(QStringLiteral("items")).toArray();
        QVERIFY(!items.isEmpty());
        QVERIFY2(items.first().toObject().value(QStringLiteral("text")).toString()
                     .contains(QStringLiteral("烤肉")),
                 "19:19 dinner summary must outrank newer non-matching summaries");
    }

    void agentTimeArgsOverrideAmbiguousNow()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_time_args.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        const QDate date = now.date().addDays(-1);
        const QString groupId = QStringLiteral("30009");
        const qlonglong dinnerId = makeInteractionAt(
            mm, groupId, QDateTime(date, QTime(19, 19)),
            QStringLiteral("我晚上吃烤肉啦"), QStringLiteral("20001"),
            QStringLiteral("主人"));
        QVERIFY(dinnerId > 0);
        QVERIFY(mm.saveInteractionSummary(
            dinnerId, QStringLiteral("在线蹲个网名说晚上吃烤肉"),
            QStringLiteral("ready")));

        MemoryAgentScope scope = ownerGroupScope(groupId, now);
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const QJsonObject result = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{
                {QStringLiteral("query"),
                 QStringLiteral("刚刚修复了系统，昨晚吃了什么")},
                {QStringLiteral("kinds"), QJsonArray{QStringLiteral("summary")}},
                {QStringLiteral("time_from"),
                 QDateTime(date, QTime(18, 0)).toString(Qt::ISODate)},
                {QStringLiteral("time_to"),
                 QDateTime(date.addDays(1), QTime(0, 0)).toString(Qt::ISODate)}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonArray items = result.value(QStringLiteral("items")).toArray();
        QVERIFY(!items.isEmpty());
        QVERIFY(items.first().toObject().value(QStringLiteral("text")).toString()
                    .contains(QStringLiteral("烤肉")));

        const QJsonObject missingTo = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("昨晚")},
                        {QStringLiteral("time_from"),
                         QDateTime(date, QTime(18, 0)).toString(Qt::ISODate)}},
            &error);
        QCOMPARE(missingTo.value(QStringLiteral("error")).toString(),
                 QStringLiteral("invalid_time_range"));

        const QJsonObject reversed = tools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{
                {QStringLiteral("query"), QStringLiteral("昨晚")},
                {QStringLiteral("time_from"),
                 QDateTime(date, QTime(20, 0)).toString(Qt::ISODate)},
                {QStringLiteral("time_to"),
                 QDateTime(date, QTime(18, 0)).toString(Qt::ISODate)}},
            &error);
        QCOMPARE(reversed.value(QStringLiteral("error")).toString(),
                 QStringLiteral("invalid_time_range"));
    }

    void planValidationRejectsScopeAndIsoTime()
    {
        const QJsonObject validNeed{
            {QStringLiteral("id"), QStringLiteral("need-1")},
            {QStringLiteral("query"), QStringLiteral("昨晚聊了什么")},
            {QStringLiteral("kinds"), QJsonArray{QStringLiteral("summary")}},
            {QStringLiteral("source_hint"), QStringLiteral("current_group")},
            {QStringLiteral("time"),
             QJsonObject{{QStringLiteral("expression"), QStringLiteral("昨晚")},
                         {QStringLiteral("target"), QStringLiteral("message_time")}}}};
        MemoryRecallPlan plan;
        QString error;
        QVERIFY2(MemoryRecallPlan::fromJson(
                     QJsonObject{{QStringLiteral("needs"),
                                  QJsonArray{validNeed}}},
                     &plan, &error),
                 qPrintable(error));
        QCOMPARE(plan.needs.size(), 1);
        QVERIFY(plan.needs.first().hasTime);
        QCOMPARE(plan.needs.first().timeTarget, MemoryTimeTarget::MessageTime);

        const QJsonObject forgedTime{
            {QStringLiteral("id"), QStringLiteral("need-1")},
            {QStringLiteral("query"), QStringLiteral("x")},
            {QStringLiteral("time"),
             QJsonObject{{QStringLiteral("expression"), QStringLiteral("昨晚")},
                         {QStringLiteral("from"), QStringLiteral("2026-10-30T18:00:00+08:00")}}}};
        QVERIFY(!MemoryRecallPlan::fromJson(
            QJsonObject{{QStringLiteral("needs"), QJsonArray{forgedTime}}},
            &plan, &error));

        const QJsonObject forgedScope{
            {QStringLiteral("id"), QStringLiteral("need-1")},
            {QStringLiteral("query"), QStringLiteral("x")},
            {QStringLiteral("group_id"), QStringLiteral("1094382543")}};
        QVERIFY(!MemoryRecallPlan::fromJson(
            QJsonObject{{QStringLiteral("needs"), QJsonArray{forgedScope}}},
            &plan, &error));

        QJsonArray tooMany;
        for (int i = 0; i < 5; ++i) {
            tooMany.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("need-%1").arg(i)},
                {QStringLiteral("query"), QStringLiteral("x")}});
        }
        QVERIFY(!MemoryRecallPlan::fromJson(
            QJsonObject{{QStringLiteral("needs"), tooMany}}, &plan, &error));
    }

    void resolverParsesCompositeAndUnresolved()
    {
        const QDateTime anchor(QDate(2026, 10, 31), QTime(2, 14));
        const QString zone = QStringLiteral("Asia/Shanghai");

        const MemoryResolvedTime lastNight = MemoryTimeResolver::resolve(
            QStringLiteral("昨晚"), MemoryTimeTarget::MessageTime, anchor, zone);
        QVERIFY(lastNight.valid);
        QCOMPARE(lastNight.from, QDateTime(QDate(2026, 10, 30), QTime(18, 0)));
        QCOMPARE(lastNight.to, QDateTime(QDate(2026, 10, 31), QTime(0, 0)));

        const MemoryResolvedTime lastWednesday = MemoryTimeResolver::resolve(
            QStringLiteral("上周三晚上"), MemoryTimeTarget::MessageTime, anchor, zone);
        QVERIFY(lastWednesday.valid);
        QCOMPARE(lastWednesday.from, QDateTime(QDate(2026, 10, 21), QTime(18, 0)));
        QCOMPARE(lastWednesday.to, QDateTime(QDate(2026, 10, 22), QTime(0, 0)));

        const MemoryResolvedTime afternoon = MemoryTimeResolver::resolve(
            QStringLiteral("今天下午"), MemoryTimeTarget::MessageTime, anchor, zone);
        QVERIFY(afternoon.valid);
        QCOMPARE(afternoon.from, QDateTime(QDate(2026, 10, 30), QTime(12, 0)));
        QCOMPARE(afternoon.interpretation,
                 QStringLiteral("previous_completed_period"));

        const MemoryResolvedTime justNow = MemoryTimeResolver::resolve(
            QStringLiteral("刚刚"), MemoryTimeTarget::MessageTime, anchor, zone);
        QVERIFY(justNow.valid);
        QCOMPARE(justNow.from, anchor.addSecs(-30 * 60));

        const MemoryResolvedTime unresolved = MemoryTimeResolver::resolve(
            QStringLiteral("不存在的日期"), MemoryTimeTarget::MessageTime, anchor, zone);
        QVERIFY(!unresolved.valid);
        QCOMPARE(unresolved.interpretation, QStringLiteral("unresolved"));
    }

    void executorDeduplicatesNeedsAndKeepsPartial()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("agent_multi_need.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        const QDate date = now.date().addDays(-1);
        const QString groupId = QStringLiteral("30010");
        const qlonglong dinnerId = makeInteractionAt(
            mm, groupId, QDateTime(date, QTime(19, 19)),
            QStringLiteral("晚上吃烤肉"), QStringLiteral("20001"),
            QStringLiteral("主人"));
        QVERIFY(dinnerId > 0);
        QVERIFY(mm.saveInteractionSummary(
            dinnerId, QStringLiteral("主人说晚上吃烤肉"), QStringLiteral("ready")));

        MemoryAgentScope scope = ownerGroupScope(groupId, now);
        scope.timezone = QStringLiteral("Asia/Shanghai");
        MemoryRecallNeed first;
        first.id = QStringLiteral("need-1");
        first.query = QStringLiteral("烤肉");
        first.kinds = {QStringLiteral("summary")};
        first.hasTime = true;
        first.timeExpression = QStringLiteral("昨晚");
        MemoryRecallNeed second = first;
        second.id = QStringLiteral("need-2");
        MemoryRecallNeed third = first;
        third.id = QStringLiteral("need-3");
        third.timeExpression = QStringLiteral("不存在的日期");
        MemoryRecallNeed eventTime = first;
        eventTime.id = QStringLiteral("need-4");
        eventTime.timeTarget = MemoryTimeTarget::EventTime;
        MemoryRecallPlan plan;
        plan.needs = {first, second, third, eventTime};

        MemoryExecutor executor(&mm, scope);
        const MemoryAgentResult result = executor.execute(plan);
        QCOMPARE(result.items.size(), 1);
        QCOMPARE(result.items.first().matchedNeedIds.size(), 3);
        QCOMPARE(result.status, QStringLiteral("partial"));
        QCOMPARE(result.needs.size(), 4);
        QCOMPARE(result.needs.at(0).status, QStringLiteral("success"));
        QCOMPARE(result.needs.at(1).status, QStringLiteral("success"));
        QCOMPARE(result.needs.at(2).status, QStringLiteral("unresolved"));
        QCOMPARE(result.needs.at(3).status, QStringLiteral("fallback"));
        QVERIFY(result.needs.at(3).interpretation.contains(
            QStringLiteral("event_time_message_time_fallback")));
        QVERIFY(result.items.first().id.startsWith(QStringLiteral("item:")));
    }

    void toolSearchKeepsAssistantExpression()
    {
        QTemporaryDir dir;
        MemoryManager mm(dir.filePath("assistant-tool.db"));
        RequestMeta meta;
        meta.channel = Channel::kQQPrivate;
        meta.sessionId = meta.actorId = QStringLiteral("10101");
        meta.eventId = QStringLiteral("assistant-tool");
        SentenceText answer;
        answer.zhText = QStringLiteral("好呀");
        answer.jaText = QStringLiteral("いいよ");
        QVERIFY(mm.saveQATurn(QStringLiteral("我答应你"), QStringLiteral("{}"),
                              {answer}, meta));
        MemoryAgentScope scope = ownerPrivateScope(QDateTime::currentDateTime(), false);
        scope.sessionId = QStringLiteral("10101");
        scope.access.sessionId = QStringLiteral("10101");
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const auto result = tools.execute(QStringLiteral("memory_search"),
            QJsonObject{{"query",QStringLiteral("好呀")},
                        {"kinds",QJsonArray{QStringLiteral("chat_history")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        bool foundAssistant = false;
        for (const auto &value : result.value(QStringLiteral("items")).toArray()) {
            const auto item = value.toObject();
            if (item.value(QStringLiteral("speaker_role")).toString()
                == QStringLiteral("assistant")) {
                foundAssistant = true;
                QCOMPARE(item.value(QStringLiteral("derived")).toString(),
                         QStringLiteral("assistant_expression"));
                QVERIFY(!item.value(QStringLiteral("person_id")).toString().isEmpty());
            }
        }
        QVERIFY(foundAssistant);
    }

    void toolSearchDoesNotDropOldTurns()
    {
        QTemporaryDir dir;
        MemoryManager mm(dir.filePath("old-turns.db"));
        RequestMeta meta;
        meta.channel = Channel::kQQPrivate;
        meta.sessionId = meta.actorId = QStringLiteral("10101");
        for (int i = 0; i < 220; ++i) {
            meta.eventId = QStringLiteral("old-%1").arg(i);
            QVERIFY(mm.saveQATurn(QStringLiteral("旧记录%1").arg(i),
                                  QStringLiteral("{}"), {}, meta));
        }
        MemoryAgentScope scope = ownerPrivateScope(QDateTime::currentDateTime(), false);
        scope.sessionId = QStringLiteral("10101");
        scope.access.sessionId = QStringLiteral("10101");
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const auto result = tools.execute(QStringLiteral("memory_search"),
            QJsonObject{{"query",QStringLiteral("旧记录0")},
                        {"kinds",QJsonArray{QStringLiteral("chat_history")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        bool found = false;
        for (const auto &value : result.value(QStringLiteral("items")).toArray()) {
            if (value.toObject().value(QStringLiteral("text")).toString()
                == QStringLiteral("旧记录0"))
                found = true;
        }
        QVERIFY(found);
    }

    void ownerGroupToolCannotSeeCrossChannelPrivateChat()
    {
        QTemporaryDir dir;
        MemoryManager mm(dir.filePath("tool-cross.db"));
        RequestMeta privateMeta;
        privateMeta.channel = Channel::kQQPrivate;
        privateMeta.sessionId = privateMeta.actorId = QStringLiteral("10101");
        privateMeta.eventId = QStringLiteral("private-secret");
        QVERIFY(mm.saveQATurn(QStringLiteral("私聊秘密"), QStringLiteral("{}"), {}, privateMeta));
        RequestMeta groupMeta;
        groupMeta.channel = Channel::kQQGroup;
        groupMeta.sessionId = QStringLiteral("30001");
        groupMeta.actorId = QStringLiteral("10101");
        groupMeta.eventId = QStringLiteral("group-secret");
        QVERIFY(mm.saveQATurn(QStringLiteral("公开内容"), QStringLiteral("{}"), {}, groupMeta));

        MemoryAgentScope scope = ownerGroupScope(QStringLiteral("30001"), QDateTime::currentDateTime());
        scope.ownerCrossChannelPrivate = true;
        scope.recentQueryTemplate.viewerIds = {privateMeta.actorId};
        RequestMeta other = privateMeta;
        other.sessionId = other.actorId = "404";
        other.eventId = "unrelated-private";
        other.subject = "qq:404";
        QVERIFY(mm.saveQATurn("其他人的私聊秘密", "{}", {}, other));
        MemoryAgentTools tools(&mm, scope);
        QString error;
        const auto result = tools.execute(QStringLiteral("memory_search"),
            QJsonObject{{"query",QStringLiteral("私聊秘密")},
                        {"kinds",QJsonArray{QStringLiteral("chat_history")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        bool found = false;
        for (const auto &value : result.value(QStringLiteral("items")).toArray())
            if (value.toObject().value(QStringLiteral("text")).toString()
                == QStringLiteral("私聊秘密"))
                found = true;
        QVERIFY(!found);
        QVERIFY(!QJsonDocument(result).toJson().contains(QString("私聊秘密").toUtf8()));

        MemoryAgentScope localOnly =
            ownerGroupScope(QStringLiteral("30001"), QDateTime::currentDateTime());
        localOnly.ownerCrossChannelPrivate = false;
        localOnly.otherChannelsVisible = false;
        localOnly.accessScope = QStringLiteral("current_group");
        MemoryAgentTools localTools(&mm, localOnly);
        const auto localResult = localTools.execute(
            QStringLiteral("memory_search"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("私聊秘密")},
                        {"kinds", QJsonArray{QStringLiteral("chat_history")}}},
            &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(!QJsonDocument(localResult).toJson().contains(QString("私聊秘密").toUtf8()));
    }

    void dashScopeProvidersParseMockResponses()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QByteArray capturedRerankRequest;
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, &capturedRerankRequest] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, &capturedRerankRequest] {
                const auto bytes = socket->readAll();
                const auto header = bytes.indexOf("\r\n\r\n");
                if (header < 0)
                    return;
                const bool rerankRequest = bytes.contains("\"documents\"");
                if (rerankRequest)
                    capturedRerankRequest = bytes.mid(header + 4);
                const QJsonObject response = rerankRequest
                    ? QJsonObject{{"output", QJsonObject{{"results",
                        QJsonArray{QJsonObject{{"index", 1}, {"relevance_score", 0.9}},
                                  QJsonObject{{"index", 0}, {"relevance_score", 0.2}}}}}}}
                    : QJsonObject{{"data", QJsonArray{QJsonObject{{"embedding",
                        QJsonArray{0.1, 0.2}}, {"index", 0}}}},
                        {"model", "text-embedding-v4"}};
                const auto body = QJsonDocument(response).toJson(QJsonDocument::Compact);
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                              "Connection: close\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        DashScopeEmbeddingProvider embedding(QUrl(base + QStringLiteral("/embeddings")),
                                             QStringLiteral("test-key"),
                                             QStringLiteral("text-embedding-v4"), 2);
        QVector<float> vector;
        QString error;
        QVERIFY2(embedding.embed(QStringLiteral("你好"), &vector, &error), qPrintable(error));
        QCOMPARE(vector.size(), 2);
        QCOMPARE(vector.at(0), 0.1f);
        QCOMPARE(vector.at(1), 0.2f);

        QList<MemoryEvidence> candidates;
        MemoryEvidence first;
        first.text = QStringLiteral("第一");
        MemoryEvidence second;
        second.text = QStringLiteral("第二");
        candidates << first << second;
        DashScopeReranker reranker(QUrl(base + QStringLiteral("/rerank")),
                                   QStringLiteral("test-key"));
        const auto ranked = reranker.rerank(QStringLiteral("查询"), candidates, 2, &error);
        QCOMPARE(ranked.size(), 2);
        QCOMPARE(ranked.first().text, QStringLiteral("第二"));
        const auto sent = QJsonDocument::fromJson(capturedRerankRequest).object();
        const auto documents = sent.value(QStringLiteral("input")).toObject()
                                   .value(QStringLiteral("documents")).toArray();
        QCOMPARE(documents.size(), 2);
        QCOMPARE(documents.at(0).toString(), QStringLiteral("第一"));
        QCOMPARE(documents.at(1).toString(), QStringLiteral("第二"));
    }

    void retrievalDatabasePathPrefersCurrentManager()
    {
        QTemporaryDir dir;
        MemoryManager configured(dir.filePath("configured.db"));
        MemoryManager current(dir.filePath("current.db"));
        LLMService model(QStringLiteral("test"));
        QCOMPARE(model.retrievalDatabasePath(),
                 ConfigManager::instance().getMemoryPath());
        model.setMemoryManager(&current);
        QCOMPARE(model.retrievalDatabasePath(), current.databasePath());
        QVERIFY(model.retrievalDatabasePath() != configured.databasePath());
    }

    void retrievalWorkerUsesOwnConnection()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("retrieval-worker.db");
        {
            MemoryManager db(path);
            RequestMeta meta;
            meta.channel = Channel::kQQPrivate;
            meta.sessionId = meta.actorId = QStringLiteral("10101");
            meta.eventId = QStringLiteral("worker-turn");
            QVERIFY(db.saveQATurn(QStringLiteral("worker 测试内容"),
                                  QStringLiteral("{}"), {}, meta));
        }
        RetrievalRequest request;
        request.query = QStringLiteral("worker");
        request.terms = {QStringLiteral("worker")};
        request.subject = QStringLiteral("user");
        request.viewerPersonId = QStringLiteral("owner");
        request.viewerIsOwner = true;
        request.currentChannel = Channel::kQQPrivate;
        request.currentSession = QStringLiteral("10101");
        request.excludeCurrent = false;
        MemoryRetrievalWorker worker(path, request, {}, {}, {}, 0, {}, {}, {});
        QSignalSpy finished(&worker, &MemoryRetrievalWorker::finished);
        worker.run();
        QCOMPARE(finished.size(), 1);
        const auto result = finished.first().first().value<RetrievalResult>();
        QVERIFY(!result.evidence.isEmpty());
    }

    void foregroundRecallContinuations_data()
    {
        QTest::addColumn<bool>("proactive");
        QTest::addColumn<QString>("protocol");
        QTest::newRow("active-native") << true << QStringLiteral("native");
        QTest::newRow("active-envelope") << true << QStringLiteral("json_envelope");
        QTest::newRow("legacy-setting-native") << false << QStringLiteral("native");
        QTest::newRow("legacy-setting-envelope") << false << QStringLiteral("json_envelope");
    }

    void foregroundRecallContinuations()
    {
        QFETCH(QString, protocol);
        QFETCH(bool, proactive);
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        const QJsonObject memory{{"agent_mode","legacy"},{"agent_protocol",protocol}};
        QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",
            QJsonDocument(QJsonObject{{"memory",memory}}).toJson(), nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("history.db"));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = "user";
        meta.eventId = meta.runId = "synthetic";
        const QString meeting = QStringLiteral("野餐集合点叫蓝桥。");
        const QString backup = QStringLiteral("备用地点叫白塔。");
        const auto now = QDateTime::currentDateTime();
        meta.receivedAtUtc = now.addDays(-1).toUTC();
        QVERIFY(db.saveQATurn(meeting,"{}",{},meta));
        meta.eventId = meta.runId = "synthetic-backup";
        meta.receivedAtUtc = now.toUTC();
        QVERIFY(db.saveQATurn(backup,"{}",{},meta));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        const bool native = protocol == "native";
        serveCompletions(server,bodies,[native, proactive](int n) {
            if (proactive && n > 2) return defaultProactiveExpressionReply();
            if (n > 2) return QStringLiteral(R"({"sentences":[{"zh_text":"蓝桥和白塔","ja_text":"はい","tags":{"emotion":"happy"}}]})");
            const QJsonObject anchor{{"type","relative_day"},{"offset", n == 1 ? -1 : 0}};
            const QJsonObject time{{"expression",n == 1 ? "昨天" : "今天"},{"target","message_time"},
                                   {"frame",QJsonObject{{"anchor",anchor}}}};
            QJsonObject args{{"needs",QJsonArray{QJsonObject{{"id","place"},{"time",time},
                {"query",n == 1 ? "集合点" : "备用地点"},{"kinds",QJsonArray{"chat_history"}}}}}};
            if (!native) args["action"] = "recall";
            return QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact));
        },[native](int n){return QString(native && n <= 2 ? "tool_calls" : "stop");},
          [](int){return QJsonObject{};}, native);
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy spoken(&model,&LLMService::sentencesReady);
        if (proactive) {
            QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
            model.requestProactiveExpression({{"target",QJsonObject{{"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}}});
            QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
            QCOMPARE(done.first().first().toJsonObject()["state"].toString(),QString("expressed"));
        } else {
        model.askDeepSeek("那次碰面约在哪里，下雨又去哪里？",{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(spoken.size(),1,8000);
        }
        QCOMPARE(bodies.size(),3);
        const auto first = QJsonDocument::fromJson(bodies.first()).object();
        if (native) QCOMPARE(first["tool_choice"].toString(),QString("auto"));
        for (int n=1; n<=2; ++n) {
            QSet<QString> ids;
            int results = 0;
            for (const auto &value : QJsonDocument::fromJson(bodies.at(n)).object()["messages"].toArray()) {
                const auto msg = value.toObject();
                const auto content = msg["content"].toString();
                if (native && msg.contains("tool_calls"))
                    QCOMPARE(msg["reasoning_content"].toString(),QString("mock-round"));
                if (native ? msg["role"] == "tool" : content.startsWith("【MEMORY_AGENT_DATA")) {
                    const auto json = native ? content : content.sliced(content.indexOf(QLatin1Char('{'))).trimmed();
                    const auto payload = QJsonDocument::fromJson(json.toUtf8()).object();
                    QVERIFY(!payload.contains("error"));
                    QStringList texts;
                    for (const auto &item : payload["items"].toArray()) {
                        const auto id = item.toObject()["id"].toString();
                        QVERIFY(!id.isEmpty() && !ids.contains(id));
                        ids.insert(id);
                        texts.append(item.toObject()["text"].toString());
                    }
                    QVERIFY2(texts.contains(results == 0 ? meeting : backup),qPrintable(content));
                    if (results == 0) QVERIFY(!texts.contains(backup));
                    ++results;
                }
            }
            QCOMPARE(results,n);
        }
    }

    void proactiveReadsOverviewHandle_data()
    {
        QTest::addColumn<bool>("native");
        QTest::newRow("native") << true;
        QTest::newRow("envelope") << false;
    }

    void proactiveReadsOverviewHandle()
    {
        QFETCH(bool,native);
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        const QJsonObject settings{{"qq",QJsonObject{{"group_memory_enabled",true},{"group_memory_allow",QJsonArray{30001}}}},
            {"memory",QJsonObject{{"owner_cross_channel_private",true},{"agent_protocol",native ? "native" : "json_envelope"}}}};
        QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",QJsonDocument(settings).toJson(),nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("overview.db"));
        QString summary = "A group observation in the morning";
        auto id = makeInteractionAt(db,"30001",QDateTime(QDate::currentDate(),QTime(8,0)),"hello","20001","owner");
        QVERIFY(id > 0);
        QVERIFY(db.saveInteractionSummary(id,summary,"ready"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        QString handle;
        serveCompletions(server,bodies,[&](int n) -> QString {
            if (n == 1) {
                QJsonObject args{
                    {"mode","overview"},
                    {"needs",QJsonArray{QJsonObject{
                        {"id","a"},
                        {"query","group"},
                        {"time",QJsonObject{
                            {"expression","今天"},
                            {"target","message_time"},
                            {"frame",QJsonObject{
                                {"anchor",QJsonObject{{"type","relative_day"},{"offset",0}}},
                                {"span",QJsonObject{{"type","day"}}}}}}}}}}};
                if (!native) args["action"] = "recall";
                return QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact));
            }
            if (n == 2) {
                for (const auto &v : QJsonDocument::fromJson(bodies.last()).object()["messages"].toArray()) {
                    const auto msg = v.toObject();
                    const auto content = msg["content"].toString();
                    if (msg["role"] != "tool" && !content.startsWith("【MEMORY_AGENT_DATA")) continue;
                    const auto payload = QJsonDocument::fromJson(content.mid(content.indexOf('{')).toUtf8()).object();
                    for (const auto &bucketValue : payload["buckets"].toArray()) {
                        const auto bucket = bucketValue.toObject();
                        if (bucket["count"].toInt() <= 0) continue;
                        handle = bucket["handles"].toArray().first().toString();
                        break;
                    }
                }
                QJsonObject args{{"handles",QJsonArray{handle}}};
                if (!native) args["action"] = "read";
                return QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact));
            }
            return defaultProactiveExpressionReply();
        },[native](int n){return QString(native && n<=2 ? "tool_calls" : "stop");},[](int){return QJsonObject{};},native);
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{{"channel","pet"},{"session_id","default"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
        QVERIFY(!handle.isEmpty());
        QCOMPARE(bodies.size(),3);
        int results = 0;
        for (const auto &v : QJsonDocument::fromJson(bodies.last()).object()["messages"].toArray()) {
            const auto msg = v.toObject();
            const auto content = msg["content"].toString();
            if (msg["role"] != "tool" && !content.startsWith("【MEMORY_AGENT_DATA")) continue;
            if (++results != 2) continue;
            const auto payload = QJsonDocument::fromJson(content.mid(content.indexOf('{')).toUtf8()).object();
            QVERIFY2(!payload.contains("error"),qPrintable(content));
            QVERIFY(content.contains(summary));
        }
        QCOMPARE(results,2);
    }

    void proactiveTargetPreservesAuthorizedGroup()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        const QJsonObject settings{
            {"qq",QJsonObject{{"group_memory_enabled",true},
                              {"group_memory_allow",QJsonArray{30001}}}},
            {"memory",QJsonObject{{"long_term_memory_enabled",true}}}};
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "setting.json",QJsonDocument(settings).toJson(),nullptr));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("proactive-group.db"));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int){return defaultProactiveExpressionReply();});
        LLMService model("test",nullptr,
            QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{
            {"channel",Channel::kQQGroup},{"session_id","30001"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
        QCOMPARE(done.first().first().toJsonObject()["state"].toString(),QString("expressed"));
        QCOMPARE(bodies.size(),1);
        QVERIFY(!QJsonDocument::fromJson(bodies.first()).object().contains("tools"));
    }

    void nonImmediateConcernIntent_data()
    {
        QTest::addColumn<QString>("timing");
        QTest::addColumn<QJsonValue>("reason");
        QTest::addColumn<QString>("rejection");
        QTest::newRow("private") << QString("private") << QJsonValue("think about the book") << QString();
        QTest::newRow("next-chat") << QString("next_chat") << QJsonValue("ask about the book when relevant") << QString();
        QTest::newRow("none") << QString("none") << QJsonValue() << QString();
        QTest::newRow("absent-reason") << QString("private") << QJsonValue(QJsonValue::Undefined) << QString("contact_reason_missing");
        QTest::newRow("blank-reason") << QString("private") << QJsonValue("   ") << QString("contact_reason_missing");
        QTest::newRow("missing-reason") << QString("next_chat") << QJsonValue() << QString("contact_reason_missing");
        QTest::newRow("invalid-reason") << QString("private") << QJsonValue(42) << QString("contact_reason_invalid");
        QTest::newRow("long-reason") << QString("private") << QJsonValue(QString(241, 'a')) << QString("contact_reason_too_long");
    }

    void nonImmediateConcernIntent()
    {
        QFETCH(QString,timing);
        QFETCH(QJsonValue,reason);
        QFETCH(QString,rejection);
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        const auto path = dir.filePath("contact-retention.db");
        auto store = std::make_unique<MemoryManager>(path);
        int version = 0;
        const auto turn = seedDueConcernForSemanticReview(*store, path, "contact-retention", &version);
        QVERIFY(turn > 0);
        const QJsonObject proposal{{"concern_action","contact"},{"note","Consider the book later."},
            {"contact",QJsonObject{{"timing",timing},{"reason",reason},{"topic","book"},
                {"motivation",QJsonObject{{"type","self_desire"},{"summary","I might ask."}}},
                {"claims",QJsonArray{}}}}};
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[&proposal](int) {
            return QString::fromUtf8(QJsonDocument(proposal).toJson(QJsonDocument::Compact));
        });
        auto model = std::make_unique<LLMService>(
            "test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model->setMemoryManager(store.get());
        QSignalSpy finished(model.get(), &LLMService::privateReviewFinished);
        model->requestPrivateReview(turn, version, QJsonObject{{"kind","concern"}});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,8000);
        QCOMPARE(bodies.size(),1);
        const auto result = finished.first().at(2).toJsonObject();
        QVERIFY(finished.first().at(3).toString().isEmpty());
        const auto contact = result.value("contact").toObject();
        QVERIFY(contact.value("semantic_status").toString() != QString("retained"));
        const auto committed = store->finishConcernReview(turn,version,result);
        QVERIFY2(committed,qPrintable(committed.failure));
        QCOMPARE(committed.contactRejection,rejection);
        const bool kept = rejection.isEmpty() && timing != "none";
        QCOMPARE(textMemorySql("SELECT outcome FROM reflection_contact"),kept ? QString("retained") : QString());
        QVERIFY(!store->hasProposedContact(turn,version));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),qint64(0));
        if (kept) {
            RequestMeta viewer;
            viewer.channel = Channel::kPet;
            viewer.sessionId = Channel::kDefaultSession;
            viewer.subject = "user";
            viewer.longTermMemoryEnabled = true;
            model.reset();
            store.reset();
            MemoryManager reopened(path);
            const auto prior = reopened.recentPrivateReflection(viewer, QJsonArray{turn}, true);
            QCOMPARE(prior.value("contact_timing").toString(),timing);
            QCOMPARE(prior.value("contact_outcome").toString(),QString("retained"));
            QVERIFY(!prior.contains("handed_off_message"));
            QTcpServer chat;
            QVERIFY(chat.listen(QHostAddress::LocalHost));
            QList<QByteArray> requests;
            serveCompletions(chat, requests, [](int) {
                return QStringLiteral(R"({"sentences":[{"zh_text":"好","ja_text":"はい","tags":{"emotion":"happy"}}]})");
            });
            LLMService foreground("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(chat.serverPort())));
            foreground.setMemoryManager(&reopened);
            QSignalSpy spoken(&foreground, &LLMService::sentencesReady);
            foreground.askDeepSeek("book", {}, viewer);
            QTRY_VERIFY_WITH_TIMEOUT(!spoken.isEmpty(), 8000);
            QVERIFY(!requests.isEmpty());
            QVERIFY(requests.last().contains(reason.toString().toUtf8()));
            QVERIFY(requests.last().contains("retained"));
            auto correction = viewer;
            correction.eventId = correction.runId = "retained-intent-correction";
            const QString cancel = QStringLiteral("之前看海的计划取消，不用再问了。");
            const auto correctionTurn = reopened.recordInput(cancel, correction, true);
            QVERIFY(correctionTurn > turn);
            QVERIFY(reopened.recordQuiet(correctionTurn, "close"));
            QVERIFY(reopened.resolveConcern(turn, correctionTurn, "cancelled", "current_input"));
            foreground.askDeepSeek(QStringLiteral("之前的看海安排还有什么要处理吗？"),
                                   reopened.getHistoryTurn(10, viewer.channel, viewer.sessionId, 0), viewer);
            QTRY_COMPARE_WITH_TIMEOUT(spoken.size(), 2, 8000);
            QVERIFY(requests.last().contains(cancel.toUtf8()));
            QVERIFY(!requests.last().contains(reason.toString().toUtf8()));
            QVERIFY(!reopened.hasProposedContact(turn, version));
            QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
        }
    }

    // Opt-in wire compatibility check. Synthetic history only, no dispatcher.
    void proactiveNativeHistoryWire_data()
    {
        QTest::addColumn<bool>("live");
        QTest::newRow("mock") << false;
        QTest::newRow("provider") << true;
    }

    void proactiveNativeHistoryWire()
    {
        QFETCH(bool,live);
        const auto key = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url = qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (live && (key.isEmpty() || url.isEmpty())) QSKIP("Opt-in synthetic provider check");
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("wire.db"));
        RequestMeta meta;
        meta.subject="user";
        meta.channel="pet";
        meta.sessionId="default";
        meta.eventId=meta.runId="wire-synthetic";
        SentenceText sentence;
        sentence.zhText="Hello";
        QVERIFY(db.saveQATurn("Hello",defaultProactiveExpressionReply(),{sentence},meta));
        QTcpServer server;
        QList<QByteArray> bodies;
        if (!live) {
            QVERIFY(server.listen(QHostAddress::LocalHost));
            serveCompletions(server,bodies,[](int){return defaultProactiveExpressionReply();});
        }
        LLMService model(live ? key : QString("test"),nullptr,
            live ? QUrl(url) : QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy requests(&model,&LLMService::chatRequestPrepared);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"source_kind","reflection"},{"topic","A book"},
            {"target",QJsonObject{{"channel","pet"},{"session_id","default"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,60000);
        QVERIFY(!requests.isEmpty());
        const auto first=requests.first().first().toJsonObject();
        QCOMPARE(first["tool_choice"].toString(),QString("auto"));
        bool sawReply=false;
        for (const auto &value:first["messages"].toArray()) {
            const auto row=value.toObject();
            if (row["role"]=="assistant") {
                sawReply=true;
                QVERIFY(row["reasoning_content"].isString());
                QVERIFY(row["reasoning_content"].toString().isEmpty());
            }
        }
        QVERIFY(sawReply);
        if (!live) QCOMPARE(QJsonDocument::fromJson(bodies.first()).object(),first);
        for (const auto &args:requests)
            QVERIFY(!QJsonDocument(args.first().toJsonObject()).toJson().contains(QStringLiteral("【记忆工具协议】").toUtf8()));
        const auto result=done.first().first().toJsonObject();
        qInfo()<<"[Acceptance] wire requests="<<requests.size()<<"state="<<result["state"].toString();
        QVERIFY(result["state"]=="expressed" || result["state"]=="declined");
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),qint64(0));
    }

    void proactiveClaimAuthority_data()
    {
        QTest::addColumn<QString>("relation");
        QTest::addColumn<QString>("handle");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<int>("http");
        QTest::newRow("history") << QString("reported_fact") << QString("user") << QString("historical_fact") << 200;
        QTest::newRow("assistant-history") << QString("assistant_expression") << QString("assistant") << QString("assistant_expression") << 400;
        QTest::newRow("inference-basis") << QString("current_inference") << QString("user") << QString("current_inference") << 422;
        QTest::newRow("role-mismatch") << QString("assistant_expression") << QString("user") << QString("expression_ref_authority_mismatch") << 200;
        QTest::newRow("time-is-not-a-source") << QString("historical_fact") << QString("time_context") << QString("expression_ref_unregistered") << 200;
        QTest::newRow("review-origin-is-not-user-evidence") << QString("historical_fact") << QString("origin") << QString("expression_ref_unregistered") << 200;
        QTest::newRow("invented-self-alias") << QString("reported_fact") << QString("mixed") << QString("expression_ref_unregistered") << 200;
        QTest::newRow("retry-fails") << QString("reported_fact") << QString("user") << QString("network_error") << 403;
    }

    void proactiveClaimAuthority()
    {
        QFETCH(QString, relation);
        QFETCH(QString, handle);
        QFETCH(QString, expected);
        QFETCH(int, http);
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("claim-authority.db"));
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = "user";
        meta.eventId = meta.runId = "claim-fixture";
        SentenceText earlierReply;
        earlierReply.zhText = QStringLiteral("你好呀。");
        QVERIFY(db.saveQATurn(QStringLiteral("周五打算去取订好的绘本。"),
                              defaultProactiveExpressionReply(), {earlierReply}, meta));
        const auto history = db.getHistoryTurn(1, meta.channel, meta.sessionId, 0);
        QCOMPARE(history.size(), 1);
        const auto turn = history.first().id;
        const auto user = QStringLiteral("chat/%1").arg(turn);
        const auto assistant = QStringLiteral("reply/%1").arg(turn);
        const QJsonArray refs = handle == "time_context" ? QJsonArray{handle}
                             : handle == "origin" ? QJsonArray{QString("reflection/%1").arg(turn)}
                             : handle == "mixed" ? QJsonArray{user, "self/" + user}
                             : QJsonArray{handle == "assistant" ? assistant : user};
        auto answer = QJsonDocument::fromJson(defaultProactiveExpressionReply().toUtf8()).object();
        answer.remove("action_claims");
        auto decision = answer.value("evidence_decision").toObject();
        decision.insert("claims", QJsonArray{QJsonObject{
            {"sentence_index",0}, {"relation", relation}, {"refs", refs},
            {"text", handle == "assistant" ? QStringLiteral("我上回问候过你。")
                                          : QStringLiteral("你说过周五打算去取绘本。")}}});
        answer.insert("evidence_decision",decision);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&answer](int) {
            return QString::fromUtf8(QJsonDocument(answer).toJson(QJsonDocument::Compact));
        }, [](int){return QString("stop");}, [](int){return QJsonObject{};}, false,
        [http](int attempt) {
            if (http == 403) return QByteArray(attempt == 1 ? "400 Bad Request" : "403 Forbidden");
            if (attempt == 1 && http == 400) return QByteArray("400 Bad Request");
            if (attempt == 1 && http == 422) return QByteArray("422 Unprocessable Entity");
            return QByteArray("200 OK");
        });
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy complete(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{{"channel","pet"},{"session_id","default"}}},
            {"evidence_claims",QJsonArray{QJsonObject{{"refs",QJsonArray{"time_context",user}}}}}});
        QTRY_COMPARE_WITH_TIMEOUT(complete.size(),1,8000);
        QCOMPARE(bodies.size(), http == 200 ? 1 : 2);
        QVERIFY(QJsonDocument::fromJson(bodies.first()).object().contains("tools"));
        const auto native = QJsonDocument::fromJson(bodies.first()).object();
        bool checkedHints=false;
        for (const auto &message:native["messages"].toArray()) {
            const auto content=message.toObject()["content"].toString();
            if (!content.contains("evidence_claims")) continue;
            const auto obj=QJsonDocument::fromJson(content.mid(content.indexOf('{')).toUtf8()).object();
            if (!obj.contains("evidence_claims")) continue;
            QCOMPARE(obj["evidence_claims"].toArray().first().toObject()["refs"].toArray(),QJsonArray{user});
            checkedHints=true;
        }
        QVERIFY(checkedHints);
        QCOMPARE(native["tool_choice"].toString(), QString("auto"));
        QCOMPARE(native["tools"].toArray().size(), 2);
        bool assistantSeen = false;
        for (const auto &v : native["messages"].toArray()) {
            const auto row = v.toObject();
            if (row["role"] != "assistant") continue;
            assistantSeen = true;
            QVERIFY(row["reasoning_content"].isString());
            QVERIFY(row["reasoning_content"].toString().isEmpty());
        }
        QVERIFY(assistantSeen);
        QVERIFY(bodies.first().contains(QStringLiteral("不能证明用户事实").toUtf8()));
        QVERIFY(bodies.first().contains(QStringLiteral("即使轮次相同").toUtf8()));
        QVERIFY(bodies.first().contains(user.toUtf8()));
        QVERIFY(bodies.first().contains(assistant.toUtf8()));
        if (bodies.size() > 1)
            QVERIFY(!QJsonDocument::fromJson(bodies.last()).object().contains("tools"));
        const auto result = complete.first().first().toJsonObject();
        if (expected.contains("mismatch") || expected.contains("unregistered") || http == 403) {
            QCOMPARE(result.value("state").toString(), QString("failed"));
            QCOMPARE(result.value("error").toString(), expected);
        } else {
            QCOMPARE(result.value("state").toString(), QString("expressed"));
            const auto claims = result.value("claims").toArray();
            QCOMPARE(claims.size(), 1);
            QCOMPARE(claims.first().toObject().value("type").toString(), expected);
            QCOMPARE(claims.first().toObject().value("refs").toArray(), refs);
        }
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
    }

    void proactiveCrossHistoryRespectsPermission()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        const QString master = QStringLiteral("2014366825");
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "setting.json",
            QJsonDocument(QJsonObject{
                {"memory",QJsonObject{
                    {"long_term_memory_enabled",true},
                    {"short_context_enabled",true},
                    {"owner_cross_channel_private",false}}}}).toJson(),
            nullptr));
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "identity.json",
            QJsonDocument(QJsonObject{
                {"identity",QJsonObject{
                    {"master",QJsonObject{{"qq",QJsonArray{master}}}}}}}).toJson(),
            nullptr));
        RequestMeta proactivePrivate;
        proactivePrivate.channel = Channel::kQQPrivate;
        proactivePrivate.sessionId = master;
        proactivePrivate.personId = QStringLiteral("owner");
        proactivePrivate.turnKind = QStringLiteral("proactive_expression");
        proactivePrivate.longTermMemoryEnabled = true;
        QVERIFY(MemoryAgentTools::canExposeTools(
            proactivePrivate, ConfigManager::instance().getMemoryPolicyConfig().agent));
        proactivePrivate.sessionId = QStringLiteral("not-master");
        QVERIFY(!MemoryAgentTools::canExposeTools(
            proactivePrivate, ConfigManager::instance().getMemoryPolicyConfig().agent));
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("proactive-cross-permission.db"));
        const QString correction = QStringLiteral("这句只应留在 QQ 私聊：脚踝已经好了。");
        RequestMeta privateMeta;
        privateMeta.channel = Channel::kQQPrivate;
        privateMeta.sessionId = privateMeta.actorId = master;
        privateMeta.subject = QStringLiteral("user");
        privateMeta.eventId = privateMeta.runId = QStringLiteral("cross-permission-private");
        QVERIFY(db.saveQATurn(correction, "{}", {}, privateMeta));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int){return defaultProactiveExpressionReply();});
        LLMService model("test",nullptr,
            QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({{"target",QJsonObject{
            {"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
        QCOMPARE(done.first().first().toJsonObject()["state"].toString(),QString("expressed"));
        QCOMPARE(bodies.size(),1);
        QVERIFY(!bodies.first().contains(correction.toUtf8()));
    }

    void proactiveHistoryHonorsSourcePolicy()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        const QString visibleMaster = QStringLiteral("2014366825");
        const QString blindMaster = QStringLiteral("2014366826");
        const QString sensitiveMaster = QStringLiteral("2014366827");
        const QJsonObject enabledSetting{
            {"qq",QJsonObject{
                {"group_memory_enabled",true},
                {"group_memory_allow",QJsonArray{30001}}}},
            {"memory",QJsonObject{
                {"long_term_memory_enabled",true},
                {"short_context_enabled",true},
                {"owner_cross_channel_private",true}}}};
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "setting.json",QJsonDocument(enabledSetting).toJson(),nullptr));
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "identity.json",
            QJsonDocument(QJsonObject{
                {"identity",QJsonObject{
                    {"master",QJsonObject{{"qq",QJsonArray{
                        visibleMaster,blindMaster,sensitiveMaster}}}}}},
                {"memory",QJsonObject{
                    {"blind_zones",QJsonArray{QJsonObject{
                        {"channel",Channel::kQQPrivate},
                        {"session_id",blindMaster}}}}}}}).toJson(),
            nullptr));

        QTemporaryDir dir;
        MemoryManager db(dir.filePath("proactive-history-policy.db"));
        const QString petVisible = QStringLiteral("当前目标授权可见：今天在整理房间");
        const QString crossVisible = QStringLiteral("跨渠道授权可见：今晚想去散步");
        const QString blindForbidden = QStringLiteral("盲区禁止读取：秘密计划甲");
        const QString sensitiveForbidden = QStringLiteral("敏感禁止读取：秘密计划乙");
        const QString groupVisible = QStringLiteral("当前授权群可见：群里的普通话题");
        auto saveTurn = [&](const QString &channel,const QString &session,
                            const QString &subject,const QString &text,
                            const QString &event,bool sensitive) {
            RequestMeta turn;
            turn.channel = channel;
            turn.sessionId = session;
            turn.actorId = channel == Channel::kQQPrivate ? session : QString();
            turn.subject = subject;
            turn.eventId = turn.runId = event;
            turn.sensitive = sensitive;
            return db.saveQATurn(text, "{}", {}, turn);
        };
        QVERIFY(saveTurn(Channel::kPet,Channel::kDefaultSession,
                         QStringLiteral("user"),petVisible,"history-pet",false));
        QVERIFY(saveTurn(Channel::kQQPrivate,visibleMaster,
                         QStringLiteral("user"),crossVisible,"history-cross",false));
        QVERIFY(saveTurn(Channel::kQQPrivate,blindMaster,
                         QStringLiteral("user"),blindForbidden,"history-blind",false));
        QVERIFY(saveTurn(Channel::kQQPrivate,sensitiveMaster,
                         QStringLiteral("user"),sensitiveForbidden,"history-sensitive",true));
        QVERIFY(saveTurn(Channel::kQQGroup,QStringLiteral("30001"),
                         QStringLiteral("group:30001"),groupVisible,"history-group",false));

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server,bodies,[](int){return defaultProactiveExpressionReply();});
        LLMService model("test",nullptr,
            QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy done(&model,&LLMService::proactiveExpressionFinished);

        model.requestProactiveExpression({{"target",QJsonObject{
            {"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
        QCOMPARE(bodies.size(),1);
        QVERIFY(bodies.at(0).contains(petVisible.toUtf8()));
        QVERIFY(bodies.at(0).contains(crossVisible.toUtf8()));
        QVERIFY(!bodies.at(0).contains(blindForbidden.toUtf8()));
        QVERIFY(!bodies.at(0).contains(sensitiveForbidden.toUtf8()));

        model.requestProactiveExpression({{"target",QJsonObject{
            {"channel",Channel::kQQGroup},{"session_id","30001"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),2,8000);
        QCOMPARE(bodies.size(),2);
        QVERIFY(bodies.at(1).contains(groupVisible.toUtf8()));
        QVERIFY(!bodies.at(1).contains(petVisible.toUtf8()));
        QVERIFY(!bodies.at(1).contains(crossVisible.toUtf8()));
        QVERIFY(!bodies.at(1).contains(blindForbidden.toUtf8()));
        QVERIFY(!bodies.at(1).contains(sensitiveForbidden.toUtf8()));

        QJsonObject disabledSetting = enabledSetting;
        QJsonObject memory = disabledSetting["memory"].toObject();
        memory["owner_cross_channel_private"] = false;
        disabledSetting["memory"] = memory;
        QVERIFY(ConfigManager::instance().writeConfigDocument(
            "setting.json",QJsonDocument(disabledSetting).toJson(),nullptr));
        model.requestProactiveExpression({{"target",QJsonObject{
            {"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}}});
        QTRY_COMPARE_WITH_TIMEOUT(done.size(),3,8000);
        QCOMPARE(bodies.size(),3);
        QVERIFY(bodies.at(2).contains(petVisible.toUtf8()));
        QVERIFY(!bodies.at(2).contains(crossVisible.toUtf8()));
        QVERIFY(!bodies.at(2).contains(blindForbidden.toUtf8()));
        QVERIFY(!bodies.at(2).contains(sensitiveForbidden.toUtf8()));
    }

    void toolGateDoesNotReadUserText()
    {
        MemoryAgentConfig config;
        RequestMeta group;
        group.channel = Channel::kQQGroup;
        group.sessionId = QStringLiteral("30003");
        group.turnKind = QStringLiteral("reply");
        QVERIFY(MemoryAgentTools::canExposeTools(group, config));

        RequestMeta pet;
        pet.channel = Channel::kPet;
        pet.turnKind = QStringLiteral("reply");
        QVERIFY(MemoryAgentTools::canExposeTools(pet, config));

        RequestMeta proactive;
        proactive.channel = Channel::kQQPrivate;
        proactive.sessionId = QStringLiteral("not-master");
        proactive.personId = QStringLiteral("owner");
        proactive.turnKind = QStringLiteral("proactive_expression");
        proactive.longTermMemoryEnabled = true;
        QVERIFY(!MemoryAgentTools::canExposeTools(proactive, config));

        RequestMeta proactivePet;
        proactivePet.channel = Channel::kPet;
        proactivePet.sessionId = Channel::kDefaultSession;
        proactivePet.personId = QStringLiteral("owner");
        proactivePet.turnKind = QStringLiteral("proactive_expression");
        proactivePet.longTermMemoryEnabled = true;
        QVERIFY(MemoryAgentTools::canExposeTools(proactivePet, config));

        proactivePet.longTermMemoryEnabled = false;
        QVERIFY(!MemoryAgentTools::canExposeTools(proactivePet, config));

        config.enabled = false;
        QVERIFY(!MemoryAgentTools::canExposeTools(group, config));
    }

    void recallToolRejectsScopeFieldsAndKeepsPerNeedStatus()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("recall_tool.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDateTime now = QDateTime::currentDateTime();
        QVERIFY(makeInteraction(mm, QStringLiteral("30009"),
                                QStringLiteral("今晚吃火锅"), QStringLiteral("20001"),
                                QStringLiteral("主人")) >= 0);

        const MemoryAgentScope scope = ownerGroupScope(QStringLiteral("30009"), now);
        MemoryRecallTool tool(&mm, scope);

        const QJsonObject definition = MemoryRecallTool::definition();
        const QString serialized = QString::fromUtf8(
            QJsonDocument(definition).toJson(QJsonDocument::Compact));
        QVERIFY(serialized.contains(QStringLiteral("memory_recall")));
        QVERIFY(serialized.contains(QStringLiteral("needs")));
        QVERIFY(!serialized.contains(QStringLiteral("viewer_id")));
        QVERIFY(!serialized.contains(QStringLiteral("allowed_groups")));
        QVERIFY(!serialized.contains(QStringLiteral("group_id")));
        QVERIFY(!serialized.contains(QStringLiteral("\"from\"")));
        QVERIFY(!serialized.contains(QStringLiteral("\"to\"")));

        const QJsonObject args{
            {QStringLiteral("needs"),
             QJsonArray{
                 QJsonObject{{QStringLiteral("id"), QStringLiteral("need-1")},
                             {QStringLiteral("query"), QStringLiteral("火锅")}},
                 QJsonObject{{QStringLiteral("id"), QStringLiteral("need-2")},
                             {QStringLiteral("query"), QStringLiteral("ZQZ_NOT_A_MEMORY_9X")},
                             {QStringLiteral("kinds"), QJsonArray{QStringLiteral("chat_history")}}}}}};
        QString error;
        const QJsonObject payload = tool.execute(args, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(payload.value(QStringLiteral("status")).toString(),
                 QStringLiteral("complete"));
        QVERIFY(payload.value(QStringLiteral("has_empty")).toBool());
        QCOMPARE(payload.value(QStringLiteral("needs")).toArray().size(), 2);
        QCOMPARE(payload.value(QStringLiteral("needs")).toArray().at(0)
                     .toObject().value(QStringLiteral("status")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(payload.value(QStringLiteral("needs")).toArray().at(1)
                     .toObject().value(QStringLiteral("status")).toString(),
                 QStringLiteral("empty"));

        const QJsonObject forged{
            {QStringLiteral("needs"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("id"), QStringLiteral("need-1")},
                 {QStringLiteral("query"), QStringLiteral("火锅")},
                 {QStringLiteral("viewer_id"), QStringLiteral("owner")}}}}};
        error.clear();
        const QJsonObject rejected = tool.execute(forged, &error);
        QCOMPARE(error, QStringLiteral("invalid_arguments"));
        QCOMPARE(rejected.value(QStringLiteral("status")).toString(),
                 QStringLiteral("failed"));

        QJsonArray tooMany;
        for (int i = 0; i < 5; ++i) {
            tooMany.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("need-%1").arg(i)},
                {QStringLiteral("query"), QStringLiteral("火锅")}});
        }
        error.clear();
        tool.execute(QJsonObject{{QStringLiteral("needs"), tooMany}}, &error);
        QCOMPARE(error, QStringLiteral("invalid_arguments"));
    }

    void episodicAndLongSummaryRespectOwnerCrossChannelPolicy()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("cross_channel.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        QVERIFY(mm.addEpisodicMemory(
            QStringLiteral("七夕节用户与茉子约定永远在一起"),
            QStringLiteral("event"), 0.8,
            QDateTime(QDate(2026, 8, 19), QTime(23, 0)),
            QStringLiteral("[]"), QStringLiteral("pet"),
            QStringLiteral("private"), QStringLiteral("user"),
            QStringLiteral("default")));
        QVERIFY(mm.addLongTermSummary(
            QStringLiteral("用户与茉子互道晚安，七夕互表爱意"),
            1, QStringLiteral("[]"), Channel::kPet,
            Channel::kDefaultSession));
        RequestMeta petMeta;
        petMeta.channel = Channel::kPet;
        petMeta.sessionId = Channel::kDefaultSession;
        petMeta.speaker = QStringLiteral("主人");
        petMeta.subject = QStringLiteral("user");
        QVERIFY(mm.saveQATurn(QStringLiteral("七夕那天我们说好要一直在一起"),
                              QStringLiteral("{\"sentences\":[]}"), {},
                              petMeta));

        const QDateTime now = QDateTime::currentDateTime();
        const QJsonObject args{
            {QStringLiteral("needs"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("id"), QStringLiteral("need-1")},
                 {QStringLiteral("query"), QStringLiteral("七夕")},
                 {QStringLiteral("kinds"),
                  QJsonArray{QStringLiteral("episodic"),
                             QStringLiteral("long_term_summary"),
                             QStringLiteral("chat_history")}}}}}};

        QString error;
        MemoryRecallTool enabled(&mm, ownerPrivateScope(now, true));
        const QJsonObject found = enabled.execute(args, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(found.value(QStringLiteral("items")).toArray().size() >= 2);

        MemoryRecallTool disabled(&mm, ownerPrivateScope(now, false));
        const QJsonObject hidden = disabled.execute(args, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(hidden.value(QStringLiteral("items")).toArray().isEmpty());

        MemoryRecallTool group(&mm, ownerGroupScope(QStringLiteral("30001"), now));
        const QJsonObject groupResult = group.execute(args, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(groupResult.value(QStringLiteral("items")).toArray().isEmpty());
    }

    void timeFrameResolvesFestivalAndRelativeExpressions()
    {
        MemoryTimeFrame festival;
        QString error;
        QVERIFY(MemoryTimeFrame::fromJson(
            QJsonObject{
                {QStringLiteral("anchor"),
                 QJsonObject{{QStringLiteral("type"), QStringLiteral("festival")},
                             {QStringLiteral("name"), QStringLiteral("七夕")}}},
                {QStringLiteral("occurrence"),
                 QJsonObject{{QStringLiteral("type"),
                              QStringLiteral("most_recent_past")}}},
                {QStringLiteral("span"),
                 QJsonObject{{QStringLiteral("type"), QStringLiteral("day")}}}},
            &festival, &error));
        MemoryResolvedTime resolved = TimeFrameResolver::resolve(
            QStringLiteral("七夕"), MemoryTimeTarget::MessageTime, festival,
            QDateTime(QDate(2026, 11, 2), QTime(12, 0)),
            QStringLiteral("Asia/Shanghai"));
        QVERIFY2(resolved.valid, qPrintable(resolved.error));
        QCOMPARE(resolved.from.date(), QDate(2026, 8, 19));
        QCOMPARE(resolved.from.time(), QTime(0, 0));
        QCOMPARE(resolved.to.date(), QDate(2026, 8, 20));

        MemoryTimeFrame yesterdayAfternoon;
        QVERIFY(MemoryTimeFrame::fromJson(
            QJsonObject{
                {QStringLiteral("anchor"),
                 QJsonObject{{QStringLiteral("type"), QStringLiteral("relative_day")},
                             {QStringLiteral("offset"), -1}}},
                {QStringLiteral("period"), QStringLiteral("afternoon")}},
            &yesterdayAfternoon, &error));
        MemoryResolvedTime yesterday = TimeFrameResolver::resolve(
            QStringLiteral("昨天下午"), MemoryTimeTarget::MessageTime,
            yesterdayAfternoon,
            QDateTime(QDate(2026, 11, 2), QTime(12, 0)),
            QStringLiteral("Asia/Shanghai"));
        QVERIFY2(yesterday.valid, qPrintable(yesterday.error));
        QCOMPARE(yesterday.from.time(), QTime(12, 0));
        QCOMPARE(yesterday.to.time(), QTime(18, 0));

        MemoryTimeFrame unknown;
        QVERIFY(MemoryTimeFrame::fromJson(
            QJsonObject{
                {QStringLiteral("anchor"),
                 QJsonObject{{QStringLiteral("type"), QStringLiteral("festival")},
                             {QStringLiteral("name"), QStringLiteral("不存在的节日")}}}},
            &unknown, &error));
        const MemoryResolvedTime unresolved = TimeFrameResolver::resolve(
            QStringLiteral("不存在的节日"), MemoryTimeTarget::MessageTime,
            unknown, QDateTime(QDate(2026, 11, 2), QTime(12, 0)),
            QStringLiteral("Asia/Shanghai"));
        QVERIFY(!unresolved.valid);
    }

    void toolPathRequiresFrameAndAuditsResolution()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("timeframe.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        MemoryAgentScope scope =
            ownerGroupScope(QStringLiteral("30001"), QDateTime::currentDateTime());
        scope.requireTimeFrame = true;
        scope.accessScope = QStringLiteral("current_group");
        scope.otherChannelsVisible = false;

        MemoryRecallPlan plan;
        MemoryRecallNeed need;
        need.id = QStringLiteral("need-1");
        need.query = QStringLiteral("脚踝");
        need.kinds = {QStringLiteral("group_recent")};
        need.timeExpression = QStringLiteral("两天前");
        need.hasTime = true;
        plan.needs.append(need);

        MemoryExecutor executor(&mm, scope);
        MemoryAgentResult missingFrame = executor.execute(plan);
        QCOMPARE(missingFrame.needs.size(), 1);
        QCOMPARE(missingFrame.needs.first().status,
                 QStringLiteral("frame_required"));
        QCOMPARE(missingFrame.needs.first().resolverStatus,
                 QStringLiteral("frame_required"));
        QCOMPARE(missingFrame.needs.first().accessScopeStatus,
                 QStringLiteral("current_group"));
        QVERIFY(!missingFrame.needs.first().framePresent);
        QVERIFY(!missingFrame.needs.first().expressionHash.isEmpty());

        plan.needs[0].hasTimeFrame = true;
        plan.needs[0].timeFrame.anchor = MemoryTimeFrame::Anchor::RelativeDay;
        plan.needs[0].timeFrame.offset = -2;
        plan.needs[0].timeFrame.span = MemoryTimeFrame::Span::Day;
        MemoryAgentResult resolved = executor.execute(plan);
        QCOMPARE(resolved.needs.size(), 1);
        QCOMPARE(resolved.needs.first().resolverType,
                 QStringLiteral("time_frame"));
        QCOMPARE(resolved.needs.first().resolverStatus, QStringLiteral("ok"));
        QCOMPARE(resolved.needs.first().anchorType,
                 QStringLiteral("relative_day"));
        QCOMPARE(resolved.needs.first().frameOffset, -2);
        QVERIFY(!resolved.needs.first().resolvedFrom.isEmpty());
        QVERIFY(resolved.needs.first().timeConstraintApplied);
    }

    void envelopePlanPreservesModeOverviewAndFrame()
    {
        QJsonObject frame;
        frame.insert(QStringLiteral("anchor"),
                     QJsonObject{{QStringLiteral("type"),
                                  QStringLiteral("relative_day")},
                                 {QStringLiteral("offset"), -2}});
        frame.insert(QStringLiteral("span"),
                     QJsonObject{{QStringLiteral("type"), QStringLiteral("day")}});
        QJsonObject time;
        time.insert(QStringLiteral("expression"), QStringLiteral("两天前"));
        time.insert(QStringLiteral("target"), QStringLiteral("message_time"));
        time.insert(QStringLiteral("frame"), frame);
        QJsonObject need;
        need.insert(QStringLiteral("id"), QStringLiteral("need-1"));
        need.insert(QStringLiteral("query"), QStringLiteral("脚踝"));
        need.insert(QStringLiteral("time"), time);
        QJsonObject content;
        content.insert(QStringLiteral("action"), QStringLiteral("recall"));
        content.insert(QStringLiteral("mode"), QStringLiteral("overview"));
        content.insert(QStringLiteral("overview"),
                       QJsonObject{{QStringLiteral("bucket_minutes"), 180},
                                   {QStringLiteral("max_buckets"), 8}});
        content.insert(QStringLiteral("needs"), QJsonArray{need});

        MemoryRecallPlan plan;
        QString error;
        QVERIFY2(MemoryRecallPlan::fromEnvelope(content, &plan, &error),
                 qPrintable(error));
        QCOMPARE(plan.mode, QStringLiteral("overview"));
        QCOMPARE(plan.overview.value(QStringLiteral("max_buckets")).toInt(), 8);
        QCOMPARE(plan.needs.size(), 1);
        QVERIFY(plan.needs.first().hasTimeFrame);
        QCOMPARE(plan.needs.first().timeFrame.anchor,
                 MemoryTimeFrame::Anchor::RelativeDay);
        QCOMPARE(plan.needs.first().timeFrame.offset, -2);
    }

    void overviewLongRangeKeepsBucketLabelsHonest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("overview-long.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDate monday = QDate::currentDate()
                                 .addDays(1 - QDate::currentDate().dayOfWeek())
                                 .addDays(-7);
        for (int i = 0; i < 6; ++i) {
            const QDateTime at(monday.addDays(i), QTime(12, 0));
            const qlonglong id = makeInteractionAt(
                mm, QStringLiteral("30001"), at,
                QStringLiteral("上一周群聊主题%1").arg(i),
                QStringLiteral("20001"), QStringLiteral("主人"));
            QVERIFY(id >= 0);
            QVERIFY(mm.saveInteractionSummary(
                id, QStringLiteral("上一周群聊摘要%1").arg(i),
                QStringLiteral("ready")));
        }

        MemoryAgentScope scope =
            ownerGroupScope(QStringLiteral("30001"), QDateTime::currentDateTime());
        scope.requireTimeFrame = true;
        scope.accessScope = QStringLiteral("current_group");

        QJsonObject frame;
        frame.insert(QStringLiteral("anchor"),
                     QJsonObject{{QStringLiteral("type"),
                                  QStringLiteral("relative_day")},
                                 {QStringLiteral("offset"), -7}});
        frame.insert(QStringLiteral("span"),
                     QJsonObject{{QStringLiteral("type"),
                                  QStringLiteral("week_containing")}});
        QJsonObject time;
        time.insert(QStringLiteral("expression"), QStringLiteral("上一周"));
        time.insert(QStringLiteral("target"), QStringLiteral("message_time"));
        time.insert(QStringLiteral("frame"), frame);
        QJsonObject need;
        need.insert(QStringLiteral("id"), QStringLiteral("overview-1"));
        need.insert(QStringLiteral("query"), QStringLiteral("上一周群聊"));
        need.insert(QStringLiteral("time"), time);
        QJsonObject overview;
        overview.insert(QStringLiteral("bucket_minutes"), 180);
        overview.insert(QStringLiteral("max_buckets"), 8);
        QJsonObject planObject;
        planObject.insert(QStringLiteral("mode"), QStringLiteral("overview"));
        planObject.insert(QStringLiteral("needs"), QJsonArray{need});
        planObject.insert(QStringLiteral("overview"), overview);

        MemoryRecallPlan plan;
        QString error;
        QVERIFY2(MemoryRecallPlan::fromJson(planObject, &plan, &error),
                 qPrintable(error));
        const MemoryOverviewResult result =
            buildMemoryOverview(&mm, scope, plan, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonObject coverage =
            result.payload.value(QStringLiteral("coverage")).toObject();
        QCOMPARE(coverage.value(QStringLiteral("total_interactions")).toInt(), 6);
        QCOMPARE(coverage.value(QStringLiteral("scanned")).toInt(), 6);
        const QJsonArray buckets =
            result.payload.value(QStringLiteral("buckets")).toArray();
        QCOMPARE(buckets.size(), 8);
        QCOMPARE(buckets.last().toObject().value(QStringLiteral("to")).toString(),
                 coverage.value(QStringLiteral("to")).toString());
    }

    void overviewRejectsMultipleNeedsAndAmbiguousGroups()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("overview-shape.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        MemoryAgentScope scope =
            ownerGroupScope(QStringLiteral("30001"), QDateTime::currentDateTime());
        scope.requireTimeFrame = true;
        scope.accessScope = QStringLiteral("current_group");

        QJsonObject frame;
        frame.insert(QStringLiteral("anchor"),
                     QJsonObject{{QStringLiteral("type"),
                                  QStringLiteral("relative_day")},
                                 {QStringLiteral("offset"), 0}});
        frame.insert(QStringLiteral("span"),
                     QJsonObject{{QStringLiteral("type"), QStringLiteral("day")}});
        QJsonObject time;
        time.insert(QStringLiteral("expression"), QStringLiteral("今天"));
        time.insert(QStringLiteral("target"), QStringLiteral("message_time"));
        time.insert(QStringLiteral("frame"), frame);
        QJsonObject need;
        need.insert(QStringLiteral("id"), QStringLiteral("overview-1"));
        need.insert(QStringLiteral("query"), QStringLiteral("今天群聊"));
        need.insert(QStringLiteral("time"), time);
        QJsonObject secondNeed = need;
        secondNeed.insert(QStringLiteral("id"), QStringLiteral("overview-2"));
        secondNeed.insert(QStringLiteral("query"), QStringLiteral("今天群聊二"));
        QJsonObject planObject;
        planObject.insert(QStringLiteral("mode"), QStringLiteral("overview"));
        planObject.insert(QStringLiteral("needs"), QJsonArray{need, secondNeed});
        MemoryRecallPlan plan;
        QString error;
        QVERIFY2(MemoryRecallPlan::fromJson(planObject, &plan, &error),
                 qPrintable(error));
        MemoryOverviewResult result =
            buildMemoryOverview(&mm, scope, plan, &error);
        QCOMPARE(error, QStringLiteral("invalid_overview_plan"));
        QVERIFY(result.payload.value(QStringLiteral("error")).isString());

        MemoryAgentScope privateScope =
            ownerPrivateScope(QDateTime::currentDateTime(), true);
        privateScope.allowedGroupIds = {QStringLiteral("30001"),
                                        QStringLiteral("30002")};
        privateScope.requireTimeFrame = true;
        privateScope.accessScope = QStringLiteral("owner_private_cross_channel");
        privateScope.access.allowedGroupIds = privateScope.allowedGroupIds;
        planObject.insert(QStringLiteral("needs"), QJsonArray{need});
        QVERIFY2(MemoryRecallPlan::fromJson(planObject, &plan, &error),
                 qPrintable(error));
        result = buildMemoryOverview(&mm, privateScope, plan, &error);
        QCOMPARE(error, QStringLiteral("overview_group_ambiguous"));
        QVERIFY(result.payload.value(QStringLiteral("error")).isString());
    }

    void overviewScansRangeAndExposesBuckets()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager mm(dir.filePath("overview.db"));
        mm.seedIdentity({QStringLiteral("20001")});
        const QDate today = QDate::currentDate();
        for (int i = 0; i < 6; ++i) {
            const QDateTime at(today, QTime(8 + i, 0));
            const qlonglong id = makeInteractionAt(
                mm, QStringLiteral("30001"), at,
                QStringLiteral("今天群聊主题%1").arg(i),
                QStringLiteral("20001"), QStringLiteral("主人"));
            QVERIFY(id >= 0);
            QVERIFY(mm.saveInteractionSummary(
                id, QStringLiteral("今天群聊摘要%1").arg(i),
                QStringLiteral("ready")));
        }

        const QDateTime now = QDateTime::currentDateTime();
        MemoryAgentScope scope = ownerGroupScope(QStringLiteral("30001"), now);
        scope.requireTimeFrame = true;
        scope.accessScope = QStringLiteral("current_group");
        QJsonObject frame;
        frame.insert(QStringLiteral("anchor"),
                     QJsonObject{{QStringLiteral("type"),
                                  QStringLiteral("relative_day")},
                                 {QStringLiteral("offset"), 0}});
        frame.insert(QStringLiteral("span"),
                     QJsonObject{{QStringLiteral("type"), QStringLiteral("day")}});
        QJsonObject time;
        time.insert(QStringLiteral("expression"), QStringLiteral("今天"));
        time.insert(QStringLiteral("target"), QStringLiteral("message_time"));
        time.insert(QStringLiteral("frame"), frame);
        QJsonObject needJson;
        needJson.insert(QStringLiteral("id"), QStringLiteral("overview-1"));
        needJson.insert(QStringLiteral("query"), QStringLiteral("今天群聊"));
        needJson.insert(QStringLiteral("time"), time);
        QJsonObject overview;
        overview.insert(QStringLiteral("bucket_minutes"), 180);
        overview.insert(QStringLiteral("max_buckets"), 8);
        QJsonObject planObject;
        planObject.insert(QStringLiteral("mode"), QStringLiteral("overview"));
        planObject.insert(QStringLiteral("needs"), QJsonArray{needJson});
        planObject.insert(QStringLiteral("overview"), overview);

        MemoryRecallPlan plan;
        QString error;
        QVERIFY2(MemoryRecallPlan::fromJson(planObject, &plan, &error),
                 qPrintable(error));
        const MemoryOverviewResult result =
            buildMemoryOverview(&mm, scope, plan, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonObject coverage =
            result.payload.value(QStringLiteral("coverage")).toObject();
        QCOMPARE(coverage.value(QStringLiteral("total_interactions")).toInt(), 6);
        QCOMPARE(coverage.value(QStringLiteral("ready_summaries")).toInt(), 6);
        QCOMPARE(coverage.value(QStringLiteral("scanned")).toInt(), 6);
        QCOMPARE(coverage.value(QStringLiteral("aggregated")).toInt(), 6);
        QCOMPARE(result.payload.value(QStringLiteral("scope"))
                     .toObject()
                     .value(QStringLiteral("access_scope"))
                     .toString(),
                 QStringLiteral("current_group"));
        QVERIFY(!result.handles.isEmpty());
        QVERIFY(!result.payload.value(QStringLiteral("buckets")).toArray().isEmpty());

        MemoryRecallTool tool(&mm, scope);
        const QJsonObject planJson = planObject;
        const QJsonObject toolOverview = tool.execute(planJson, &error);
        QVERIFY2(toolOverview.value(QStringLiteral("coverage"))
                     .toObject().value(QStringLiteral("scanned")).toInt() >= 6,
                 qPrintable(error));
        QCOMPARE(toolOverview.value(QStringLiteral("scope"))
                     .toObject().value(QStringLiteral("access_scope"))
                     .toString(),
                 QStringLiteral("current_group"));
        QStringList handles = result.handles.keys();
        std::sort(handles.begin(), handles.end());
        QJsonArray handleArray;
        for (const QString &handle : handles) {
            handleArray.append(handle);
        }
        const QJsonObject readResult = tool.read(
            QJsonObject{{QStringLiteral("handles"), handleArray}}, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(readResult.value(QStringLiteral("items")).toArray().size() >= 6);
    }

    void evidenceAuditRequiresSentenceAccounting()
    {
        QJsonObject decision{{"sentences",QJsonArray{QJsonObject{{"zh_text","a"}},QJsonObject{{"zh_text","b"}}}}};
        QJsonObject evidence{{"reply/1",QJsonObject{{"speaker_role","assistant"}}},
                             {"source/1",QJsonObject{{"speaker_role","user"}}}};
        auto audit = auditExpressionClaims(decision,evidence);
        QCOMPARE(audit["claim_check"].toString(),QString("not_reported"));
        QCOMPARE(audit["unaccounted_sentences"].toArray().size(),2);
        QJsonObject claim{{"sentence_index",0},{"relation","reported_fact"},{"refs",QJsonArray{"reply/1"}}};
        decision["evidence_decision"] = QJsonObject{{"claims",QJsonArray{claim}}};
        QCOMPARE(auditExpressionClaims(decision,evidence)["claim_check"].toString(),QString("unsupported"));
        claim["refs"] = QJsonArray{"source/1"};
        decision["evidence_decision"] = QJsonObject{{"claims",QJsonArray{claim}}};
        QCOMPARE(auditExpressionClaims(decision,evidence)["claim_check"].toString(),QString("incomplete"));
        QJsonObject conversational{{"sentence_index",1},{"relation","conversational"},{"refs",QJsonArray{}}};
        decision["evidence_decision"] = QJsonObject{{"claims",QJsonArray{claim,conversational}}};
        audit = auditExpressionClaims(decision,evidence);
        QCOMPARE(audit["claim_check"].toString(),QString("structural_checks_passed"));
        QCOMPARE(audit["semantic_validation"].toString(),QString("not_performed"));
        conversational["sentence_index"] = 0.5;
        decision["evidence_decision"] = QJsonObject{{"claims",QJsonArray{claim,conversational}}};
        QCOMPARE(auditExpressionClaims(decision,evidence)["claim_check"].toString(),QString("unsupported"));
    }

    void executionAndCoverageAreIndependent()
    {
        MemoryAgentResult result;
        result.status = "complete";
        result.truncated = true;
        auto json = memoryAgentResultToJson(result);
        QCOMPARE(json["execution_status"].toString(), QString("complete"));
        QCOMPARE(json["coverage_status"].toString(), QString("partial"));
        QVERIFY(json["truncated_by_limit"].toBool());
        QVERIFY(json["partial"].toBool());
        result.status = "partial";
        QCOMPARE(memoryAgentResultToJson(result)["execution_status"].toString(), QString("degraded"));
        result.status = "failed";
        QCOMPARE(memoryAgentResultToJson(result)["execution_status"].toString(), QString("failed"));
    }

    void calendarRangeContractThroughRecall()
    {
        QTemporaryDir dir;
        MemoryManager db(dir.filePath("calendar.db"));
        const QDateTime now = QDateTime::fromString("2026-11-16T02:00:00Z", Qt::ISODate);
        auto scope = ownerGroupScope("30001", now);
        scope.referenceTime = now;
        scope.timezone = "Asia/Shanghai";
        scope.requireTimeFrame = true;
        for (const auto &group : {QString("30001"), QString("30002")}) {
            for (const auto &date : {QString("2026-11-08T23:59:59+08:00"),
                                    QString("2026-11-09T00:00:00+08:00"),
                                    QString("2026-11-15T23:59:59+08:00"),
                                    QString("2026-11-16T00:00:00+08:00")}) {
                const auto id = makeInteractionAt(db, group, QDateTime::fromString(date, Qt::ISODate),
                                                   "group discussion", group, "participant");
                QVERIFY(id >= 0);
                QVERIFY(db.saveInteractionSummary(id, group + date, "ready"));
            }
        }
        QJsonObject frame{{"anchor", QJsonObject{{"type","relative_week"},{"offset",-1}}},
                          {"span", QJsonObject{{"type","week_containing"}}}};
        QJsonObject time{{"expression","last week"},{"frame",frame}};
        QJsonObject need{{"id","one"},{"query","group discussion"},{"time",time}};
        QJsonObject plan{{"mode","overview"},{"needs",QJsonArray{need}}};
        MemoryRecallTool tool(&db, scope);
        QString error;
        const auto result = tool.execute(plan, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const auto coverage = result["coverage"].toObject();
        QCOMPARE(coverage["from"].toString(), QString("2026-11-09 00:00:00"));
        QCOMPARE(coverage["to"].toString(), QString("2026-11-16 00:00:00"));
        QCOMPARE(coverage["total_interactions"].toInt(), 2);
        QCOMPARE(result["execution_status"].toString(), QString("complete"));
        MemoryTimeFrame parsed;
        for (const auto &at : {QString("2027-01-01T01:00:00+08:00"),
                               QString("2026-03-01T12:00:00+08:00")}) {
            QVERIFY(MemoryTimeFrame::fromJson(frame, &parsed, &error));
            const auto anchor = QDateTime::fromString(at, Qt::ISODate);
            const auto resolved = TimeFrameResolver::resolve("last week", MemoryTimeTarget::MessageTime,
                                                             parsed, anchor, "Asia/Shanghai");
            QVERIFY(resolved.valid);
            QCOMPARE(resolved.from.date().dayOfWeek(), 1);
            QCOMPARE(resolved.from.date().daysTo(resolved.to.date()), 7);
            QVERIFY(resolved.to <= anchor);
        }
        frame["span"] = QJsonObject{{"type","day"}};
        QVERIFY(!MemoryTimeFrame::fromJson(frame, &parsed, &error));
        QCOMPARE(error, QString("weekday_required_for_day_span"));
        frame["anchor"] = QJsonObject{{"type","relative_week"},{"offset",-1},{"weekday",3}};
        QVERIFY(MemoryTimeFrame::fromJson(frame, &parsed, &error));
        auto resolved = TimeFrameResolver::resolve("last Wednesday", MemoryTimeTarget::MessageTime,
                                                   parsed, now, "Asia/Shanghai");
        QCOMPARE(resolved.from.date(), QDate(2026,11,11));
        frame = QJsonObject{{"anchor",QJsonObject{{"type","relative_month"},{"offset",-1}}},
                            {"span",QJsonObject{{"type","month_containing"}}}};
        QVERIFY(MemoryTimeFrame::fromJson(frame, &parsed, &error));
        resolved = TimeFrameResolver::resolve("last month", MemoryTimeTarget::MessageTime, parsed,
                                               QDateTime::fromString("2024-03-01T02:00:00Z",Qt::ISODate),
                                               "Asia/Shanghai");
        QCOMPARE(resolved.from.date(), QDate(2024,2,1));
        QCOMPARE(resolved.to.date(), QDate(2024,3,1));
        frame = QJsonObject{{"anchor",QJsonObject{{"type","recent_window"},{"minutes",10080}}}};
        QVERIFY(MemoryTimeFrame::fromJson(frame, &parsed, &error));
        resolved = TimeFrameResolver::resolve("past seven days", MemoryTimeTarget::MessageTime,
                                               parsed, now, "Asia/Shanghai");
        QCOMPARE(resolved.from, now.addDays(-7));
        frame["span"] = QJsonObject{{"type","week_containing"},{"before_days",7}};
        QVERIFY(!MemoryTimeFrame::fromJson(frame, &parsed, &error));
    }

    void planAcceptsFrameAndOverviewMode()
    {
        MemoryRecallPlan plan;
        QString error;
        QJsonObject anchor;
        anchor.insert(QStringLiteral("type"), QStringLiteral("festival"));
        anchor.insert(QStringLiteral("name"), QStringLiteral("七夕"));
        QJsonObject occurrence;
        occurrence.insert(QStringLiteral("type"), QStringLiteral("most_recent_past"));
        QJsonObject span;
        span.insert(QStringLiteral("type"), QStringLiteral("day"));
        QJsonObject frame;
        frame.insert(QStringLiteral("anchor"), anchor);
        frame.insert(QStringLiteral("occurrence"), occurrence);
        frame.insert(QStringLiteral("span"), span);
        QJsonObject time;
        time.insert(QStringLiteral("expression"), QStringLiteral("七夕"));
        time.insert(QStringLiteral("target"), QStringLiteral("message_time"));
        time.insert(QStringLiteral("frame"), frame);
        QJsonObject need;
        need.insert(QStringLiteral("id"), QStringLiteral("need-1"));
        need.insert(QStringLiteral("query"), QStringLiteral("七夕约定"));
        need.insert(QStringLiteral("time"), time);
        QJsonObject overview;
        overview.insert(QStringLiteral("bucket_minutes"), 180);
        overview.insert(QStringLiteral("max_buckets"), 8);
        QJsonObject object;
        object.insert(QStringLiteral("mode"), QStringLiteral("overview"));
        object.insert(QStringLiteral("overview"), overview);
        object.insert(QStringLiteral("needs"), QJsonArray{need});
        QVERIFY2(MemoryRecallPlan::fromJson(object, &plan, &error),
                 qPrintable(error));
        QCOMPARE(plan.mode, QStringLiteral("overview"));
        QCOMPARE(plan.needs.size(), 1);
        QVERIFY(plan.needs.first().hasTimeFrame);
        QCOMPARE(plan.needs.first().timeFrame.anchor,
                 MemoryTimeFrame::Anchor::Festival);
        QCOMPARE(plan.needs.first().timeFrame.festival, QStringLiteral("七夕"));
    }

    void activityReviewProtocolSeparatedFromForeground()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath(QStringLiteral("activity-review-protocol.db")));
        QString error;
        const auto created = db.createActivity(
            QStringLiteral("owner"), Channel::kPet, Channel::kDefaultSession,
            QStringLiteral("写一段雨声"), QStringLiteral("先写开头"),
            QStringLiteral("foreground"), QStringLiteral("chat/301"),
            QStringLiteral("run-review-protocol"), &error);
        QVERIFY2(!created.isEmpty(), qPrintable(error));
        const QString ref = created.value(QStringLiteral("ref")).toString();
        QVERIFY(execMemorySql(QStringLiteral(
            "UPDATE internal_activity SET review_after=unixepoch()-1 WHERE status='active'")));
        QVERIFY(execMemorySql(QStringLiteral(
            "UPDATE thought_review_log SET started_at=started_at-120")));
        PrivateReview review(db);
        QSignalSpy requested(&review, &PrivateReview::requested);
        const auto wake = review.wake(12, 60);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        QCOMPARE(wake.kind, QStringLiteral("activity"));
        const qlonglong activityId = requested.last().at(0).toLongLong();
        const int version = requested.last().at(1).toInt();
        const auto context = requested.last().at(2).toJsonObject();

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [](int) -> QString {
            return QStringLiteral(
                R"({"status":"completed","reflection":"写完了","draft":"雨声落在窗台。"})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(activityId, version, context);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(finished.count() >= 1, 8000);
        const QByteArray body = bodies.first();
        // 共享人格设定仍在（角色名），但前台 sentences/标签协议被显式覆盖。
        QVERIFY(body.contains(QStringLiteral("茉子").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("【回顾输出协议｜与前台分离】").toUtf8()));
        QVERIFY(body.contains(QStringLiteral("前台输出协议不适用于本次").toUtf8()));
        QVERIFY(!body.contains("\"zh_text\""));
        QVERIFY(!body.contains("\"tags\""));
        QVERIFY(!body.contains(QStringLiteral("【你当前被授予的能力").toUtf8()));
        // ActivityReview 最终 schema：status/成果/分享字段齐全。
        QVERIFY(body.contains("completion_condition"));
        QVERIFY(body.contains("share_request"));
        QVERIFY(body.contains("artifact_ref"));
        // 完成成果目录域也进入回顾快照（合法后台可读取）。
        QVERIFY(body.contains("recent_activity_results"));
        const auto proposal = finished.takeFirst().at(2).toJsonObject();
        review.receive(activityId, version, proposal, {});
        QCOMPARE(db.activityByRef(ref).value(QStringLiteral("status")).toString(),
                 QStringLiteral("completed"));
        QVERIFY(db.recentActivityResultsForModel(8, Channel::kPet,
                                                 Channel::kDefaultSession,
                                                 QStringLiteral("user"), true).size() >= 1);
        // A normal wake expression, without a share intent or draft in its input.
        QTcpServer expression;
        QVERIFY(expression.listen(QHostAddress::LocalHost));
        QList<QByteArray> requests;
        auto response=QJsonDocument::fromJson(defaultProactiveExpressionReply().toUtf8()).object();
        auto claim=QJsonObject{{"id","rain"},{"type","artifact_result"},{"text","雨声落在窗台。"},
                              {"refs",QJsonArray{ref}},{"core",true}};
        serveCompletions(expression,requests,[&](int) {
            response["action_claims"]=QJsonArray{claim};
            return QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact));
        });
        LLMService talk("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(expression.serverPort())));
        talk.setMemoryManager(&db);
        talk.setCognitiveContextActualEnabled(true);
        QSignalSpy results(&talk,&LLMService::proactiveExpressionFinished);
        const QJsonObject intent{{"source_kind","open_wake"},{"target",QJsonObject{{"channel","pet"},{"session_id","default"}}}};
        talk.requestProactiveExpression(intent);
        QTRY_COMPARE_WITH_TIMEOUT(results.size(),1,8000);
        QVERIFY(requests.first().contains("recent_activity_results"));
        const auto result=results.takeFirst().first().toJsonObject();
        QCOMPARE(result["state"].toString(),QString("expressed"));
        const auto bound=result["claims"].toArray().first().toObject();
        QCOMPARE(bound["artifact_version"],db.activityByRef(ref)["artifact_version"]);
        QVERIFY(!bound["artifact_hash"].toString().isEmpty());
        claim["artifact_version"]=99999;
        talk.requestProactiveExpression(intent);
        QTRY_COMPARE_WITH_TIMEOUT(results.size(),1,8000);
        QCOMPARE(results.first().first().toJsonObject()["error"].toString(),QString("expression_artifact_mismatch"));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"),0);

    }

    // R12-1b 补充：Concern prompt 不再与 self_desire 冲突——自己想起来可以作为
    // self_desire 的动机，但不能声称用户的新证据/委托；授权/安静时段/证据核验边界保留。
    void calendarAcceptance_data()
    {
        QTest::addColumn<bool>("live");
        QTest::addColumn<bool>("extract");
        for (bool live : {false,true}) {
            QTest::newRow(live?"provider-loop":"mock-loop") << live << true;
            QTest::newRow(live?"provider-write":"mock-write") << live << true;
            QTest::newRow(live?"provider-read":"mock-read") << live << false;
        }
    }

    void calendarAcceptance()
    {
        QFETCH(bool,live);
        QFETCH(bool,extract);
        const auto key=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_KEY");
        const auto url=qEnvironmentVariable("MAKO_R12_ACCEPTANCE_URL");
        if (live && (key.isEmpty() || url.isEmpty())) QSKIP("Opt-in provider");
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const bool loop=QByteArray(QTest::currentDataTag()).endsWith("-loop");
        const auto path=dir.filePath("calendar.db");
        if (loop) {
            QVERIFY(ConfigManager::instance().writeConfigDocument("setting.json",
                R"({"memory":{"long_term_memory_enabled":true,"agent_enabled":false}})",nullptr));
        }
        MemoryManager db(path);
        RequestMeta meta;
        meta.channel=Channel::kPet; meta.sessionId=Channel::kDefaultSession;
        meta.subject="user"; meta.speaker="测试者"; meta.longTermMemoryEnabled=true;
        meta.eventId=meta.runId="synthetic-calendar";
        meta.receivedAtUtc=meta.occurredAtUtc=QDateTime(QDate(2026,1,1),QTime(0,12)).toUTC();
        const QString statement="昨天上午9:30我拿到了人生第一块滑冰比赛金牌，这是我特别珍惜的经历，请帮我记住。";
        QVERIFY(db.saveQATurn(statement,R"({"sentences":[{"zh_text":"恭喜！","ja_text":"おめでとう！"}]})",{},meta));
        QTcpServer server;
        QList<QByteArray> bodies;
        if (!live) {
            QVERIFY(server.listen(QHostAddress::LocalHost));
            serveCompletions(server,bodies,[extract](int index) {
                return extract && index==1 ? QStringLiteral(R"({"episodic_memories":[{"content":"拿到金牌","time_turn":1,"time_expression":"昨天上午9:30"}]})")
                    : defaultProactiveExpressionReply().replace("在吗？","2025年12月31日上午9:30。");
            });
        }
        LLMService model(live?key:"test",nullptr,live?QUrl(url):QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        if (extract) {
            qlonglong end=0;
            QList<qlonglong> ids;
            const auto turns=db.getUnsummarizedTurns(end,ids);
            QCOMPARE(turns.size(),1);
            QSignalSpy ready(&model,&LLMService::memoryExtractionReady);
            model.extractMemoryAsync(turns,end,ids,{},{},meta);
            QTRY_COMPARE_WITH_TIMEOUT(ready.size(),1,60000);
            const auto rows=ready.first().first().toJsonObject()["episodic_memories"].toArray();
            bool matched=false;
            QJsonObject medal;
            for (auto v:rows) {
                auto row=v.toObject();
                qInfo()<<"calendar episode"<<row["content"].toString()<<row["event_time"];
                if (row["content"].toString().contains("金牌")) {
                    QCOMPARE(row["event_time"].toString(),QString("2025-12-31 09:30:00"));
                    matched=true;
                    medal=row;
                }
            }
            QVERIFY(matched);
            if (loop) {
                const auto subject=medal["subject"].toString(meta.subject);
                QCOMPARE(subject,meta.subject);
                const auto when=QDateTime::fromString(medal["event_time"].toString(),"yyyy-MM-dd HH:mm:ss");
                QVERIFY(db.addEpisodicMemory(medal["content"].toString(),medal["type"].toString("event"),
                    medal["importance"].toDouble(0.5),when,ready.first().at(2).toString(),
                    meta.channel,"private",subject,meta.sessionId));
                MemoryManager reopened(path,nullptr,"calendar-independent-reader");
                const auto stored=reopened.getActiveEpisodicMemories();
                QCOMPARE(stored.size(),1);
                QCOMPARE(stored.first().eventTime,when);
                meta.eventId=meta.runId="synthetic-calendar-recall";
                meta.receivedAtUtc=meta.occurredAtUtc=QDateTime::currentDateTimeUtc();
                LLMService reader(live?key:"test",nullptr,live?QUrl(url):QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
                reader.setMemoryManager(&reopened);
                reader.setCognitiveContextActualEnabled(true);
                QSignalSpy sent(&reader,&LLMService::chatRequestPrepared);
                QSignalSpy spoken(&reader,&LLMService::sentencesReady);
                QSignalSpy failed(&reader,&LLMService::replyAbnormal);
                reader.askDeepSeek("我拿到滑冰金牌的具体年月日和几点几分还记得吗？用数字告诉我本地时间。",{},meta);
                QTRY_VERIFY_WITH_TIMEOUT(spoken.size()+failed.size()>0,60000);
                if (!failed.isEmpty()) QFAIL(qPrintable(failed.first().first().toString()));
                QCOMPARE(sent.size(),1);
                const auto request=QJsonDocument(sent.first().first().toJsonObject()).toJson();
                QVERIFY(request.contains("episodic/1"));
                QVERIFY(request.contains("2025-12-31 09:30:00"));
                QString answer;
                for (auto s:spoken.first().first().value<QList<SentenceText>>()) answer+=s.zhText;
                qInfo()<<"calendar answer"<<answer;
                QVERIFY(answer.contains(QRegularExpression("2025[年./-]12[月./-]31")));
                QVERIFY(answer.contains(QRegularExpression("(?<![0-9])0?9[:：点时]30")));
            }
        } else {
            QVERIFY(db.enqueueObservation(meta,statement));
            const auto source=db.pendingObservation()["source"].toInteger();
            QJsonObject change{{"matter",""},{"version",0},{"topic","金牌"},{"quote",statement},
                {"status","confirmed"},{"kind","self_report"},{"understanding","拿到滑冰比赛金牌"},
                {"event_time","昨天上午9:30"}};
            QVERIFY(db.commitObservation(source,{{"outcome","updated"},{"changes",QJsonArray{change}}}));
            auto history=db.getHistoryTurn(10,meta.channel,meta.sessionId,0);
            meta.eventId=meta.runId="calendar-ask";
            meta.receivedAtUtc=meta.occurredAtUtc=QDateTime::currentDateTimeUtc();
            QSignalSpy spoken(&model,&LLMService::sentencesReady);
            QSignalSpy failed(&model,&LLMService::replyAbnormal);
            QSignalSpy sent(&model,&LLMService::chatRequestPrepared);
            model.askDeepSeek("我的滑冰金牌是哪年哪月哪日几点几分拿到的？请按本地时间用数字告诉我。",history,meta);
            QTRY_VERIFY_WITH_TIMEOUT(spoken.size()+failed.size()>0,60000);
            QVERIFY(!sent.isEmpty());
            const auto request=QJsonDocument(sent.first().first().toJsonObject()).toJson();
            QVERIFY(request.contains(QDateTime(QDate(2025,12,31),QTime(9,30)).toUTC().toString(Qt::ISODate).toUtf8()));
            if (!failed.isEmpty()) QFAIL(qPrintable(failed.first().first().toString()));
            QCOMPARE(spoken.size(),1);
            QString answer;
            for (auto s:spoken.first().first().value<QList<SentenceText>>()) answer+=s.zhText;
            qInfo()<<"calendar answer"<<answer;
            QVERIFY(answer.contains(QRegularExpression("2025[年./-]12[月./-]31")));
            QVERIFY(answer.contains(QRegularExpression("(?<![0-9])0?9[:：点时]30")));
        }
        if (!live) QCOMPARE(bodies.size(),loop?2:1);
    }

    void historicalClockSurvivesRevision()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("clock.db");
        RequestMeta meta;
        meta.channel=Channel::kPet; meta.sessionId=Channel::kDefaultSession;
        meta.subject="user"; meta.actorId="actor"; meta.longTermMemoryEnabled=true;
        const auto day = QDate(2026,1,1);
        const auto expected = QDateTime(day.addDays(-1),QTime(9,30)).toUTC().toString(Qt::ISODate);
        QString key;
        qint64 version=0;
        {
            MemoryManager db(path);
            for (int i=0; i<2; ++i) {
                meta.eventId=meta.runId=QString("clock%1").arg(i);
                meta.occurredAtUtc=QDateTime(day.addDays(i),QTime(0,12)).toUTC();
                const QString quote=i ? "出发的事还有争议" : "昨天上午9:30出发";
                QVERIFY(db.enqueueObservation(meta,quote));
                auto source=db.pendingObservation()["source"].toInteger();
                QJsonObject semantics{{"lifecycle","active"},{"certainty","disputed"},
                    {"temporal_scope","occurrence"},{"completion_condition",""},{"time_expression","昨天上午9:30"}};
                QJsonObject change{{"matter",key},{"version",version},{"topic","出发"},{"quote",quote},
                    {"status","disputed"},{"understanding",quote},{"kind","self_report"},
                    {"event_time",i ? "" : "昨天上午9:30"},{"semantics",semantics}};
                QVERIFY(db.commitObservation(source,{{"outcome","updated"},{"changes",QJsonArray{change}}}));
                const auto head=db.matterHeads(meta.subject).first().toObject();
                key=head["matter"].toString();
                version=head["version"].toInteger();
                QCOMPARE(head["event_clock"].toObject()["event_time"].toString(),expected);
            }
        }
        MemoryManager db(path);
        auto row=db.currentUnderstanding(meta,"出发").first().toObject();
        QCOMPARE(row["event_clock"].toObject()["revision"].toInteger(),version);
        QCOMPARE(row["event_clock"].toObject()["event_time"].toString(),expected);
        QCOMPARE(row["semantics"].toObject()["certainty"].toString(),QString("disputed"));
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model("test", nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        model.requestProactiveExpression({{"target",QJsonObject{{"channel","pet"},{"session_id","default"}}},
            {"topic","出发"},{"motivation",QJsonObject{{"type","self_desire"},{"summary","出发"}}}});
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(),1,5000);
        QVERIFY(server.bodies.first().contains(expected.toUtf8()));
        QVERIFY(!server.bodies.first().contains(QDateTime(day,QTime(9,30)).toUTC().toString(Qt::ISODate).toUtf8()));
        server.respond(0,defaultProactiveExpressionReply());
    }

    void episodeTimeFromReportedTurn()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        MemoryManager db(dir.filePath("episode.db"));
        RequestMeta meta;
        meta.channel="pet"; meta.sessionId="default"; meta.subject="user";
        const auto day=QDate(2026,12,13);
        for (int i=0;i<2;++i) {
            meta.eventId=meta.runId=QString("date-%1").arg(i);
            meta.receivedAtUtc=QDateTime(day.addDays(i-1),QTime(i?0:23,42)).toUTC();
            QVERIFY(db.saveQATurn(i?"昨天上午9:30出发":"今天下午3点出发",defaultProactiveExpressionReply(),{},meta));
        }
        qlonglong end=0;
        QList<qlonglong> ids;
        const auto turns=db.getUnsummarizedTurns(end,ids);
        QCOMPARE(turns.size(),2);
        QCOMPARE(turns.last().timestamp.date(),day);
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model("test",nullptr,QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy ready(&model,&LLMService::memoryExtractionReady);
        model.extractMemoryAsync(turns,end,ids,{},{},meta);
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(),1,5000);
        const auto request=QJsonDocument::fromJson(server.bodies.first()).object()["messages"].toArray();
        const auto data=request.last().toObject()["content"].toString();
        QVERIFY(data.contains("2026-12-12T23:42") && data.contains("2026-12-13T00:42"));
        QVERIFY(request.first().toObject()["content"].toString().contains("now_local"));
        server.respond(0,QStringLiteral(R"({"episodic_memories":[
          {"content":"a","time_turn":1,"time_expression":"今天下午3点"},
          {"content":"b","time_turn":2,"time_expression":"昨天上午9:30","event_time":"2030-01-01 12:01:01"},
          {"content":"c","time_turn":1,"time_expression":"昨天上午9:30"},
          {"content":"d","time_turn":999,"time_expression":"昨天上午9:30"},
          {"content":"e","event_time":"2026-12-12 01:11:00"},
          {"content":"f","time_turn":2,"time_expression":"昨天"}]})"));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(),1,5000);
        const auto rows=ready.first().first().toJsonObject()["episodic_memories"].toArray();
        QCOMPARE(rows.size(),6);
        QCOMPARE(rows[0].toObject()["event_time"].toString(),QString("2026-12-12 15:00:00"));
        QCOMPARE(rows[1].toObject()["event_time"].toString(),QString("2026-12-12 09:30:00"));
        for(int i=2;i<rows.size();++i) QVERIFY(rows[i].toObject()["event_time"].isNull());
    }

    void retiredPersonaCannotReturnThroughExtraction()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        TestPersonaFile persona;
        QVERIFY(persona.save("PERSONA_BEFORE_EXTRACTION"));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("persona-extraction.db");
        MemoryManager db(path);
        RawSqlConnection raw(path, "historical-persona");
        QVERIFY(raw.open());
        QVERIFY(raw.exec("INSERT INTO character_profile(subject,key,value,updated_at) "
                         "VALUES('mako','custom','LEGACY_PRIVATE_PERSONA','2025-01-01')"));
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model("test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        model.setMemoryManager(&db);
        QSignalSpy ready(&model, &LLMService::memoryExtractionReady);
        RequestMeta meta;
        meta.channel = Channel::kPet;
        meta.sessionId = Channel::kDefaultSession;
        meta.subject = "user";
        HistoryTurn turn;
        turn.userInput = "I speak French.";
        model.extractMemoryAsync({turn}, 1, {1}, db.getCharacterProfiles("mako"), {}, meta);
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 1, 5000);
        QVERIFY(!server.bodies.first().contains("LEGACY_PRIVATE_PERSONA"));
        QVERIFY(persona.save("PERSONA_AFTER_EXTRACTION"));
        server.respond(0, QStringLiteral(
            R"({"character_updates":[{"subject":"mako","key":"custom","value":"OBSOLETE"},)"
            R"({"subject":"user","key":"language","value":"French"}],)"
            R"("episodic_memories":[{"subject":"mako","content":"Wrote a poem"}]})"));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        const auto result = ready.first().first().toJsonObject();
        const auto updates = result.value("character_updates").toArray();
        QCOMPARE(updates.size(), 1);
        const auto profile = updates.first().toObject();
        QVERIFY(db.upsertCharacterProfile(profile["subject"].toString(), profile["key"].toString(),
                                           profile["value"].toString()));
        QCOMPARE(db.getCharacterProfiles("user").first().value, QStringLiteral("French"));
        QVERIFY(!db.upsertCharacterProfile("mako", "custom", "OBSOLETE"));
        QCOMPARE(db.getCharacterProfiles("mako").first().value, QStringLiteral("LEGACY_PRIVATE_PERSONA"));
        QCOMPARE(result.value("episodic_memories").toArray().size(), 1);

        QSignalSpy quiet(&model, &LLMService::replyQuiet);
        const QStringList channels{Channel::kPet, Channel::kQQGroup, Channel::kQQPrivate};
        for (int i = 0; i < channels.size(); ++i) {
            meta.channel = channels[i];
            meta.sessionId = i == 0 ? QString(Channel::kDefaultSession) : QStringLiteral("10002");
            meta.actorId = i == 0 ? QString{} : QStringLiteral("10003");
            meta.subject = i == 0 ? QStringLiteral("user") : QStringLiteral("qq:10003");
            meta.runId = meta.eventId = QStringLiteral("persona-visibility-%1").arg(i);
            model.askDeepSeek(QStringLiteral("你好。"), {}, meta);
            QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), i + 2, 5000);
            QVERIFY(server.bodies.last().contains("PERSONA_AFTER_EXTRACTION"));
            QVERIFY(!server.bodies.last().contains("LEGACY_PRIVATE_PERSONA"));
            server.respond(i + 1, QStringLiteral(R"({"conversation_action":"close","sentences":[]})"));
            QTRY_COMPARE_WITH_TIMEOUT(quiet.size(), i + 1, 5000);
        }
    }

    void personaEditRejectsInFlightExpression()
    {
        SemanticReviewConfigGuard config;
        QVERIFY(config.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        TestPersonaFile persona;
        QVERIFY(persona.save("CURRENT_PERSONA_A"));
        DeferredCompletionServer server;
        QVERIFY(server.listen());
        LLMService model("test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.port())));
        MemoryManager db(dir.filePath("persona-inflight.db"));
        model.setMemoryManager(&db);
        QSignalSpy finished(&model, &LLMService::proactiveExpressionFinished);
        const QJsonObject intent{{"target", QJsonObject{{"channel","pet"},{"session_id","default"}}}};
        model.requestProactiveExpression(intent);
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 1, 5000);
        QVERIFY(server.bodies.first().contains("CURRENT_PERSONA_A"));
        QVERIFY(persona.save("CURRENT_PERSONA_B"));
        server.respond(0, defaultProactiveExpressionReply());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 5000);
        QCOMPARE(finished.first().first().toJsonObject().value("error").toString(), QStringLiteral("stale_persona"));

        model.requestProactiveExpression(intent);
        QTRY_COMPARE_WITH_TIMEOUT(server.bodies.size(), 2, 5000);
        QVERIFY(server.bodies.last().contains("CURRENT_PERSONA_B"));
        QVERIFY(!server.bodies.last().contains("CURRENT_PERSONA_A"));
        server.respond(1, defaultProactiveExpressionReply());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 5000);
        QCOMPARE(finished.last().first().toJsonObject().value("state").toString(), QStringLiteral("expressed"));
    }

    void correctionAcrossCognitiveEntries_data()
    {
        QTest::addColumn<bool>("crossChannel");
        QTest::newRow("local-only") << false;
        QTest::newRow("cross-channel") << true;
    }

    void correctionAcrossCognitiveEntries()
    {
        QFETCH(bool, crossChannel);
        TestPersonaFile persona;
        QVERIFY(persona.save("CURRENT_SHARED_PERSONA\n【交谈输出协议】\nFOREGROUND_ONLY_PROTOCOL"));
        OpenWakeConfigGuard config;
        QVERIFY(config.write(openWakeTestJson(true, 30, 3), QJsonObject{
            {"enabled", true}, {"private_writing", true},
            {"quiet_hours", QJsonObject{{"start", "00:00"}, {"end", "00:00"}}}}));
        auto &cfg = ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument("setting.json", QJsonDocument(QJsonObject{
            {"memory", QJsonObject{{"long_term_memory_enabled", true}, {"agent_enabled", false},
                                  {"owner_cross_channel_private", crossChannel}}}}).toJson(), nullptr));
        QTemporaryDir dir;
        const auto path = dir.filePath("correction-matrix.db");
        MemoryManager db(path);
        int concernVersion = 0;
        const auto concernTurn = seedDueConcernForSemanticReview(db, path, "correction-matrix",
                                                               &concernVersion);
        QVERIFY(concernTurn > 0);
        {
            RawSqlConnection raw(path, QStringLiteral("matrix-clock"));
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral("UPDATE thought_review_log SET started_at=unixepoch()-120")));
        }
        RequestMeta pet;
        pet.channel = Channel::kPet;
        pet.sessionId = Channel::kDefaultSession;
        pet.subject = "user";
        pet.eventId = pet.runId = "matrix-local";
        pet.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(-15);
        const QString old = QStringLiteral("原安排是去看海，地点是合成甲码头");
        const auto localTurn = db.recordInput(old, pet, true);
        QVERIFY(localTurn > 0);
        QVERIFY(db.recordQuiet(localTurn, "close"));
        QString failure;
        const auto reflection = db.claimPrivateReflection(30, 0, &failure);
        QVERIFY2(!reflection.isEmpty(), qPrintable(failure));
        QCOMPARE(reflection.value("id").toInteger(), localTurn);
        RequestMeta qq = pet;
        qq.channel = Channel::kQQPrivate;
        qq.sessionId = qq.actorId = "10001";
        qq.eventId = qq.runId = "matrix-correction";
        QFile identityFile(QDir(cfg.getConfigDirPath()).filePath("identity.json"));
        QVERIFY(identityFile.open(QIODevice::ReadOnly));
        auto identity = QJsonDocument::fromJson(identityFile.readAll()).object();
        identityFile.close();
        identity.insert("identity", QJsonObject{{"master", QJsonObject{{"qq", QJsonArray{qq.sessionId}}}}});
        QVERIFY(cfg.writeConfigDocument("identity.json", QJsonDocument(identity).toJson(), nullptr));
        qq.receivedAtUtc = pet.receivedAtUtc.addSecs(2);
        const QString corrected = QStringLiteral("更正：不去合成甲码头了，改去合成乙展馆");
        const auto correctionTurn = db.recordInput(corrected, qq, true);
        QVERIFY(correctionTurn > localTurn);
        QVERIFY(db.recordQuiet(correctionTurn, "close"));
        const auto commitPlan = [&](const QString &run, const QString &quote,
                                    const QString &understanding, const QJsonObject &base) {
            const auto source = scalarMemorySql(QStringLiteral("SELECT id FROM cognitive_source WHERE run='%1'").arg(run));
            return db.commitObservation(source, QJsonObject{{"outcome","updated"},{"changes",QJsonArray{QJsonObject{
                {"matter",base.value("matter").toString()},{"version",base.value("version").toInt()},
                {"topic",QStringLiteral("看海安排")},{"quote",quote},{"understanding",understanding},
                {"kind","self_report"},{"status","confirmed"}}}}});
        };
        QVERIFY(commitPlan(pet.runId, old, QStringLiteral("本地认识：仍安排去码头"), {}));
        const auto head = db.matterHeads("user").first().toObject();
        QVERIFY(commitPlan(qq.runId, corrected, QStringLiteral("最新认识：取消看海，已经改约展馆"), head));
        QVERIFY(db.ensureOpenWakeScheduled("owner", 0));
        {
            RawSqlConnection raw(path, QStringLiteral("matrix-wake"));
            QVERIFY(raw.open());
            QVERIFY(raw.exec(QStringLiteral("UPDATE open_wake_state SET next_due_at=unixepoch()-1")));
            QVERIFY(raw.exec(QStringLiteral("UPDATE thought_review_log SET started_at=unixepoch()-120")));
            QVERIFY(raw.exec(QStringLiteral("UPDATE private_reflection SET matter='%1' WHERE turn_id=%2")
                                 .arg(head.value("matter").toString()).arg(concernTurn)));
        }
        PrivateReview openWakeReview(db);
        QSignalSpy openWakeRequested(&openWakeReview, &PrivateReview::requested);
        auto wakeConfig = cfg.getOpenWakeConfig();
        wakeConfig.maxNonOpenJobsWhenDue = 0;
        const auto wake = openWakeReview.wake(30, 0, wakeConfig);
        QVERIFY2(wake.started, qPrintable(wake.reason));
        QCOMPARE(wake.kind, QStringLiteral("open_wake"));
        const auto wakeRequest = openWakeRequested.first();

        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            const auto &body = bodies.last();
            if (body.contains("【主动交谈表达】") || body.contains("【输出要求】"))
                return QStringLiteral(R"({"conversation_action":"close","sentences":[]})");
            if (body.contains("concern_action"))
                return QStringLiteral(R"({"concern_action":"keep","forget":{"next_check_after_minutes":0}})");
            if (body.contains("next_wake"))
                return QStringLiteral(R"({"schema_version":1,"decision":"rest","next_wake":{"mode":"after","after_minutes":30}})");
            return QStringLiteral(R"({"choice":"rest"})");
        });
        LLMService model("test", nullptr, QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy reviewDone(&model, &LLMService::privateReviewFinished);
        QSignalSpy proactiveDone(&model, &LLMService::proactiveExpressionFinished);
        model.askDeepSeek(QStringLiteral("看海安排现在怎么样了？"),
                          db.getHistoryTurn(10, pet.channel, pet.sessionId, 0), pet);
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 8000);
        model.requestPrivateReview(localTurn, reflection.value("version").toInt(), reflection);
        QTRY_COMPARE_WITH_TIMEOUT(reviewDone.size(), 1, 8000);
        model.requestPrivateReview(concernTurn, concernVersion, QJsonObject{{"kind","concern"}});
        QTRY_COMPARE_WITH_TIMEOUT(reviewDone.size(), 2, 8000);
        model.requestPrivateReview(wakeRequest.at(0).toLongLong(), wakeRequest.at(1).toInt(),
                                   wakeRequest.at(2).toJsonObject());
        QTRY_COMPARE_WITH_TIMEOUT(reviewDone.size(), 3, 8000);
        model.requestProactiveExpression(QJsonObject{
            {"target", QJsonObject{{"channel", pet.channel}, {"session_id", pet.sessionId}}},
            {"topic", QStringLiteral("看海安排")},
            {"motivation", QJsonObject{{"type","self_desire"},{"summary",QStringLiteral("想到旧安排")}}}});
        QTRY_COMPARE_WITH_TIMEOUT(proactiveDone.size(), 1, 8000);
        QCOMPARE(bodies.size(), 5);
        const QStringList entries{"foreground", "reflection", "concern", "open_wake", "proactive"};
        for (int i = 0; i < entries.size(); ++i) {
            QVERIFY2(bodies[i].contains("CURRENT_SHARED_PERSONA"), qPrintable(entries[i]));
            QCOMPARE(bodies[i].contains("FOREGROUND_ONLY_PROTOCOL"), i == 0 || i == 4);
            QVERIFY2(bodies[i].contains("合成乙展馆") == crossChannel, qPrintable(entries[i]));
            QVERIFY2(bodies[i].contains(crossChannel ? "最新认识：取消看海" : "本地认识：仍安排去码头"),
                     qPrintable(entries[i]));
            if (!crossChannel) QVERIFY2(!bodies[i].contains("最新认识：取消看海"), qPrintable(entries[i]));
        }
    }

    void concernPromptSelfDesireMotivationConsistent()
    {
        SemanticReviewConfigGuard guard;
        QVERIFY(guard.enable());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath(QStringLiteral("concern-prompt.db"));
        MemoryManager db(path);
        int version = 0;
        const QString statement = QStringLiteral("昨晚睡好了。");
        const auto reported = QDateTime::currentDateTimeUtc().addSecs(-1200);
        const qlonglong turn = seedDueConcernForSemanticReview(
            db, path, QStringLiteral("self-desire"), &version, statement, reported);
        QVERIFY(turn > 0);
        QVERIFY(version > 0);
        RequestMeta correction;
        correction.channel = Channel::kPet;
        correction.sessionId = Channel::kDefaultSession;
        correction.subject = QStringLiteral("user");
        correction.eventId = correction.runId = QStringLiteral("concern-multiline-correction");
        correction.receivedAtUtc = QDateTime::currentDateTimeUtc().addSecs(2);
        const QString corrected = QStringLiteral("现在还早。\n想再躺一会儿。");
        const auto correctionTurn = db.recordInput(corrected, correction, true);
        QVERIFY(correctionTurn > turn);
        QVERIFY(db.recordQuiet(correctionTurn, QStringLiteral("close")));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> bodies;
        serveCompletions(server, bodies, [&](int) -> QString {
            if (bodies.size() > 1) {
                return QStringLiteral(R"({"conversation_action":"defer","evidence_decision":{"question":"是否联系",)"
                                      R"("question_type":"fact","used_evidence":[],"evidence_status":"sufficient",)"
                                      R"("basis":"已回答昨晚的情况，之后的状态未知","claims":[],"unresolved_conflicts":[],)"
                                      R"("consult_required":false},"sentences":[]})");
            }
            return QStringLiteral(
                R"({"concern_action":"keep","forget":{"next_check_after_minutes":0}})");
        });
        LLMService model(QStringLiteral("test"), nullptr,
                         QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort())));
        model.setMemoryManager(&db);
        model.setCognitiveContextActualEnabled(true);
        QSignalSpy finished(&model, &LLMService::privateReviewFinished);
        model.requestPrivateReview(turn, version,
                                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("concern")}});
        QTRY_COMPARE_WITH_TIMEOUT(bodies.size(), 1, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(finished.count() >= 1, 8000);
        const QString body = QString::fromUtf8(bodies.first());
        // 旧矛盾句删除；新表述允许"自己想起来"作为 self_desire 动机。
        QVERIFY(!body.contains(QStringLiteral("只是想起来不构成现在打扰的理由")));
        QVERIFY(body.contains(QStringLiteral("自己想起来可以作为 self_desire 的动机")));
        QVERIFY(body.contains(QStringLiteral("但不能声称这是用户的新证据或委托")));
        // Equal endpoints disable quiet hours, without changing evidence checks.
        QVERIFY(body.contains(QStringLiteral("服务端会逐条做确定性核验")));
        QVERIFY(!body.contains(QStringLiteral("安静时段")));
        QVERIFY(!body.contains(QStringLiteral("quiet_hours")));
        QVERIFY(body.contains(QStringLiteral("前台输出协议不适用于本次")));
        const auto request = QJsonDocument::fromJson(bodies.first()).object();
        bool sawCorrection = false;
        bool sawStatement = false;
        for (const auto &message : request.value("messages").toArray()) {
            const auto thread = QJsonDocument::fromJson(
                message.toObject().value("content").toString().toUtf8()).object();
            const auto source = thread["concern"].toObject()["source_statement"].toObject();
            if (!source.isEmpty()) {
                QCOMPARE(source["text"].toString(), statement);
                QCOMPARE(source["reported_at"].toString(), reported.toString(Qt::ISODateWithMs));
                QCOMPARE(source["ref"].toString(), QStringLiteral("chat/%1").arg(turn));
                QCOMPARE(QDateTime::fromString(source["reported_local"].toString(),Qt::ISODateWithMs).toUTC(),reported.toUTC());
                sawStatement = true;
            }
            for (const auto &value : thread.value("since").toArray()) {
                const auto row = value.toObject();
                if (row.value("turn").toInteger() != correctionTurn) continue;
                QCOMPARE(row.value("text").toString(), corrected);
                sawCorrection = true;
            }
        }
        QVERIFY(sawStatement);
        QVERIFY(sawCorrection);
        const auto projection = model.lastCognitiveShadowReport().value("projection").toObject();
        QVERIFY(projection.value("b_refs_total").toInt() > 0);
        QCOMPARE(projection.value("b_refs_invalid").toInt(-1), 0);
        const auto review = finished.takeFirst();
        QVERIFY(review.at(3).toString().isEmpty());
        QVERIFY(db.finishConcernReview(turn, version, review.at(2).toJsonObject()));

        QSignalSpy expressed(&model, &LLMService::proactiveExpressionFinished);
        model.requestProactiveExpression({
            {"target",QJsonObject{{"channel",Channel::kPet},{"session_id",Channel::kDefaultSession}}},
            {"topic","想起了之前聊到的作息"}});
        QTRY_COMPARE_WITH_TIMEOUT(expressed.size(), 1, 8000);
        QCOMPARE(bodies.size(), 2);
        const auto messages = QJsonDocument::fromJson(bodies.last()).object()["messages"].toArray();
        QStringList userMessages;
        for (const auto &value : messages) {
            const auto message = value.toObject();
            if (message["role"].toString() == "user") userMessages << message["content"].toString();
        }
        const auto conversation = userMessages.join('\n');
        QVERIFY(conversation.contains(statement));
        QVERIFY(conversation.indexOf(corrected) > conversation.indexOf(statement));
        QCOMPARE(expressed.first().at(0).toJsonObject()["state"].toString(), QStringLiteral("declined"));
        QCOMPARE(scalarMemorySql("SELECT count(*) FROM action_outbox"), qint64(0));
    }

};

QTEST_GUILESS_MAIN(TestMemoryAgent)
#include "tst_memoryagent.moc"
