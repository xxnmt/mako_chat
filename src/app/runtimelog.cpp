#include "runtimelog.h"

#if __has_include("mako_build_identity.h")
#include "mako_build_identity.h"
#else
#define MAKO_BUILD_GIT_SHA "unknown"
#define MAKO_BUILD_WORKTREE "unknown"
#endif
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMessageAuthenticationCode>
#include <QRegularExpression>
#include <QSet>
#include "wakeobservation.h"
#include "privatethinkinglog.h"
#include <QUuid>
#include <cstdio>
#include <memory>

namespace {
struct Sink {
    QMutex mutex;
    std::unique_ptr<QFile> file;
    std::unique_ptr<QFile> raw;
    QStringList secrets;
    QByteArray salt;
    quint64 sequence = 0;
    bool privateEnabled = false;
    QString directory;
    QString sessionName;
    QDate date;
    bool separate = true;
    QtMessageHandler previous = nullptr;
};
Sink &sink()
{
    static Sink instance;
    return instance;
}

bool openFile(Sink &s, const QString &directory, bool separate, QDate date, QString *error)
{
    const auto name = separate ? s.sessionName : "logs_" + date.toString("yyyyMMdd") + ".txt";
    const auto folder = QDir(directory).filePath("diagnostic");
    auto file = std::make_unique<QFile>(QDir(folder).filePath(name));
    if (!QDir().mkpath(folder) || !file->open(QIODevice::WriteOnly | QIODevice::Append)) {
        if (error) *error = file->fileName() + ": " + file->errorString();
        return false;
    }
    std::unique_ptr<QFile> raw;
    if (s.privateEnabled) {
        const auto privateDir = QDir(directory).filePath("private");
        raw = std::make_unique<QFile>(QDir(privateDir).filePath(name));
        if (!QDir().mkpath(privateDir) || !raw->open(QIODevice::WriteOnly | QIODevice::Append)
            || QFileInfo(*raw).canonicalFilePath()==QFileInfo(*file).canonicalFilePath()) {
            if (error) *error = QStringLiteral("private log unavailable");
            return false;
        }
    }
    s.raw = std::move(raw);
    s.file = std::move(file);
    s.directory = directory;
    WakeObservation::detail::recorder().configureRun(directory,s.sessionName,s.salt);
    PrivateThinkingLog::detail::recorder().configureRun(directory,s.sessionName,separate);
    s.date = date;
    s.separate = separate;
    return true;
}

// 配置指纹：只读 setting.json + identity.json 的字节，拼起来取 SHA-256 前 12 位。
// 用途是事后把日志和当时生效的配置对上号；绝不写回配置，也不暴露密钥原文。
QString configFingerprint(const QString &configDir)
{
    QByteArray bytes;
    bool any = false;
    for (const QString &name : {QStringLiteral("setting.json"), QStringLiteral("identity.json")}) {
        QFile file(QDir(configDir).filePath(name));
        if (!file.exists() || !file.open(QIODevice::ReadOnly))
            continue;
        bytes += file.readAll();
        any = true;
    }
    if (!any) return {};
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().left(12));
}

// Never forward unclassified text into a diagnostic file. Only export known
// event types and typed fields. Opaque identifiers are scoped to one installation.
QString alias(const Sink &s, const QString &value)
{
    return "anon_" + QString::fromLatin1(QMessageAuthenticationCode::hash(
        value.toUtf8(),s.salt,QCryptographicHash::Sha256).toHex().left(16));
}

