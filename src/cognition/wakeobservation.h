#pragma once

// 阶段 0 观测（只读）：记录 OpenWake 每次唤醒"接触了什么信息、解析出什么决策"。
//
// 设计约束（见 docs/STAGE0_WAKE_OBSERVATION_DESIGN.md）：
//  * 观测关闭时零开销：不序列化、不计算哈希、不开文件（调用方先判 enabled()）；
//  * 只写白名单字段（id/枚举/计数/长度/哈希/身份），不写正文、不写文本派生量；
//  * 有界异步队列，满则丢弃并计数，绝不阻塞 OpenWake 主流程；
//  * 观测失败不得改变任何业务结果；
//  * 不写数据库、不新增模型调用与网络请求。
//
// 术语：
//  * decision_raw：模型输出经响应协议解析后、业务归一化前的决策值；
//  * note_raw_empty：note 是有效字符串且内容为空；
//  * note_missing：note 字段缺失/null；
//  * note_invalid：note 存在但类型不是字符串；
//  * decision_final：业务流程最终采用（落库）的决策值。
//
// rest_explicit 的判定在分析侧完成，必须同时满足：
//   decision_raw == "rest" && note_raw_empty == true
//   && note_missing == false && note_invalid == false
//
// 头文件实现（header-only），避免为观测新增编译单元与测试目标依赖。

#include "wakeobservationconfig.h"
#include <memory>
#include <QByteArray>
#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QThread>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageAuthenticationCode>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QUuid>

#include <QElapsedTimer>
#include <QSet>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>

namespace WakeObservation {

#ifdef MAKO_WAKE_TEST_SWITCH
inline QDateTime fixtureClock;
#endif

inline bool validRef(const QString &ref);

namespace detail {

constexpr int kQueueCapacity = 128;
constexpr int kMaxLineBytes = 8192;
constexpr int kMaxTrackedWakes = 32;

inline QString sha256(const QByteArray &payload)
{
    return QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
}

// 记录器：有界异步写入 + 按唤醒 id 关联响应。
// 私人副本只能流向单独的写盘器。仅传递公开输出，不接收 HTTP 头。
inline std::atomic_bool privateEnabled{false};
// The standalone Stage 0 export must only contain OpenWake records.
inline std::atomic_bool runtimeSession{false};

inline QJsonValue privateValue(const QJsonValue &value,const QStringList &secrets,int depth=0)
{
    if (depth>32) return "[depth]";
    if (value.isObject()) {
        QJsonObject result;
        const auto object=value.toObject();
        static const QRegularExpression denied("reasoning|thinking|authorization|api[_-]?key|access[_-]?token|password|secret|image_url|audio_data|base64",
                                                QRegularExpression::CaseInsensitiveOption);
        for (auto it=object.begin();it!=object.end();++it)
            if (!denied.match(it.key()).hasMatch())
                result[privateValue(it.key(),secrets,depth+1).toString()]=privateValue(it.value(),secrets,depth+1);
        return result;
    }
    if (value.isArray()) {
        QJsonArray result;
        for (const auto &v:value.toArray()) result.append(privateValue(v,secrets,depth+1));
        return result;
    }
    if (!value.isString()) return value;
    auto text=value.toString();
    for (const auto &key:secrets) if (!key.isEmpty()) text.replace(key,"[credential]");
    static const QRegularExpression secret(R"rx((?i)(?:bearer\s+|(?:api[_-]?key|access[_-]?token|authorization|token)["']?\s*[:=]\s*["']?(?:bearer\s+)?)[^\s"&,;']+|\bsk-[a-z0-9_-]{8,}|data:[^,\s]*;base64,[a-z0-9+/=]+)rx");
    text.replace(secret,"[removed]");
    return text;
}

struct Recorder
{
    std::unique_ptr<Recorder> privateSink;
    bool privateWriter=false;
    QStringList secrets;

    void configurePrivate(bool on,const QStringList &keys)
    {
        std::lock_guard<std::mutex> lock(mutex);
        secrets=on ? keys : QStringList{};
        privateEnabled.store(on);
    }

