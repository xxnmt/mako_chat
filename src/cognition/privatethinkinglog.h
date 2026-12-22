#pragma once

// 私人可读思考日志（只读旁路，零侵入业务链路）：
//   * 存放于 <log_dir>/private_thinking/，仅限本机私人查阅；
//   * 独立开关控制（logging.private_thinking + 可选后台子开关 logging.private_thinking_background），
//     不依赖 WakeObservation/private_trace，关闭时仅做一次原子布尔判断（零开销）；
//   * 请求/响应按 call_id 配对后合并为单张 Markdown 阅读卡片异步落盘，绝不阻塞网络或主线程；
//   * 剥离固定人设与协议模板，保留动态上下文于 <details> 折叠块，完整保留 DeepSeek 思考过程，
//     并将 JSON 正式输出排版为易读中文；
//   * 仍对已知 API Key / Token / Bearer / 图片 Base64 做基础脱敏，防止凭据与大段乱码污染阅读。

#include <QByteArray>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace PrivateThinkingLog {

struct CallMeta {
    QString entry;        // reply / expression / review / verifier / cognition / extract / interaction
    QString trigger;      // 面向阅读者的触发者说明，如 "用户（欧尼酱） · QQ私聊" / "OpenWake（wake/196 v1）"
    QString inputSummary; // 可选：已提取的明确输入提示（例如前台用户原话）
    QString channel;      // 可选：渠道标识
    QString traceId;      // 可选：如 wake:196:1 / concern:1273:3
    int round = 0;        // 工具多轮回查序号（>0 时标明轮次）
    bool background = false; // true = 后台任务（interaction / cognition / extract / verifier）
};

namespace detail {

constexpr int kQueueCapacity = 128;
constexpr int kMaxPendingCalls = 64;
constexpr qint64 kMaxFileBytes = 20LL * 1024LL * 1024LL; // 20 MB 自动切分 _partN.md

inline std::atomic_bool enabledFlag{false};
inline std::atomic_bool backgroundFlag{false};

inline QString sanitizeText(QString text, const QStringList &secrets)
{
    if (text.isEmpty()) return text;
    for (const auto &secret : secrets) {
        if (!secret.isEmpty())
            text.replace(secret, QStringLiteral("[已脱敏凭据]"));
    }
    static const QRegularExpression secretRx(
        R"rx((?i)(?:bearer\s+|(?:api[_-]?key|access[_-]?token|authorization|token)["']?\s*[:=]\s*["']?(?:bearer\s+)?)[^\s"&,;']{6,}|\bsk-[a-z0-9_-]{8,})rx");
    text.replace(secretRx, QStringLiteral("[已脱敏凭据]"));
    static const QRegularExpression dataUriRx(
        R"rx(data:[^,\s"']*;base64,[A-Za-z0-9+/=]{24,})rx",
        QRegularExpression::CaseInsensitiveOption);
    text.replace(dataUriRx, QStringLiteral("[图片/媒体数据已省略]"));
    return text;
}

inline QString compactSnippet(QString text, int maxChars = 240)
{
    text = text.trimmed();
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    if (maxChars > 0 && text.size() > maxChars)
        return text.left(maxChars) + QStringLiteral("…");
    return text;
}

inline QString singleLine(QString text, int maxChars = 240)
{
    text.replace(QStringLiteral("\r\n"), QStringLiteral(" "));
    text.replace(QLatin1Char('\n'), QLatin1Char(' '));
    text = text.simplified();
    if (maxChars > 0 && text.size() > maxChars)
        return text.left(maxChars) + QStringLiteral("…");
    return text;
}

inline QString blockquote(const QString &text)
{
    if (text.trimmed().isEmpty()) return QStringLiteral("> （空）");
    QString normalized = text;
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    const QStringList lines = normalized.split(QLatin1Char('\n'));
    QStringList quoted;
    quoted.reserve(lines.size());
    for (const QString &line : lines) {
        if (line.trimmed().isEmpty())
            quoted.append(QStringLiteral(">"));
        else
            quoted.append(QStringLiteral("> ") + line);
    }
    return quoted.join(QLatin1Char('\n'));
}

inline QString messageContentText(const QJsonValue &contentVal)
{
    if (contentVal.isString()) return contentVal.toString();
    if (contentVal.isArray()) {
        QStringList parts;
        for (const auto &item : contentVal.toArray()) {
            const auto obj = item.toObject();
            const auto type = obj.value(QStringLiteral("type")).toString();
            if (type == QStringLiteral("text")) {
                const auto t = obj.value(QStringLiteral("text")).toString().trimmed();
                if (!t.isEmpty()) parts.append(t);
            } else if (type == QStringLiteral("image_url")) {
                parts.append(QStringLiteral("[图片]"));
            } else if (!type.isEmpty()) {
                parts.append(QStringLiteral("[%1]").arg(type));
            }
        }
        return parts.join(QLatin1Char('\n'));
    }
    return {};
}

inline QString decodeAssistantReplyText(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return {};
    if (trimmed.startsWith(QLatin1Char('{'))) {
        QJsonParseError err;
        const auto doc = QJsonDocument::fromJson(trimmed.toUtf8(), &err);
        if (err.error == QJsonParseError::NoError && doc.isObject()) {
            const auto obj = doc.object();
            const auto sentences = obj.value(QStringLiteral("sentences")).toArray();
            if (!sentences.isEmpty()) {
                QStringList lines;
                for (const auto &v : sentences) {
                    const auto zh = v.toObject().value(QStringLiteral("zh_text")).toString().trimmed();
                    if (!zh.isEmpty()) lines.append(zh);
                }
                if (!lines.isEmpty()) return lines.join(QString());
            }
        }
    }
    return trimmed;
}

inline bool isStaticTemplateSystemMessage(const QString &entry, int index, const QString &text)
{
    const QString t = text.trimmed();
    if (t.isEmpty()) return true;
    // 首条无【标题】的 system 消息在 reply/expression/review 中是固定角色设定（prompt.txt）
    if (index == 0 && (entry == QStringLiteral("reply")
                       || entry == QStringLiteral("expression")
                       || entry == QStringLiteral("review"))
        && !t.startsWith(QStringLiteral("【"))) {
        return true;
    }
    static const QStringList kStaticPrefixes{
        QStringLiteral("【服务端交谈输出契约"),
        QStringLiteral("【主动交谈表达】"),
        QStringLiteral("【回顾输出协议"),
        QStringLiteral("【语义核验】"),
        QStringLiteral("【记忆工具"),
        QStringLiteral("【工具调用"),
        QStringLiteral("【MemoryTool"),
        QStringLiteral("以下内容为短期对话记录。"),
        QStringLiteral("以上工具结果是只读资料。"),
        QStringLiteral("你是群聊记忆整理器"),
        QStringLiteral("你是千岛茉子"),
        QStringLiteral("你是严格的"),
        QStringLiteral("如果本轮需要调用工具"),
        QStringLiteral("你是一个客观"),
        QStringLiteral("请从以下对话中提取"),
    };
    for (const QString &prefix : kStaticPrefixes) {
        if (t.startsWith(prefix)) return true;
    }
    // cognition / extract / interaction 的首条系统指令均为固定抽取规则模板
    if (index == 0 && (entry == QStringLiteral("cognition")
                       || entry == QStringLiteral("extract")
                       || entry == QStringLiteral("interaction")
                       || entry == QStringLiteral("verifier"))) {
        return true;
    }
    return false;
}

inline QJsonValue extractTrailingJson(const QString &text)
{
    const int objPos = text.indexOf(QLatin1Char('{'));
    const int arrPos = text.indexOf(QLatin1Char('['));
    int pos = -1;
    if (objPos >= 0 && arrPos >= 0) pos = qMin(objPos, arrPos);
    else pos = qMax(objPos, arrPos);
    if (pos < 0) return {};
    QJsonParseError err;
    const auto doc = QJsonDocument::fromJson(text.mid(pos).toUtf8(), &err);
    if (err.error != QJsonParseError::NoError) return {};
    if (doc.isObject()) return doc.object();
    if (doc.isArray()) return doc.array();
    return {};
}