QString diagnostic(const Sink &s, const QString &message, const QMessageLogContext &context)
{
    static const QRegularExpression prefix(R"(^\[(RuntimeLog|Reply|Reminder|AppController|Pet|Wake|Snapshot|Evidence|ReflectionContact|Review|OpenWake|Reflection|Concern|Activity|Attention|Contact|ProactiveExpression|Semantic|ActionCommitter|Proposal|Receipt|Outbox|Share|ShareProposal|Conversation|Cognition|Cognitive|Memory|MemoryTool|MemoryIndex|MemoryManager|LLM|QQ|QQChannel|PetChannel|SessionRouter|Membership|Persona|ConfigManager|TTS|Vision|Timing|Delivery|WakeObservation)\](?:\[(Actual|Shadow|debug)\])?\s*)");
    const auto match = prefix.match(message);
    const auto module = match.hasMatch() ? match.captured(1) : QStringLiteral("Other");
    QString result = "[" + module + "]";
    if (context.line>0) result += " site=" + alias(s,QString::fromUtf8(context.file ? context.file : "")).mid(5)
                                      + ":" + QString::number(context.line);
    if (!match.hasMatch() || match.captured(2)=="debug" || message.contains('\n') || message.contains('\r'))
        return result + " redacted chars=" + QString::number(message.size());
    if (!match.captured(2).isEmpty()) result += " mode=" + match.captured(2);
    const auto tail = message.mid(match.capturedEnd());
    if (module=="Attention" && tail.startsWith("state_write_failed ")) {
        static const QRegularExpression pattern(
            R"(^state_write_failed (activity_share_recovery_cursor|current_activity|last_activity_result|last_switch_reason|last_start_at|last_wake_at|last_defer_reason|action_permissions) ([0-9]{1,8})(?: |$))");
        const auto m=pattern.match(tail);
        result+=" event=state_write_failed";
        if (m.hasMatch()) result+=" state_key="+m.captured(1)+" sqlite_code="+m.captured(2);
        return result;
    }
    static const QSet<QString> events = [] { const auto list = QStringLiteral(
        "attempt result start finish finished response request committed deferred cancelled interrupted claimed "
        "unresolved db_failure update_failed uncovered protocol_rejection intent saved activity_created claim_rejected tick_drain interval contact_rejected contact_committed contact_commit_pending recovered reviewing "
        "idle skip tick scheduled suspended backoff verification declared claim dispatch receipt withheld proposal contact action retrieval propose "
        "consult_history settled submit_failed cancelled_before_send deferred_before_send skip_terminal "
        "cancelled_at_channel_boundary stale_callback share_intent share_intent_stored share_expression_requested "
        "share_expression_finished share_expression_cancelled share_expression_existing share_intent_invalidated "
        "review_failed foreground_created foreground_create_failed action_applied failure failure_not_recorded "
        "channel_boundary_blocked skip_terminal_at_boundary session settings received sent grouped inputs pacing submission_blocked ready").split(' '); return QSet<QString>(list.begin(),list.end()); }();
    if (module=="Cognition" || module=="Semantic") {
        static const QRegularExpression usage(R"re("(prompt_tokens|completion_tokens|total_tokens|reasoning_tokens)"\s*:\s*([0-9]+))re");
        auto tokens=usage.globalMatch(tail);
        while (tokens.hasNext()) {
            const auto hit=tokens.next();
            result+=" "+hit.captured(1)+"="+hit.captured(2);
        }
    }
    if (module=="RuntimeLog" && tail.startsWith("requested directory unavailable"))
        return result+" event=directory_unavailable";
    if (module=="RuntimeLog" && tail.startsWith("could not switch directory"))
        return result+" event=directory_switch_failed";
    if (module=="Semantic" || module=="Contact") {
        static const QRegularExpression handle(R"(\b(?:chat|reply|source|wake|activity|thought|concern|reflection|raw)/[1-9][0-9]{0,17}(?:[:@][1-9][0-9]{0,8})?\b)");
        const int start=tail.indexOf("refs=");
        if (start>=0) {
            auto refs=handle.globalMatch(tail,start);
            while (refs.hasNext()) result += " evidence_ref="+refs.next().captured();
        }
    }
    const auto event = tail.section(' ',0,0);
    if (events.contains(event)) result += " event=" + event;
    if (module=="QQ" && tail.startsWith("记录但不回复")) return result+" event=record_only";
    if (module=="QQ" && tail.startsWith("未通过发送者")) return result+" event=policy_denied";
    if (module=="QQ" && tail.startsWith("消息触发隐私")) return result+" event=privacy_blocked";
    if (module=="QQ" && tail.startsWith("收到非 JSON")) return result+" malformed_packet";
    if (module=="QQ" && tail.startsWith("WebSocket")) return result+" websocket";
    static const QRegularExpression route(R"re(^(收到消息|路由输入|已接受发送请求（非送达确认）):\s*"?(qq_group|qq_private|pet)"?\s+(?:"/"\s+)?"?([0-9]+|default)"?)re");
    const auto routed=route.match(tail);
    if (routed.hasMatch())
        result += " channel="+routed.captured(2)+" session="+alias(s,routed.captured(3));
    static const QRegularExpression field(R"re((?:^|\s)([A-Za-z_][A-Za-z0-9_]*)=\s*"?([A-Za-z0-9_:.@/+-]+)"?(?=\s|$))re");
    static const QRegularExpression numbers(R"(^(?:[0-9]+(?:[./][0-9]+)?|[0-9]+->+[0-9]+)$)");
    static const QRegularExpression refs(R"(^(?:chat|reply|raw|source|activity|reflection|wake|thought|concern|reminder|revision)/[0-9]+(?:[:@/][0-9]+)*$)");
    static const QRegularExpression actionKey(R"(^(?:wake|reflection|concern|thought|activity):[0-9]+(?::[0-9]+)*:(?:contact|share)$)");
    static const QRegularExpression date(R"(^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.+-]+Z?$)");
    static const QRegularExpression metrics(R"(^(?:(?:input|baseline|saved|elapsed|latency|duration|retry|prepare|total|prompt|completion|reasoning|model|budget|remaining|note|payload|term|artifact|share|origin|missing|steps|next|full|dedup|context|action_context|output|message|response|request|history|event|candidate|contact|interval|cooldown|timeout|tool|queue|retrieval|evidence|generation)_(?:count|ms|chars|bytes|tokens|seconds|rows|limit|version|epoch|len)|sql_type|sqlite_code|by|queried|eligible|serialized|omitted|bytes_before|bytes_after|committed|withheld|failed|A|B|C|D|http|network|native_tools|messages|next_due_epoch|pid|round|attempt|version|epoch|steps|items|events|evidence|sources|claims|candidates|history|reflection|private_context|sentences|len|chars|bytes|turn|activity|wake|ordinal|errors|invalid|omits|missing|failures|requested|effective|min|max|artifact|recovered|history_projected|privacy_leaks|privacy_filtered|association_items|lexical_count|semantic_count|scan_rows|budget_truncated|association_timeout|association_failed|dup_count|dup_evidence|retcode)$)");
    static const QRegularExpression codes(R"(^(?:configured_protocol|fallback|selected|motivation_type|withheld_reason|reason_shape|operation|reason_code|kind|state|decision|stage|reason|status|entry|error|code|action|origin_kind|channel|target_channel|scope|protocol|call|mode|type|coverage|finish_reason|outcome|requested_timing|final_timing|diagnostic|degraded_reason|payload_result|item_result|item_reason|purpose|automatic_retrieval|worktree|build|history|backend|result|timing|contact|semantic_status)$)");
    static const QSet<QString> labels = [] {
        const auto list=QStringLiteral(
            "association deferred_to_tool consider consult contact_intent retained proposed express expressed reply unreported inference user_commitment "
            "artifact_result execution_result new_evidence reported_fact current_inference entailed_coverage verifier_insufficient verifier_insufficient_noncore verifier_contradicted verifier_truncated "
            "expression_ref_purpose_mismatch expression_ref_not_action_evidence missing_refs contact_reason_invalid "
            "contact_reason_filtered contact_reason_too_long invalid_action_claims claim_insufficient verify_failed "
            "blank null_value invalid_type present reasoning_field begin closed snapshot_read source_read basis_copy basis_prior prior_change "
            "consult_read basis_consult reflection_update contact_insert del_exec existing_exec upsert_exec source_exec scheduling_exec "
            "native_http_rejected no_candidate no_idle busy not_due cooldown budget suspended disabled started open_wake reflection activity concern rest reflect start_activity activity_action contact next_chat private now "
            "keep revise resolve drop yield yielded cancelled interrupted rejected pending permitted deferred committed "
            "proposed verified withheld expired completed paused active resume abandon share delivered handed_off "
            "protocol_accepted protocol_rejected known_failed unknown failed accepted declined success ok complete partial "
            "error empty degraded missing none true false owner user assistant pet qq_private qq_group tool native json_envelope "
            "memory_recall memory_read foreground_reply proactive_expression private_review now none commit_rejected contact_rejected no_change updated schema parse failed withheld stop length debug release clean dirty "
            "prepare generate commit parse persist verify policy schema network_error truncated json_parse db_error cas_conflict "
            "filtered writing_disabled invalid_origin_json contact_reason_missing contact_plan_missing expression_declined contact_decision_mismatch "
            "stale_ref expression_ref_unregistered expression_ref_authority_mismatch claim_coverage_incomplete repair_failed "
            "evidence_changed source_unavailable context_epoch_changed deferred_to_tool speak close defer entailed insufficient "
            "contradicted unsupported supported conflict historical_fact current_state assistant_expression conversational "
            "self_desire concern_followup activity_share internal_state projected not_eligible already_projected -").split(' ');
        return QSet<QString>(list.begin(),list.end());
    }();
    static const QSet<QString> ids{"run","run_id","id","request","request_id","key","action_key","session","session_id",
        "senderHash","sender","group","echo","event_id","source","ref","origin","scope_key","trigger","artifact_ref"};
    if (module=="Attention" && tail.startsWith("backlog=")) {
        const auto data=QJsonDocument::fromJson(tail.mid(8).toUtf8()).object();
        const auto age=data["oldest_age_seconds"].toInteger(-1);
        if (age>=0) result+=" oldest_age_seconds="+QString::number(age);
        for (const QString group : {"pending","by_state"}) {
            const auto counts=data[group].toObject();
            for (const QString name : {"message","activity_result","due_wake","recovery","pending","claimed","done","failed","cancelled"}) {
                const auto n=counts[name].toInteger(-1);
                if (n>=0) result+=" "+group+"."+name+"="+QString::number(n);
            }
        }
        return result;
    }
    if (module=="Reflection" || module=="Concern") {
        static const QRegularExpression commit(R"re(^committed\s+([0-9]+)\s+([0-9]+)\s+"([a-z_]+)"\s+"([a-z_]*)")re");
        const auto m=commit.match(tail);
        if (m.hasMatch()) {
            result+=" id="+m.captured(1)+" version="+m.captured(2);
            if (labels.contains(m.captured(3))) result+=" decision="+m.captured(3);
            if (labels.contains(m.captured(4))) result+=" timing="+m.captured(4);
        }
    }
    auto it = field.globalMatch(tail);
    while (it.hasNext()) {
        const auto part=it.next();
        const auto key=part.captured(1);
        auto value=part.captured(2);
        if (key=="by" && module!="Concern") continue;
        if ((key=="current_activity" || key=="activity") && refs.match(value).hasMatch()) {
            // Typed activity reference.
        } else if (ids.contains(key)) {
            if ((key=="id" || key=="source") && !QSet<QString>{"Review","OpenWake","Activity","Contact","Cognition","Semantic","Reminder"}.contains(module)) value=alias(s,value);
            else if (!refs.match(value).hasMatch() && !actionKey.match(value).hasMatch()
                && !((key=="id" || key=="source") && value.toLongLong()>0)) value=alias(s,value);
        } else if (metrics.match(key).hasMatch() && numbers.match(value).hasMatch()) {
            // Numerical observations only.
        } else if (codes.match(key).hasMatch()) {
            if (!labels.contains(value)) value=alias(s,value);
        } else if (module=="RuntimeLog" && key=="git_sha" && value.size()==40
                   && !value.contains(QRegularExpression("[^0-9a-f]"))) {
        } else if ((key=="next_due_utc" || key=="next_due_local" || key=="current_local_time" || key=="next_due_at" || key=="next_eligible" ||
                    key=="review_after" || key=="reported_at" || key=="event_time") && date.match(value).hasMatch()) {
        } else if ((key=="committed" || key=="enabled" || key=="persistRaw" || key=="persistChat" || key=="reply"
                    || key=="coverage_complete" || key=="length_recovery" || key=="budget_truncated")
                   && (value=="true" || value=="false" || value=="0" || value=="1")) {
        } else continue;
        result += " "+key+"="+value;
    }
    return result;
}

