#include "configmanager.h"
#include <QTemporaryFile>
#include "debuglog.h"
#include "wakeobservationconfig.h"
#include "utterance.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonParseError>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSaveFile>

namespace {

QList<qlonglong> readIdArray(const QJsonArray &array)
{
    QList<qlonglong> ids;
    for (const QJsonValue &value : array) {
        ids.append(value.isDouble()
                       ? static_cast<qlonglong>(value.toDouble())
                       : value.toString().toLongLong());
    }
    return ids;
}

} // namespace

bool ConfigManager::loadSetting()
{
    QFile file(m_configFilePath);
    if(!file.exists()){
        qDebug()<<"[ConfigManger]配置文件不存在，已初始化";
        // m_apiKey="sk-placeholder-key";
        // m_ttsUrl="http://127.0.0.1:9880";
        return saveSetting();
    }

    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qDebug()<<"[ConfigManger]配置文件无法读取，保留原文件";
        return false;
    }

    QByteArray fileData=file.readAll();
    file.close();

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(fileData, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        qDebug()<<"[ConfigManager]配置文件 JSON 损坏，保留原文件，不自动覆盖";
        return false;
    }

    QJsonObject rootObj = doc.object();
    m_inputPauseMs = qBound(0,rootObj["conversation"].toObject()["input_pause_ms"].toInt(1600),6000);
    const auto logging = rootObj["logging"].toObject();
    m_privateTrace = (!logging.contains("private_trace") || logging.value("private_trace").toBool());
    m_privateThinking = logging.value("private_thinking").toBool(false);
    m_privateThinkingBackground = logging.value("private_thinking_background").toBool(false);
    m_observeWake = (!logging.contains("wake_observation") || logging.value("wake_observation").toBool());
    WakeObservation::configured.store(m_observeWake, std::memory_order_relaxed);
    m_logDirectory = logging["directory"].toString().trimmed();
    m_separateLogRuns = logging["separate_runs"].toBool(true);

    m_visionEnabled=rootObj["api"].toObject()["vision_enabled"].toBool(false);
    m_visionModel=rootObj["api"].toObject()["vision_model"].toString("qwen3-vl-plus").trimmed();

    // 读取 api 模块下的参数
    if (rootObj.contains("api") && rootObj["api"].isObject()) {
        QJsonObject apiObj = rootObj["api"].toObject();
        m_apiKey = apiObj.value("deepseek_api_key").toString("sk-placeholder-key");
        m_dashscopeApiKey = apiObj.value("dashscope_api_key").toString();
        m_dashscopeBaseUrl = apiObj.value("dashscope_base_url").toString();
        m_ttsUrl = apiObj.value("gpt_sovits_url").toString("http://127.0.0.1:9880");
    }
    else
    {
        qDebug()<<"[ConfigManger]:api配置缺失，使用默认值";
        m_apiKey = "sk-placeholder-key";
        m_dashscopeApiKey.clear();
        m_dashscopeBaseUrl.clear();
        m_ttsUrl = "http://127.0.0.1:9880";
    }

    ++m_settingsRevision;
    m_memoryPolicy = MemoryPolicyConfig{};
    m_debugFullLogs = false;
    m_shortMemoryLength = 15;
    m_summaryMemoryLength = 15;
    if (rootObj.contains("memory") && rootObj["memory"].isObject()) {
        QJsonObject memoryObj = rootObj["memory"].toObject();
        m_shortMemoryLength = memoryObj.value("short_term_length").toInt(15);
        m_summaryMemoryLength = memoryObj.value("summary_length").toInt(15);
        m_debugFullLogs = memoryObj.value("debug_full_logs").toBool(false);

        m_memoryPolicy.shortContextEnabled =
            memoryObj.value("short_context_enabled").toBool(true);
        m_memoryPolicy.longTermMemoryEnabled =
            memoryObj.value("long_term_memory_enabled").toBool(true);
        m_memoryPolicy.interaction.groupIdleMinutes =
            qBound(1, memoryObj.value("qq_group_idle_minutes").toInt(15), 1440);
        m_memoryPolicy.interaction.groupBatchSize =
            qBound(1, memoryObj.value("qq_group_batch_size").toInt(50), 500);
        m_memoryPolicy.interaction.gapSeconds =
            qBound(10, memoryObj.value("interaction_gap_seconds").toInt(90), 3600);
        m_memoryPolicy.interaction.maxEvents =
            qBound(1, memoryObj.value("interaction_max_events").toInt(20), 100);
        m_memoryPolicy.interaction.maxMinutes =
            qBound(1, memoryObj.value("interaction_max_minutes").toInt(10), 120);

        const QJsonObject recentObj =
            memoryObj.value("recent_group_context").toObject();
        m_memoryPolicy.recentContext.enabled =
            recentObj.value("enabled").toBool(true);
        m_memoryPolicy.recentContext.maxAgeMinutes =
            qBound(1, recentObj.value("max_age_minutes").toInt(30), 1440);
        m_memoryPolicy.recentContext.candidateLimitPerGroup =
            qBound(1, recentObj.value("candidate_limit_per_group").toInt(50), 500);
        m_memoryPolicy.recentContext.maxOwnerGroups =
            qBound(1, recentObj.value("max_owner_groups").toInt(2), 20);
        m_memoryPolicy.recentContext.targetedItemLimit =
            qBound(1, recentObj.value("targeted_item_limit").toInt(10), 100);
        m_memoryPolicy.recentContext.targetedCharBudget =
            qBound(100, recentObj.value("targeted_char_budget").toInt(1200), 8000);
        m_memoryPolicy.recentContext.overviewItemLimit =
            qBound(1, recentObj.value("overview_item_limit").toInt(50), 500);
        m_memoryPolicy.recentContext.overviewCharBudget =
            qBound(100, recentObj.value("overview_char_budget").toInt(2200), 12000);
        m_memoryPolicy.recentContext.hotWindowItems =
            qBound(1, recentObj.value("hot_window_items").toInt(10), 100);
        m_memoryPolicy.recentContext.warmLineMaxChars =
            qBound(8, recentObj.value("warm_line_max_chars").toInt(24), 200);

        m_memoryPolicy.agent.enabled =
            memoryObj.value("agent_enabled").toBool(true);
        if (memoryObj.value("agent_mode").toString().compare(QStringLiteral("legacy"), Qt::CaseInsensitive) == 0)
            qInfo() << "[MemoryTool] legacy configuration uses main-model tools";
        m_memoryPolicy.agent.protocol =
            memoryObj.value("agent_protocol")
                .toString(QStringLiteral("native"))
                .toLower();
        if (m_memoryPolicy.agent.protocol != QStringLiteral("json_envelope")) {
            m_memoryPolicy.agent.protocol = QStringLiteral("native");
        }
        m_memoryPolicy.agent.ownerCrossChannelPrivate =
            memoryObj.value("owner_cross_channel_private").toBool(false);
        m_memoryPolicy.agent.timeoutMs =
            qBound(1000, memoryObj.value("agent_timeout_ms").toInt(6000), 15000);
        m_memoryPolicy.agent.maxRounds =
            qBound(1, memoryObj.value("agent_max_rounds").toInt(2), 4);
        m_memoryPolicy.agent.maxResults =
            qBound(1, memoryObj.value("agent_max_results").toInt(8), 20);

        const QJsonObject retrievalObj = memoryObj.value("retrieval").toObject();
        m_memoryPolicy.retrieval.indexEnabled =
            retrievalObj.value("index_enabled").toBool(true);
        m_memoryPolicy.retrieval.autoBackfill =
            retrievalObj.value("auto_backfill").toBool(false);

        m_memoryPolicy.retrieval.candidateLimit =
            qBound(10, retrievalObj.value("candidate_limit").toInt(40), 200);
        m_memoryPolicy.retrieval.rerankLimit =
            qBound(1, retrievalObj.value("rerank_limit").toInt(10), 40);
        m_memoryPolicy.retrieval.rerankEnabled =
            retrievalObj.value("rerank_enabled").toBool(true);
        m_memoryPolicy.retrieval.embeddingEnabled =
            retrievalObj.value("embedding_enabled").toBool(false);
        m_memoryPolicy.retrieval.embeddingProvider =
            retrievalObj.value("embedding_provider").toString();
        m_memoryPolicy.retrieval.embeddingEndpoint =
            retrievalObj.value("embedding_endpoint").toString();
        m_memoryPolicy.retrieval.embeddingApiKeyEnv =
            retrievalObj.value("embedding_api_key_env").toString(QStringLiteral("DASHSCOPE_API_KEY"));
        m_memoryPolicy.retrieval.embeddingModel =
            retrievalObj.value("embedding_model").toString();
        m_memoryPolicy.retrieval.embeddingDimension =
            qBound(0, retrievalObj.value("embedding_dimension").toInt(0), 8192);
        m_memoryPolicy.retrieval.rerankEndpoint =
            retrievalObj.value("rerank_endpoint").toString();
        m_memoryPolicy.retrieval.rerankModel =
            retrievalObj.value("rerank_model").toString(QStringLiteral("qwen3-rerank"));
        m_memoryPolicy.retrieval.embeddingApiKey = m_dashscopeApiKey;
        m_memoryPolicy.retrieval.dashscopeBaseUrl = m_dashscopeBaseUrl;
        QString dashScopeBase = m_dashscopeBaseUrl.trimmed();
        while (dashScopeBase.endsWith(QLatin1Char('/')))
            dashScopeBase.chop(1);
        if (!dashScopeBase.isEmpty()) {
            if (m_memoryPolicy.retrieval.embeddingEndpoint.isEmpty())
                m_memoryPolicy.retrieval.embeddingEndpoint =
                    dashScopeBase + QStringLiteral("/compatible-mode/v1/embeddings");
            if (m_memoryPolicy.retrieval.rerankEndpoint.isEmpty())
                m_memoryPolicy.retrieval.rerankEndpoint =
                    dashScopeBase + QStringLiteral("/api/v1/services/rerank/text-rerank/text-rerank");
        }

        m_memoryPolicy.policyVersion =
            memoryObj.value("privacy_policy_version").toString(QStringLiteral("r3"));
        if (m_memoryPolicy.policyVersion.isEmpty()) {
            m_memoryPolicy.policyVersion = QStringLiteral("r3");
        }

        const QJsonArray rules = memoryObj.value("privacy_rules").toArray();
        int index = 0;
        for (const QJsonValue &value : rules) {
            if (!value.isObject()) {
                continue;
            }
            const QJsonObject ruleObj = value.toObject();
            PrivacyRule rule;
            rule.type = ruleObj.value("type").toString().toLower();
            rule.value = ruleObj.value("value").toString();
            rule.action = ruleObj.value("action").toString(QStringLiteral("redact")).toLower();
            rule.id = ruleObj.value("id").toString(
                QStringLiteral("rule-%1").arg(index));
            ++index;

            if (rule.value.isEmpty()
                || (rule.type != QStringLiteral("exact")
                    && rule.type != QStringLiteral("keyword")
                    && rule.type != QStringLiteral("pattern"))
                || (rule.action != QStringLiteral("redact")
                    && rule.action != QStringLiteral("block"))) {
                qDebug() << "[ConfigManager]忽略无效隐私规则:" << rule.id;
                continue;
            }
            m_memoryPolicy.privacyRules.append(rule);
        }
    }
    else
    {
        qDebug()<<"[ConfigManger]:memory配置缺失，使用默认值";
    }
    if (m_summaryMemoryLength < 1) {
        m_summaryMemoryLength = 15;
    }
    setDebugFullLogsEnabled(m_debugFullLogs);

    // 时间管理（TD-037；缺省值与 TimeManager 构造默认值保持一致）
    m_nightStart = QTime(22, 0);
    m_nightEnd = QTime(7, 0);
    m_blushLasting = 30;
    m_emotionLasting = 15;
    m_distanceLasting = 15;
    m_bubbleLasting = 15;
    if (rootObj.contains("time") && rootObj["time"].isObject()) {
        QJsonObject timeObj = rootObj["time"].toObject();
        const QTime nightStart = QTime::fromString(
            timeObj.value("night_start").toString("22:00"), "HH:mm");
        const QTime nightEnd = QTime::fromString(
            timeObj.value("night_end").toString("07:00"), "HH:mm");
        if (nightStart.isValid()) {
            m_nightStart = nightStart;
        }
        if (nightEnd.isValid()) {
            m_nightEnd = nightEnd;
        }
        m_blushLasting = qBound(1, timeObj.value("blush_lasting").toInt(30), 3600);
        m_emotionLasting = qBound(1, timeObj.value("emotion_lasting").toInt(15), 3600);
        m_distanceLasting = qBound(1, timeObj.value("distance_lasting").toInt(15), 3600);
        m_bubbleLasting = qBound(1, timeObj.value("bubble_lasting").toInt(15), 3600);
    }
    // QQ 协议端（OneBot WS）
    m_qqEnabled = false;
    m_qqWsUrl = QStringLiteral("ws://127.0.0.1:3001");
    m_qqAccessToken.clear();
    m_qqReply = QQReplyPolicy{};
    m_qqGroupMemory = QQGroupMemoryConfig{};
    if (rootObj.contains("qq") && rootObj["qq"].isObject()) {
        QJsonObject qqObj = rootObj["qq"].toObject();
        m_qqEnabled = qqObj.value("enabled").toBool(false);
        m_qqWsUrl = qqObj.value("ws_url").toString(QStringLiteral("ws://127.0.0.1:3001"));
        m_qqAccessToken = qqObj.value("access_token").toString();

        if (qqObj.contains("reply") && qqObj.value("reply").isObject()) {
            const QJsonObject replyObj = qqObj.value("reply").toObject();
            m_qqReply.privateMode = replyObj.value("private").toString(m_qqReply.privateMode);
            m_qqReply.groupMode = replyObj.value("group").toString(m_qqReply.groupMode);
            m_qqReply.masterAnyGroup = replyObj.value("master_any_group").toBool(false);
            m_qqReply.privateAllow = readIdArray(replyObj.value("private_allow").toArray());
            m_qqReply.groupAllow = readIdArray(replyObj.value("group_allow").toArray());
            m_qqReply.restrictEmptyGroupList = replyObj.value("restrict_empty_group_list").toBool(false);
            if (replyObj.value("private_memory_allow").isArray())
                m_qqReply.privateMemoryAllow = readIdArray(replyObj.value("private_memory_allow").toArray());
        }

        m_qqGroupMemory.enabled = qqObj.value("group_memory_enabled").toBool(false);
        m_qqGroupMemory.groupAllow =
            readIdArray(qqObj.value("group_memory_allow").toArray());
        m_qqGroupMemory.membershipRefreshMinutes =
            qBound(0, qqObj.value("membership_refresh_minutes").toInt(30), 1440);
        m_qqGroupMemory.membershipMaxAgeMinutes =
            qBound(1, qqObj.value("membership_max_age_minutes").toInt(1440), 10080);

        const QJsonObject modes = qqObj.value("group_memory_mode").toObject();
        for (auto it = modes.constBegin(); it != modes.constEnd(); ++it) {
            bool ok = false;
            const QQGroupMemoryMode mode =
                qqGroupMemoryModeFromString(it.value().toString(), &ok);
            if (!ok) {
                qDebug() << "[ConfigManager]忽略无效群记忆模式:" << it.key()
                         << it.value().toString();
                continue;
            }
            m_qqGroupMemory.modeByGroup.insert(it.key(), mode);
        }

        const QJsonObject senderAllow =
            qqObj.value("group_sender_allowlist").toObject();
        for (auto it = senderAllow.constBegin(); it != senderAllow.constEnd(); ++it) {
            if (!it.value().isArray()) {
                continue;
            }
            m_qqGroupMemory.senderAllowByGroup.insert(
                it.key(), readIdArray(it.value().toArray()));
        }
    }

    // Missing fields are interpreted consistently on startup and reload.
    {
        QJsonObject ttsObj = rootObj["tts"].toObject();
        m_ttsMode = ttsObj.value("mode").toString("api");
        m_ttsReferenceDirectory = ttsObj.value("reference_audio_dir").toString().trimmed();
        m_gptWeightsPath = ttsObj.value("gpt_weights_path").toString("");
        m_sovitsWeightsPath = ttsObj.value("sovits_weights_path").toString("");
        m_gptSovitsRootPath = ttsObj.value("gpt_sovits_root_path").toString("");
        m_pythonPath = ttsObj.value("python_path").toString("");
    }

    qDebug() << "[ConfigManager] 配置成功自本地加载:" << m_configFilePath;
    return true;

}