    std::mutex mutex;
    std::condition_variable cv;
    struct PendingLine { QString path; QByteArray bytes; };
    std::deque<PendingLine> queue;
    QString runLog;
    QByteArray aliasSalt;
    qint64 traceSequence=0;
    std::unique_ptr<QThread> worker;
    bool started = false;
    bool stopping = false;

    // 统计（只读诊断，不写进每条记录）
    qint64 enqueued = 0;
    qint64 written = 0;
    qint64 dropped = 0;
    qint64 serializeFailed = 0;
    qint64 writeFailed = 0;
    qint64 lastEnqueueMs = 0;
    qint64 lastWriteMs = 0;

    // 按唤醒 id 关联 response_id 与本次曝光集合。
    // 用 map 而非单槽：并发/交错时不会把 A 的响应关联到 B。
    QHash<QString, QString> responseByWake;
    QHash<QString, QStringList> exposureByWake;

    QSet<QString> completeKeys;
    QStringList order;
    qint64 invalidFields = 0;
    qint64 evicted = 0;
    qint64 startFailed = 0;
    QString target, privateTarget;

    static QString path()
    {
        const QString override = qEnvironmentVariable("MAKO_WAKE_OBSERVE_PATH");
        if (!override.isEmpty()) return override;
        return QCoreApplication::applicationDirPath()
            + QStringLiteral("/app_data/observability/wake_observation.jsonl");
    }

    template<class Device>
    static bool writeLine(Device &file, const QByteArray &line)
    {
        const auto bytes = line + '\n';
        return file.write(bytes) == bytes.size() && file.flush();
    }