QString protect(const Sink &s, QString message)
{
    for (const auto &secret : s.secrets) message.replace(secret,"[credential]");
    static const QRegularExpression auth(R"re((?i)(authorization["']?\s*[:=]\s*["']?(?:bearer\s+)?|bearer\s+|(?:api[_-]?key|access_token|token)["']?\s*[:=]\s*["']?)[^\s"&,;']+)re");
    static const QRegularExpression key(R"(\bsk-[a-zA-Z0-9_-]{8,})");
    message.replace(auth,"\\1[credential]");
    message.replace(key,"[credential]");
    return message;
}

// Only the diagnostic allowlist's output crosses this boundary. No free text,
// console lines or arbitrary module names are forwarded to the trace.
void traceEvent(const QString &safe, quint64 sequence,const QString &raw)
{
    const auto module=safe.section(']',0,0).mid(1);
    static const QSet<QString> modules{"RuntimeLog","Wake","Review","Reflection","Concern",
        "Contact","Activity","Attention","Cognition","Cognitive","ProactiveExpression",
        "Semantic","ActionCommitter","Outbox","Delivery","Receipt","Reply","MemoryTool",
        "SessionRouter","Conversation","Timing","Proposal","Share","WakeObservation"};
    if (!modules.contains(module) || safe.contains(" redacted ")) return;
    QJsonObject fields;
    QJsonArray refs;
    const auto parts=safe.split(' ',Qt::SkipEmptyParts);
    for (const auto &part:parts) {
        const auto pos=part.indexOf('=');
        if (pos<=0) continue;
        const auto key=part.left(pos), value=part.mid(pos+1);
        if (key=="evidence_ref") refs.append(value);
        else if (key!="site") fields[key]=value;
    }
    if (fields.isEmpty()) return;
    if (!refs.isEmpty()) fields["evidence_refs"]=refs;
    QJsonObject row{{"phase","diagnostic"},{"module",module},{"seq",qint64(sequence)},{"fields",fields}};
    const auto ref=fields["ref"].toString();
    static const QRegularExpression source(R"(^(wake|reflection|concern|activity|thought)/([1-9][0-9]*)(?:[:@]([1-9][0-9]*))?$)");
    const auto match=source.match(ref);
    const auto version=fields["version"].toString();
    if (match.hasMatch() && version.toInt()>0 && (match.captured(3).isEmpty() || match.captured(3)==version))
        row["trace_id"]=match.captured(1)+":"+match.captured(2)+":"+version;
    else if (fields["run_id"].toString().startsWith("anon_"))
        row["trace_id"]=fields["run_id"];
    WakeObservation::detail::recorder().push(row,WakeObservation::detail::privateEnabled.load() ? QJsonObject{{"message",raw}} : QJsonObject{});
}