QJsonObject ConfigManager::effectiveSettings() const
{
    QJsonObject apiObj;
    apiObj.insert("deepseek_api_key", m_apiKey);
    apiObj.insert("dashscope_api_key", m_dashscopeApiKey);
    apiObj.insert("dashscope_base_url", m_dashscopeBaseUrl);
    apiObj.insert("vision_enabled",m_visionEnabled);
    apiObj.insert("vision_model",m_visionModel);
    apiObj.insert("gpt_sovits_url", m_ttsUrl);

    QJsonObject memoryObj;
    memoryObj.insert("short_term_length", m_shortMemoryLength);
    memoryObj.insert("summary_length", m_summaryMemoryLength);
    memoryObj.insert("short_context_enabled", m_memoryPolicy.shortContextEnabled);
    memoryObj.insert("long_term_memory_enabled", m_memoryPolicy.longTermMemoryEnabled);
    memoryObj.insert("debug_full_logs", m_debugFullLogs);
    memoryObj.insert("qq_group_idle_minutes", m_memoryPolicy.interaction.groupIdleMinutes);
    memoryObj.insert("qq_group_batch_size", m_memoryPolicy.interaction.groupBatchSize);
    memoryObj.insert("interaction_gap_seconds", m_memoryPolicy.interaction.gapSeconds);
    memoryObj.insert("interaction_max_events", m_memoryPolicy.interaction.maxEvents);
    memoryObj.insert("interaction_max_minutes", m_memoryPolicy.interaction.maxMinutes);
    QJsonObject recentContextObj;
    recentContextObj.insert("enabled", m_memoryPolicy.recentContext.enabled);
    recentContextObj.insert("max_age_minutes", m_memoryPolicy.recentContext.maxAgeMinutes);
    recentContextObj.insert("candidate_limit_per_group",
                            m_memoryPolicy.recentContext.candidateLimitPerGroup);
    recentContextObj.insert("max_owner_groups", m_memoryPolicy.recentContext.maxOwnerGroups);
    recentContextObj.insert("targeted_item_limit",
                            m_memoryPolicy.recentContext.targetedItemLimit);
    recentContextObj.insert("targeted_char_budget",
                            m_memoryPolicy.recentContext.targetedCharBudget);
    recentContextObj.insert("overview_item_limit",
                            m_memoryPolicy.recentContext.overviewItemLimit);
    recentContextObj.insert("overview_char_budget",
                            m_memoryPolicy.recentContext.overviewCharBudget);
    recentContextObj.insert("hot_window_items",
                            m_memoryPolicy.recentContext.hotWindowItems);
    recentContextObj.insert("warm_line_max_chars",
                            m_memoryPolicy.recentContext.warmLineMaxChars);
    memoryObj.insert("recent_group_context", recentContextObj);
    QJsonObject retrievalObj;
    retrievalObj.insert("index_enabled", m_memoryPolicy.retrieval.indexEnabled);
    retrievalObj.insert("auto_backfill", m_memoryPolicy.retrieval.autoBackfill);
    retrievalObj.insert("candidate_limit", m_memoryPolicy.retrieval.candidateLimit);
    retrievalObj.insert("rerank_limit", m_memoryPolicy.retrieval.rerankLimit);
    retrievalObj.insert("rerank_enabled", m_memoryPolicy.retrieval.rerankEnabled);
    retrievalObj.insert("embedding_enabled", m_memoryPolicy.retrieval.embeddingEnabled);
    retrievalObj.insert("embedding_provider", m_memoryPolicy.retrieval.embeddingProvider);
    retrievalObj.insert("embedding_endpoint", m_memoryPolicy.retrieval.embeddingEndpoint);
    retrievalObj.insert("embedding_api_key_env", m_memoryPolicy.retrieval.embeddingApiKeyEnv);
    retrievalObj.insert("embedding_model", m_memoryPolicy.retrieval.embeddingModel);
    retrievalObj.insert("embedding_dimension", m_memoryPolicy.retrieval.embeddingDimension);
    retrievalObj.insert("rerank_endpoint", m_memoryPolicy.retrieval.rerankEndpoint);
    retrievalObj.insert("rerank_model", m_memoryPolicy.retrieval.rerankModel);
    memoryObj.insert("retrieval", retrievalObj);
    memoryObj.insert("agent_enabled", m_memoryPolicy.agent.enabled);
    memoryObj.insert("agent_protocol", m_memoryPolicy.agent.protocol);
    memoryObj.insert("owner_cross_channel_private",
                     m_memoryPolicy.agent.ownerCrossChannelPrivate);
    memoryObj.insert("agent_timeout_ms", m_memoryPolicy.agent.timeoutMs);
    memoryObj.insert("agent_max_rounds", m_memoryPolicy.agent.maxRounds);
    memoryObj.insert("agent_max_results", m_memoryPolicy.agent.maxResults);
    memoryObj.insert("privacy_policy_version", m_memoryPolicy.policyVersion);
    QJsonArray privacyRules;
    for (const PrivacyRule &rule : m_memoryPolicy.privacyRules) {
        QJsonObject ruleObj;
        ruleObj.insert("id", rule.id);
        ruleObj.insert("type", rule.type);
        ruleObj.insert("value", rule.value);
        ruleObj.insert("action", rule.action);
        privacyRules.append(ruleObj);
    }
    memoryObj.insert("privacy_rules", privacyRules);

    QJsonObject timeObj;
    timeObj.insert("night_start", m_nightStart.toString("HH:mm"));
    timeObj.insert("night_end", m_nightEnd.toString("HH:mm"));
    timeObj.insert("blush_lasting", m_blushLasting);
    timeObj.insert("emotion_lasting", m_emotionLasting);
    timeObj.insert("distance_lasting", m_distanceLasting);
    timeObj.insert("bubble_lasting", m_bubbleLasting);

    QJsonObject qqObj;
    qqObj.insert("enabled", m_qqEnabled);
    qqObj.insert("ws_url", m_qqWsUrl);
    qqObj.insert("access_token", m_qqAccessToken);

    QJsonObject replyObj;
    replyObj.insert("private", m_qqReply.privateMode);
    replyObj.insert("group", m_qqReply.groupMode);
    replyObj.insert("master_any_group", m_qqReply.masterAnyGroup);
    QJsonArray privateAllow;
    for (qlonglong id : m_qqReply.privateAllow) {
        privateAllow.append(static_cast<double>(id));
    }
    QJsonArray groupAllow;
    for (qlonglong id : m_qqReply.groupAllow) {
        groupAllow.append(static_cast<double>(id));
    }
    replyObj.insert("private_allow", privateAllow);
    replyObj.insert("group_allow", groupAllow);
    replyObj.insert("restrict_empty_group_list", m_qqReply.restrictEmptyGroupList);
    if (m_qqReply.privateMemoryAllow) {
        QJsonArray accounts;
        for (const auto id : *m_qqReply.privateMemoryAllow) accounts.append(QString::number(id));
        replyObj.insert("private_memory_allow", accounts);
    }
    qqObj.insert("reply", replyObj);

    qqObj.insert("group_memory_enabled", m_qqGroupMemory.enabled);
    QJsonArray groupMemoryAllow;
    for (qlonglong id : m_qqGroupMemory.groupAllow) {
        groupMemoryAllow.append(static_cast<double>(id));
    }
    qqObj.insert("group_memory_allow", groupMemoryAllow);
    qqObj.insert("membership_refresh_minutes",
                 m_qqGroupMemory.membershipRefreshMinutes);
    qqObj.insert("membership_max_age_minutes",
                 m_qqGroupMemory.membershipMaxAgeMinutes);

    QJsonObject groupModes;
    for (auto it = m_qqGroupMemory.modeByGroup.constBegin();
         it != m_qqGroupMemory.modeByGroup.constEnd(); ++it) {
        groupModes.insert(it.key(), qqGroupMemoryModeToString(it.value()));
    }
    qqObj.insert("group_memory_mode", groupModes);

    QJsonObject senderAllowMap;
    for (auto it = m_qqGroupMemory.senderAllowByGroup.constBegin();
         it != m_qqGroupMemory.senderAllowByGroup.constEnd(); ++it) {
        QJsonArray ids;
        for (qlonglong id : it.value()) {
            ids.append(static_cast<double>(id));
        }
        senderAllowMap.insert(it.key(), ids);
    }
    qqObj.insert("group_sender_allowlist", senderAllowMap);

    QJsonObject rootObj;
    rootObj.insert("logging", QJsonObject{{"directory",m_logDirectory},{"separate_runs",m_separateLogRuns},{"wake_observation",m_observeWake},{"private_trace",m_privateTrace},{"private_thinking",m_privateThinking},{"private_thinking_background",m_privateThinkingBackground}});
    rootObj.insert("conversation", QJsonObject{{"input_pause_ms",m_inputPauseMs}});
    rootObj.insert("api", apiObj);
    rootObj.insert("memory", memoryObj);
    rootObj.insert("time", timeObj);
    rootObj.insert("qq", qqObj);

    QJsonObject ttsObj;
    ttsObj.insert("mode", m_ttsMode);
    ttsObj.insert("reference_audio_dir", m_ttsReferenceDirectory);
    ttsObj.insert("gpt_weights_path", m_gptWeightsPath);
    ttsObj.insert("sovits_weights_path", m_sovitsWeightsPath);
    ttsObj.insert("gpt_sovits_root_path", m_gptSovitsRootPath);
    ttsObj.insert("python_path", m_pythonPath);
    rootObj.insert("tts", ttsObj);
    return rootObj;
}