    void run()
    {
        QFile file;
        for (;;) {
            PendingLine line;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] { return stopping || !queue.empty(); });
                if (queue.empty()) break;
                line = std::move(queue.front());
                queue.pop_front();
            }
            QElapsedTimer timer;
            timer.start();
            if (file.fileName()!=line.path) {
                if (file.isOpen()) file.close();
                file.setFileName(line.path);
            }
            const auto folder=QFileInfo(line.path).absolutePath();
            const bool opened = file.isOpen() ||
                (QDir().mkpath(folder) &&
                 (!privateWriter || (!QFileInfo(line.path).isSymLink()
                     && !QFileInfo(folder).isSymLink()
                     && QFileInfo(folder).canonicalFilePath().compare(
                        QFileInfo(QDir(folder).filePath("../diagnostic")).canonicalFilePath(),Qt::CaseInsensitive)!=0)) &&

                 file.open(QIODevice::WriteOnly | QIODevice::Append));
            const bool ok = opened && writeLine(file, line.bytes);
            if (!ok) file.close();
            std::lock_guard<std::mutex> lock(mutex);
            if (ok) ++written;
            else ++writeFailed;
            lastWriteMs = timer.elapsed();
        }
    }

    bool ensureStarted()
    {
        if (started) return true;
        try {
            if (target.isEmpty()) target = path();
            // QFile uses Qt thread-local state. Give Qt ownership of TLS teardown too.
            worker.reset(QThread::create([this] { run(); }));
            worker->start();
            if (!worker->isRunning()) {
                ++startFailed;
                worker.reset();
                return false;
            }
            started = true;
            return true;
        } catch (...) {
            ++startFailed;
            return false;
        }
    }

    // 关联键 = "id:version"：同一唤醒的重试（version 变化）不会串到上一次。
    static QString wakeKey(qlonglong wakeId, int version)
    {
        return QString::number(wakeId) + QLatin1Char(':') + QString::number(version);
    }

    void remember(const QString &key, const QString &responseId, const QStringList &refs)
    {
        order.removeAll(key);
        order.append(key);
        responseByWake.insert(key, responseId);
        exposureByWake.insert(key, refs);
        while (responseByWake.size() > kMaxTrackedWakes) {
            const QString oldest = order.takeFirst();
            ++evicted;
            completeKeys.remove(oldest);
            responseByWake.remove(oldest);
            exposureByWake.remove(oldest);
        }
    }

    void configureRun(const QString &directory,const QString &sessionName,const QByteArray &salt={})
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto id=sessionName.right(16).left(12);
        if (id!=runLog) traceSequence=0;
        runLog=id;
        aliasSalt=salt;
        runtimeSession.store(qEnvironmentVariableIsEmpty("MAKO_WAKE_OBSERVE_PATH"));
        const auto custom=qEnvironmentVariable("MAKO_WAKE_OBSERVE_PATH");
        const auto name="trace_"+sessionName.mid(5).chopped(4)+".jsonl";
        target=custom.isEmpty() ? QDir(directory).filePath("diagnostic/"+name) : custom;
        privateTarget=custom.isEmpty() ? QDir(directory).filePath("private/"+name) : QString{};
    }

    void enqueuePrivate(const QString &path,const QJsonObject &record,const QByteArray &data)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (data.size()>256*1024) { ++serializeFailed; return; }
        QJsonObject row=record;
        if (!data.isEmpty()) row["private_data"]=QJsonDocument::fromJson(data).object();
        auto line=QJsonDocument(row).toJson(QJsonDocument::Compact);
        const bool split=line.size()>kMaxLineBytes;
        const int parts=split ? (data.size()+4095)/4096 : 1;
        if (!parts || parts+int(queue.size())>kQueueCapacity) { ++dropped; return; }
        QList<QByteArray> lines;
        for (int i=0;i<parts;++i) {
            if (split) {
                row={{"run_log",record["run_log"]},{"trace_seq",record["trace_seq"]},{"phase",record["phase"]},
                     {"part",i+1},{"parts",parts},{"complete",i+1==parts},
                     {"private_json_b64",QString::fromLatin1(data.mid(i*4096,4096).toBase64())}};
                line=QJsonDocument(row).toJson(QJsonDocument::Compact);
            }
            if (line.size()>kMaxLineBytes) { ++serializeFailed; return; }
            lines.append(line);
        }
        target=path;
        if (!ensureStarted()) return;
        for (const auto &part:lines) { queue.push_back({path,part}); ++enqueued; }
        cv.notify_one();
    }

    QString alias(const QString &value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (aliasSalt.isEmpty() || value.isEmpty()) return {};
        return "anon_"+QString::fromLatin1(QMessageAuthenticationCode::hash(
            value.toUtf8(),aliasSalt,QCryptographicHash::Sha256).toHex().left(16));
    }

    void push(QJsonObject record,const QJsonObject &payload={})
    {
        QElapsedTimer timer;
        timer.start();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping) { ++dropped; return; }
            record["ts"]=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
            record["trace_seq"]=++traceSequence;
            if (!runLog.isEmpty()) record["run_log"]=runLog;
            const auto wake=record.value("wake_id").toInteger();
            const int version=record.value("wake_version").toInt();
            if (wake>0 && version>0) record["trace_id"]=QString("wake:%1:%2").arg(wake).arg(version);
            const auto line=QJsonDocument(record).toJson(QJsonDocument::Compact);
            if (line.size() > kMaxLineBytes) {
                ++serializeFailed;
                lastEnqueueMs = timer.elapsed();
                return;
            }
            if (int(queue.size()) >= kQueueCapacity) {
                ++dropped;
                lastEnqueueMs = timer.elapsed();
                return;
            }
            if (!ensureStarted()) return;
            queue.push_back({target,line});
            ++enqueued;
            if (privateEnabled.load() && !privateTarget.isEmpty()) {
                if (!privateSink) {
                    privateSink=std::make_unique<Recorder>();
                    privateSink->privateWriter=true;
                }
                const auto data=payload.isEmpty() ? QByteArray{} :
                    QJsonDocument(privateValue(payload,secrets).toObject()).toJson(QJsonDocument::Compact);
                privateSink->enqueuePrivate(privateTarget,record,data);
            }
            lastEnqueueMs = timer.elapsed();
        }
        cv.notify_one();
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        cv.notify_all();
        if (worker) { worker->wait(); worker.reset(); }
        std::lock_guard<std::mutex> lock(mutex);
        started = stopping = false;
        if (privateSink) privateSink->stop();
        if (!privateWriter && !runLog.isEmpty()) runtimeSession.store(false);
        privateTarget.clear();
        target.clear();
        runLog.clear();
        aliasSalt.clear();
        secrets.clear();
    }

    ~Recorder()
    {
        stop();
    }
};