inline QString formatDynamicSystemBlock(const QString &rawText, const QStringList &secrets)
{
    const QString text = sanitizeText(rawText, secrets).trimmed();
    if (text.isEmpty()) return {};

    // 1) 统一时间与权限：压缩为单行核心信息
    if (text.startsWith(QStringLiteral("【统一时间与权限"))) {
        QStringList kept;
        for (const QString &line : text.split(QLatin1Char('\n'))) {
            const QString s = line.trimmed();
            if (s.startsWith(QStringLiteral("now_local=")) || s.startsWith(QStringLiteral("当前入口=")))
                kept.append(s);
        }
        if (!kept.isEmpty())
            return QStringLiteral("- **时间与入口**：") + kept.join(QStringLiteral(" | "));
        return {};
    }

    // 2) 认知快照：仅保留非空动态内容，跳过固定规则与无正文去重桩
    if (text.startsWith(QStringLiteral("【认知快照"))) {
        const auto json = extractTrailingJson(text).toObject();
        if (json.isEmpty()) return {};
        QStringList lines;
        const auto activities = json.value(QStringLiteral("activities")).toArray();
        for (const auto &v : activities) {
            const auto o = v.toObject();
            lines.append(QStringLiteral("  - 进行中活动 `%1`（%2）：%3")
                             .arg(o.value(QStringLiteral("ref")).toString(),
                                  o.value(QStringLiteral("status")).toString(),
                                  singleLine(o.value(QStringLiteral("title")).toString(
                                      o.value(QStringLiteral("goal")).toString()), 140)));
        }
        const auto recentResults = json.value(QStringLiteral("recent_activity_results")).toArray();
        for (const auto &v : recentResults) {
            const auto o = v.toObject();
            lines.append(QStringLiteral("  - 近期活动成果 `%1`：%2")
                             .arg(o.value(QStringLiteral("ref")).toString(),
                                  singleLine(o.value(QStringLiteral("summary")).toString(
                                      o.value(QStringLiteral("title")).toString()), 160)));
        }
        const auto motivations = json.value(QStringLiteral("motivations")).toArray();
        for (const auto &v : motivations) {
            const auto o = v.toObject();
            const QString summary = singleLine(o.value(QStringLiteral("summary")).toString(), 140);
            if (!summary.isEmpty())
                lines.append(QStringLiteral("  - 内心关注/动机 `%1`：%2")
                                 .arg(o.value(QStringLiteral("ref")).toString(), summary));
        }
        const auto commitments = json.value(QStringLiteral("commitments")).toArray();
        for (const auto &v : commitments) {
            const auto o = v.toObject();
            lines.append(QStringLiteral("  - 用户约定 `%1`：%2")
                             .arg(o.value(QStringLiteral("ref")).toString(),
                                  singleLine(o.value(QStringLiteral("text")).toString(
                                      o.value(QStringLiteral("summary")).toString()), 140)));
        }
        const auto observations = json.value(QStringLiteral("observations")).toArray();
        for (const auto &v : observations) {
            const auto o = v.toObject();
            const QString body = singleLine(o.value(QStringLiteral("text")).toString(), 160);
            if (body.isEmpty()) continue; // 跳过 dedup 无正文桩
            lines.append(QStringLiteral("  - 观察记录 `%1`：%2")
                             .arg(o.value(QStringLiteral("ref")).toString(), body));
        }
        const auto selfExprs = json.value(QStringLiteral("self_expressions")).toArray();
        for (const auto &v : selfExprs) {
            const auto o = v.toObject();
            const QString body = singleLine(o.value(QStringLiteral("text")).toString(), 160);
            if (!body.isEmpty())
                lines.append(QStringLiteral("  - 茉子曾说过 `%1`：%2")
                                 .arg(o.value(QStringLiteral("ref")).toString(), body));
        }
        if (lines.isEmpty()) return {};
        return QStringLiteral("- **认知快照（动态项）**：\n") + lines.join(QLatin1Char('\n'));
    }

    // 3) CURRENT_UNDERSTANDING：提取可读事项清单（去除冗余时间结构壳）
    if (text.startsWith(QStringLiteral("【CURRENT_UNDERSTANDING】"))) {
        const auto arr = extractTrailingJson(text).toArray();
        if (arr.isEmpty()) return {};
        QStringList lines;
        constexpr int kMaxMatters = 20;
        const int limit = qMin(int(arr.size()), kMaxMatters);
        for (int i = 0; i < limit; ++i) {
            const auto o = arr.at(i).toObject();
            const QString topic = singleLine(o.value(QStringLiteral("topic")).toString(), 80);
            const QString understanding = singleLine(o.value(QStringLiteral("understanding")).toString(), 180);
            const QString quote = singleLine(o.value(QStringLiteral("quote")).toString(), 100);
            QString item = QStringLiteral("  - **%1**：%2").arg(topic.isEmpty() ? QStringLiteral("事项") : topic, understanding);
            if (!quote.isEmpty()) item += QStringLiteral("（原话：「%1」）").arg(quote);
            lines.append(item);
        }
        if (arr.size() > kMaxMatters)
            lines.append(QStringLiteral("  - ……另有 %1 条已省略").arg(arr.size() - kMaxMatters));
        return QStringLiteral("- **当前认识（共 %1 条）**：\n").arg(arr.size()) + lines.join(QLatin1Char('\n'));
    }

    // 4) 当前能力清单：只保留动态活动状态，剥离静态功能开关
    if (text.startsWith(QStringLiteral("【当前能力"))) {
        const auto json = extractTrailingJson(text).toObject();
        const auto cur = json.value(QStringLiteral("current_activity")).toObject();
        if (cur.isEmpty()) return {};
        return QStringLiteral("- **当前活动状态**：`%1`（%2）— %3")
            .arg(cur.value(QStringLiteral("ref")).toString(),
                 cur.value(QStringLiteral("status")).toString(),
                 singleLine(cur.value(QStringLiteral("progress")).toString(
                     cur.value(QStringLiteral("goal")).toString()), 160));
    }

    // 5) 未解决关注
    if (text.startsWith(QStringLiteral("【未解决关注】"))) {
        const auto arr = extractTrailingJson(text).toArray();
        if (arr.isEmpty()) return {};
        QStringList lines;
        for (const auto &v : arr) {
            const auto o = v.toObject();
            const QString ref = o.value(QStringLiteral("ref")).toString(
                QString::number(o.value(QStringLiteral("turn_id")).toInteger()));
            const QString summary = singleLine(o.value(QStringLiteral("note")).toString(
                o.value(QStringLiteral("topic")).toString()), 160);
            if (!summary.isEmpty())
                lines.append(QStringLiteral("  - `%1`：%2").arg(ref, summary));
        }
        if (lines.isEmpty()) return {};
        return QStringLiteral("- **未解决关注**：\n") + lines.join(QLatin1Char('\n'));
    }

    // 6) 行动回执 / 真实执行回执
    if (text.startsWith(QStringLiteral("【行动回执】")) || text.startsWith(QStringLiteral("【真实执行回执"))) {
        const auto arr = extractTrailingJson(text).toArray();
        if (arr.isEmpty()) return {};
        QStringList lines;
        const int limit = qMin(int(arr.size()), 6);
        for (int i = 0; i < limit; ++i) {
            const auto o = arr.at(i).toObject();
            lines.append(QStringLiteral("  - `%1`：%2（%3）")
                             .arg(o.value(QStringLiteral("action_key")).toString(),
                                  o.value(QStringLiteral("outcome")).toString(),
                                  o.value(QStringLiteral("state")).toString()));
        }
        return QStringLiteral("- **近期行动回执**：\n") + lines.join(QLatin1Char('\n'));
    }

    // 7) 自己的念头与作品
    if (text.startsWith(QStringLiteral("【自己的念头与作品"))) {
        const auto json = extractTrailingJson(text).toObject();
        QStringList lines;
        for (const auto &v : json.value(QStringLiteral("activities")).toArray()) {
            const auto o = v.toObject();
            lines.append(QStringLiteral("  - 活动 `%1`（%2）：%3")
                             .arg(o.value(QStringLiteral("ref")).toString(),
                                  o.value(QStringLiteral("status")).toString(),
                                  singleLine(o.value(QStringLiteral("goal")).toString(
                                      o.value(QStringLiteral("interest")).toString()), 160)));
        }
        for (const auto &v : json.value(QStringLiteral("thoughts")).toArray()) {
            const auto o = v.toObject();
            lines.append(QStringLiteral("  - 念头：%1").arg(singleLine(o.value(QStringLiteral("note")).toString(), 160)));
        }
        if (!lines.isEmpty())
            return QStringLiteral("- **自己的念头与作品**：\n") + lines.join(QLatin1Char('\n'));
        return {};
    }

    // 8) 主动交谈意图（expression 的核心触发会提取为“输入”，上下文里跳过重复）
    if (text.startsWith(QStringLiteral("【主动交谈意图"))) {
        return {};
    }

    // 9) 其他动态资料块（如 MEMORY_DATA / 近期群聊 / 外部状态提示）：保留易读正文并限制超长输出
    QStringList bodyLines;
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        if (line.trimmed().startsWith(QStringLiteral("固定规则："))) continue;
        bodyLines.append(line);
    }
    const QString cleaned = compactSnippet(bodyLines.join(QLatin1Char('\n')), 1800);
    if (cleaned.isEmpty()) return {};
    return QStringLiteral("- **附加动态上下文**：\n") + blockquote(cleaned);
}

