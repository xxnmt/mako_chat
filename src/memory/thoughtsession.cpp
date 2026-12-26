#include "memorymanager.h"
#include "memoryreadpolicy.h"
#include "personasnapshot.h"
#include "cognitiveorigin.h"
#include <QDir>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSqlQuery>
#include <QSqlError>

// Stage 1 is opt-in. v33 stays untouched without explicit migration approval.
bool MemoryManager::migrateThoughtSessions()
{
    QSqlQuery q(m_db);
    const QStringList ddl{
        "CREATE TABLE thought_session("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,revision INTEGER NOT NULL DEFAULT 1 CHECK(revision=1),"
        "owner_scope TEXT NOT NULL CHECK(owner_scope='owner'),wake_id INTEGER NOT NULL REFERENCES open_wake(id),"
        "wake_version INTEGER NOT NULL,run_id TEXT NOT NULL UNIQUE,context_epoch INTEGER NOT NULL,"
        "persona_revision TEXT NOT NULL,boundary TEXT NOT NULL,process_kind TEXT NOT NULL,"
        "note TEXT NOT NULL CHECK(length(note) BETWEEN 1 AND 240),open_question TEXT,"
        "formation_mode TEXT NOT NULL,uncertainty TEXT NOT NULL,raw_choice TEXT NOT NULL,final_choice TEXT NOT NULL,"
        "disposition TEXT NOT NULL,link_count INTEGER NOT NULL,formed_at_utc TEXT NOT NULL,recorded_at_utc TEXT NOT NULL,"
        "UNIQUE(wake_id,wake_version))",
        "CREATE INDEX thought_recent ON thought_session(owner_scope,formed_at_utc DESC,id DESC)",
        "CREATE TABLE thought_link(id INTEGER PRIMARY KEY,session_id INTEGER NOT NULL REFERENCES thought_session(id),"
        "level TEXT NOT NULL,kind TEXT NOT NULL,source_id INTEGER NOT NULL,version INTEGER NOT NULL,"
        "facet TEXT NOT NULL,digest TEXT NOT NULL,relation TEXT NOT NULL,reason TEXT,"
        "UNIQUE(session_id,level,kind,source_id,version,facet))",
        "CREATE INDEX thought_children ON thought_link(kind,source_id,version)",
        "CREATE TRIGGER thought_no_edit BEFORE UPDATE ON thought_session BEGIN SELECT RAISE(ABORT,'immutable'); END",
        "CREATE TRIGGER thought_link_no_edit BEFORE UPDATE ON thought_link BEGIN SELECT RAISE(ABORT,'immutable'); END",
        "CREATE TRIGGER forget_wake_thought AFTER DELETE ON open_wake BEGIN DELETE FROM thought_session WHERE wake_id=OLD.id; END",
        "CREATE TRIGGER forget_thought_links AFTER DELETE ON thought_session BEGIN DELETE FROM thought_link WHERE session_id=OLD.id; END",
        "PRAGMA user_version=34"};
    for (const auto &sql : ddl)
        if (!q.exec(sql)) return false;
    return true;
}

