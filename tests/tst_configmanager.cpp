#include <QtTest>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTime>
#include <QScopeGuard>

#include "configmanager.h"
#include "debuglog.h"
#include "wakeobservationconfig.h"
#include "utterance.h"

class TestConfigManager : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        // ConfigManager 以 applicationDirPath/app_data/config 为配置目录；
        // 测试可执行文件位于 <build>/tests，因此不会影响正式配置。
        m_configDir = QCoreApplication::applicationDirPath() + "/app_data/config";
        QVERIFY(QDir().mkpath(m_configDir));
        m_identityPath = m_configDir + "/identity.json";

        QJsonObject root;

        QJsonObject self;
        self.insert("qq", QJsonArray{"10001", "10002"});
        QJsonObject master;
        master.insert("qq", QJsonArray{"20001", "20002"});
        QJsonObject identity;
        identity.insert("self", self);
        identity.insert("master", master);
        root.insert("identity", identity);

        QJsonObject zone;
        zone.insert("channel", Channel::kQQGroup);
        zone.insert("session_id", "group:123456");
        QJsonObject memory;
        memory.insert("blind_zones", QJsonArray{zone});
        root.insert("memory", memory);

        QJsonObject appearance;
        appearance.insert("follow_external_mood", false);
        root.insert("appearance", appearance);

        QJsonObject quiet;
        quiet.insert("start", "22:30");
        quiet.insert("end", "07:00");
        QJsonObject target1;
        target1.insert("channel", Channel::kPet);
        target1.insert("session_id", Channel::kDefaultSession);
        QJsonObject target2;
        target2.insert("channel", Channel::kQQGroup);
        target2.insert("session_id", "group:123456");
        QJsonObject schedule;
        schedule.insert("at", "07:30");
        schedule.insert("type", "fixed");

        QJsonObject proactive;
        proactive.insert("enabled", true);
        proactive.insert("private_writing", true);
        proactive.insert("daily_limit", 5);
        proactive.insert("cooldown_seconds", 600);
        proactive.insert("idle_seconds", 900);
        proactive.insert("contact_daily_limit", 7);
        proactive.insert("concern_default_check_minutes", 600);
        proactive.insert("concern_retention_days", 30);
        proactive.insert("quiet_hours", quiet);
        proactive.insert("targets", QJsonArray{target1, target2});
        proactive.insert("schedule", QJsonArray{schedule});
        root.insert("proactive", proactive);

        QFile file(m_identityPath);
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "无法写入 identity.json");
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
        file.close();
    }

    void cleanupTestCase()
    {
        QFile::remove(m_identityPath);
        QFile::remove(m_configDir + "/setting.json");
    }

    void editorAppliesSettingsAndPreservesOptions()
    {
        auto &config = ConfigManager::instance();
        const auto path = config.getConfigFilePath();
        QFile previous(path);
        const bool existed = previous.exists();
        QByteArray original;
        if (existed) {
            QVERIFY(previous.open(QIODevice::ReadOnly));
            original = previous.readAll();
            previous.close();
        }
        const auto restore = qScopeGuard([&] {
            if (existed) config.writeConfigDocument("setting.json", original, nullptr);
            else QFile::remove(path);
        });
        const QByteArray contents = R"({"memory":{"short_term_length":25,"retrieval":{"rerank_enabled":false,"future_option":7}},"extra":{"enabled":true}})";
        QString error;
        QVERIFY2(config.writeConfigDocument("setting.json", contents, &error), qPrintable(error));
        QCOMPARE(config.getShortMemoryLength(), 25);
        QVERIFY(!config.getMemoryPolicyConfig().retrieval.rerankEnabled);
        QVERIFY(!config.writeConfigDocument("setting.json", R"({"memory":{"retrieval":[]}})", &error));
        QFile saved(path);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), contents);
        saved.close();
        config.setShortMemoryLength(26);
        QVERIFY(config.saveSetting());
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const auto root = QJsonDocument::fromJson(saved.readAll()).object();
        QCOMPARE(root["memory"].toObject()["retrieval"].toObject()["future_option"].toInt(), 7);
        QVERIFY(root["extra"].toObject()["enabled"].toBool());
    }

    void parsesQQAccountLists()
    {
        ConfigManager &cfg = ConfigManager::instance();
        QCOMPARE(cfg.getSelfQQAccounts(), (QStringList{"10001", "10002"}));
        QCOMPARE(cfg.getMasterQQAccounts(), (QStringList{"20001", "20002"}));
    }

    void masterLookupIsExact()
    {
        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.isMasterQQ("20001"));
        QVERIFY(cfg.isMasterQQ("20002"));
        QVERIFY(!cfg.isMasterQQ("10001")); // self 不算 master
        QVERIFY(!cfg.isMasterQQ("99999"));
        QVERIFY(!cfg.isMasterQQ(""));      // 空 uin 不应误判
    }

    void blindZoneLooksUpByDoubleKey()
    {
        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.isBlindZone(Channel::kQQGroup, "group:123456"));
        QVERIFY(!cfg.isBlindZone(Channel::kQQGroup, "group:000000"));
        QVERIFY(!cfg.isBlindZone(Channel::kPet, "group:123456")); // 渠道不同
    }

    void parsesAppearanceFlag()
    {
        QVERIFY(!ConfigManager::instance().getFollowExternalMood());
    }

    void parsesProactiveConfig()
    {
        const ProactiveConfig cfg = ConfigManager::instance().getProactiveConfig();
        QVERIFY(cfg.enabled);
        QVERIFY(cfg.privateWriting);
        QCOMPARE(cfg.dailyLimit, 5);
        QCOMPARE(cfg.cooldownSeconds, 600);
        QCOMPARE(cfg.idleSeconds, 900);
        QCOMPARE(cfg.contactDailyLimit, 7);
        QCOMPARE(cfg.concernDefaultCheckMinutes, 600);
        QCOMPARE(cfg.concernRetentionDays, 30);
        QCOMPARE(cfg.quietStart, QStringLiteral("22:30"));
        QCOMPARE(cfg.quietEnd, QStringLiteral("07:00"));
        QCOMPARE(cfg.targets.size(), 2);
        QCOMPARE(cfg.targets.at(0).first, Channel::kPet);
        QCOMPARE(cfg.targets.at(0).second, Channel::kDefaultSession);
        QCOMPARE(cfg.targets.at(1).first, Channel::kQQGroup);
        const auto path = ConfigManager::instance().getConfigDirPath() + "/identity.json";
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(file.readAll()).object().value("proactive").toObject()
                     .value("schedule").toArray().first().toObject().value("at").toString(),
                 QStringLiteral("07:30"));
    }

    void shortMemoryLengthHasDefault()
    {
        // 测试目录下可能自动生成默认 setting.json，取默认值 15
        QCOMPARE(ConfigManager::instance().getShortMemoryLength(), 15);
    }

    void parsesTimeAndSummaryConfig()
    {
        QJsonObject memory;
        memory.insert("short_term_length", 12);
        memory.insert("summary_length", 8);
        QJsonObject time;
        time.insert("night_start", "21:30");
        time.insert("night_end", "06:30");
        time.insert("blush_lasting", 45);
        time.insert("emotion_lasting", 20);
        time.insert("distance_lasting", 25);
        time.insert("bubble_lasting", 18);
        QJsonObject root;
        root.insert("memory", memory);
        root.insert("time", time);
        writeSettingFile(root);

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.loadSetting());
        QCOMPARE(cfg.getShortMemoryLength(), 12);
        QCOMPARE(cfg.getSummaryMemoryLength(), 8);
        QCOMPARE(cfg.getNightStartTime(), QTime(21, 30));
        QCOMPARE(cfg.getNightEndTime(), QTime(6, 30));
        QCOMPARE(cfg.getBlushLasting(), 45);
        QCOMPARE(cfg.getEmotionLasting(), 20);
        QCOMPARE(cfg.getDistanceLasting(), 25);
        QCOMPARE(cfg.getBubbleLasting(), 18);
    }

    void timeConfigFallsBackToDefaults()
    {
        QJsonObject memory;
        memory.insert("short_term_length", 15);
        QJsonObject root;
        root.insert("memory", memory);
        writeSettingFile(root);

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.loadSetting());
        QCOMPARE(cfg.getSummaryMemoryLength(), 15);
        QCOMPARE(cfg.getNightStartTime(), QTime(22, 0));
        QCOMPARE(cfg.getNightEndTime(), QTime(7, 0));
        QCOMPARE(cfg.getBlushLasting(), 30);
        QCOMPARE(cfg.getEmotionLasting(), 15);
        QCOMPARE(cfg.getDistanceLasting(), 15);
        QCOMPARE(cfg.getBubbleLasting(), 15);
    }

    void configValuesAreClamped()
    {
        QJsonObject time;
        time.insert("blush_lasting", 0);
        time.insert("emotion_lasting", 99999);
        time.insert("distance_lasting", -5);
        time.insert("bubble_lasting", -5);
        QJsonObject root;
        root.insert("time", time);
        writeSettingFile(root);

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.loadSetting());
        QCOMPARE(cfg.getBlushLasting(), 1);
        QCOMPARE(cfg.getEmotionLasting(), 3600);
        QCOMPARE(cfg.getDistanceLasting(), 1);
        QCOMPARE(cfg.getBubbleLasting(), 1);
    }

    void memoryPolicyDefaultsAreConservative()
    {
        writeSettingFile(QJsonObject{});

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.loadSetting());
        const MemoryPolicyConfig policy = cfg.getMemoryPolicyConfig();
        QVERIFY(policy.shortContextEnabled);
        QVERIFY(policy.longTermMemoryEnabled);
        QCOMPARE(policy.policyVersion, QStringLiteral("r3"));
        QVERIFY(policy.privacyRules.isEmpty());
        QVERIFY(!cfg.getDebugFullLogs());
        QVERIFY(!debugFullLogsEnabled());
        QVERIFY(policy.retrieval.rerankEnabled);
        QCOMPARE(policy.retrieval.rerankLimit, 10);
        QCOMPARE(policy.retrieval.candidateLimit, 40);
        QCOMPARE(policy.interaction.groupIdleMinutes, 15);
        QCOMPARE(policy.interaction.groupBatchSize, 50);
        QCOMPARE(policy.interaction.gapSeconds, 90);
        QCOMPARE(policy.interaction.maxEvents, 20);
        QCOMPARE(policy.interaction.maxMinutes, 10);
        QVERIFY(policy.recentContext.enabled);
        QCOMPARE(policy.recentContext.maxAgeMinutes, 30);
        QCOMPARE(policy.recentContext.candidateLimitPerGroup, 50);
        QCOMPARE(policy.recentContext.maxOwnerGroups, 2);
        QCOMPARE(policy.recentContext.targetedCharBudget, 1200);
        QCOMPARE(policy.recentContext.overviewCharBudget, 2200);
        QVERIFY(policy.agent.enabled);
        QCOMPARE(policy.agent.mode, QStringLiteral("tool"));
        QCOMPARE(policy.agent.protocol, QStringLiteral("native"));
        QVERIFY(!policy.agent.ownerCrossChannelPrivate);
        QCOMPARE(policy.agent.timeoutMs, 6000);
        QCOMPARE(policy.agent.maxRounds, 2);
        QCOMPARE(policy.agent.maxResults, 8);

        const QQGroupMemoryConfig groups = cfg.getQQGroupMemoryConfig();
        QVERIFY(!groups.enabled);
        QVERIFY(groups.groupAllow.isEmpty());
        QVERIFY(groups.senderAllowByGroup.isEmpty());
        QCOMPARE(groups.membershipRefreshMinutes, 30);
        QCOMPARE(groups.membershipMaxAgeMinutes, 1440);
    }

    void parsesMemoryPolicyAndGroupMemory()
    {
        QJsonObject memory;
        memory.insert("short_context_enabled", false);
        memory.insert("long_term_memory_enabled", false);
        memory.insert("debug_full_logs", true);
        memory.insert("qq_group_idle_minutes", 7);
        memory.insert("qq_group_batch_size", 12);
        memory.insert("interaction_gap_seconds", 45);
        memory.insert("interaction_max_events", 8);
        memory.insert("interaction_max_minutes", 3);
        QJsonObject recent;
        recent.insert("enabled", false);
        recent.insert("max_age_minutes", 12);
        recent.insert("candidate_limit_per_group", 7);
        recent.insert("max_owner_groups", 3);
        recent.insert("targeted_item_limit", 4);
        recent.insert("targeted_char_budget", 500);
        recent.insert("overview_item_limit", 20);
        recent.insert("overview_char_budget", 900);
        recent.insert("hot_window_items", 5);
        recent.insert("warm_line_max_chars", 18);
        memory.insert("recent_group_context", recent);
        memory.insert("agent_enabled", false);
        memory.insert("agent_mode", QStringLiteral("legacy"));
        memory.insert("agent_protocol", QStringLiteral("json_envelope"));
        memory.insert("owner_cross_channel_private", true);
        memory.insert("agent_plan_v2", false);
        memory.insert("agent_trigger", QStringLiteral("always"));
        memory.insert("agent_timeout_ms", 4000);
        memory.insert("agent_max_rounds", 4);
        memory.insert("agent_max_results", 12);
        memory.insert("privacy_policy_version", QStringLiteral("test-r3"));

        QJsonObject rule;
        rule.insert("id", QStringLiteral("phone"));
        rule.insert("type", QStringLiteral("pattern"));
        rule.insert("value", QStringLiteral("\\b1\\d{10}\\b"));
        rule.insert("action", QStringLiteral("redact"));
        QJsonObject blockRule;
        blockRule.insert("id", QStringLiteral("real-name"));
        blockRule.insert("type", QStringLiteral("exact"));
        blockRule.insert("value", QStringLiteral("张三"));
        blockRule.insert("action", QStringLiteral("block"));
        memory.insert("privacy_rules", QJsonArray{rule, blockRule});

        QJsonObject qq;
        qq.insert("group_memory_enabled", true);
        qq.insert("group_memory_allow", QJsonArray{30001});
        qq.insert("group_retention_days", 7);
        qq.insert("membership_refresh_minutes", 15);
        qq.insert("membership_max_age_minutes", 120);
        QJsonObject modes;
        modes.insert("30001", QStringLiteral("group_authorized"));
        qq.insert("group_memory_mode", modes);
        QJsonObject senderAllow;
        senderAllow.insert("30001", QJsonArray{20002, 20003});
        qq.insert("group_sender_allowlist", senderAllow);

        QJsonObject root;
        root.insert("memory", memory);
        root.insert("qq", qq);
        writeSettingFile(root);

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(cfg.loadSetting());

        const MemoryPolicyConfig policy = cfg.getMemoryPolicyConfig();
        QVERIFY(!policy.shortContextEnabled);
        QVERIFY(!policy.longTermMemoryEnabled);
        QVERIFY(cfg.getDebugFullLogs());
        QVERIFY(debugFullLogsEnabled());
        QCOMPARE(policy.interaction.groupIdleMinutes, 7);
        QCOMPARE(policy.interaction.groupBatchSize, 12);
        QCOMPARE(policy.interaction.gapSeconds, 45);
        QCOMPARE(policy.interaction.maxEvents, 8);
        QCOMPARE(policy.interaction.maxMinutes, 3);
        QVERIFY(!policy.recentContext.enabled);
        QCOMPARE(policy.recentContext.maxAgeMinutes, 12);
        QCOMPARE(policy.recentContext.candidateLimitPerGroup, 7);
        QCOMPARE(policy.recentContext.maxOwnerGroups, 3);
        QCOMPARE(policy.recentContext.targetedCharBudget, 500);
        QCOMPARE(policy.recentContext.overviewCharBudget, 900);
        QVERIFY(!policy.agent.enabled);
        QCOMPARE(policy.agent.mode, QStringLiteral("tool"));
        QCOMPARE(policy.agent.protocol, QStringLiteral("json_envelope"));
        QVERIFY(policy.agent.ownerCrossChannelPrivate);
        QCOMPARE(policy.agent.timeoutMs, 4000);
        QCOMPARE(policy.agent.maxRounds, 4);
        QCOMPARE(policy.agent.maxResults, 12);
        QCOMPARE(policy.policyVersion, QStringLiteral("test-r3"));
        QCOMPARE(policy.privacyRules.size(), 2);
        QCOMPARE(policy.privacyRules.at(0).id, QStringLiteral("phone"));
        QCOMPARE(policy.privacyRules.at(1).action, QStringLiteral("block"));

        const QQGroupMemoryConfig groups = cfg.getQQGroupMemoryConfig();
        QVERIFY(groups.enabled);
        QCOMPARE(groups.groupAllow, (QList<qlonglong>{30001}));
        QCOMPARE(groups.membershipRefreshMinutes, 15);
        QCOMPARE(groups.membershipMaxAgeMinutes, 120);
        QCOMPARE(groups.modeByGroup.value(QStringLiteral("30001")),
                 QQGroupMemoryMode::GroupAuthorized);
        QCOMPARE(groups.senderAllowByGroup.value(QStringLiteral("30001")).size(), 2);

        const QQConfig qqConfig = cfg.getQQConfig();
        QVERIFY(qqConfig.groupMemory.enabled);
        QCOMPARE(qqConfig.groupMemory.groupAllow, (QList<qlonglong>{30001}));

        // save/reload 双向一致
        QVERIFY(cfg.saveSetting());
        QVERIFY(cfg.loadSetting());
        QCOMPARE(cfg.getMemoryPolicyConfig().privacyRules.size(), 2);
        QCOMPARE(cfg.getQQGroupMemoryConfig().membershipRefreshMinutes, 15);
        QCOMPARE(cfg.getQQGroupMemoryConfig().membershipMaxAgeMinutes, 120);
        QFile savedConfig(cfg.getConfigFilePath());
        QVERIFY(savedConfig.open(QIODevice::ReadOnly));
        const auto document = QJsonDocument::fromJson(savedConfig.readAll()).object();
        QCOMPARE(document["qq"].toObject()["group_retention_days"].toInt(),7);
        const auto savedMemory = document["memory"].toObject();
        QCOMPARE(savedMemory["agent_mode"].toString(), QStringLiteral("legacy"));
        QCOMPARE(savedMemory["agent_trigger"].toString(), QStringLiteral("always"));
        QCOMPARE(savedMemory["agent_plan_v2"], QJsonValue(false));
        const MemoryAgentConfig agent = cfg.getMemoryPolicyConfig().agent;
        QVERIFY(!agent.enabled);
        QCOMPARE(agent.mode, QStringLiteral("tool"));
        QCOMPARE(agent.protocol, QStringLiteral("json_envelope"));
        QVERIFY(agent.ownerCrossChannelPrivate);
        QCOMPARE(agent.timeoutMs, 4000);
        QCOMPARE(agent.maxRounds, 4);
        QCOMPARE(agent.maxResults, 12);
    }

    void wakeObservationRoundTrip()
    {
        auto &cfg=ConfigManager::instance();
        QVERIFY(cfg.writeConfigDocument("setting.json",R"({"logging":{"wake_observation":true,"private_trace":true,"future":17},"tts":{"gpt_model_dir":"legacy","sovits_model_dir":"old"}})",nullptr));
        QVERIFY(WakeObservation::configured.load());
        QCOMPARE(WakeObservation::enabled(),WakeObservation::environmentOverride()!=0);
        QVERIFY(cfg.saveSetting());
        QFile f(m_configDir+"/setting.json");
        QVERIFY(f.open(QIODevice::ReadOnly));
        const auto doc=QJsonDocument::fromJson(f.readAll()).object();
        const auto saved=doc["logging"].toObject();
        QCOMPARE(doc["tts"].toObject()["gpt_model_dir"].toString(),"legacy");
        QCOMPARE(doc["tts"].toObject()["sovits_model_dir"].toString(),"old");
        QVERIFY(!cfg.effectiveSettings()["tts"].toObject().contains("sovits_model_dir"));
        QVERIFY(!cfg.effectiveSettings()["qq"].toObject().contains("group_retention_days"));
        f.close();
        QCOMPARE(saved["future"].toInt(),17);
        QVERIFY(saved["wake_observation"].toBool());
        QVERIFY(saved["private_trace"].toBool());
        QVERIFY(!cfg.writeConfigDocument("setting.json",R"({"logging":{"private_trace":1}})",nullptr));
        QVERIFY(!cfg.writeConfigDocument("identity.json",R"({"cognition":{"thought_sessions":{"enabled":1}}})",nullptr));
        QVERIFY(!cfg.writeConfigDocument("setting.json",R"({"logging":{"wake_observation":"false"}})",nullptr));
        QVERIFY(cfg.writeConfigDocument("setting.json","{}",nullptr));
        QVERIFY(WakeObservation::configured.load());
        QVERIFY(cfg.writeConfigDocument("setting.json",R"({"logging":{"wake_observation":false,"private_trace":false}})",nullptr));
        QVERIFY(!WakeObservation::configured.load());
        QVERIFY(!cfg.privateThinkingEnabled());
        QVERIFY(!cfg.privateThinkingBackgroundEnabled());
        QVERIFY(cfg.writeConfigDocument("setting.json",R"({"logging":{"private_thinking":true,"private_thinking_background":true}})",nullptr));
        QVERIFY(cfg.privateThinkingEnabled());
        QVERIFY(cfg.privateThinkingBackgroundEnabled());
        QVERIFY(cfg.effectiveSettings()["logging"].toObject()["private_thinking"].toBool());
        QVERIFY(cfg.effectiveSettings()["logging"].toObject()["private_thinking_background"].toBool());
        QVERIFY(!cfg.writeConfigDocument("setting.json",R"({"logging":{"private_thinking":1}})",nullptr));
        QVERIFY(!cfg.writeConfigDocument("setting.json",R"({"logging":{"private_thinking_background":"yes"}})",nullptr));
    }

    void corruptSettingIsPreserved()
    {
        const QByteArray broken("{ \"api\": ");
        QFile file(m_configDir + "/setting.json");
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "无法写入损坏配置");
        file.write(broken);
        file.close();

        ConfigManager &cfg = ConfigManager::instance();
        QVERIFY(!cfg.loadSetting());

        QFile check(m_configDir + "/setting.json");
        QVERIFY2(check.open(QIODevice::ReadOnly), "无法读取配置");
        QCOMPARE(check.readAll(), broken);
    }

    // 主动联系/关注的执行端约束：缺省值来自 ProactiveConfig，读取时按上下界夹紧。
    void proactiveExecutionConfigDefaultsAndClamps()
    {
        ConfigManager &cfg = ConfigManager::instance();
        // 缺省：identity.json 没给新键时使用默认值。
        QJsonObject proactive;
        proactive.insert("enabled", true);
        QJsonObject root;
        root.insert("proactive", proactive);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        ProactiveConfig parsed = cfg.getProactiveConfig();
        QCOMPARE(parsed.contactDailyLimit, 3);
        QCOMPARE(parsed.concernDefaultCheckMinutes, 720);
        QCOMPARE(parsed.concernRetentionDays, 14);

        // 下界夹紧。
        proactive.insert("contact_daily_limit", -5);
        proactive.insert("concern_default_check_minutes", -10);
        proactive.insert("concern_retention_days", 0);
        root.insert("proactive", proactive);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        parsed = cfg.getProactiveConfig();
        QCOMPARE(parsed.contactDailyLimit, 0);
        QCOMPARE(parsed.concernDefaultCheckMinutes, 0);
        QCOMPARE(parsed.concernRetentionDays, 1);

        // 上界夹紧。
        proactive.insert("contact_daily_limit", 1000);
        proactive.insert("concern_default_check_minutes", 20000);
        proactive.insert("concern_retention_days", 1000);
        root.insert("proactive", proactive);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        parsed = cfg.getProactiveConfig();
        QCOMPARE(parsed.contactDailyLimit, 99);
        QCOMPARE(parsed.concernDefaultCheckMinutes, 10080);
        QCOMPARE(parsed.concernRetentionDays, 365);
    }

    // R12-1a：OpenWake 配置的缺省/合法解析/夹紧，以及快照字节预算字段。
    void openWakeConfigDefaultsAndClamps()
    {
        ConfigManager &cfg = ConfigManager::instance();
        // 缺省：identity.json 没有 cognition.open_wake 段。
        writeIdentityFile(QJsonObject{});
        cfg.reloadIdentity();
        OpenWakeConfig openWake = cfg.getOpenWakeConfig();
        QVERIFY(!openWake.enabled);
        QVERIFY(!openWake.allowContact);
        QCOMPARE(openWake.initialDelaySeconds, 900);
        QCOMPARE(openWake.minIntervalSeconds, 300);
        QCOMPARE(openWake.defaultIntervalSeconds, 1800);
        QCOMPARE(openWake.maxIntervalSeconds, 86400);
        QCOMPARE(openWake.maxNonOpenJobsWhenDue, 3);
        QCOMPARE(openWake.maxModelStepsPerWake, 3);
        QCOMPARE(openWake.maxPerDay, 12);
        QCOMPARE(openWake.sharedBudgetPercent, 30);
        QCOMPARE(cfg.getSnapshotBudgetBytes(), 4096);

        // 合法值解析。
        QJsonObject cognition{
            {QStringLiteral("open_wake"),
             QJsonObject{{QStringLiteral("enabled"), true},
                         {QStringLiteral("allow_contact"), true},
                         {QStringLiteral("initial_delay_seconds"), 1200},
                         {QStringLiteral("min_interval_seconds"), 900},
                         {QStringLiteral("default_interval_seconds"), 2400},
                         {QStringLiteral("max_interval_seconds"), 7200},
                         {QStringLiteral("max_non_open_jobs_when_due"), 5},
                         {QStringLiteral("max_model_steps_per_wake"), 6},
                         {QStringLiteral("max_per_day"), 20},
                         {QStringLiteral("shared_budget_percent"), 45}}},
            {QStringLiteral("snapshot_budget_bytes"), 6000}};
        QJsonObject root;
        root.insert(QStringLiteral("cognition"), cognition);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        openWake = cfg.getOpenWakeConfig();
        QVERIFY(openWake.enabled);
        QVERIFY(openWake.allowContact);
        QCOMPARE(openWake.initialDelaySeconds, 1200);
        QCOMPARE(openWake.minIntervalSeconds, 900);
        QCOMPARE(openWake.defaultIntervalSeconds, 2400);
        QCOMPARE(openWake.maxIntervalSeconds, 7200);
        QCOMPARE(openWake.maxNonOpenJobsWhenDue, 5);
        QCOMPARE(openWake.maxModelStepsPerWake, 6);
        QCOMPARE(openWake.maxPerDay, 20);
        QCOMPARE(openWake.sharedBudgetPercent, 45);
        QCOMPARE(cfg.getSnapshotBudgetBytes(), 6000);

        // 下界夹紧；default_interval 落在 [min,max] 内。
        cognition.insert(QStringLiteral("open_wake"),
                         QJsonObject{{QStringLiteral("enabled"), true},
                                     {QStringLiteral("initial_delay_seconds"), -100},
                                     {QStringLiteral("min_interval_seconds"), 1},
                                     {QStringLiteral("default_interval_seconds"), 1},
                                     {QStringLiteral("max_interval_seconds"), 999999},
                                     {QStringLiteral("max_non_open_jobs_when_due"), -1},
                                     {QStringLiteral("max_model_steps_per_wake"), 0},
                                     {QStringLiteral("max_per_day"), -3},
                                     {QStringLiteral("shared_budget_percent"), 0}});
        cognition.insert(QStringLiteral("snapshot_budget_bytes"), 100);
        root.insert(QStringLiteral("cognition"), cognition);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        openWake = cfg.getOpenWakeConfig();
        QCOMPARE(openWake.initialDelaySeconds, 60);
        QCOMPARE(openWake.minIntervalSeconds, 300);
        QCOMPARE(openWake.defaultIntervalSeconds, 300);
        QCOMPARE(openWake.maxIntervalSeconds, 86400);
        QCOMPARE(openWake.maxNonOpenJobsWhenDue, 0);
        QCOMPARE(openWake.maxModelStepsPerWake, 1);
        QCOMPARE(openWake.maxPerDay, 0);
        QCOMPARE(openWake.sharedBudgetPercent, 1);
        QCOMPARE(cfg.getSnapshotBudgetBytes(), 2048);

        // 上界夹紧。
        cognition.insert(QStringLiteral("open_wake"),
                         QJsonObject{{QStringLiteral("enabled"), false},
                                     {QStringLiteral("initial_delay_seconds"), 999999},
                                     {QStringLiteral("min_interval_seconds"), 999999},
                                     {QStringLiteral("default_interval_seconds"), 999999},
                                     {QStringLiteral("max_interval_seconds"), 999999},
                                     {QStringLiteral("max_non_open_jobs_when_due"), 99},
                                     {QStringLiteral("max_model_steps_per_wake"), 99},
                                     {QStringLiteral("max_per_day"), 999},
                                     {QStringLiteral("shared_budget_percent"), 999}});
        cognition.insert(QStringLiteral("snapshot_budget_bytes"), 999999);
        root.insert(QStringLiteral("cognition"), cognition);
        writeIdentityFile(root);
        cfg.reloadIdentity();
        openWake = cfg.getOpenWakeConfig();
        QVERIFY(!openWake.enabled);
        QCOMPARE(openWake.initialDelaySeconds, 86400);
        QCOMPARE(openWake.minIntervalSeconds, 86400);
        QCOMPARE(openWake.defaultIntervalSeconds, 86400);
        QCOMPARE(openWake.maxIntervalSeconds, 86400);
        QCOMPARE(openWake.maxNonOpenJobsWhenDue, 20);
        QCOMPARE(openWake.maxModelStepsPerWake, 8);
        QCOMPARE(openWake.maxPerDay, 96);
        QCOMPARE(openWake.sharedBudgetPercent, 100);
        QCOMPARE(cfg.getSnapshotBudgetBytes(), 8192);
    }

private:
    void writeSettingFile(const QJsonObject &root)
    {
        QFile file(m_configDir + "/setting.json");
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "无法写入 setting.json");
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
        file.close();
    }

    void writeIdentityFile(const QJsonObject &root)
    {
        QFile file(m_identityPath);
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "无法写入 identity.json");
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
        file.close();
    }

    QString m_configDir;
    QString m_identityPath;
};

QTEST_GUILESS_MAIN(TestConfigManager)
#include "tst_configmanager.moc"