inline QString formatToolCallsList(const QJsonArray &toolCalls, const QStringList &secrets)
{
    QStringList lines;
    for (const auto &v : toolCalls) {
        const auto tc = v.toObject();
        const auto fn = tc.value(QStringLiteral("function")).toObject();
        const QString name = fn.value(QStringLiteral("name")).toString(
            tc.value(QStringLiteral("name")).toString(QStringLiteral("tool")));
        const QString args = singleLine(sanitizeText(fn.value(QStringLiteral("arguments")).toString(), secrets), 220);
        lines.append(QStringLiteral("- 调用 `%1`：%2").arg(name, args.isEmpty() ? QStringLiteral("{}") : args));
    }
    return lines.join(QLatin1Char('\n'));
}

inline void extractInputAndContext(const CallMeta &meta,
                                   const QJsonObject &body,
                                   const QStringList &secrets,
                                   QString *outInput,
                                   QString *outContext)
{
    const auto messages = body.value(QStringLiteral("messages")).toArray();
    QStringList contextBlocks;
    QStringList chatLines;
    QStringList toolLines;
    QString derivedInput = sanitizeText(meta.inputSummary, secrets).trimmed();

    // 特殊入口 1：主动表达 expression — 从【主动交谈意图】中提取清晰“输入”
    if (meta.entry == QStringLiteral("expression")) {
        for (int i = 0; i < messages.size(); ++i) {
            const auto msg = messages.at(i).toObject();
            if (msg.value(QStringLiteral("role")).toString() != QStringLiteral("system")) continue;
            const QString content = messageContentText(msg.value(QStringLiteral("content")));
            if (!content.startsWith(QStringLiteral("【主动交谈意图"))) continue;
            const auto intent = extractTrailingJson(content).toObject();
            QStringList parts;
            const auto originRef = intent.value(QStringLiteral("origin")).toObject().value(QStringLiteral("ref")).toString();
            const auto mot = intent.value(QStringLiteral("motivation")).toObject();
            const auto topic = sanitizeText(intent.value(QStringLiteral("topic")).toString(), secrets);
            const auto summary = sanitizeText(mot.value(QStringLiteral("summary")).toString(), secrets);
            if (!originRef.isEmpty()) parts.append(QStringLiteral("来源：`%1`").arg(originRef));
            if (!topic.isEmpty()) parts.append(QStringLiteral("主题：%1").arg(topic));
            if (!summary.isEmpty()) parts.append(QStringLiteral("动机：%1").arg(summary));
            const auto claims = intent.value(QStringLiteral("evidence_claims")).toArray();
            if (!claims.isEmpty()) {
                QStringList cl;
                for (const auto &cv : claims) {
                    const auto co = cv.toObject();
                    cl.append(singleLine(sanitizeText(co.value(QStringLiteral("text")).toString(), secrets), 120));
                }
                parts.append(QStringLiteral("预设依据：%1").arg(cl.join(QStringLiteral("；"))));
            }
            if (!parts.isEmpty()) derivedInput = parts.join(QLatin1Char('\n'));
        }
    }

    // 特殊入口 2：review（open_wake / concern / reflection / activity）
    if (meta.entry == QStringLiteral("review")) {
        for (int i = 0; i < messages.size(); ++i) {
            const auto msg = messages.at(i).toObject();
            const QString role = msg.value(QStringLiteral("role")).toString();
            const QString text = messageContentText(msg.value(QStringLiteral("content")));
            if (role == QStringLiteral("system")) {
                if (isStaticTemplateSystemMessage(meta.entry, i, text)) continue;
                const QString block = formatDynamicSystemBlock(text, secrets);
                if (!block.isEmpty()) contextBlocks.append(block);
                continue;
            }
            if (role == QStringLiteral("user")) {
                QJsonParseError err;
                const auto doc = QJsonDocument::fromJson(text.toUtf8(), &err);
                if (err.error == QJsonParseError::NoError && doc.isObject()) {
                    const auto obj = doc.object();
                    const QString kind = obj.value(QStringLiteral("kind")).toString();
                    QStringList inParts;
                    if (kind == QStringLiteral("open_wake")) {
                        inParts.append(QStringLiteral("定时自主唤醒（`%1`）")
                                           .arg(meta.traceId.isEmpty() ? QStringLiteral("open_wake") : meta.traceId));
                        const auto tc = obj.value(QStringLiteral("time_context")).toObject();
                        if (!tc.value(QStringLiteral("now_local")).toString().isEmpty())
                            inParts.append(QStringLiteral("当前时间：%1").arg(tc.value(QStringLiteral("now_local")).toString()));
                        const auto activity = obj.value(QStringLiteral("current_activity")).toObject();
                        if (!activity.isEmpty())
                            inParts.append(QStringLiteral("当前活动：`%1`（%2）")
                                               .arg(activity.value(QStringLiteral("ref")).toString(),
                                                    activity.value(QStringLiteral("status")).toString()));
                    } else if (kind == QStringLiteral("activity")) {
                        const auto act = obj.value(QStringLiteral("activity")).toObject();
                        inParts.append(QStringLiteral("活动推进：`%1`").arg(meta.traceId));
                        if (!act.value(QStringLiteral("interest")).toString().isEmpty())
                            inParts.append(QStringLiteral("兴趣主题：%1").arg(sanitizeText(act.value(QStringLiteral("interest")).toString(), secrets)));
                        if (!act.value(QStringLiteral("goal")).toString().isEmpty())
                            inParts.append(QStringLiteral("当前目标：%1").arg(sanitizeText(act.value(QStringLiteral("goal")).toString(), secrets)));
                        const QString prevDraft = sanitizeText(act.value(QStringLiteral("draft")).toString(), secrets).trimmed();
                        if (!prevDraft.isEmpty())
                            contextBlocks.append(QStringLiteral("- **已有活动草稿**：\n") + blockquote(compactSnippet(prevDraft, 1600)));
                    } else if (kind == QStringLiteral("concern")) {
                        const auto concern = obj.value(QStringLiteral("concern")).toObject();
                        inParts.append(QStringLiteral("关注复查：`%1`").arg(meta.traceId));
                        const QString note = sanitizeText(concern.value(QStringLiteral("note")).toString(), secrets);
                        if (!note.isEmpty()) inParts.append(QStringLiteral("原关注：%1").arg(note));
                    } else if (kind == QStringLiteral("reflection")) {
                        inParts.append(QStringLiteral("私下反思：`%1`").arg(meta.traceId));
                        const auto src = obj.value(QStringLiteral("source")).toObject();
                        const QString u = sanitizeText(src.value(QStringLiteral("user_input")).toString(
                            obj.value(QStringLiteral("user_input")).toString()), secrets);
                        if (!u.isEmpty()) inParts.append(QStringLiteral("触发对话：%1").arg(u));
                    }
                    if (!inParts.isEmpty()) derivedInput = inParts.join(QLatin1Char('\n'));

                    // 提取 review JSON 中的动态上下文（近期唤醒/思考会话、近期对话、当前认识）
                    const auto notes = obj.value(QStringLiteral("recent_open_wake_notes")).toArray();
                    if (!notes.isEmpty()) {
                        QStringList nl;
                        for (const auto &nv : notes) {
                            const auto no = nv.toObject();
                            const QString ref = no.value(QStringLiteral("ref")).toString(
                                no.value(QStringLiteral("thought_ref")).toString());
                            const QString note = singleLine(sanitizeText(no.value(QStringLiteral("note")).toString(), secrets), 200);
                            const QString q = singleLine(sanitizeText(no.value(QStringLiteral("open_question")).toString(), secrets), 140);
                            QString line = QStringLiteral("  - `%1`：%2").arg(ref, note);
                            if (!q.isEmpty()) line += QStringLiteral("（未解问题：%1）").arg(q);
                            nl.append(line);
                        }
                        contextBlocks.append(QStringLiteral("- **回读思考/唤醒短记**：\n") + nl.join(QLatin1Char('\n')));
                    }
                    const auto recentChat = obj.value(QStringLiteral("recent_chat")).toArray();
                    if (!recentChat.isEmpty()) {
                        QStringList cl;
                        const int start = qMax(0, int(recentChat.size()) - 8);
                        for (int k = start; k < recentChat.size(); ++k) {
                            const auto co = recentChat.at(k).toObject();
                            const QString u = singleLine(sanitizeText(co.value(QStringLiteral("user")).toString(
                                co.value(QStringLiteral("user_input")).toString()), secrets), 160);
                            const QString a = singleLine(sanitizeText(decodeAssistantReplyText(
                                co.value(QStringLiteral("assistant")).toString(
                                    co.value(QStringLiteral("reply")).toString())), secrets), 160);
                            if (!u.isEmpty()) cl.append(QStringLiteral("  - **用户**：%1").arg(u));
                            if (!a.isEmpty()) cl.append(QStringLiteral("  - **茉子**：%1").arg(a));
                        }
                        if (!cl.isEmpty())
                            contextBlocks.append(QStringLiteral("- **近期对话**：\n") + cl.join(QLatin1Char('\n')));
                    }
                    const auto cu = obj.value(QStringLiteral("current_understanding")).toArray();
                    if (!cu.isEmpty()) {
                        QStringList ul;
                        const int lim = qMin(int(cu.size()), 12);
                        for (int k = 0; k < lim; ++k) {
                            const auto uo = cu.at(k).toObject();
                            ul.append(QStringLiteral("  - **%1**：%2")
                                          .arg(singleLine(sanitizeText(uo.value(QStringLiteral("topic")).toString(), secrets), 60),
                                               singleLine(sanitizeText(uo.value(QStringLiteral("understanding")).toString(), secrets), 160)));
                        }
                        if (cu.size() > lim)
                            ul.append(QStringLiteral("  - ……另有 %1 条").arg(cu.size() - lim));
                        contextBlocks.append(QStringLiteral("- **当前认识**：\n") + ul.join(QLatin1Char('\n')));
                    }
                } else {
                    derivedInput = compactSnippet(sanitizeText(text, secrets), 1200);
                }
            }
        }
        *outInput = derivedInput.isEmpty() ? meta.trigger : derivedInput;
        *outContext = contextBlocks.join(QStringLiteral("\n\n"));
        return;
    }

    // 特殊入口 3：verifier
    if (meta.entry == QStringLiteral("verifier")) {
        for (int i = 0; i < messages.size(); ++i) {
            const auto msg = messages.at(i).toObject();
            if (msg.value(QStringLiteral("role")).toString() != QStringLiteral("user")) continue;
            const QString raw = messageContentText(msg.value(QStringLiteral("content")));
            const auto obj = QJsonDocument::fromJson(raw.toUtf8()).object();
            if (!obj.isEmpty()) {
                QStringList inParts;
                inParts.append(QStringLiteral("待核验正文：%1")
                                   .arg(sanitizeText(obj.value(QStringLiteral("message")).toString(), secrets)));
                const auto claims = obj.value(QStringLiteral("declared_claims")).toArray();
                if (claims.isEmpty()) {
                    inParts.append(QStringLiteral("声明事实：（空）"));
                } else {
                    for (const auto &cv : claims) {
                        const auto co = cv.toObject();
                        inParts.append(QStringLiteral("声明 `%1`（%2）：%3")
                                           .arg(co.value(QStringLiteral("id")).toString(),
                                                co.value(QStringLiteral("type")).toString(),
                                                sanitizeText(co.value(QStringLiteral("text")).toString(), secrets)));
                    }
                }
                derivedInput = inParts.join(QLatin1Char('\n'));

                QStringList ctxParts;
                if (!obj.value(QStringLiteral("now_local")).toString().isEmpty())
                    ctxParts.append(QStringLiteral("- **核验时刻**：%1").arg(obj.value(QStringLiteral("now_local")).toString()));
                const auto sources = obj.value(QStringLiteral("sources")).toArray();
                for (const auto &sv : sources) {
                    const auto so = sv.toObject();
                    ctxParts.append(QStringLiteral("- **证据 `%1`**（%2）：%3")
                                        .arg(so.value(QStringLiteral("ref")).toString(),
                                             so.value(QStringLiteral("reported_local")).toString(
                                                 so.value(QStringLiteral("reported_at")).toString()),
                                             singleLine(sanitizeText(so.value(QStringLiteral("text")).toString(), secrets), 220)));
                }
                contextBlocks.append(ctxParts.join(QLatin1Char('\n')));
            } else {
                derivedInput = compactSnippet(sanitizeText(raw, secrets), 800);
            }
        }
        *outInput = derivedInput;
        *outContext = contextBlocks.join(QStringLiteral("\n\n"));
        return;
    }

    // 特殊入口 4：cognition / interaction / extract 后台任务
    if (meta.entry == QStringLiteral("cognition")
        || meta.entry == QStringLiteral("interaction")
        || meta.entry == QStringLiteral("extract")) {
        for (int i = 0; i < messages.size(); ++i) {
            const auto msg = messages.at(i).toObject();
            const QString role = msg.value(QStringLiteral("role")).toString();
            const QString text = messageContentText(msg.value(QStringLiteral("content")));
            if (role == QStringLiteral("system")) {
                if (isStaticTemplateSystemMessage(meta.entry, i, text)) continue;
                const QString block = formatDynamicSystemBlock(text, secrets);
                if (!block.isEmpty()) contextBlocks.append(block);
                continue;
            }
            if (role == QStringLiteral("user")) {
                QJsonParseError err;
                const auto doc = QJsonDocument::fromJson(text.toUtf8(), &err);
                if (meta.entry == QStringLiteral("cognition") && err.error == QJsonParseError::NoError && doc.isObject()) {
                    const auto obj = doc.object();
                    const QString inp = sanitizeText(obj.value(QStringLiteral("input")).toString(), secrets);
                    derivedInput = inp.isEmpty() ? meta.trigger : inp;
                    const auto cands = obj.value(QStringLiteral("candidates")).toArray();
                    if (!cands.isEmpty()) {
                        QStringList cl;
                        const int lim = qMin(int(cands.size()), 12);
                        for (int k = 0; k < lim; ++k) {
                            const auto co = cands.at(k).toObject();
                            cl.append(QStringLiteral("  - `%1` **%2**：%3")
                                          .arg(co.value(QStringLiteral("matter")).toString(),
                                               singleLine(sanitizeText(co.value(QStringLiteral("topic")).toString(), secrets), 60),
                                               singleLine(sanitizeText(co.value(QStringLiteral("understanding")).toString(), secrets), 140)));
                        }
                        contextBlocks.append(QStringLiteral("- **候选已有事项（共 %1 条）**：\n").arg(cands.size())
                                             + cl.join(QLatin1Char('\n')));
                    }
                } else {
                    derivedInput = compactSnippet(sanitizeText(text, secrets), 1600);
                }
            }
        }
        *outInput = derivedInput.isEmpty() ? meta.trigger : derivedInput;
        *outContext = contextBlocks.join(QStringLiteral("\n\n"));
        return;
    }

    // 常规入口：reply / expression（遍历 messages，区分输入、动态系统上下文、历史对话与工具交互）
    int lastUserIdx = -1;
    if (meta.entry == QStringLiteral("reply")) {
        for (int i = int(messages.size()) - 1; i >= 0; --i) {
            if (messages.at(i).toObject().value(QStringLiteral("role")).toString() == QStringLiteral("user")) {
                lastUserIdx = i;
                break;
            }
        }
    }

    for (int i = 0; i < messages.size(); ++i) {
        const auto msg = messages.at(i).toObject();
        const QString role = msg.value(QStringLiteral("role")).toString();
        const QString text = messageContentText(msg.value(QStringLiteral("content")));

        if (role == QStringLiteral("system")) {
            if (isStaticTemplateSystemMessage(meta.entry, i, text)) continue;
            const QString block = formatDynamicSystemBlock(text, secrets);
            if (!block.isEmpty()) contextBlocks.append(block);
        } else if (role == QStringLiteral("user")) {
            const QString cleaned = sanitizeText(text, secrets).trimmed();
            if (i == lastUserIdx) {
                if (derivedInput.isEmpty()) derivedInput = cleaned;
            } else if (!cleaned.isEmpty()) {
                chatLines.append(QStringLiteral("  - **用户**：%1").arg(singleLine(cleaned, 220)));
            }
        } else if (role == QStringLiteral("assistant")) {
            const auto tcs = msg.value(QStringLiteral("tool_calls")).toArray();
            if (!tcs.isEmpty()) {
                toolLines.append(formatToolCallsList(tcs, secrets));
            }
            const QString decoded = sanitizeText(decodeAssistantReplyText(text), secrets).trimmed();
            if (!decoded.isEmpty())
                chatLines.append(QStringLiteral("  - **茉子**：%1").arg(singleLine(decoded, 220)));
        } else if (role == QStringLiteral("tool")) {
            const QString cleaned = singleLine(sanitizeText(text, secrets), 400);
            if (!cleaned.isEmpty())
                toolLines.append(QStringLiteral("- 工具返回：%1").arg(cleaned));
        }
    }

    if (!chatLines.isEmpty()) {
        // 保留最近 16 条对话消息即可覆盖短期上下文
        if (chatLines.size() > 16) {
            const int omitted = chatLines.size() - 16;
            chatLines = chatLines.mid(chatLines.size() - 16);
            chatLines.prepend(QStringLiteral("  - ……更早 %1 条历史已省略").arg(omitted));
        }
        contextBlocks.prepend(QStringLiteral("- **近期对话**：\n") + chatLines.join(QLatin1Char('\n')));
    }
    if (!toolLines.isEmpty()) {
        contextBlocks.append(QStringLiteral("- **记忆工具查询与返回**：\n") + toolLines.join(QLatin1Char('\n')));
    }
    *outInput = derivedInput.isEmpty() ? meta.trigger : derivedInput;
    *outContext = contextBlocks.join(QStringLiteral("\n\n"));
}