namespace {
QString digest(const QJsonArray &values)
{
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(values).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

QString boundary()
{
    auto &cfg = ConfigManager::instance();
    const auto policy = cfg.getMemoryPolicyConfig();
    QJsonArray fields{policy.agent.ownerCrossChannelPrivate,QJsonArray::fromStringList(cfg.getMasterQQAccounts())};
    for (const auto &z : cfg.blindZones()) fields.append(QJsonArray{z.channel,z.sessionId});
    for (const auto &r : policy.privacyRules) fields.append(QJsonArray{r.id,r.type,r.value,r.action});
    return digest(fields);
}

QString persona()
{
    return PersonaSnapshot::load(QDir(ConfigManager::instance().getConfigDirPath()).filePath("prompt.txt")).revision;
}

bool safe(const QString &text)
{
    return MemoryReadPolicy{}.allows("pet","default",text);
}

bool audit(const QSqlDatabase &db, const QString &kind, const QString &run, qint64 id, const QString &reason)
{
    QSqlQuery q(db);
    q.prepare("INSERT INTO cognitive_audit(kind,run,data) VALUES(?,?,?)");
    q.addBindValue(kind);
    q.addBindValue(run);
    q.addBindValue(QString::fromUtf8(QJsonDocument(QJsonObject{{"session",id},{"reason",reason},
        {"policy","owner_open_wake_v1"}}).toJson(QJsonDocument::Compact)));
    return q.exec();
}

// Only full owner statements with an unambiguous identity can be L0 inputs.
// The digest pins both the source event and its exact text across callbacks.
QString sourceDigest(const QSqlDatabase &db, qint64 id, int version, const QString *quote=nullptr, const QString &matter={})
{
    QSqlQuery q(db);
    q.prepare("SELECT s.channel,s.session,s.input,s.event,s.reported,r.matter,r.quote,r.status,r.understanding "
              "FROM cognitive_source s JOIN matter_revision r ON r.source=s.id "
              "JOIN chat_history h ON h.cognitive_event=s.event AND h.channel=s.channel AND h.session_id=s.session "
              "AND h.user_input=s.input AND h.subject=s.subject "
              "WHERE s.id=? AND r.version=? AND (?='' OR r.matter=?) AND s.subject='user' AND h.sensitive=0 AND h.turn_kind='reply' "
              "AND h.turn_state IN ('handed_off','quiet') AND r.kind='self_report' "
              "AND NOT EXISTS(SELECT 1 FROM matter_revision newer WHERE newer.matter=r.matter AND newer.version>r.version)");
    q.addBindValue(id); q.addBindValue(version);
    q.addBindValue(matter.isEmpty()?QStringLiteral(""):matter); q.addBindValue(matter);
    if (!q.exec() || !q.next()) return {};
    const auto channel=q.value(0).toString(), session=q.value(1).toString(), text=q.value(2).toString();
    const auto fragment=q.value(6).toString();
    auto &cfg=ConfigManager::instance();
    if (!((channel=="pet" && session=="default") || (channel=="qq_private"
          && cfg.getMemoryPolicyConfig().agent.ownerCrossChannelPrivate && cfg.isMasterQQ(session)))
        || fragment.isEmpty() || !text.contains(fragment) || (quote && *quote!=fragment)
        || !MemoryReadPolicy{}.allows(channel,session,text)) return {};
    QJsonArray values;
    for (int i=0;i<9;++i) values.append(q.value(i).toString());
    if (q.next()) return {};
    return digest(values);
}

QString thoughtRef(qint64 id) { return QStringLiteral("thought_session/%1:1").arg(id); }

struct ReadContext {
    QSqlDatabase db;
    QString revision, permissions;
    // Chains are bounded and strictly decreasing. A missing or edited ancestor
    // cannot be replaced by another object with the same numeric id.
    QJsonObject read(qint64 id, int depth=0) const
    {
        if (depth>=64) return {};
        QSqlQuery q(db);
        q.prepare("SELECT t.note,t.open_question,t.formation_mode,t.uncertainty,t.formed_at_utc,t.disposition,"
                  "t.run_id,t.link_count FROM thought_session t JOIN open_wake w ON w.id=t.wake_id "
                  "AND w.version=t.wake_version AND w.run_id=t.run_id AND w.state='committed' "
                  "AND w.scope_key=t.owner_scope WHERE t.id=? AND t.persona_revision=? AND t.boundary=?");
        q.addBindValue(id); q.addBindValue(revision); q.addBindValue(permissions);
        if (!q.exec() || !q.next()) return {};
        const auto note=q.value(0).toString(), question=q.value(1).toString();
        if (!safe(note) || (!question.isEmpty() && !safe(question))) return {};
        QJsonObject row{{"ref",thoughtRef(id)},{"note",note},{"open_question",question},
            {"formation_mode",q.value(2).toString()},{"uncertainty",q.value(3).toString()},
            {"formed_at_utc",q.value(4).toString()},{"disposition",q.value(5).toString()}};
        const int expected=q.value(7).toInt();
        q.finish();
        q.prepare("SELECT kind,source_id,digest,version,facet FROM thought_link WHERE session_id=?");
        q.addBindValue(id);
        if (!q.exec()) return {};
        int count=0;
        while (q.next()) {
            const auto source=q.value(1).toLongLong();
            const auto kind=q.value(0).toString();
            QString actual;
            if (kind=="source") {
                const auto facet=q.value(4).toString();
                if (facet!="user_statement" && !facet.startsWith("matter:")) return {};
                actual=sourceDigest(db,source,q.value(3).toInt(),nullptr,facet.startsWith("matter:") ? facet.mid(7) : QString{});
            }
            else if (kind=="thought_session" && source<id) {
                const auto parent=read(source,depth+1);
                if (!parent.isEmpty()) actual=digest({parent});
            }
            if (actual.isEmpty() || actual!=q.value(2).toString()) return {};
            ++count;
        }
        return count==expected ? row : QJsonObject{};
    }
};
}

bool MemoryManager::thoughtSessionsEnabled() const
{
    auto &cfg=ConfigManager::instance();
    const auto wake=cfg.getOpenWakeConfig();
    return m_thoughtSchema && cfg.thoughtSessionsRequested()
        && wake.enabled && wake.maxPerDay>0 && cfg.getProactiveConfig().dailyLimit>0
        && cfg.getMemoryPolicyConfig().longTermMemoryEnabled && MemoryReadPolicy{}.allowsSession("pet","default");
}

QJsonArray MemoryManager::openWakeInputs() const
{
    auto recent=recentOpenWakeNotes(2,"owner");
    if (!thoughtSessionsEnabled()) return recent;
    const ReadContext ctx{m_db,persona(),boundary()};
    QSqlQuery q(m_db);
    // Only committed owner wakes advance the rotation, including across restarts.
    // Every other slot visits all leaves (including paused) in stable order.
    const QString leaves=QStringLiteral(
        " FROM thought_session t WHERE t.owner_scope='owner' "
        "AND t.disposition IN ('open','continue','paused') "
        "AND NOT EXISTS(SELECT 1 FROM thought_link l WHERE l.kind='thought_session' AND l.source_id=t.id) ");
    if (!q.exec("SELECT count(*),(SELECT count(*) FROM open_wake WHERE scope_key='owner' "
                "AND state='committed')" + leaves) || !q.next()) return recent;
    const auto count=q.value(0).toLongLong(), n=q.value(1).toLongLong();
    if (!count) return recent;
    const auto offset=(n/2)%count;
    auto scan=[&](bool latest,qint64 start,qint64 limit) {
        QSqlQuery page(m_db);
        page.prepare("SELECT t.id"+leaves+(latest ? "AND t.disposition!='paused' " : "")
                     +"ORDER BY t.formed_at_utc DESC,t.id DESC LIMIT ? OFFSET ?");
        page.addBindValue(limit);
        page.addBindValue(start);
        if (!page.exec()) return false;
        while (page.next()) {
            const auto row=ctx.read(page.value(0).toLongLong());
            if (row.isEmpty()) continue;
            if (recent.size()==2) recent.removeLast();
            recent.append(row);
            return true;
        }
        return false;
    };
    if (n%2==0 && scan(true,0,16)) return recent;
    const qint64 budget=qMin<qint64>(count,n%2==0 ? 16 : 32);
    const auto tail=qMin(budget,count-offset);
    if (!scan(false,offset,tail) && tail<budget) scan(false,0,budget-tail);
    return recent;
}


// Dispatch must validate the queued identity without selecting a different leaf.
bool MemoryManager::wakeThoughtStillVisible(const QJsonObject &row) const
{
    if (!thoughtSessionsEnabled()) return false;
    const auto id=row["ref"].toString().section('/',1).section(':',0,0).toLongLong();
    if (id<=0) return false;
    QSqlQuery q(m_db);
    q.prepare("SELECT 1 FROM thought_link WHERE kind='thought_session' AND source_id=?");
    q.addBindValue(id);
    if (!q.exec() || q.next() || q.lastError().isValid()) return false;
    const auto state=row["disposition"].toString();
    return (state=="open" || state=="continue" || state=="paused")
        && ReadContext{m_db,persona(),boundary()}.read(id)==row;
}

QJsonObject MemoryManager::bindWakeThought(const QJsonObject &thread, const QJsonArray &messages,
                                          const QString &revision, const QHash<QString,QString> &matters) const
{
    const auto origin=thread["origin"].toObject();
    if (!thoughtSessionsEnabled() || thread["kind"]!="open_wake" || origin["kind"]!="open_wake"
        || origin["scope"]!="owner" || revision!=persona()) return {};
    bool privateContext=false;
    QJsonObject visible;
    QSet<QString> ambiguous;
    for (const auto &message : messages) {
        const auto m=message.toObject();
        if (m["role"]!="user") continue;
        const auto input=QJsonDocument::fromJson(m["content"].toString().toUtf8()).object();
        if (input["origin"].toObject()!=origin) continue;
        for (const auto &v : input["recent_open_wake_notes"].toArray()) {
            const auto row=v.toObject();
            const auto ref=row["ref"].toString();
            if (!ref.startsWith("thought_session/")) continue;
            const auto id=ref.section('/',1).section(':',0,0).toLongLong();
            privateContext=true;
            if (!wakeThoughtStillVisible(row)) continue;
            audit(m_db,"thought_read",origin["run_id"].toString(),id,"request_bound");
            visible[ref]=QJsonObject{{"id",id},{"version",1},{"kind","thought_session"},{"digest",digest({row})}};
        }
        for (const auto &v : input["current_understanding"].toArray()) {
            const auto row=v.toObject();
            const auto base=row["evidence_ref"].toString();
            const auto ref=row["thought_ref"].toString(base);
            const auto matter=matters.value(ref);
            if (matter.isEmpty()) continue;
            if (visible.contains(ref)) { ambiguous.insert(ref); continue; }
            const auto id=base.section('/',1).toLongLong();
            const int version=row["revision"].toInt();
            const auto quote=row["quote"].toString();
            if (id<=0 || base!=QString("source/%1").arg(id) || version<=0 || row["source_kind"]!="self_report") continue;
            const auto hash=sourceDigest(m_db,id,version,&quote,matter);
            if (!hash.isEmpty())
                visible[ref]=QJsonObject{{"id",id},{"version",version},{"kind","source"},{"matter",matter},{"digest",hash}};
        }
    }
    for (const auto &ref : ambiguous) visible.remove(ref);
    return {{"origin",origin},{"persona",revision},{"boundary",boundary()},
            {"action_epoch",thread["action_context_epoch"]},{"visible",visible},{"private_context",privateContext}};
}

bool MemoryManager::appendWakeThought(qlonglong wake,int version,const QString &choice,
                                      const QString &note,const QJsonObject &draft,QJsonObject *trace)
{
    // Invoked after wake CAS and before commit. Semantic rejection leaves the
    // internal decision intact. SQL failure aborts the whole local transaction.
    const auto reject=[&](const char *why) {
        if (trace) *trace={{"event","rejected"},{"reason",QLatin1String(why)}};
        qInfo().noquote()<<"[OpenWake] thought_rejected wake="<<wake<<"reason="<<why;
        return true;
    };
    if (draft["private_context"].toBool() && !draft.contains("spec")) return true;
    if (!thoughtSessionsEnabled()) return reject("disabled");
    if (choice=="contact") return reject("separate_action_transaction");
    const auto origin=draft["origin"].toObject();
    const auto raw=draft["raw"].toString();
    const auto spec=draft["spec"].toObject();
    const auto run=origin["run_id"].toString();
    const ReadContext ctx{m_db,persona(),boundary()};
    if (draft["persona"]!=ctx.revision || draft["boundary"]!=ctx.permissions
        || draft["action_epoch"].toInteger(-1)!=actionContextEpoch()
        || origin["kind"]!="open_wake" || origin["scope"]!="owner"
        || origin["id"].toInteger()!=wake || origin["version"].toInt()!=version
        || run.isEmpty()) return reject("stale_binding");
    QSqlQuery q(m_db);
    q.prepare("SELECT run_id,current_context_epoch FROM open_wake WHERE id=? AND version=? "
              "AND scope_key='owner' AND state='committed'");
    q.addBindValue(wake); q.addBindValue(version);
    if (!q.exec()) return false;
    if (!q.next() || q.value(0).toString()!=run || q.value(1).toLongLong()!=origin["epoch"].toInteger(-1))
        return reject("stale_origin");
    q.finish();
    const auto question=spec["open_question"].toString().trimmed();
    const auto process=spec["process_kind"].toString(), mode=spec["formation_mode"].toString();
    auto disposition=spec["disposition"].toString();
    const auto prior=spec["previous"].toString();
    const auto relation=spec["relation"].toString(), reason=spec["reason"].toString().trimmed();
    // Only an omitted disposition on a new retained thought is unambiguous.
    const bool inferredOpen=spec["retain"].toBool() && prior.isEmpty() && relation.isEmpty()
        && !spec.contains("disposition");
    if (inferredOpen) disposition="open";
    if (!prior.isEmpty() && !spec.contains("disposition")) {
        if (relation=="pause") disposition="paused";
        else if (relation=="close") disposition="closed";
        else if (relation=="correct" || relation=="continue" || relation=="refine") disposition="continue";
    }
    const auto refs=spec["refs"].toArray();
    const auto visible=draft["visible"].toObject();
    for (const auto &field : {"open_question","previous","relation","reason"})
        if (spec.contains(field) && !spec[field].isString()) return reject("invalid_field");
    if (!spec["retain"].toBool() || note.isEmpty() || note.size()>240 || question.size()>120 || reason.size()>120
        || !safe(note) || (!question.isEmpty() && !safe(question)) || (!reason.isEmpty() && !safe(reason))
        || !spec["refs"].isArray() || refs.size()>8 || !spec["uncertain"].isBool()
        || !QStringList{"intent","decision"}.contains(process)
        || !QStringList{"open","continue","paused","closed"}.contains(disposition)
        || !QStringList{"direct","inductive","derived","hypothesis","unknown"}.contains(mode)
        || !QStringList{"reflect","rest","contact","start_activity","activity_action"}.contains(raw)
        || (raw!=choice && !(raw=="contact" && choice=="reflect")))
        return reject("invalid_thought");
    if ((prior.isEmpty() && (!relation.isEmpty() || disposition=="continue" || mode=="derived"))
        || (!prior.isEmpty() && (reason.isEmpty() || !QStringList{"continue","refine","correct","close","pause"}.contains(relation)
            || (relation=="close")!=(disposition=="closed") || (relation=="pause")!=(disposition=="paused")))
        || (mode=="direct" && refs.isEmpty()) || (mode=="inductive" && refs.size()<2)
        || ((mode=="hypothesis" || mode=="unknown") && !spec["uncertain"].toBool())
        || (mode=="unknown" && (!refs.isEmpty() || !prior.isEmpty())))
        return reject("invalid_basis");
    QSet<QString> seen, distinctSources;
    QJsonArray links;
    for (const auto &value : refs) {
        const auto ref=value.toString();
        const auto item=visible[ref].toObject();
        if (item["kind"]!="source" || item["digest"].toString().isEmpty())
            return reject("source_not_bound");
        const auto source=QString::number(item["id"].toInteger());
        // Each matter has its own revision and digest, but shares the same testimony.
        const auto facet=source + "/" + item["matter"].toString();
        if (seen.contains(facet)) return reject("duplicate_source");
        if (sourceDigest(m_db,item["id"].toInteger(),item["version"].toInt(),nullptr,
                         item["matter"].toString())!=item["digest"].toString())
            return reject("source_unavailable");
        seen.insert(facet);
        distinctSources.insert(source);
        links.append(item);
    }
    if (mode=="inductive" && distinctSources.size()<2) return reject("invalid_basis");
    if (!prior.isEmpty()) {
        const auto parent=visible[prior].toObject();
        const auto id=parent["id"].toInteger();
        const auto row=ctx.read(id,1); // Reserve one level for the new child.
        if (row.isEmpty() && !ctx.read(id).isEmpty()) return reject("depth_limit");
        if (parent["kind"]!="thought_session" || row.isEmpty() || row["ref"]!=prior
            || digest({row})!=parent["digest"].toString()) return reject("invalid_previous");
        q.prepare("SELECT 1 FROM thought_link WHERE kind='thought_session' AND source_id=?");
        q.addBindValue(id);
        if (!q.exec()) return false;
        if (q.next()) return reject("superseded");
        if (!audit(m_db,"thought_use",run,id,relation)) return false;
        links.append(parent);
    }
    q.prepare("INSERT INTO thought_session(owner_scope,wake_id,wake_version,run_id,context_epoch,"
              "persona_revision,boundary,process_kind,note,open_question,formation_mode,uncertainty,"
              "raw_choice,final_choice,disposition,link_count,formed_at_utc,recorded_at_utc) "
              "VALUES('owner',?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    q.addBindValue(wake); q.addBindValue(version); q.addBindValue(run);
    q.addBindValue(origin["epoch"].toInteger()); q.addBindValue(ctx.revision); q.addBindValue(ctx.permissions);
    q.addBindValue(process); q.addBindValue(note); q.addBindValue(question); q.addBindValue(mode);
    q.addBindValue(spec["uncertain"].toBool() ? "uncertain" : "stated");
    q.addBindValue(raw); q.addBindValue(choice); q.addBindValue(disposition); q.addBindValue(links.size());
    q.addBindValue(draft["formed"].toString()); q.addBindValue(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    if (!q.exec()) return false;
    const auto id=q.lastInsertId().toLongLong();
    for (const auto &link : links) {
        const auto item=link.toObject();
        const bool parent=item["kind"]=="thought_session";
        q.prepare("INSERT INTO thought_link(session_id,level,kind,source_id,version,facet,digest,relation,reason) "
                  "VALUES(?,?,?,?,?,?,?,?,?)");
        q.addBindValue(id); q.addBindValue(parent?"L1":"L0"); q.addBindValue(item["kind"].toString());
        q.addBindValue(item["id"].toInteger()); q.addBindValue(item["version"].toInt());
        const auto matter=item["matter"].toString();
        q.addBindValue(parent ? QStringLiteral("note") : matter.isEmpty() ? QStringLiteral("user_statement")
                                                                          : "matter:"+matter); q.addBindValue(item["digest"].toString());
        q.addBindValue(parent?relation:QStringLiteral("basis")); q.addBindValue(reason);
        if (!q.exec()) return false;
    }
    if (!audit(m_db,"thought_append",run,id,disposition)) return false;
    // Export only checked enums and server-side ids. The caller publishes after commit.
    if (trace) {
        *trace={{"event","append"},{"session_id",id},{"disposition",disposition},{"inferred_open",inferredOpen}};
        if (!prior.isEmpty()) {
            trace->insert("previous_session_id",visible[prior].toObject()["id"].toInteger());
            trace->insert("relation",relation);
        }
    }
    return true;
}