bool ConfigManager::saveSetting()
{
    QJsonObject existing;
    QFile previous(m_configFilePath);
    if (previous.exists()) {
        if (!previous.open(QIODevice::ReadOnly)) return false;
        const auto document = QJsonDocument::fromJson(previous.readAll());
        previous.close();
        if (!document.isObject()) return false;
        existing = document.object();
    }

    const auto rootObj = effectiveSettings();
    for (auto section = rootObj.constBegin(); section != rootObj.constEnd(); ++section) {
        auto preserved = existing.value(section.key()).toObject();
        const auto values = section.value().toObject();
        for (auto value = values.constBegin(); value != values.constEnd(); ++value) {
            if (value.key() == "retrieval" || value.key() == "recent_group_context" || value.key() == "reply") {
                auto nested = preserved.value(value.key()).toObject();
                const auto updates = value.value().toObject();
                for (auto field = updates.constBegin(); field != updates.constEnd(); ++field)
                    nested.insert(field.key(), field.value());
                preserved.insert(value.key(), nested);
            } else {
                preserved.insert(value.key(), value.value());
            }
        }
        existing.insert(section.key(), preserved);
    }
    QString error;
    const bool saved = writeConfigDocument("setting.json", QJsonDocument(existing).toJson(), &error);
    if (!saved) qWarning() << "[ConfigManager] 配置保存失败:" << error;
    return saved;
}

