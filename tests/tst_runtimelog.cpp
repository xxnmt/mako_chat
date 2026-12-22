#include "runtimelog.h"
#include "wakeobservation.h"
#include "privatethinkinglog.h"
#include <QtTest>
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <QFile>
#include <QProcess>
#include <QScopeGuard>
#include <cstdio>

class TestRuntimeLog : public QObject {
    Q_OBJECT
    static bool enableRaw(const QString &root)
    {
        QDir(root).mkpath("config");
        QFile file(QDir(root).filePath("config/setting.json"));
        return file.open(QIODevice::WriteOnly) && file.write(R"({"memory":{"debug_full_logs":true}})")>0;
    }
private slots:
    void pairedTracePrivacyAndChunks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        RuntimeLog::start(dir.path());
        const auto root=dir.filePath("logs");
        QJsonObject config{
                           {"api",QJsonObject{{"deepseek_api_key","known-secret"}}}};
        const auto ok=RuntimeLog::applySettings(root,config);
        auto &rec=WakeObservation::detail::recorder();
        rec.push({{"phase","model_request"}},{{"message","PRIVATE-A known-secret sk-0000000000 Bearer hidden-token"},
            {"reasoning_content","HIDDEN"},{"image_url","SECRET-IMAGE"}});
        const QString longText(10000,QChar(u'春'));
        rec.push({{"phase","model_response"}},{{"content",longText}});
        WakeObservation::thoughtCommitted(12,3,{{"event","append"},{"session_id",19}},
                                         "PRIVATE-NOTE",{{"spec",QJsonObject{{"open_question","PRIVATE-QUESTION"}}}});
        WakeObservation::delivery("reply_attempt","PRIVATE-KEY","PRIVATE-B");
        WakeObservation::delivery("reply_result","PRIVATE-KEY",{},"protocol_accepted");
        config["logging"]=QJsonObject{{"wake_observation",true},{"private_trace",false}};
        const auto off=RuntimeLog::applySettings(root,config);
        rec.push({{"phase","after_disable"}},{{"message","PRIVATE-OFF"}});
        RuntimeLog::stop();
        QVERIFY(ok && off);
        QDir folder(root+"/diagnostic");
        const auto names=folder.entryList({"trace_*.jsonl"});
        QCOMPARE(names.size(),1);
        QFile safe(folder.filePath(names.first())), raw(root+"/private/"+names.first());
        QVERIFY(safe.open(QIODevice::ReadOnly) && raw.open(QIODevice::ReadOnly));
        const auto diagnostic=safe.readAll(), bytes=raw.readAll();
        QVERIFY(diagnostic.contains("after_disable") && !bytes.contains("after_disable"));
        QVERIFY(!diagnostic.contains("PRIVATE") && !diagnostic.contains("private_data"));
        for (const auto &item:{"known-secret","sk-0000000000","hidden-token","HIDDEN","SECRET-IMAGE","PRIVATE-OFF"})
            QVERIFY(!bytes.contains(item) && !diagnostic.contains(item));
        QVERIFY(bytes.contains("PRIVATE-A") && bytes.contains("PRIVATE-NOTE") && bytes.contains("PRIVATE-QUESTION"));
        QVERIFY(QDir(root+"/private").entryList({"*.txt"}).isEmpty());
        QHash<int,QJsonObject> rows;
        for (const auto &line:diagnostic.split('\n')) {
            if (line.isEmpty()) continue;
            const auto row=QJsonDocument::fromJson(line).object();
            rows.insert(row["trace_seq"].toInt(),row);
        }
        QByteArray assembled;
        int part=0;
        bool complete=false;
        QString delivery;
        for (const auto &line:bytes.split('\n')) {
            if (line.isEmpty()) continue;
            QVERIFY(line.size()<=8192);
            const auto row=QJsonDocument::fromJson(line).object();
            const auto metadata=rows.value(row["trace_seq"].toInt());
            QVERIFY(!metadata.isEmpty());
            QCOMPARE(row["run_log"],metadata["run_log"]);
            QCOMPARE(row["phase"],metadata["phase"]);
            if (row.contains("part")) {
                QCOMPARE(row["part"].toInt(),++part);
                assembled+=QByteArray::fromBase64(row["private_json_b64"].toString().toLatin1());
                complete=row["complete"].toBool();
            }
            if (row["phase"]=="delivery") {
                if (delivery.isEmpty()) delivery=row["delivery_id"].toString();
                QCOMPARE(row["delivery_id"],delivery);
            }
        }
        QVERIFY(!delivery.isEmpty() && complete && part>1);
        QCOMPARE(QJsonDocument::fromJson(assembled).object()["content"].toString(),longText);
    }

    void privateSinkFailureIsolated()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        // Start disabled to isolate the live transition from startup events.
        QVERIFY(QDir(dir.path()).mkpath("config"));
        QFile initial(dir.filePath("config/setting.json"));
        QVERIFY(initial.open(QIODevice::WriteOnly));
        QVERIFY(initial.write(R"({"logging":{"wake_observation":false}})")>0);
        initial.close();
        RuntimeLog::start(dir.path());
        const auto root=dir.filePath("logs");
        QFile obstacle(root+"/private");
        const bool blocked=obstacle.open(QIODevice::WriteOnly);
        const auto before=WakeObservation::stats()["private"].toObject()["write_failed"].toInteger();
        const bool ok=RuntimeLog::applySettings(root,{{"logging",QJsonObject{{"wake_observation",true},{"private_trace",true}}}});
        WakeObservation::delivery("reply_attempt","PRIVATE-KEY","PRIVATE");
        RuntimeLog::stop();
        QVERIFY(blocked && ok);
        QCOMPARE(WakeObservation::stats()["private"].toObject()["write_failed"].toInteger(),before+1);
        QDir folder(root+"/diagnostic");
        for (const auto &name:folder.entryList(QDir::Files)) {
            QFile f(folder.filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY(!f.readAll().contains("PRIVATE"));
        }
    }

    void sharedTrace()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto first=dir.filePath("logs"), second=dir.filePath("moved");
        QJsonObject settings{{"logging",QJsonObject{{"wake_observation",true}}}};
        // Start disabled to isolate the live transition from startup events.
        QVERIFY(QDir(dir.path()).mkpath("config"));
        QFile initial(dir.filePath("config/setting.json"));
        QVERIFY(initial.open(QIODevice::WriteOnly));
        QVERIFY(initial.write(R"({"logging":{"wake_observation":false}})")>0);
        initial.close();
        RuntimeLog::start(dir.path());
        QVERIFY(QDir(first+"/diagnostic").entryList({"trace_*.jsonl"}).isEmpty());
        QVERIFY(RuntimeLog::applySettings(first,settings));
        qInfo().noquote()<<"[Review] result kind=open_wake ref=wake/128 version=2 decision=rest stage=commit reason=stale_ref";
        qInfo().noquote()<<"[Review] result kind=reflection ref=reflection/128 version=2 reason=PRIVATE_BODY";
        qInfo().noquote()<<"[LLM][debug] PRIVATE_CHAT";
        QVERIFY(RuntimeLog::applySettings(second,settings));
        qInfo().noquote()<<"[Review] attempt kind=concern ref=concern/128 version=2 run_id=PRIVATE_RUN";
        QVERIFY(RuntimeLog::applySettings(second,{{"logging",QJsonObject{{"wake_observation",false}}}}));
        qWarning().noquote()<<"[Attention] state_write_failed activity_share_recovery_cursor 5 PRIVATE_SQL";
        qWarning().noquote()<<"[Attention] state_write_failed PRIVATE_KEY 5 PRIVATE_SQL";
        qInfo().noquote()<<"[Review] attempt kind=concern ref=concern/888 version=1";
        RuntimeLog::stop();
        QString run;
        qint64 prev=0;
        for (const auto &root:{first,second}) {
            QDir traces(root+"/diagnostic");
            const auto names=traces.entryList({"trace_*.jsonl"});
            QCOMPARE(names.size(),1);
            QFile trace(traces.filePath(names.first()));
            QVERIFY(trace.open(QIODevice::ReadOnly));
            const auto bytes=trace.readAll();
            if (root==first) QVERIFY(bytes.contains("stale_ref"));
            QVERIFY(!bytes.contains("PRIVATE") && !bytes.contains("888 version") && !bytes.contains("concern/888"));
            QFile diag(root+"/diagnostic/logs_"+names.first().mid(6).chopped(6)+".txt");
            QVERIFY(diag.open(QIODevice::ReadOnly));
            const auto diagnostics=diag.readAll();
            if (root==second) {
                QVERIFY(diagnostics.contains("state_key=activity_share_recovery_cursor sqlite_code=5"));
                QVERIFY(!diagnostics.contains("PRIVATE_KEY") && !diagnostics.contains("PRIVATE_SQL"));
            }
            QStringList ids;
            for (const auto &line:bytes.split('\n')) {
                if (line.isEmpty()) continue;
                const auto row=QJsonDocument::fromJson(line).object();
                const auto session=row["run_log"].toString();
                if (run.isEmpty()) run=session;
                QCOMPARE(session,run);
                QCOMPARE(run.size(),12);
                QCOMPARE(row["trace_seq"].toInteger(),++prev);
                const auto prefix="run_log="+run+" seq="+QString::number(row["seq"].toInteger())+" ";
                QVERIFY(diagnostics.contains(prefix.toUtf8()));
                ids<<row["trace_id"].toString();
            }
            if (root==first) QCOMPARE(ids,QStringList({"wake:128:2","reflection:128:2"}));
            else QCOMPARE(ids,QStringList({"concern:128:2"}));
        }
    }

    void pairedPrivacyAndLiveSwitch()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        RuntimeLog::start(root.path());
        auto stop=qScopeGuard([]{RuntimeLog::stop();});
        const auto base=root.filePath("logs");
        const auto diagnostic=base+"/diagnostic";
        const auto raw=base+"/private";
        QVERIFY(!QDir(raw).exists());
        qInfo() << "unknown PRIVATE_BEFORE";
        QJsonObject settings{{"memory",QJsonObject{{"debug_full_logs",true}}},
                             {"api",QJsonObject{{"deepseek_api_key","SECRET_CONFIG"}}}};
        QVERIFY(RuntimeLog::applySettings(base,settings));
        qInfo().noquote() << "[Review] result kind=open_wake ref=wake/128 version=2 decision=contact stage=commit reason=-";
        qDebug().noquote() << "[QQ]收到消息: qq_private 987654321 senderHash=123456 len=9";
        qInfo().noquote() << "[QQChannel]已接受发送请求（非送达确认）: qq_private 987654321 chars=4";
        qInfo().noquote() << "[LLM][debug] messages: PRIVATE_BODY\n[Review] id=987654321";
        qWarning().noquote() << "SECRET_CONFIG Authorization: Bearer SECRET_TOKEN access_token=SECRET_QQ";
        qInfo().noquote() << "[Outbox] settled key=wake:128:2:contact outcome=handed_off";
        qInfo().noquote() << "[Contact] contact_rejected kind=concern id=128 version=2 reason=contact_decision_mismatch";
        qInfo().noquote() << "[Semantic] declared claim request=private_abc refs=QJsonArray([\"chat/73\",\"PRIVATE_REF\"])";
        qWarning() << "[Review] db_failure kind=reflection turn=" << 1042 << "operation=" << "reflection_update" << "sqlite_code=" << 5;
        qWarning() << "[Concern] update_failed by=" << 52 << "ref=" << "reflection/952";
        qInfo() << "[Semantic] uncovered request=" << "PRIVATE_REQUEST" << "ordinal=" << 2 << "type=" << "current_inference";
        qInfo() << "[Reflection] committed" << 128 << 2 << QString("keep") << QString("next_chat");
        qInfo().noquote() << R"([Attention] backlog={"pending":{"message":2,"PRIVATE_KEY":1},"oldest_age_seconds":12})";
        qInfo().noquote() << "[Activity] activity_created wake=128 activity=activity/5";
        QVERIFY(RuntimeLog::applySettings(base,{}));
        qInfo() << "PRIVATE_AFTER";
        const auto name=QDir(raw).entryList({"*.txt"}).value(0);
        QVERIFY(!name.isEmpty());
        QFile privateFile(raw+"/"+name), safeFile(diagnostic+"/"+name);
        QVERIFY(privateFile.open(QIODevice::ReadOnly) && safeFile.open(QIODevice::ReadOnly));
        const auto full=privateFile.readAll(), safe=safeFile.readAll();
        QVERIFY(full.contains("PRIVATE_BODY") && !full.contains("PRIVATE_BEFORE") && !full.contains("PRIVATE_AFTER"));
        QVERIFY(!full.contains("SECRET_") && !safe.contains("SECRET_"));
        QVERIFY(!safe.contains("PRIVATE") && !safe.contains("987654321") && !safe.contains("private_abc"));
        QVERIFY(safe.contains("ref=wake/128") && safe.contains("decision=contact"));
        QVERIFY(safe.contains("key=wake:128:2:contact") && safe.contains("outcome=handed_off"));
        QVERIFY(safe.contains("event=contact_rejected kind=concern id=128 version=2 reason=contact_decision_mismatch"));
        QVERIFY(safe.contains("evidence_ref=chat/73"));
        QVERIFY(safe.contains("id=128 version=2 decision=keep timing=next_chat"));
        QVERIFY(safe.contains("event=db_failure kind=reflection turn=1042 operation=reflection_update sqlite_code=5"));
        QVERIFY(safe.contains("event=update_failed by=52 ref=reflection/952"));
        QVERIFY(safe.contains("event=uncovered") && safe.contains("ordinal=2 type=current_inference"));
        QVERIFY(safe.contains("pending.message=2") && safe.contains("oldest_age_seconds=12"));
        QVERIFY(safe.contains("activity=activity/5"));
        const auto peer=QRegularExpression("session=anon_[0-9a-f]+").match(QString::fromUtf8(safe)).captured();
        QVERIFY(!peer.isEmpty());
        QCOMPARE(safe.count(peer.toUtf8()),2);
        for (const auto &row : full.split('\n')) {
            const int end=row.indexOf(" [");
            if (end>0) QVERIFY(safe.contains(row.left(end)));
        }
    }

    void stableAliasAndPrivateFailure()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile blocker(root.filePath("logs/private"));
        QVERIFY(QDir(root.path()).mkpath("logs"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        QSet<QString> aliases;
        for (int n=0;n<2;++n) {
            RuntimeLog::start(root.path());
            QString error;
            const bool changed = RuntimeLog::applySettings(root.filePath("logs"),
                {{"memory",QJsonObject{{"debug_full_logs",true}}}},&error);
            qInfo().noquote()<<"[QQ]收到消息: qq_group 456789987 senderHash=123 len=9";
            qInfo().noquote()<<"[Wake] tick selected=none reason=no_idle source=- next_due_epoch=200";
            qInfo().noquote()<<"[LLM][debug] PRIVATE_FALLBACK";
            RuntimeLog::stop();
            QVERIFY(!changed && !error.isEmpty());
        }
        QDir dir(root.filePath("logs/diagnostic"));
        const auto names=dir.entryList({"*.txt"});
        QCOMPARE(names.size(),2);
        for (const auto &name : names) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto text=file.readAll();
            QVERIFY(!text.contains("PRIVATE_FALLBACK") && !text.contains("456789987"));
            QVERIFY(text.contains("reason=no_idle") && text.contains("next_due_epoch=200"));
            const auto alias=QRegularExpression("session=anon_[0-9a-f]+").match(QString::fromUtf8(text)).captured();
            QVERIFY(!alias.isEmpty());
            aliases.insert(alias);
        }
        QCOMPARE(aliases.size(),1);
    }

    void restoresSelectedDirectoryAndAppendsAcrossStarts()
    {
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkdir("config"));
        QFile config(root.filePath("config/setting.json"));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write(R"({"memory":{"debug_full_logs":true},"logging":{"directory":"selected","separate_runs":false}})");
        config.close();
        for (int n = 0; n < 2; ++n) {
            RuntimeLog::start(root.path());
            qInfo() << "session-marker" << n;
            RuntimeLog::stop();
        }
        const QDir logs(root.filePath("selected/private"));
        QCOMPARE(logs.entryList({"logs_*.txt"}).size(),1);
        QFile log(logs.filePath(logs.entryList({"logs_*.txt"}).first()));
        QVERIFY(log.open(QIODevice::ReadOnly));
        QCOMPARE(log.readAll().count("session-marker"),2);
    }
    void savesImmediatelyAndChangesDirectory()
    {
        QTemporaryDir root;
        QVERIFY(enableRaw(root.path()));
        QVERIFY(root.isValid());
        RuntimeLog::start(root.path());
        auto guard = qScopeGuard([] { RuntimeLog::stop(); });
        const QDir initial(root.filePath("logs/private"));
        QCOMPARE(initial.entryList({"logs_*.txt"}).size(), 1);
        qInfo().noquote() << QStringLiteral("第一条消息");
        QFile file(initial.filePath(initial.entryList({"logs_*.txt"}).first()));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll().contains(QStringLiteral("[INFO] 第一条消息").toUtf8()));
        const QDir selected(root.filePath("selected/private"));
        QVERIFY(RuntimeLog::configure(root.filePath("selected"), false));
        const QString name = selected.entryList({"logs_*.txt"}).value(0);
        QCOMPARE(name, "logs_" + QDate::currentDate().toString("yyyyMMdd") + ".txt");
        QFile daily(selected.filePath(name));
        QVERIFY(!RuntimeLog::configure(daily.fileName(), true));
        qWarning() << "after-switch";
        QVERIFY(daily.open(QIODevice::ReadOnly));
        QVERIFY(daily.readAll().contains("[WARN] after-switch"));
        QVERIFY(!file.readAll().contains("after-switch"));
    }

    void sessionHeaderDescribesRunAndConfig()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir(root.path()).mkdir("config"));
        const QByteArray settings = R"({"memory":{"debug_full_logs":true},"logging":{"separate_runs":true}})";
        const QByteArray identity = R"({"identity":{"master":{"qq":["10001"]}}})";
        QFile setting(root.filePath("config/setting.json"));
        QVERIFY(setting.open(QIODevice::WriteOnly));
        QVERIFY(setting.write(settings) == settings.size());
        setting.close();
        QFile identityFile(root.filePath("config/identity.json"));
        QVERIFY(identityFile.open(QIODevice::WriteOnly));
        QVERIFY(identityFile.write(identity) == identity.size());
        identityFile.close();

        RuntimeLog::start(root.path());
        auto guard = qScopeGuard([] { RuntimeLog::stop(); });
        qInfo().noquote() << QStringLiteral("header-marker");

        const QDir logs(root.filePath("logs/private"));
        QCOMPARE(logs.entryList({"logs_*.txt"}).size(), 1);
        QFile log(logs.filePath(logs.entryList({"logs_*.txt"}).first()));
        QVERIFY(log.open(QIODevice::ReadOnly));
        // 会话头必须是新文件的第一条记录。
        const QString header = QString::fromUtf8(log.readLine());
        QVERIFY(header.contains("[INFO]"));
        QVERIFY(header.contains("pid="));
        QVERIFY(header.contains("qt="));
        QVERIFY(header.contains("config_hash="));
        QVERIFY(header.contains("app="));
        QVERIFY(header.contains("config="));
        // 指纹只读配置字节：setting.json + identity.json 的 SHA-256 前 12 位。
        const QByteArray expected =
            QCryptographicHash::hash(settings + identity, QCryptographicHash::Sha256)
                .toHex().left(12);
        QVERIFY(header.contains(QStringLiteral("config_hash=") + QString::fromLatin1(expected)));
        QVERIFY(log.readAll().contains("header-marker"));
    }

    void newRunAndProcessTermination()
    {
        QTemporaryDir root;
        QVERIFY(enableRaw(root.path()));
        QVERIFY(root.isValid());
        QDir logs(root.filePath("logs/private"));
        for (int run = 1; run <= 2; ++run) {
            QProcess child;
            // 不依赖 QProcess 管道读取子进程 stdout（部分受限环境管道不可用）：
            // 把输出重定向到文件，断言的属性仍是"子进程启动后写出 ready"。
            const QString readyFile = root.filePath(QStringLiteral("child-ready-%1.txt").arg(run));
            child.setStandardOutputFile(readyFile);
            child.start(QCoreApplication::applicationFilePath(), {"--child-log",root.path()});
            QVERIFY(child.waitForStarted());
            auto childReady = [&readyFile] {
                QFile file(readyFile);
                return file.open(QIODevice::ReadOnly)
                    && file.readAll().trimmed().contains("ready");
            };
            QTRY_VERIFY_WITH_TIMEOUT(childReady(), 10000);
            child.kill();
            QVERIFY(child.waitForFinished());
            QCOMPARE(logs.entryList({"*.txt"}).size(),run);
        }
        for (const auto &name : logs.entryList({"*.txt"})) {
            QFile file(logs.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QVERIFY(file.readAll().contains("[INFO] last-before-termination"));
        }
    }

    void privateThinkingMarkdownAndBackgroundToggle()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        RuntimeLog::start(root.path());
        const QString base = root.filePath("logs");

        // 默认关闭：不创建 private_thinking 目录
        QVERIFY(!PrivateThinkingLog::enabled());
        QVERIFY(!QDir(base + "/private_thinking").exists());

        // 即使关闭 wake_observation 与 private_trace，单独开启 private_thinking 也能正常工作
        QJsonObject cfg{
            {"api", QJsonObject{{"deepseek_api_key", "TOP-SECRET-KEY-999"}}},
            {"logging", QJsonObject{
                {"wake_observation", false},
                {"private_trace", false},
                {"private_thinking", true},
                {"private_thinking_background", false}
            }}
        };
        QVERIFY(RuntimeLog::applySettings(base, cfg));
        QVERIFY(PrivateThinkingLog::enabled());
        QVERIFY(!PrivateThinkingLog::includeBackground());

        // 1) 前台对话：应剥离固定人设与协议模板，保留动态上下文于 <details>，完整记录思考过程与易读正文
        PrivateThinkingLog::CallMeta replyMeta;
        replyMeta.entry = QStringLiteral("reply");
        replyMeta.trigger = QStringLiteral("用户（欧尼酱） · QQ私聊");
        replyMeta.inputSummary = QStringLiteral("晚饭吃啥好呀 TOP-SECRET-KEY-999");
        replyMeta.background = false;
        const QJsonObject replyBody{
            {"model", "deepseek-reasoner"},
            {"messages", QJsonArray{
                QJsonObject{{"role", "system"}, {"content", "STATIC_PERSONA_TEMPLATE_SHOULD_BE_STRIPPED"}},
                QJsonObject{{"role", "system"}, {"content", "【服务端交谈输出契约 v1】STATIC_CONTRACT_SHOULD_BE_STRIPPED"}},
                QJsonObject{{"role", "system"}, {"content", "【CURRENT_UNDERSTANDING】\n[{\"topic\":\"晚饭偏好\",\"understanding\":\"喜欢胡萝卜炖牛肉\",\"quote\":\"胡萝卜炖牛肉最好吃\"}]"}},
                QJsonObject{{"role", "user"}, {"content", "刚才发了图 data:image/png;base64,AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"}},
                QJsonObject{{"role", "assistant"}, {"content", "{\"sentences\":[{\"zh_text\":\"刚才那张图真好看呀。\",\"ja_text\":\"さっきの絵きれい\"}]}"}},
                QJsonObject{{"role", "user"}, {"content", "晚饭吃啥好呀 TOP-SECRET-KEY-999"}}
            }}
        };
        const QJsonObject replyEnvelope{
            {"choices", QJsonArray{QJsonObject{
                {"finish_reason", "stop"},
                {"message", QJsonObject{
                    {"reasoning_content", "先回忆欧尼酱平时喜欢吃胡萝卜炖牛肉，语气轻柔一点。Bearer leaked-token-123"},
                    {"content", "{\"conversation_action\":\"reply\",\"evidence_decision\":{\"basis\":\"结合已知口味偏好建议\"},\"sentences\":[{\"zh_text\":\"今晚要不要吃胡萝卜炖牛肉呀？\",\"ja_text\":\"今夜はシチューにする？\",\"tags\":{\"emotion\":\"caring\"}}]}"}
                }}
            }}},
            {"usage", QJsonObject{
                {"prompt_tokens", 1200},
                {"completion_tokens", 150},
                {"completion_tokens_details", QJsonObject{{"reasoning_tokens", 90}}}
            }}
        };
        PrivateThinkingLog::recordDirect(replyMeta, replyBody, replyEnvelope, 1450);

        // 2) 后台任务在子开关关闭时不得写入
        PrivateThinkingLog::CallMeta bgOffMeta;
        bgOffMeta.entry = QStringLiteral("interaction");
        bgOffMeta.trigger = QStringLiteral("后台群聊摘要（interaction/999）");
        bgOffMeta.background = true;
        PrivateThinkingLog::recordDirect(
            bgOffMeta,
            QJsonObject{{"model", "deepseek-v4-flash"}, {"messages", QJsonArray{QJsonObject{{"role", "user"}, {"content", "BG_SKIPPED_PAYLOAD"}}}}},
            QJsonObject{{"choices", QJsonArray{QJsonObject{{"finish_reason", "stop"}, {"message", QJsonObject{{"content", "{\"summary\":\"BG_SKIPPED_SUMMARY\"}"}}}}}}});

        // 3) 开启后台子开关后，后台任务写入同一个 .md 文件
        auto logging = cfg["logging"].toObject();
        logging["private_thinking_background"] = true;
        cfg["logging"] = logging;
        QVERIFY(RuntimeLog::applySettings(base, cfg));
        QVERIFY(PrivateThinkingLog::includeBackground());

        PrivateThinkingLog::CallMeta bgOnMeta;
        bgOnMeta.entry = QStringLiteral("interaction");
        bgOnMeta.trigger = QStringLiteral("后台群聊摘要（interaction/1001）");
        bgOnMeta.background = true;
        PrivateThinkingLog::recordDirect(
            bgOnMeta,
            QJsonObject{{"model", "deepseek-v4-flash"}, {"messages", QJsonArray{
                QJsonObject{{"role", "system"}, {"content", "你是群聊记忆整理器。STATIC_BG_RULE"}},
                QJsonObject{{"role", "user"}, {"content", "P1: 晚饭吃拉面"}}
            }}},
            QJsonObject{{"choices", QJsonArray{QJsonObject{{"finish_reason", "stop"}, {"message", QJsonObject{
                {"reasoning_content", "客观总结群友提到的晚饭拉面。"},
                {"content", "{\"summary\":\"P1 提到晚饭吃拉面\",\"segments\":[],\"claims\":[]}"}
            }}}}}});

        // 4) 关闭主开关后停止写入
        logging["private_thinking"] = false;
        cfg["logging"] = logging;
        QVERIFY(RuntimeLog::applySettings(base, cfg));
        PrivateThinkingLog::recordDirect(
            replyMeta,
            QJsonObject{{"model", "deepseek-reasoner"}, {"messages", QJsonArray{QJsonObject{{"role", "user"}, {"content", "AFTER_DISABLE_SHOULD_NOT_WRITE"}}}}},
            replyEnvelope);

        RuntimeLog::stop();

        QDir thinkingDir(base + "/private_thinking");
        const auto mdFiles = thinkingDir.entryList({"thinking_*.md"}, QDir::Files);
        QCOMPARE(mdFiles.size(), 1);
        QFile mdFile(thinkingDir.filePath(mdFiles.first()));
        QVERIFY(mdFile.open(QIODevice::ReadOnly));
        const QString md = QString::fromUtf8(mdFile.readAll());

        // 断言易读内容、折叠块、思考正文与脱敏
        QVERIFY(md.contains(QStringLiteral("用户（欧尼酱） · QQ私聊")));
        QVERIFY(md.contains(QStringLiteral("<details>")));
        QVERIFY(md.contains(QStringLiteral("晚饭偏好")));
        QVERIFY(md.contains(QStringLiteral("先回忆欧尼酱平时喜欢吃胡萝卜炖牛肉")));
        QVERIFY(md.contains(QStringLiteral("今晚要不要吃胡萝卜炖牛肉呀？")));
        QVERIFY(md.contains(QStringLiteral("后台群聊摘要（interaction/1001）")));
        QVERIFY(md.contains(QStringLiteral("P1 提到晚饭吃拉面")));

        // 断言静态模板、日文噪声、凭据、Base64、关闭状态记录均未泄露
        QVERIFY(!md.contains(QStringLiteral("STATIC_PERSONA_TEMPLATE_SHOULD_BE_STRIPPED")));
        QVERIFY(!md.contains(QStringLiteral("STATIC_CONTRACT_SHOULD_BE_STRIPPED")));
        QVERIFY(!md.contains(QStringLiteral("STATIC_BG_RULE")));
        QVERIFY(!md.contains(QStringLiteral("今夜はシチューにする？")));
        QVERIFY(!md.contains(QStringLiteral("TOP-SECRET-KEY-999")));
        QVERIFY(!md.contains(QStringLiteral("leaked-token-123")));
        QVERIFY(!md.contains(QStringLiteral("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA")));
        QVERIFY(!md.contains(QStringLiteral("BG_SKIPPED_PAYLOAD")));
        QVERIFY(!md.contains(QStringLiteral("BG_SKIPPED_SUMMARY")));
        QVERIFY(!md.contains(QStringLiteral("AFTER_DISABLE_SHOULD_NOT_WRITE")));

        // 确认未污染 diagnostic 日志
        QDir diagDir(base + "/diagnostic");
        for (const auto &name : diagDir.entryList(QDir::Files)) {
            QFile f(diagDir.filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QByteArray bytes = f.readAll();
            QVERIFY(!bytes.contains("胡萝卜炖牛肉"));
        }
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    qunsetenv("MAKO_WAKE_OBSERVE");
    qunsetenv("MAKO_WAKE_OBSERVE_PATH");
    if (args.size()==3 && args[1]=="--child-log") {
        RuntimeLog::start(args[2]);
        qInfo() << "last-before-termination";
        std::puts("ready");
        std::fflush(stdout);
        return app.exec();
    }
    TestRuntimeLog test;
    return QTest::qExec(&test, argc, argv);
}
#include "tst_runtimelog.moc"