void handle(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    auto &s = sink();
    QtMessageHandler previous;
    QString console;
    {
        QMutexLocker lock(&s.mutex);
        const auto now = QDateTime::currentDateTime();
        if (s.file && !s.separate && s.date != now.date()) {
            QString error;
            if (!openFile(s,s.directory,false,now.date(),&error))
                std::fprintf(stderr,"[RuntimeLog] %s\n",qPrintable(error));
        }
        if (s.file) {
            const QString level = type==QtDebugMsg ? "DEBUG" : type==QtInfoMsg ? "INFO" :
                type==QtWarningMsg ? "WARN" : type==QtCriticalMsg ? "ERROR" : "FATAL";
            const auto prefix = now.toString(Qt::ISODateWithMs) + " run_log="
                + s.sessionName.right(16).left(12) + " seq=" + QString::number(++s.sequence) + " ["+level+"] ";
            const auto raw = protect(s,message);
            const auto safe = diagnostic(s,raw,context);
            const auto write = [&](QFile &file,const QString &text) {
                const auto line = (prefix+text+'\n').toUtf8();
                if (file.write(line)!=line.size() || !file.flush())
                    std::fprintf(stderr,"[RuntimeLog] write failed: %s\n",qPrintable(file.errorString()));
            };
            write(*s.file,safe);
            if (s.raw) write(*s.raw,raw);
            if (WakeObservation::enabled() && WakeObservation::detail::runtimeSession.load()) traceEvent(safe,s.sequence,raw);
            console = safe;
        } else console = diagnostic(s,message,context);
        previous = s.previous;
    }
    if (previous) previous(type,context,console);
    else std::fprintf(stderr,"%s\n",qPrintable(qFormatLogMessage(type,context,console)));
}
}