inline Recorder &recorder()
{
    static Recorder instance;
    return instance;
}

inline QJsonArray mentionsOf(const QString &content, const QStringList &exposureRefs, bool complete)
{
    QJsonArray mentions;
    if (!content.isEmpty()) {
        static const QRegularExpression handle(QStringLiteral(
            "\\b(ref:[0-9]{1,19}|(?:chat|reply|source|wake|reflection|concern|activity|thought|reminder|matter|raw|raw_event)/[0-9]{1,19}(?::(?:user|assistant|[0-9]+))?(?:@[0-9]+)?)(?![A-Za-z0-9_:/@])"));
        QStringList seen;
        auto it = handle.globalMatch(content);
        while (it.hasNext()) {
            const QString hit = it.next().captured(1);
            if (seen.contains(hit) || !validRef(hit)) continue;
            if (seen.size() >= 32) break;
            seen.append(hit);
            const bool inExposure = exposureRefs.contains(hit);
            mentions.append(QJsonObject{
                {QStringLiteral("handle"), hit},
                {QStringLiteral("mention_status"),
                 inExposure ? QStringLiteral("mention_matches_exposure")
                            : complete ? QStringLiteral("mention_not_in_exposure") : QStringLiteral("reference_unknown")},
                {QStringLiteral("matched_exposure_ref"),
                 inExposure ? QJsonValue(hit) : QJsonValue(QJsonValue::Null)}});
        }
    }
    if (mentions.isEmpty()) {
        mentions.append(QJsonObject{
            {QStringLiteral("handle"), QString()},
            {QStringLiteral("mention_status"), QStringLiteral("reference_unknown")},
            {QStringLiteral("matched_exposure_ref"), QJsonValue(QJsonValue::Null)}});
    }
    return mentions;
}

inline QJsonValue nullableString(const QString &value)
{
    return value.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(value);
}

} // namespace detail


inline QString decisionCode(const QJsonValue &value)
{
    if (value.isUndefined() || value.isNull()) return "missing";
    if (!value.isString()) return "invalid_type";
    static const QSet<QString> allowed{"rest","reflect","contact","start_activity","activity_action"};
    return allowed.contains(value.toString()) ? value.toString() : QStringLiteral("invalid_enum");
}

inline bool validRef(const QString &ref)
{
    if (ref=="wake_schedule/owner") return true;
    static const QRegularExpression pattern(QStringLiteral(
        "\\A(ref:|(?:chat|reply|source|wake|reflection|concern|activity|thought|reminder|matter|raw|raw_event|claim|summary|receipt|delivery|chunk|episodic)/)"
        "([1-9][0-9]{0,18})(?::(assistant|user|[1-9][0-9]{0,9}))?(?:@([1-9][0-9]{0,9}))?\\z"));
    const auto match = pattern.match(ref);
    if (!match.hasMatch() || match.captured(2).toLongLong()<=0) return false;
    const auto suffix = match.captured(3);
    if (match.capturedStart(4)>=0 && match.captured(4).toInt()<=0) return false;
    if (suffix.isEmpty()) return true;
    if (match.captured(1)=="chat/") return suffix=="user" || suffix=="assistant";
    return (match.captured(1)=="wake/" || match.captured(1)=="concern/"
            || match.captured(1)=="reflection/") && suffix.toInt()>0
        && (match.capturedStart(4)<0 || suffix==match.captured(4));
}