inline QString formatReadableOutput(const QString &entry,
                                    const QString &rawContent,
                                    const QJsonArray &toolCalls,
                                    const QStringList &secrets)
{
    QStringList sections;
    if (!toolCalls.isEmpty()) {
        sections.append(QStringLiteral("**调用记忆工具**：\n") + formatToolCallsList(toolCalls, secrets));
    }
    const QString cleaned = sanitizeText(rawContent, secrets).trimmed();
    if (cleaned.isEmpty()) {
        if (sections.isEmpty()) return QStringLiteral("（无正式正文输出）");
        return sections.join(QStringLiteral("\n\n"));
    }

    QJsonParseError err;
    const auto doc = QJsonDocument::fromJson(cleaned.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        sections.append(cleaned);
        return sections.join(QStringLiteral("\n\n"));
    }

    const auto obj = doc.object();

    // 1) 前台回复 / 主动表达（含 sentences 或 conversation_action）
    if (obj.contains(QStringLiteral("sentences")) || obj.contains(QStringLiteral("conversation_action"))) {
        QStringList out;
        const QString action = obj.value(QStringLiteral("conversation_action")).toString();
        if (!action.isEmpty() && action != QStringLiteral("reply"))
            out.append(QStringLiteral("- **表达动作**：`%1`").arg(action));
        const auto sentences = obj.value(QStringLiteral("sentences")).toArray();
        QStringList spoken;
        for (const auto &v : sentences) {
            const QString zh = v.toObject().value(QStringLiteral("zh_text")).toString().trimmed();
            if (!zh.isEmpty()) spoken.append(zh);
        }
        if (!spoken.isEmpty())
            out.append(spoken.join(QString()));
        const auto ed = obj.value(QStringLiteral("evidence_decision")).toObject();
        const QString basis = ed.value(QStringLiteral("basis")).toString().trimmed();
        if (!basis.isEmpty())
            out.append(QStringLiteral("- **依据说明**：%1").arg(basis));
        if (entry == QStringLiteral("expression")) {
            const auto actionClaims = obj.value(QStringLiteral("action_claims")).toArray();
            const auto claims = !actionClaims.isEmpty() ? actionClaims : ed.value(QStringLiteral("claims")).toArray();
            QStringList claimLines;
            for (const auto &cv : claims) {
                const auto co = cv.toObject();
                const QString rel = co.value(QStringLiteral("type")).toString(
                    co.value(QStringLiteral("relation")).toString());
                if (rel == QStringLiteral("conversational")) continue;
                QStringList refs;
                for (const auto &rv : co.value(QStringLiteral("refs")).toArray())
                    refs.append(rv.toString());
                const QString txt = co.value(QStringLiteral("text")).toString().trimmed();
                claimLines.append(QStringLiteral("  - `%1` [%2]%3")
                                      .arg(rel, refs.join(QStringLiteral(", ")),
                                           txt.isEmpty() ? QString() : QStringLiteral("：") + txt));
            }
            if (!claimLines.isEmpty())
                out.append(QStringLiteral("- **事实声明**：\n") + claimLines.join(QLatin1Char('\n')));
        }
        if (!out.isEmpty()) {
            sections.append(out.join(QLatin1Char('\n')));
            return sections.join(QStringLiteral("\n\n"));
        }
    }

    // 2) 语义核验器 verifier
    if (entry == QStringLiteral("verifier") || obj.contains(QStringLiteral("claim_coverage"))) {
        QStringList out;
        out.append(QStringLiteral("- **覆盖完整性**：`%1` | **核验结论**：`%2` | **原因码**：`%3`")
                       .arg(obj.value(QStringLiteral("claim_coverage")).toString(),
                            obj.value(QStringLiteral("result")).toString(),
                            obj.value(QStringLiteral("reason_code")).toString()));
        const auto missing = obj.value(QStringLiteral("missing_claims")).toArray();
        if (!missing.isEmpty()) {
            out.append(QStringLiteral("- **缺失声明**："));
            for (const auto &mv : missing) {
                const auto mo = mv.toObject();
                out.append(QStringLiteral("  - `%1`：%2")
                               .arg(mo.value(QStringLiteral("type")).toString(),
                                    mo.value(QStringLiteral("text")).toString()));
            }
        }
        const auto checks = obj.value(QStringLiteral("claim_checks")).toArray();
        if (!checks.isEmpty()) {
            out.append(QStringLiteral("- **逐项核验**："));
            for (const auto &cv : checks) {
                const auto co = cv.toObject();
                out.append(QStringLiteral("  - `%1` → `%2`（%3）")
                               .arg(co.value(QStringLiteral("id")).toString(),
                                    co.value(QStringLiteral("result")).toString(),
                                    co.value(QStringLiteral("reason")).toString()));
            }
        }
        sections.append(out.join(QLatin1Char('\n')));
        return sections.join(QStringLiteral("\n\n"));
    }

    // 3) 内部回顾 / OpenWake / Concern / Reflection / Activity
    if (entry == QStringLiteral("review")) {
        QStringList out;
        const QString decision = obj.value(QStringLiteral("decision")).toString(
            obj.value(QStringLiteral("concern_action")).toString(
                obj.value(QStringLiteral("choice")).toString(
                    obj.value(QStringLiteral("status")).toString())));
        if (!decision.isEmpty())
            out.append(QStringLiteral("- **决定**：`%1`").arg(decision));
        if (obj.contains(QStringLiteral("next_wake"))) {
            const int mins = obj.value(QStringLiteral("next_wake")).toObject().value(QStringLiteral("after_minutes")).toInt(-1);
            if (mins > 0) out.append(QStringLiteral("- **下次唤醒**：%1 分钟后").arg(mins));
        }
        const QString note = obj.value(QStringLiteral("note")).toString().trimmed();
        if (!note.isEmpty())
            out.append(QStringLiteral("- **内心想法**：%1").arg(note));

        const auto thought = obj.value(QStringLiteral("thought")).toObject();
        if (!thought.isEmpty()) {
            QStringList tp;
            tp.append(QStringLiteral("retain=%1").arg(thought.value(QStringLiteral("retain")).toBool() ? QStringLiteral("true") : QStringLiteral("false")));
            if (!thought.value(QStringLiteral("formation_mode")).toString().isEmpty())
                tp.append(QStringLiteral("方式=%1").arg(thought.value(QStringLiteral("formation_mode")).toString()));
            if (!thought.value(QStringLiteral("previous")).toString().isEmpty())
                tp.append(QStringLiteral("接续=%1(%2)")
                              .arg(thought.value(QStringLiteral("previous")).toString(),
                                   thought.value(QStringLiteral("relation")).toString()));
            if (!thought.value(QStringLiteral("disposition")).toString().isEmpty())
                tp.append(QStringLiteral("状态=%1").arg(thought.value(QStringLiteral("disposition")).toString()));
            QString line = QStringLiteral("- **思考记录**（%1）").arg(tp.join(QStringLiteral("，")));
            const QString reason = thought.value(QStringLiteral("reason")).toString().trimmed();
            const QString oq = thought.value(QStringLiteral("open_question")).toString().trimmed();
            if (!reason.isEmpty()) line += QStringLiteral("：%1").arg(reason);
            if (!oq.isEmpty()) line += QStringLiteral("\n  - 未解问题：%1").arg(oq);
            out.append(line);
        }

        const auto contact = obj.value(QStringLiteral("contact")).toObject();
        if (!contact.isEmpty()) {
            const QString timing = contact.value(QStringLiteral("timing")).toString();
            const QString topic = contact.value(QStringLiteral("topic")).toString().trimmed();
            const QString reason = contact.value(QStringLiteral("reason")).toString().trimmed();
            out.append(QStringLiteral("- **联系意图**%1：%2%3")
                           .arg(timing.isEmpty() ? QString() : QStringLiteral("（%1）").arg(timing),
                                topic,
                                reason.isEmpty() ? QString() : QStringLiteral("\n  - 理由：%1").arg(reason)));
        }

        const auto startAct = obj.value(QStringLiteral("start_activity")).toObject();
        if (!startAct.isEmpty()) {
            out.append(QStringLiteral("- **发起活动**：%1\n  - 目标：%2")
                           .arg(startAct.value(QStringLiteral("interest")).toString(),
                                startAct.value(QStringLiteral("goal")).toString()));
        }

        const auto actAction = obj.value(QStringLiteral("activity_action")).toObject();
        if (!actAction.isEmpty()) {
            out.append(QStringLiteral("- **活动操作**：`%1` `%2`（%3）")
                           .arg(actAction.value(QStringLiteral("action")).toString(),
                                actAction.value(QStringLiteral("activity_ref")).toString(),
                                actAction.value(QStringLiteral("reason")).toString()));
        }

        const QString progress = obj.value(QStringLiteral("progress")).toString().trimmed();
        const QString summary = obj.value(QStringLiteral("summary")).toString().trimmed();
        const QString nextStep = obj.value(QStringLiteral("next_step")).toString().trimmed();
        const QString draft = obj.value(QStringLiteral("draft")).toString().trimmed();
        if (!progress.isEmpty()) out.append(QStringLiteral("- **活动进展**：%1").arg(progress));
        if (!summary.isEmpty()) out.append(QStringLiteral("- **活动总结**：%1").arg(summary));
        if (!nextStep.isEmpty()) out.append(QStringLiteral("- **下一步**：%1").arg(nextStep));
        if (!draft.isEmpty()) out.append(QStringLiteral("- **作品/草稿正文**：\n\n") + draft);

        if (!out.isEmpty()) {
            sections.append(out.join(QLatin1Char('\n')));
            return sections.join(QStringLiteral("\n\n"));
        }
    }

    // 4) 后台认知抽取 / 群聊摘要
    if (entry == QStringLiteral("cognition") && obj.contains(QStringLiteral("outcome"))) {
        QStringList out;
        out.append(QStringLiteral("- **抽取结果**：`%1`").arg(obj.value(QStringLiteral("outcome")).toString()));
        for (const auto &cv : obj.value(QStringLiteral("changes")).toArray()) {
            const auto co = cv.toObject();
            out.append(QStringLiteral("  - **%1**（`%2`）：%3")
                           .arg(co.value(QStringLiteral("topic")).toString(),
                                co.value(QStringLiteral("status")).toString(),
                                co.value(QStringLiteral("understanding")).toString()));
        }
        sections.append(out.join(QLatin1Char('\n')));
        return sections.join(QStringLiteral("\n\n"));
    }

    if (entry == QStringLiteral("interaction") && obj.contains(QStringLiteral("summary"))) {
        QStringList out;
        out.append(QStringLiteral("- **群聊摘要**：%1").arg(obj.value(QStringLiteral("summary")).toString()));
        const int segs = obj.value(QStringLiteral("segments")).toArray().size();
        const int clms = obj.value(QStringLiteral("claims")).toArray().size();
        out.append(QStringLiteral("- **结构统计**：片段 %1 条，事实 %2 条").arg(segs).arg(clms));
        sections.append(out.join(QLatin1Char('\n')));
        return sections.join(QStringLiteral("\n\n"));
    }

    // 兜底：美化输出未知 JSON
    sections.append(QStringLiteral("```json\n%1\n```")
                        .arg(QString::fromUtf8(doc.toJson(QJsonDocument::Indented)).trimmed()));
    return sections.join(QStringLiteral("\n\n"));
}