bool RuntimeLog::configure(const QString &directory, bool separateRuns, QString *error)
{
    auto &s = sink();
    QMutexLocker lock(&s.mutex);
    const auto path = QDir::cleanPath(QDir(directory).absolutePath());
    if (s.file && path==s.directory && separateRuns==s.separate) return true;
    return openFile(s,path,separateRuns,QDate::currentDate(),error);
}

bool RuntimeLog::applySettings(const QString &directory, const QJsonObject &settings, QString *error)
{
    auto &s=sink();
    const auto loggingObj=settings["logging"].toObject();
    WakeObservation::configured.store((!loggingObj.contains("wake_observation") || loggingObj.value("wake_observation").toBool()));
    const bool full=settings["memory"].toObject()["debug_full_logs"].toBool(false);
    const bool separate=loggingObj["separate_runs"].toBool(true);
    const bool thinkingOn=loggingObj.value("private_thinking").toBool(false);
    const bool thinkingBg=loggingObj.value("private_thinking_background").toBool(false);
    const auto api=settings["api"].toObject();
    const auto envName=settings["memory"].toObject()["retrieval"].toObject()["embedding_api_key_env"]
        .toString("DASHSCOPE_API_KEY").toLocal8Bit();
    {
        QMutexLocker lock(&s.mutex);
        for (const auto &secret : {api["deepseek_api_key"].toString(),api["dashscope_api_key"].toString(),
                                  settings["qq"].toObject()["access_token"].toString(),
                                  qEnvironmentVariable(envName.constData())}) {
            if (!secret.isEmpty() && !s.secrets.contains(secret)) s.secrets.append(secret);
        }
        WakeObservation::detail::recorder().configurePrivate(
            (!loggingObj.contains("private_trace") || loggingObj.value("private_trace").toBool())
            && qEnvironmentVariableIsEmpty("MAKO_WAKE_OBSERVE_PATH"),s.secrets);
        const QString cleanDir=QDir::cleanPath(QDir(directory).absolutePath());
        PrivateThinkingLog::detail::recorder().configureRun(cleanDir,s.sessionName,separate);
        PrivateThinkingLog::detail::recorder().configure(thinkingOn,thinkingBg,s.secrets);
        s.privateEnabled=full;
        if (!full) s.raw.reset();
        if (s.file && cleanDir==s.directory
            && s.separate==separate && bool(s.raw)==full) return true;
        if (!openFile(s,QDir(directory).absolutePath(),separate,QDate::currentDate(),error)) {
            s.raw.reset();
            WakeObservation::detail::recorder().configurePrivate(false,{});
            s.privateEnabled=false;
            if (!s.file) openFile(s,QDir(directory).absolutePath(),separate,QDate::currentDate(),nullptr);
            return false;
        }
    }
    return true;
}