bool ConfigManager::writeConfigDocument(const QString &name, const QByteArray &contents, QString *error)
{
    const auto fail = [error](const QString &message) {
        if (error) *error = message;
        return false;
    };
    if (name != "setting.json" && name != "identity.json" && name != "prompt.txt")
        return fail(QStringLiteral("未知配置文件"));
    if (name == "prompt.txt") {
        if (QString::fromUtf8(contents).trimmed().isEmpty())
            return fail(QStringLiteral("角色提示词不能为空"));
    } else {
        QJsonParseError parseError;
        const auto document = QJsonDocument::fromJson(contents, &parseError);
        if (!document.isObject())
            return fail(parseError.error == QJsonParseError::NoError
                        ? QStringLiteral("配置根节点必须为 JSON 对象") : parseError.errorString());
        const auto root = document.object();
        const QStringList sections = name == "setting.json"
            ? QStringList{"api", "memory", "time", "qq", "tts", "conversation"}
            : QStringList{"identity", "memory", "appearance", "proactive", "cognition"};
        for (const auto &section : sections) {
            if (root.contains(section) && !root.value(section).isObject())
                return fail(QStringLiteral("%1 必须为 JSON 对象").arg(section));
        }
        const auto checkType = [&](const QString &section, const QString &key, QJsonValue::Type type) {
            const auto value = root.value(section).toObject().value(key);
            return value.isUndefined() || value.type() == type;
        };
        if (name == "setting.json") {
            const auto pause = root["conversation"].toObject().value("input_pause_ms");
            if (!pause.isUndefined() && (!pause.isDouble() || pause.toInt(-1)<0 || pause.toInt()>6000))
                return fail(QStringLiteral("连续输入等待须为 0 至 6000 毫秒的整数"));
            if ((root.contains("logging") && !root["logging"].isObject())
                || !checkType("logging","directory",QJsonValue::String)
                || !checkType("logging","separate_runs",QJsonValue::Bool)
                || !checkType("logging","private_trace",QJsonValue::Bool)
                || !checkType("logging","private_thinking",QJsonValue::Bool)
                || !checkType("logging","private_thinking_background",QJsonValue::Bool)
                || !checkType("logging","wake_observation",QJsonValue::Bool)
                || !checkType("memory","debug_full_logs",QJsonValue::Bool))
                return fail(QStringLiteral("日志设置格式无效"));
            const auto logging = root["logging"].toObject();
            const auto directory = logging["directory"].toString().trimmed();
            if (directory != m_logDirectory || logging["separate_runs"].toBool(true)!=m_separateLogRuns) {
                const QDir target(QDir(getAppDataPath()).absoluteFilePath(directory.isEmpty() ? "logs" : directory));
                QTemporaryFile probe(target.filePath(".mako-log-XXXXXX"));
                if (!target.mkpath(".") || !probe.open())
                    return fail(QStringLiteral("无法写入日志目录：") + target.path());
            }
            if (!checkType("memory", "retrieval", QJsonValue::Object)
                || !checkType("memory", "recent_group_context", QJsonValue::Object)
                || !checkType("memory", "privacy_rules", QJsonValue::Array)
                || !checkType("qq", "reply", QJsonValue::Object)
                || !checkType("qq", "group_memory_mode", QJsonValue::Object)
                || !checkType("qq", "group_sender_allowlist", QJsonValue::Object))
                return fail(QStringLiteral("请检查记忆与 QQ 嵌套字段的对象或数组类型"));
        } else if (!checkType("identity", "self", QJsonValue::Object)
                   || !checkType("identity", "master", QJsonValue::Object)
                   || !checkType("memory", "blind_zones", QJsonValue::Array)
                   || !checkType("proactive", "targets", QJsonValue::Array)
                   || !checkType("cognition", "thought_sessions", QJsonValue::Object)
                   || ([&] {
                        const auto value=root["cognition"].toObject()["thought_sessions"].toObject().value("enabled");
                        return !value.isUndefined() && !value.isBool();
                   })()
                   || !checkType("cognition", "semantic_verifier", QJsonValue::Object)) {
            return fail(QStringLiteral("请检查身份、盲区和主动活动字段的对象或数组类型"));
        }
    }

    QSaveFile file(QDir(m_configDirPath).filePath(name));
    if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size() || !file.commit())
        return fail(file.errorString());
    if (name == "setting.json") return loadSetting();
    if (name == "identity.json") reloadIdentity();
    return true;
}