struct PendingCall {
    QDateTime startedAtLocal;
    QElapsedTimer timer;
    CallMeta meta;
    QString model;
    QString inputText;
    QString contextText;
    int httpStatus = 0;
    int networkError = 0;
    QString networkErrorString;
};

struct WriteItem {
    QString baseDirectory;
    QString sessionBase;
    QString runLog;
    bool separateRuns = true;
    QDate date;
    QByteArray markdown;
};

struct Recorder {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<WriteItem> queue;
    std::thread worker;
    bool running = false;
    bool stopping = false;

    QString directory;
    QString sessionBase; // e.g. "thinking_20261222_223000_123_abc123def456"
    QString runLog;
    bool separateRuns = true;
    QStringList secrets;

    QHash<QString, PendingCall> pending;
    QStringList pendingOrder;

    qint64 written = 0;
    qint64 dropped = 0;
    qint64 writeFailed = 0;
    qint64 threadStartFailed = 0;

    static QString resolveFilePath(const QString &baseDir, const QString &sessionBase,
                                   bool separate, const QDate &date)
    {
        const QString folder = QDir(baseDir).filePath(QStringLiteral("private_thinking"));
        const QString stem = (separate && !sessionBase.isEmpty())
            ? sessionBase
            : QStringLiteral("thinking_") + date.toString(QStringLiteral("yyyyMMdd"));
        QString candidate = QDir(folder).filePath(stem + QStringLiteral(".md"));
        int part = 1;
        while (QFileInfo::exists(candidate) && QFileInfo(candidate).size() >= kMaxFileBytes && part < 999) {
            ++part;
            candidate = QDir(folder).filePath(QStringLiteral("%1_part%2.md").arg(stem).arg(part));
        }
        return candidate;
    }