// Only immutable event handles have no version. Schedule and mutable records
// cannot be resolved from an unversioned handle alone.
inline bool unversionedRef(const QString &ref)
{
    static const QRegularExpression immutable(QStringLiteral(
        R"(\A(?:chat/[1-9][0-9]*(?::user|:assistant)?|source/[1-9][0-9]*)\z)"));
    return immutable.match(ref).hasMatch();
}

struct Exposure {
    QJsonArray rows;
    QStringList unresolved;
    int total = 0;
    int unique = 0;
    int omitted = 0;
    int dedup = 0;
    int discarded = 0;
    bool complete = true;
};

inline QString request(qint64 id, int version, const QByteArray &body, const QJsonArray &messages,
                       const Exposure *exposure)
{
    if (!enabled() || id <= 0 || version <= 0) return {};
    auto &rec = detail::recorder();
    const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QStringList refs;
    QJsonObject record{{"phase","request"},{"response_id",token},{"wake_id",id},{"wake_version",version},
        {"kind","open_wake"},{"mode",exposure ? "actual" : "legacy"},
        {"request_hash",detail::sha256(body)},
        {"messages_hash",detail::sha256(QJsonDocument(messages).toJson(QJsonDocument::Compact))},
        {"exposure_coverage",!exposure ? "unknown" : exposure->complete ? "full" : "partial"}};
    if (exposure) {
        static const QSet<QString> fields{"ref","kind","facet","version","order","visibility","duplicated","truncated"};
        static const QSet<QString> kinds{"unknown","user_statement","external_observation","assistant_expression",
            "derived_summary","self_inference","internal_autonomous_record","user_delegation","execution_result","activity_artifact"};
        static const QSet<QString> facets{"unknown","","user_statement","assistant_expression","summary","artifact","motivation","activity"};
        static const QSet<QString> visibility{"unknown","body_visible","reference_only","not_exposed"};
        int discarded = exposure->discarded;
        QJsonArray safeRows, unresolved;
        for (const auto &ref : exposure->unresolved) {
            if (validRef(ref)) unresolved.append(ref);
            else ++discarded;
        }
        for (const auto &v : exposure->rows) {
            auto row = v.toObject();
            for (const auto &field : row.keys()) {
                if (!fields.contains(field)) { row.remove(field); ++discarded; }
            }
            const auto ref = row.value("ref").toString();
            if (!validRef(ref)) { ++discarded; continue; }
            const auto validate = [&](const QString &field, const QSet<QString> &allowed) {
                if (!row.value(field).isString() || !allowed.contains(row.value(field).toString())) {
                    ++discarded;
                    row[field] = "unknown";
                }
            };
            validate("kind",kinds);
            validate("facet",facets);
            validate("visibility",visibility);
            for (const auto field : {"order","version"}) {
                if (row.value(field).toInt(-1)<0) {
                    ++discarded;
                    row[field]=0;
                    row["visibility"]="unknown";
                }
            }
            for (const auto field : {"duplicated","truncated"}) {
                if (row.value(field)!="unknown") ++discarded;
                row[field]="unknown";
            }
            if ((row["version"].toInt()==0 && !unversionedRef(ref))
                || row["kind"]=="unknown" || row["facet"]=="unknown")
                row["visibility"]="unknown";
            if (row["visibility"]=="unknown") record["exposure_coverage"]="partial";
            if (row["order"].toInt()>0) refs.append(ref);
            safeRows.append(row);
        }
        if (discarded || !unresolved.isEmpty()) record["exposure_coverage"]="partial";
        record["exposure"] = safeRows;
        record["unresolved_refs"] = unresolved;
        record["global_counts"] = QJsonObject{{"exposure_total",exposure->total},
            {"unique_refs",exposure->unique},{"dedup_rows",exposure->dedup},
            {"budget_omitted",exposure->omitted},{"discarded",discarded}};
        std::lock_guard<std::mutex> lock(rec.mutex);
        rec.invalidFields += discarded;
    }
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        const auto key = detail::Recorder::wakeKey(id,version);
        rec.remember(key,token,refs);
        if (record["exposure_coverage"]=="full") rec.completeKeys.insert(key);
        else rec.completeKeys.remove(key);
    }
    rec.push(record);
    return token;
}