void RuntimeLog::start(const QString &appData)
{
    QFile config(QDir(appData).filePath("config/setting.json"));
    QJsonObject settings;
    if (config.open(QIODevice::ReadOnly))
        settings = QJsonDocument::fromJson(config.readAll()).object();
    auto &s = sink();
    s.sequence=0;
    // Each installation gets its own random pseudonym key, outside log exports.
    QDir().mkpath(appData);
    s.salt=QUuid::createUuid().toRfc4122();
    QFile saltFile(QDir(appData).filePath(".diagnostic-salt"));
    if (saltFile.open(QIODevice::ReadOnly)) {
        const auto saved=saltFile.read(17);
        if (saved.size()==16) s.salt=saved;
    } else if (saltFile.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        saltFile.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        if (saltFile.write(s.salt)!=16 || !saltFile.flush())
            std::fprintf(stderr,"[RuntimeLog] identity aliases limited to this run\n");
    }
    const auto logging=settings["logging"].toObject();
    s.sessionName = "logs_" + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz") + "_" +
                    QUuid::createUuid().toString(QUuid::Id128).left(12) + ".txt";
    const auto standard = QDir(appData).filePath("logs");
    const auto configured = logging["directory"].toString().trimmed();
    QString error;
    if (!applySettings(configured.isEmpty() ? standard : QDir(appData).absoluteFilePath(configured),settings,&error)
        && !s.file)
        configure(standard,logging["separate_runs"].toBool(true));
    {
        QMutexLocker lock(&s.mutex);
        s.previous = qInstallMessageHandler(handle);
    }
    // 会话头：身份、版本、运行环境与配置指纹放在同一条 INFO 里，方便事后
    // 把一次运行和当时的配置对应起来。这里只读配置，不修改任何文件。
    const QString configDir = QDir(appData).filePath("config");
#ifdef QT_DEBUG
    const QString build = QStringLiteral("debug");
#else
    const QString build = QStringLiteral("release");
#endif
    qInfo().noquote() << QStringLiteral(
        "[RuntimeLog] session app=%1 version=%2 pid=%3 qt=%4 build=%5 exe_dir=%6 config=%7 config_hash=%8"
        " git_sha=%9 worktree=%10")
        .arg(QCoreApplication::applicationName(),
             QCoreApplication::applicationVersion(),
             QString::number(QCoreApplication::applicationPid()),
             QString::fromLatin1(qVersion()),
             build,
             QDir::toNativeSeparators(QCoreApplication::applicationDirPath()),
             QDir::toNativeSeparators(configDir),
             configFingerprint(configDir),
             QStringLiteral(MAKO_BUILD_GIT_SHA),
             QStringLiteral(MAKO_BUILD_WORKTREE));
    qInfo().noquote() << "[WakeObservation] settings enabled=" << WakeObservation::enabled();
    if (!error.isEmpty()) qWarning().noquote() << "[RuntimeLog] requested directory unavailable:" << error;
}