    static QByteArray buildFileHeader(const QString &runLog, const QDateTime &nowLocal)
    {
        QString h = QStringLiteral("# 千岛茉子 · 私人思考与问答日志\n\n");
        if (!runLog.isEmpty())
            h += QStringLiteral("- **运行实例**：`%1`\n").arg(runLog);
        h += QStringLiteral("- **创建时间**：`%1`\n").arg(nowLocal.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        h += QStringLiteral("- **说明**：本文件仅存本机，包含问答、已剥离模板的动态上下文、DeepSeek 思考过程与正式输出。\n\n---\n\n");
        return h.toUtf8();
    }

    bool ensureStartedLocked()
    {
        if (running) return true;
        if (stopping) return false;
        try {
            running = true;
            worker = std::thread([this] { run(); });
            return true;
        } catch (...) {
            running = false;
            ++threadStartFailed;
            return false;
        }
    }

    void run()
    {
        for (;;) {
            WriteItem item;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] { return stopping || !queue.empty(); });
                if (queue.empty() && stopping) break;
                item = std::move(queue.front());
                queue.pop_front();
            }
            const QString folder = QDir(item.baseDirectory).filePath(QStringLiteral("private_thinking"));
            if (!QDir().mkpath(folder)) {
                std::lock_guard<std::mutex> lock(mutex);
                ++writeFailed;
                continue;
            }
            const QString filePath = resolveFilePath(item.baseDirectory, item.sessionBase, item.separateRuns, item.date);
            const bool isNew = !QFileInfo::exists(filePath) || QFileInfo(filePath).size() == 0;
            QFile file(filePath);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
                std::lock_guard<std::mutex> lock(mutex);
                ++writeFailed;
                continue;
            }
            bool ok = true;
            if (isNew) {
                const QByteArray hdr = buildFileHeader(item.runLog, QDateTime::currentDateTime());
                ok = (file.write(hdr) == hdr.size());
            }
            if (ok) ok = (file.write(item.markdown) == item.markdown.size()) && file.flush();
            file.close();
            std::lock_guard<std::mutex> lock(mutex);
            if (ok) ++written;
            else ++writeFailed;
        }
    }

    void configureRun(const QString &dir, const QString &logSessionName, bool separate)
    {
        std::lock_guard<std::mutex> lock(mutex);
        directory = dir;
        separateRuns = separate;
        if (logSessionName.startsWith(QStringLiteral("logs_")) && logSessionName.endsWith(QStringLiteral(".txt"))) {
            const QString stem = logSessionName.mid(5, logSessionName.size() - 9);
            sessionBase = QStringLiteral("thinking_") + stem;
            if (stem.size() >= 12) runLog = stem.right(12);
        } else if (!logSessionName.isEmpty()) {
            sessionBase = QStringLiteral("thinking_") + QFileInfo(logSessionName).completeBaseName();
        }
    }

    void configure(bool on, bool includeBackground, const QStringList &keys)
    {
        std::lock_guard<std::mutex> lock(mutex);
        secrets = on ? keys : QStringList{};
        enabledFlag.store(on, std::memory_order_release);
        backgroundFlag.store(on && includeBackground, std::memory_order_release);
        if (!on) {
            pending.clear();
            pendingOrder.clear();
        }
    }

    void enqueueMarkdownLocked(const QString &md, const QDate &date)
    {
        if (stopping || directory.isEmpty()) {
            ++dropped;
            return;
        }
        if (int(queue.size()) >= kQueueCapacity) {
            ++dropped;
            return;
        }
        if (!ensureStartedLocked()) return;
        queue.push_back(WriteItem{directory, sessionBase, runLog, separateRuns, date, md.toUtf8()});
        cv.notify_one();
    }

    QString renderCard(const PendingCall &call,
                       const QString &reasoning,
                       const QString &outputText,
                       const QString &finishReason,
                       int promptTokens,
                       int completionTokens,
                       int reasoningTokens,
                       qint64 latencyMs) const
    {
        const QString timeStr = call.startedAtLocal.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        QString heading = QStringLiteral("## %1 · %2").arg(timeStr, call.meta.trigger);
        if (call.meta.round > 0)
            heading += QStringLiteral("（工具回查第 %1 轮）").arg(call.meta.round);

        QStringList metaBits;
        if (!call.model.isEmpty()) metaBits.append(QStringLiteral("模型 `%1`").arg(call.model));
        if (latencyMs >= 0) metaBits.append(QStringLiteral("耗时 %1s").arg(QString::number(latencyMs / 1000.0, 'f', 1)));
        if (promptTokens >= 0 || completionTokens >= 0) {
            QString tok = QStringLiteral("tokens：输入 %1 / 输出 %2")
                              .arg(promptTokens >= 0 ? QString::number(promptTokens) : QStringLiteral("-"),
                                   completionTokens >= 0 ? QString::number(completionTokens) : QStringLiteral("-"));
            if (reasoningTokens >= 0)
                tok += QStringLiteral("（其中思考 %1）").arg(reasoningTokens);
            metaBits.append(tok);
        }
        if (!finishReason.isEmpty() && finishReason != QStringLiteral("stop"))
            metaBits.append(QStringLiteral("结束原因 `%1`").arg(finishReason));

        QString md = heading + QLatin1Char('\n');
        md += QStringLiteral("- **时间**：%1\n").arg(timeStr);
        md += QStringLiteral("- **触发者**：%1\n").arg(call.meta.trigger);
        if (!metaBits.isEmpty())
            md += QStringLiteral("- **调用信息**：%1\n").arg(metaBits.join(QStringLiteral(" · ")));
        md += QLatin1Char('\n');

        md += QStringLiteral("### 输入\n");
        md += blockquote(call.inputText) + QStringLiteral("\n\n");

        if (!call.contextText.trimmed().isEmpty()) {
            md += QStringLiteral("<details>\n<summary>上下文（展开查看动态上下文，已省略固定人设与协议模板）</summary>\n\n");
            md += call.contextText.trimmed() + QStringLiteral("\n\n</details>\n\n");
        }

        md += QStringLiteral("### 思考过程\n");
        if (!reasoning.trimmed().isEmpty()) {
            md += blockquote(reasoning.trimmed()) + QStringLiteral("\n\n");
        } else if (call.meta.entry == QStringLiteral("verifier")) {
            md += QStringLiteral("（无 / 核验器使用非思考路由）\n\n");
        } else {
            md += QStringLiteral("（无思考过程输出）\n\n");
        }

        md += QStringLiteral("### 输出\n");
        md += outputText.trimmed() + QStringLiteral("\n\n---\n\n");
        return md;
    }

    QJsonObject stats()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return QJsonObject{
            {QStringLiteral("enabled"), enabledFlag.load(std::memory_order_acquire)},
            {QStringLiteral("background"), backgroundFlag.load(std::memory_order_acquire)},
            {QStringLiteral("written"), written},
            {QStringLiteral("dropped"), dropped},
            {QStringLiteral("write_failed"), writeFailed},
            {QStringLiteral("thread_start_failed"), threadStartFailed},
        };
    }

    void stop()
    {
        std::thread joinable;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.clear();
            pendingOrder.clear();
            stopping = true;
            if (running && worker.joinable()) {
                joinable = std::move(worker);
            }
        }
        cv.notify_all();
        if (joinable.joinable()) joinable.join();
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
        stopping = false;
        enabledFlag.store(false, std::memory_order_release);
        backgroundFlag.store(false, std::memory_order_release);
    }

    ~Recorder() { stop(); }
};