void ConfigManager::initAppDataPath()
{
    QDir appDir(QCoreApplication::applicationDirPath());
    m_configDirPath=appDir.filePath("app_data/config");
    m_configFilePath=QDir(m_configDirPath).filePath("setting.json");

    if(!QDir().mkpath(m_configDirPath)){
        qDebug() << "[ConfigManager] 无法创建配置目录:" << m_configDirPath;
    }
    else{
        qDebug()<<"[ConfigManager]目录已存在，无需重复创建:"<<m_configDirPath;
    }
}

QString ConfigManager::getApiKey() const
{
    return m_apiKey;
}

void ConfigManager::setApiKey(const QString &apiKey)
{
    m_apiKey=apiKey;
}

QString ConfigManager::getDashScopeApiKey() const
{
    return m_dashscopeApiKey;
}

void ConfigManager::setDashScopeApiKey(const QString &apiKey)
{
    m_dashscopeApiKey = apiKey;
}

QString ConfigManager::getDashScopeBaseUrl() const
{
    return m_dashscopeBaseUrl;
}

void ConfigManager::setDashScopeBaseUrl(const QString &baseUrl)
{
    m_dashscopeBaseUrl = baseUrl;
}

QString ConfigManager::getTTSUrl() const
{
    return m_ttsUrl;
}