QString RuntimeLog::overview()
{
    auto &s=sink();
    QMutexLocker lock(&s.mutex);
    const auto stats=WakeObservation::stats();
    const auto thinking=PrivateThinkingLog::stats();
    const auto brief=[](const QJsonObject &v) {
        return QStringLiteral("写入 %1 行，丢弃 %2，写入失败 %3，序列化失败 %4，启动失败 %5")
            .arg(v["written"].toInteger()).arg(v["dropped"].toInteger()).arg(v["write_failed"].toInteger())
            .arg(v["serialize_failed"].toInteger()).arg(v["thread_start_failed"].toInteger());
    };
    const QString thinkingBrief = QStringLiteral("写入 %1 条，丢弃 %2，写入失败 %3，启动失败 %4")
        .arg(thinking["written"].toInteger()).arg(thinking["dropped"].toInteger())
        .arg(thinking["write_failed"].toInteger()).arg(thinking["thread_start_failed"].toInteger());
    const QString thinkingState = PrivateThinkingLog::enabled()
        ? (PrivateThinkingLog::includeBackground() ? QStringLiteral("开（含后台）") : QStringLiteral("开"))
        : QStringLiteral("关");
    return QStringLiteral("版本 %1 · %2 · Qt %3\n文本日志   脱敏 %4   私人 %5\n运行追踪   %6    %7\n私人追踪   %8    %9\n思考日志   %10    %11")
        .arg(QStringLiteral(MAKO_BUILD_GIT_SHA).left(12),QStringLiteral(MAKO_BUILD_WORKTREE),qVersion(),
             s.file ? "开" : "关",s.raw ? "开" : "关",WakeObservation::enabled() ? "开" : "关",
             brief(stats),WakeObservation::enabled() && WakeObservation::detail::privateEnabled.load() ? "开" : "关",
             brief(stats["private"].toObject()),thinkingState,thinkingBrief);
}

void RuntimeLog::stop()
{
    auto &s = sink();
    QMutexLocker lock(&s.mutex);
    qInstallMessageHandler(s.previous);
    WakeObservation::detail::recorder().configurePrivate(false,{});
    WakeObservation::detail::recorder().stop();
    PrivateThinkingLog::detail::recorder().stop();
    s.file.reset();
    s.raw.reset();
    s.secrets.clear();
}