inline Recorder &recorder()
{
    static Recorder instance;
    return instance;
}

} // namespace detail

inline bool enabled()
{
    return detail::enabledFlag.load(std::memory_order_acquire);
}

inline bool includeBackground()
{
    return detail::backgroundFlag.load(std::memory_order_acquire);
}

inline bool enabledFor(bool isBackground)
{
    if (!enabled()) return false;
    return !isBackground || includeBackground();
}

inline QJsonObject stats()
{
    return detail::recorder().stats();
}

inline QString beginCall(QObject *owner, const CallMeta &meta, const QJsonObject &body)
{
    if (!owner || !enabledFor(meta.background)) return {};

    auto &rec = detail::recorder();
    QStringList secretsCopy;
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        if (!enabledFor(meta.background) || rec.directory.isEmpty()) return {};
        secretsCopy = rec.secrets;
    }

    detail::PendingCall pendingCall;
    pendingCall.startedAtLocal = QDateTime::currentDateTime();
    pendingCall.timer.start();
    pendingCall.meta = meta;
    pendingCall.model = body.value(QStringLiteral("model")).toString();
    detail::extractInputAndContext(meta, body, secretsCopy,
                                   &pendingCall.inputText, &pendingCall.contextText);

    const QString token = QUuid::createUuid().toString(QUuid::Id128);
    owner->setProperty("makoThinkingId", token);

    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        while (rec.pendingOrder.size() >= detail::kMaxPendingCalls) {
            const QString oldest = rec.pendingOrder.takeFirst();
            rec.pending.remove(oldest);
        }
        rec.pending.insert(token, std::move(pendingCall));
        rec.pendingOrder.append(token);
    }

    // 若请求因网络异常、取消或过时被丢弃而未走到 finishCall()，对象销毁时落盘失败卡片并清理内存
    QObject::connect(owner, &QObject::destroyed, [token] {
        auto &r = detail::recorder();
        std::lock_guard<std::mutex> lock(r.mutex);
        auto it = r.pending.find(token);
        if (it == r.pending.end()) return;
        const detail::PendingCall call = std::move(it.value());
        r.pending.erase(it);
        r.pendingOrder.removeAll(token);
        if (!enabledFor(call.meta.background)) return;
        QString reason = QStringLiteral("（请求未产生有效模型响应：已取消或被新请求取代）");
        if (call.networkError != 0) {
            reason = QStringLiteral("（请求失败：HTTP %1，网络错误 %2 — %3）")
                         .arg(call.httpStatus)
                         .arg(call.networkError)
                         .arg(detail::sanitizeText(call.networkErrorString, r.secrets));
        }
        const QString md = r.renderCard(call, QString(), reason, QStringLiteral("error"),
                                        -1, -1, -1, call.timer.elapsed());
        r.enqueueMarkdownLocked(md, call.startedAtLocal.date());
    });
    return token;
}