void ConfigManager::setTTSUrl(const QString &ttsUrl)
{
    m_ttsUrl=ttsUrl;
}

QString ConfigManager::getTTSMode() const
{
    return m_ttsMode;
}

void ConfigManager::setTTSMode(const QString &mode)
{
    m_ttsMode=mode;
}

QString ConfigManager::defaultTTSReferenceDirectory() const
{
    return QDir(getAppDataPath()).filePath("reference_audio");
}

QString ConfigManager::ttsReferenceDirectory() const
{
    if (m_ttsReferenceDirectory.isEmpty()) return defaultTTSReferenceDirectory();
    return QDir(getAppDataPath()).absoluteFilePath(m_ttsReferenceDirectory);
}

QString ConfigManager::getGPTWeightsPath() const
{
    return m_gptWeightsPath;
}

void ConfigManager::setGPTWeightsPath(const QString &path)
{
    m_gptWeightsPath=path;
}

QString ConfigManager::getSoVITSWeightsPath() const
{
    return m_sovitsWeightsPath;
}

void ConfigManager::setSoVITSWeightsPath(const QString &path)
{
    m_sovitsWeightsPath=path;
}

QString ConfigManager::getGPTSovitsRootPath() const
{
    return m_gptSovitsRootPath;
}

QString ConfigManager::getPythonPath() const
{
    return m_pythonPath;
}

void ConfigManager::setPythonPath(const QString &path)
{
    m_pythonPath=path;
}

void ConfigManager::setGPTSovitsRootPath(const QString &path)
{
    m_gptSovitsRootPath=path;
}

int ConfigManager::getShortMemoryLength()
{
    return m_shortMemoryLength;
}

void ConfigManager::setShortMemoryLength(const int length)
{
    m_shortMemoryLength=length;
}

int ConfigManager::getSummaryMemoryLength() const
{
    return m_summaryMemoryLength;
}

void ConfigManager::setSummaryMemoryLength(int length)
{
    m_summaryMemoryLength = qBound(1, length, 999);
}

bool ConfigManager::getDebugFullLogs() const
{
    return m_debugFullLogs;
}

QTime ConfigManager::getNightStartTime() const
{
    return m_nightStart;
}

void ConfigManager::setNightStartTime(const QTime &time)
{
    if (time.isValid()) {
        m_nightStart = time;
    }
}

QTime ConfigManager::getNightEndTime() const
{
    return m_nightEnd;
}

void ConfigManager::setNightEndTime(const QTime &time)
{
    if (time.isValid()) {
        m_nightEnd = time;
    }
}

int ConfigManager::getBlushLasting() const
{
    return m_blushLasting;
}

void ConfigManager::setBlushLasting(int seconds)
{
    m_blushLasting = qBound(1, seconds, 3600);
}

int ConfigManager::getEmotionLasting() const
{
    return m_emotionLasting;
}

void ConfigManager::setEmotionLasting(int seconds)
{
    m_emotionLasting = qBound(1, seconds, 3600);
}

int ConfigManager::getDistanceLasting() const
{
    return m_distanceLasting;
}

void ConfigManager::setDistanceLasting(int seconds)
{
    m_distanceLasting = qBound(1, seconds, 3600);
}