inline void outcome(qint64 id,int version,const QString &token,const QString &error,
                    const QJsonObject &proposal,const QString &content)
{
    if (!enabled() || token.isEmpty()) return;
    auto &rec = detail::recorder();
    QStringList refs;
    const auto key = detail::Recorder::wakeKey(id,version);
    bool complete = false;
    const auto note = proposal.value("note");
    const auto decision = decisionCode(proposal.value("decision"));
    static const QSet<QString> errors{"","network_error","writing_disabled","filtered","truncated","json_parse"};
    const bool validError = errors.contains(error);
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        if (rec.responseByWake.value(key)!=token) return;
        refs = rec.exposureByWake.value(key);
        complete = rec.completeKeys.contains(key);
        static const QSet<QString> fields{"schema_version","decision","note","next_wake","contact","start_activity","activity_action"};
        for (const auto &name : proposal.keys()) if (!fields.contains(name)) ++rec.invalidFields;
        if (!validError) ++rec.invalidFields;
        if (decision=="invalid_enum" || decision=="invalid_type") ++rec.invalidFields;
    }
    rec.push({{"phase","outcome"},{"response_id",token},{"wake_id",id},{"wake_version",version},
        {"decision_raw",decision},{"error",validError ? error : QStringLiteral("invalid_enum")},
        {"note_missing",note.isUndefined() || note.isNull()},
        {"note_invalid",!note.isNull() && !note.isUndefined() && !note.isString()},
        {"note_raw_empty",note.isString() && note.toString().trimmed().isEmpty()},
        {"note_len",note.toString().size()},
        {"explicit_mentions",detail::mentionsOf(error.isEmpty() ? content : QString(),refs,complete)}});
}

inline void abandon(qint64 id, int version, const QString &token)
{
    if (token.isEmpty()) return;
    auto &rec = detail::recorder();
    const auto key = detail::Recorder::wakeKey(id,version);
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        if (rec.responseByWake.value(key)!=token) return;
        rec.responseByWake.remove(key);
        rec.exposureByWake.remove(key);
        rec.order.removeAll(key);
        rec.completeKeys.remove(key);
    }
    rec.push({{"phase","outcome"},{"response_id",token},{"wake_id",id},
              {"wake_version",version},{"error","superseded"}});
}

inline void thoughtCommitted(qint64 id,int version,const QJsonObject &result,
                             const QString &note={},const QJsonObject &draft={})
{
    if (result.isEmpty()) return;
    QJsonObject event=result;
    event["phase"]="thought";
    event["wake_id"]=id;
    event["wake_version"]=version;
    QJsonObject payload;
    if (detail::privateEnabled.load() && result["event"]=="append") {
        const auto spec=draft["spec"].toObject();
        payload={{"note",note},{"open_question",spec["open_question"]},{"reason",spec["reason"]}};
    }
    detail::recorder().push(event,payload);
}

inline void terminal(qint64 id,int version,const QString &state,const QString &decision={},
                     int noteLength=0,qint64 activityId=0)
{
    if (!enabled() || id<=0) return;
    auto &rec = detail::recorder();
    QString token;
    static const QSet<QString> allowed{"committed","deferred","cancelled","interrupted","cas_conflict","db_error","rejected"};
    const auto key = detail::Recorder::wakeKey(id,version);
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        token = rec.responseByWake.take(key);
        rec.exposureByWake.remove(key);
        rec.order.removeAll(key);
        rec.completeKeys.remove(key);
        if (!allowed.contains(state)) ++rec.invalidFields;
    }
    const bool committed = state=="committed";
    rec.push({{"phase","final"},{"response_id",detail::nullableString(token)},
        {"association",token.isEmpty() ? "missing" : "by_wake_id_version"},
        {"wake_id",id},{"wake_version",version},{"state",allowed.contains(state) ? state : QStringLiteral("invalid_enum")},
        {"decision_final",committed ? QJsonValue(decisionCode(decision)) : QJsonValue(QJsonValue::Null)},
        {"attempted_decision",decision.isEmpty() ? QStringLiteral("missing") : decisionCode(decision)},
        {"activity_created",committed && activityId>0},{"activity_id",activityId>0 && committed ? QJsonValue(activityId) : QJsonValue(QJsonValue::Null)},
        {"note_len",noteLength},{"persisted",committed || state=="deferred" || state=="cancelled" || state=="interrupted"}});
}