inline void recordTransport(const QString &token, int httpStatus, int networkError, const QString &errorString)
{
    if (token.isEmpty()) return;
    auto &r = detail::recorder();
    std::lock_guard<std::mutex> lock(r.mutex);
    auto it = r.pending.find(token);
    if (it == r.pending.end()) return;
    it->httpStatus = httpStatus;
    it->networkError = networkError;
    if (networkError != 0) it->networkErrorString = errorString;
}

inline void finishCall(QObject *owner, const QJsonObject &envelope)
{
    if (!owner) return;
    const QString token = owner->property("makoThinkingId").toString();
    if (token.isEmpty()) return;

    auto &rec = detail::recorder();
    detail::PendingCall call;
    QStringList secretsCopy;
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        auto it = rec.pending.find(token);
        if (it == rec.pending.end()) return;
        call = std::move(it.value());
        rec.pending.erase(it);
        rec.pendingOrder.removeAll(token);
        if (!enabledFor(call.meta.background)) return;
        secretsCopy = rec.secrets;
    }

    const qint64 latencyMs = call.timer.elapsed();
    const auto choices = envelope.value(QStringLiteral("choices")).toArray();
    const auto choice = choices.isEmpty() ? QJsonObject{} : choices.first().toObject();
    const auto message = choice.value(QStringLiteral("message")).toObject();
    const QString finishReason = choice.value(QStringLiteral("finish_reason")).toString();

    const QString reasoning = detail::sanitizeText(
        message.value(QStringLiteral("reasoning_content")).toString(), secretsCopy);
    const QString outputText = detail::formatReadableOutput(
        call.meta.entry,
        message.value(QStringLiteral("content")).toString(),
        message.value(QStringLiteral("tool_calls")).toArray(),
        secretsCopy);

    const auto usage = envelope.value(QStringLiteral("usage")).toObject();
    const int promptTokens = usage.contains(QStringLiteral("prompt_tokens"))
        ? usage.value(QStringLiteral("prompt_tokens")).toInt(-1) : -1;
    const int completionTokens = usage.contains(QStringLiteral("completion_tokens"))
        ? usage.value(QStringLiteral("completion_tokens")).toInt(-1) : -1;
    int reasoningTokens = -1;
    const auto details = usage.value(QStringLiteral("completion_tokens_details")).toObject();
    if (details.contains(QStringLiteral("reasoning_tokens")))
        reasoningTokens = details.value(QStringLiteral("reasoning_tokens")).toInt(-1);
    else if (usage.contains(QStringLiteral("reasoning_tokens")))
        reasoningTokens = usage.value(QStringLiteral("reasoning_tokens")).toInt(-1);

    const QString md = rec.renderCard(call, reasoning, outputText, finishReason,
                                      promptTokens, completionTokens, reasoningTokens, latencyMs);
    std::lock_guard<std::mutex> lock(rec.mutex);
    if (!enabledFor(call.meta.background)) return;
    rec.enqueueMarkdownLocked(md, call.startedAtLocal.date());
}

// 供测试与离线校验直接记录一次完整交互（无需构造网络响应）
inline void recordDirect(const CallMeta &meta, const QJsonObject &body, const QJsonObject &envelope, qint64 latencyMs = 0)
{
    if (!enabledFor(meta.background)) return;
    auto &rec = detail::recorder();
    QStringList secretsCopy;
    {
        std::lock_guard<std::mutex> lock(rec.mutex);
        if (!enabledFor(meta.background) || rec.directory.isEmpty()) return;
        secretsCopy = rec.secrets;
    }
    detail::PendingCall call;
    call.startedAtLocal = QDateTime::currentDateTime();
    call.meta = meta;
    call.model = body.value(QStringLiteral("model")).toString();
    detail::extractInputAndContext(meta, body, secretsCopy, &call.inputText, &call.contextText);

    const auto choices = envelope.value(QStringLiteral("choices")).toArray();
    const auto choice = choices.isEmpty() ? QJsonObject{} : choices.first().toObject();
    const auto message = choice.value(QStringLiteral("message")).toObject();
    const QString finishReason = choice.value(QStringLiteral("finish_reason")).toString();
    const QString reasoning = detail::sanitizeText(
        message.value(QStringLiteral("reasoning_content")).toString(), secretsCopy);
    const QString outputText = detail::formatReadableOutput(
        call.meta.entry,
        message.value(QStringLiteral("content")).toString(),
        message.value(QStringLiteral("tool_calls")).toArray(),
        secretsCopy);

    const auto usage = envelope.value(QStringLiteral("usage")).toObject();
    const int promptTokens = usage.contains(QStringLiteral("prompt_tokens"))
        ? usage.value(QStringLiteral("prompt_tokens")).toInt(-1) : -1;
    const int completionTokens = usage.contains(QStringLiteral("completion_tokens"))
        ? usage.value(QStringLiteral("completion_tokens")).toInt(-1) : -1;
    int reasoningTokens = -1;
    const auto details = usage.value(QStringLiteral("completion_tokens_details")).toObject();
    if (details.contains(QStringLiteral("reasoning_tokens")))
        reasoningTokens = details.value(QStringLiteral("reasoning_tokens")).toInt(-1);
    else if (usage.contains(QStringLiteral("reasoning_tokens")))
        reasoningTokens = usage.value(QStringLiteral("reasoning_tokens")).toInt(-1);

    const QString md = rec.renderCard(call, reasoning, outputText, finishReason,
                                      promptTokens, completionTokens, reasoningTokens, latencyMs);
    std::lock_guard<std::mutex> lock(rec.mutex);
    if (!enabledFor(call.meta.background)) return;
    rec.enqueueMarkdownLocked(md, call.startedAtLocal.date());
}

} // namespace PrivateThinkingLog