int ConfigManager::getBubbleLasting() const
{
    return m_bubbleLasting;
}

void ConfigManager::setBubbleLasting(int seconds)
{
    m_bubbleLasting = qBound(1, seconds, 3600);
}

QString ConfigManager::getConfigDirPath() const
{
    return m_configDirPath;
}

QString ConfigManager::getConfigFilePath() const
{
    return m_configFilePath;
}

QString ConfigManager::getAppDataPath() const
{
    QDir appPath(m_configDirPath);
    appPath.cdUp();
    return appPath.absolutePath();
}

QString ConfigManager::logDirectory() const
{
    return QDir(getAppDataPath()).absoluteFilePath(m_logDirectory.isEmpty() ? QStringLiteral("logs") : m_logDirectory);
}

QString ConfigManager::getMemoryPath() const
{
    return getAppDataPath()+"/memory/QianDaoMoZi_memory.db";
}

ConfigManager::ConfigManager() {
    initAppDataPath();
    loadSetting();
}

// ===== 多渠道扩展配置（identity.json，Phase 0 只读解析）=====

// 懒加载 identity.json：缺失或损坏时使用默认值并提示（不自动创建，由用户手动配置）
void ConfigManager::ensureIdentityLoaded() const
{
    if (m_identityLoaded) {
        return;
    }
    m_identityLoaded = true;

    const QString identityPath = m_configDirPath + "/identity.json";
    QFile file(identityPath);
    if (!file.exists()) {
        qDebug() << "[ConfigManager]identity.json 不存在，使用默认配置（QQ 渠道接入前请手动创建）:" << identityPath;
        return;
    }
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qDebug() << "[ConfigManager]identity.json 打开失败，使用默认配置";
        return;
    }
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    file.close();
    if (parseError.error != QJsonParseError::NoError) {
        qDebug() << "[ConfigManager]identity.json 解析失败:" << parseError.errorString();
        return;
    }

    QJsonObject rootObj = doc.object();

    // 身份绑定（按 uin 绑定，与昵称无关）
    QJsonObject identityObj = rootObj.value("identity").toObject();
    for (const QJsonValue &v : identityObj.value("self").toObject().value("qq").toArray()) {
        m_selfQQ.append(v.toString());
    }
    for (const QJsonValue &v : identityObj.value("master").toObject().value("qq").toArray()) {
        m_masterQQ.append(v.toString());
    }

    // 记忆盲区
    for (const QJsonValue &v : rootObj.value("memory").toObject().value("blind_zones").toArray()) {
        QJsonObject z = v.toObject();
        BlindZone zone;
        zone.channel = z.value("channel").toString();
        zone.sessionId = z.value("session_id").toString();
        if (!zone.channel.isEmpty() && !zone.sessionId.isEmpty()) {
            m_blindZones.append(zone);
        }
    }

    // 立绘跟随开关（D1 决策）
    m_followExternalMood = rootObj.value("appearance").toObject().value("follow_external_mood").toBool(true);

    // 主动对话配置（Phase 0 只解析不调度）
    QJsonObject proObj = rootObj.value("proactive").toObject();
    m_proactive.enabled = proObj.value("enabled").toBool(false);
    m_proactive.privateWriting = proObj.value("private_writing").toBool(false);
    m_proactive.dailyLimit = proObj.value("daily_limit").toInt(3);
    m_proactive.cooldownSeconds = proObj.value("cooldown_seconds").toInt(900);
    m_proactive.idleSeconds = proObj.value("idle_seconds").toInt(1800);
    // 执行端约束：缺省值即默认行为；越界值在这里夹紧，运行期不再二次判断。
    m_proactive.contactDailyLimit =
        qBound(0, proObj.value("contact_daily_limit").toInt(3), 99);
    m_proactive.concernDefaultCheckMinutes =
        qBound(0, proObj.value("concern_default_check_minutes").toInt(720), 10080);
    m_proactive.concernRetentionDays =
        qBound(1, proObj.value("concern_retention_days").toInt(14), 365);
    // 语义核验（切片 C）：缺省开启核验；预算在这里夹紧，运行期不再二次判断。
    {
        const QJsonObject cognitionObj = rootObj.value("cognition").toObject();
        m_thoughtSessions = cognitionObj["thought_sessions"].toObject()["enabled"].toBool(false);
        const QJsonObject verifierObj = cognitionObj.value("semantic_verifier").toObject();
        m_semanticVerifier.enabled = verifierObj.value("enabled").toBool(true);
        m_semanticVerifier.maxVerifierCalls =
            qBound(0, verifierObj.value("max_verifier_calls").toInt(1), 4);
        // R12-0 回顾失败退避：数组元素 30..86400 秒、最多 5 个；max_review_failures 1..10。
        // 非法/缺失时沿用默认 [120,300,900] 与 4（三次退避后第 4 次 suspended），不改 schema、不做配置迁移。
        m_proactive.reviewBackoffSeconds = {120, 300, 900};
        if (const auto backoff = cognitionObj.value("review_backoff_seconds");
            backoff.isArray()) {
            QList<int> parsed;
            for (const auto &value : backoff.toArray()) {
                const int seconds = value.toInt(0);
                if (seconds <= 0) continue;
                parsed.append(qBound(30, seconds, 86400));
                if (parsed.size() >= 5) break;
            }
            if (!parsed.isEmpty()) m_proactive.reviewBackoffSeconds = parsed;
        }
        m_proactive.maxReviewFailures =
            qBound(1, cognitionObj.value("max_review_failures").toInt(4), 10);

        // R12-1a：OpenWake 调度配置。缺省 enabled=false / allow_contact=false（安全默认：
        // 不开启就不创建任何内部唤醒）。各字段在这里夹紧；min/default/max 之间再做一次
        // 一致性归一，避免非法配置把"默认间隔"落在 [min,max] 之外。
        {
            const QJsonObject openWakeObj = cognitionObj.value("open_wake").toObject();
            OpenWakeConfig openWake;
            openWake.enabled = openWakeObj.value("enabled").toBool(false);
            openWake.allowContact = openWakeObj.value("allow_contact").toBool(false);
            openWake.initialDelaySeconds =
                qBound(OpenWakeConfig::minDelaySeconds, openWakeObj.value("initial_delay_seconds").toInt(openWake.initialDelaySeconds), OpenWakeConfig::maxDelaySeconds);
            // 默认最小间隔 300 秒：模型仍可在协议 5..1440 分钟内提议，提交边界再按
            // [min,max] 夹紧（夹紧不是失败）；缺省时也用同一套 effective 规则。
            int minInterval =
                qBound(OpenWakeConfig::minFollowupSeconds, openWakeObj.value("min_interval_seconds").toInt(openWake.minIntervalSeconds), OpenWakeConfig::maxDelaySeconds);
            int maxInterval =
                qBound(OpenWakeConfig::minFollowupSeconds, openWakeObj.value("max_interval_seconds").toInt(openWake.maxIntervalSeconds), OpenWakeConfig::maxDelaySeconds);
            if (maxInterval < minInterval) maxInterval = minInterval;
            const int defaultInterval = qBound(
                minInterval,
                openWakeObj.value("default_interval_seconds").toInt(openWake.defaultIntervalSeconds),
                maxInterval);
            openWake.minIntervalSeconds = minInterval;
            openWake.maxIntervalSeconds = maxInterval;
            openWake.defaultIntervalSeconds = defaultInterval;
            openWake.maxNonOpenJobsWhenDue =
                qBound(0, openWakeObj.value("max_non_open_jobs_when_due").toInt(3), 20);
            openWake.maxModelStepsPerWake =
                qBound(1, openWakeObj.value("max_model_steps_per_wake").toInt(3), 8);
            openWake.maxPerDay = qBound(0, openWakeObj.value("max_per_day").toInt(openWake.maxPerDay), OpenWakeConfig::maxDailyLimit);
            openWake.sharedBudgetPercent =
                qBound(1, openWakeObj.value("shared_budget_percent").toInt(30), 100);
            m_openWake = openWake;
        }
        // R12-1a：快照提示词字节预算。本片只解析/保存，接线由下一 agent 完成。
        m_snapshotBudgetBytes =
            qBound(2048, cognitionObj.value("snapshot_budget_bytes").toInt(4096), 8192);
        // R12-C4：统一认知投影已完成跨入口接入；保留显式开关用于既有部署兼容与回滚。
        m_contextActualEnabled =
            cognitionObj.value("context_actual_enabled").toBool(false);
    }
    QJsonObject quietObj = proObj.value("quiet_hours").toObject();
    m_proactive.quietStart = quietObj.value("start").toString("23:00");
    m_proactive.quietEnd = quietObj.value("end").toString("08:00");
    for (const QJsonValue &v : proObj.value("targets").toArray()) {
        QJsonObject t = v.toObject();
        m_proactive.targets.append(qMakePair(t.value("channel").toString(Channel::kPet),
                                             t.value("session_id").toString(Channel::kDefaultSession)));
    }
    qDebug() << "[ConfigManager]identity.json 加载完成: self" << m_selfQQ.size()
             << "个 / master" << m_masterQQ.size() << "个 / 盲区" << m_blindZones.size() << "个";
}