inline void failed(qint64 id,int version,const QString &code,const QString &decision={})
{
    terminal(id,version,code=="cas_conflict" || code=="db_error" ? code : QStringLiteral("rejected"),decision);
}

inline void action(const QString &key, bool receipt, const QString &state)
{
    static const QRegularExpression pattern(QStringLiteral("\\Awake:([1-9][0-9]{0,18}):([1-9][0-9]{0,9}):contact\\z"));
    const auto match = pattern.match(key);
    const auto id = match.captured(1).toLongLong();
    const auto version = match.captured(2).toInt();
    if (!enabled() || id<=0 || version<=0) return;
    static const QSet<QString> allowed{"committed","handed_off","protocol_accepted","rejected","failed","unknown","cancelled","known_failed","protocol_rejected","pending","withheld"};
    auto &rec = detail::recorder();
    if (!allowed.contains(state)) {
        std::lock_guard<std::mutex> lock(rec.mutex);
        ++rec.invalidFields;
    }
    rec.push({{"phase",receipt ? "receipt" : "action"},{"wake_id",id},{"wake_version",version},
              {"state",allowed.contains(state) ? state : QStringLiteral("invalid_enum")}});
}

// 诊断统计（只读；不写进记录行，避免把"尚未发生的写盘耗时"写进同一条记录）。
inline void delivery(const char *stage,const QString &key,const QString &text={},const QString &outcome={})
{
    if (!enabled() || !detail::runtimeSession.load()) return;
    static const QSet<QString> states{"protocol_accepted","handed_off","failed","known_failed","unknown",
        "cancelled","rejected","protocol_rejected","withheld","pending"};
    QJsonObject row{{"phase","delivery"},{"event",QLatin1String(stage)}};
    if (!key.isEmpty()) {
        row["delivery_id"]=detail::recorder().alias(key);
    }
    if (!outcome.isEmpty()) row["state"]=states.contains(outcome) ? outcome : "unknown";
    QJsonObject data;
    if (detail::privateEnabled.load()) data={{"key",key},{"text",text},{"outcome",outcome}};
    detail::recorder().push(row,data);
}

inline QJsonObject stats()
{
    auto &rec = detail::recorder();
    std::lock_guard<std::mutex> lock(rec.mutex);
    QJsonObject extra;
    if (rec.privateSink) {
        auto &sink=*rec.privateSink;
        std::lock_guard<std::mutex> guard(sink.mutex);
        extra={{"written",sink.written},{"dropped",sink.dropped},{"write_failed",sink.writeFailed},
               {"serialize_failed",sink.serializeFailed},{"thread_start_failed",sink.startFailed}};
    }
    return QJsonObject{
        {"private",extra},
        {"thread_start_failed", rec.startFailed},{"discarded_fields",rec.invalidFields},
        {"evicted",rec.evicted},{"tracked",rec.order.size()},
        {QStringLiteral("enqueued"), rec.enqueued},
        {QStringLiteral("written"), rec.written},
        {QStringLiteral("dropped"), rec.dropped},
        {QStringLiteral("serialize_failed"), rec.serializeFailed},
        {QStringLiteral("write_failed"), rec.writeFailed},
        {QStringLiteral("observe_enqueue_ms"), rec.lastEnqueueMs},
        {QStringLiteral("observe_write_ms"), rec.lastWriteMs}};
}

} // namespace WakeObservation