QStringList ConfigManager::getSelfQQAccounts()
{
    ensureIdentityLoaded();
    return m_selfQQ;
}

QStringList ConfigManager::getMasterQQAccounts()
{
    ensureIdentityLoaded();
    return m_masterQQ;
}

bool ConfigManager::isMasterQQ(const QString &uin)
{
    ensureIdentityLoaded();
    return m_masterQQ.contains(uin);
}

bool ConfigManager::isBlindZone(const QString &channel, const QString &sessionId)
{
    ensureIdentityLoaded();
    for (const BlindZone &z : m_blindZones) {
        if (z.channel == channel && z.sessionId == sessionId) {
            return true;
        }
    }
    return false;
}

bool ConfigManager::getFollowExternalMood()
{
    ensureIdentityLoaded();
    return m_followExternalMood;
}

ProactiveConfig ConfigManager::getProactiveConfig()
{
    ensureIdentityLoaded();
    return m_proactive;
}

SemanticVerifierConfig ConfigManager::getSemanticVerifierConfig()
{
    ensureIdentityLoaded();
    return m_semanticVerifier;
}

OpenWakeConfig ConfigManager::getOpenWakeConfig() const
{
    ensureIdentityLoaded();
    return m_openWake;
}

bool ConfigManager::openWakeAllowContact() const
{
    // R12-2a：只读确认 allow_contact；与 enabled 解耦（enabled 控制是否创建唤醒，
    // allow_contact 控制 OpenWake 能否产生 contact 提案）。缺省 false 是安全默认。
    ensureIdentityLoaded();
    return m_openWake.allowContact;
}

int ConfigManager::getSnapshotBudgetBytes() const
{
    ensureIdentityLoaded();
    return m_snapshotBudgetBytes;
}

bool ConfigManager::contextActualEnabled() const
{
    ensureIdentityLoaded();
    return m_contextActualEnabled;
}

QQConfig ConfigManager::getQQConfig() const
{
    QQConfig config;
    config.enabled = m_qqEnabled;
    config.wsUrl = m_qqWsUrl;
    config.accessToken = m_qqAccessToken;
    config.reply = m_qqReply;
    config.groupMemory = m_qqGroupMemory;
    return config;
}

MemoryPolicyConfig ConfigManager::getMemoryPolicyConfig() const
{
    return m_memoryPolicy;
}

QQGroupMemoryConfig ConfigManager::getQQGroupMemoryConfig() const
{
    return m_qqGroupMemory;
}

void ConfigManager::reloadIdentity()
{
    ++m_settingsRevision;
    m_identityLoaded = false;
    m_selfQQ.clear();
    m_masterQQ.clear();
    m_blindZones.clear();
    m_followExternalMood = true;
    m_proactive = ProactiveConfig();
    m_semanticVerifier = SemanticVerifierConfig();
    m_thoughtSessions = false;
    m_openWake = OpenWakeConfig();
    m_snapshotBudgetBytes = 4096;
    ensureIdentityLoaded();
}

void ConfigManager::loadIdentityConfig()
{
    ensureIdentityLoaded();
}
