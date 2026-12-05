#include "chatmodel.h"
#include "tool_result_status.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

static void setToolResult(ChatMessage &message, const QString &content, bool isError)
{
    if (!content.isEmpty())
        message.toolResultText = content;
    message.hasToolResult = true;
    // The exec tool can report cancellation before the chat abort event or
    // in a persisted result with no separate cancellation flag.
    message.isCancelled = message.isCancelled || content.trimmed().startsWith(
        QLatin1String("Command aborted before exit code was captured"), Qt::CaseInsensitive);
    message.isError = !message.isCancelled && toolResultIsError(content, isError);
}

static QString chatDisplayContent(const QString &content)
{
    QString display = content;
    const QStringList tags{QStringLiteral("knowledge-base-policy"),
                           QStringLiteral("workspace-policy"),
                           QStringLiteral("template-parameters"),
                           QStringLiteral("imaging-domain")};
    for (const QString &tag : tags) {
        const QString begin = QStringLiteral("<%1>").arg(tag);
        const QString end = QStringLiteral("</%1>").arg(tag);
        int beginPos = display.indexOf(begin);
        while (beginPos >= 0) {
            const int endPos = display.indexOf(end, beginPos + begin.size());
            display = endPos >= 0 ? display.left(beginPos) + display.mid(endPos + end.size())
                                  : display.left(beginPos);
            beginPos = display.indexOf(begin);
        }
    }
    return display.trimmed();
}

static bool parseAskUserArgs(const QString &argsJson,
                             QString *question,
                             QVariantList *options,
                             bool *multi,
                             bool *allowText,
                             QString *header)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(argsJson.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return false;

    QJsonObject object = document.object();
    const QJsonArray grouped = object.value(QStringLiteral("questions")).toArray();
    if (!grouped.isEmpty()) {
        // 第一版只渲染分组里的第一个问题；其余问题仍会由 ask_user 工具
        // 一次性收齐答案，这里保证卡片至少能显示并提交。
        object = grouped.at(0).toObject();
    }

    const QString text = object.value(QStringLiteral("question")).toString().trimmed();
    if (text.isEmpty())
        return false;
    if (question)
        *question = text;
    if (header)
        *header = object.value(QStringLiteral("header")).toString().trimmed();
    if (multi)
        *multi = object.value(QStringLiteral("multi")).toBool(false);
    if (allowText)
        *allowText = object.value(QStringLiteral("allow_text")).toBool(true);
    if (options) {
        options->clear();
        const QJsonArray rawOptions = object.value(QStringLiteral("options")).toArray();
        for (const QJsonValue &value : rawOptions) {
            QVariantMap option;
            if (value.isString()) {
                const QString label = value.toString().trimmed();
                if (label.isEmpty())
                    continue;
                option.insert(QStringLiteral("label"), label);
            } else if (value.isObject()) {
                const QJsonObject entry = value.toObject();
                const QString label =
                    entry.value(QStringLiteral("label")).toString().trimmed();
                if (label.isEmpty())
                    continue;
                option.insert(QStringLiteral("label"), label);
                const QString description =
                    entry.value(QStringLiteral("description")).toString().trimmed();
                if (!description.isEmpty())
                    option.insert(QStringLiteral("description"), description);
                if (entry.value(QStringLiteral("recommended")).toBool(false))
                    option.insert(QStringLiteral("recommended"), true);
            } else {
                continue;
            }
            options->append(option);
        }
    }
    return true;
}

static QString formatQuestionAnswer(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();
    if (value.isArray()) {
        QStringList parts;
        for (const QJsonValue &entry : value.toArray()) {
            const QString text = entry.isString() ? entry.toString() : formatQuestionAnswer(entry);
            if (!text.isEmpty())
                parts.append(text);
        }
        return parts.join(QStringLiteral("、"));
    }
    if (value.isObject()) {
        QStringList parts;
        const QJsonObject object = value.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QString text = formatQuestionAnswer(it.value());
            if (!text.isEmpty())
                parts.append(QStringLiteral("%1: %2").arg(it.key(), text));
        }
        return parts.join(QStringLiteral("；"));
    }
    if (value.isNull() || value.isUndefined())
        return QString();
    return value.toVariant().toString();
}

ChatModel::ChatModel(QObject *parent)
    : QAbstractListModel(parent)
{
    // 起跳节流 (leading-edge throttle)：
    //   - 第一个 chunk 立刻 flush，并启动一个节流窗口；
    //   - 窗口期间到达的 chunk 累积进 content + m_streamPending，置 m_streamDirty；
    //   - 窗口到期：若 dirty → 再 flush 一次（推送 delta 给 QML insert）并续期；
    //                若空闲 → 定时器停掉，等下一个 chunk 触发立刻 flush。
    m_streamFlushTimer.setSingleShot(true);
    connect(&m_streamFlushTimer, &QTimer::timeout, this, [this]() {
        if (!m_streamDirty)
            return;
        flushStream();
        if (m_streamFlushRow < 0 || m_streamFlushRow >= m_messages.count())
            return;
        // flushStream 已把 pending 合并进 content，长度即为「QML 端当前总文本长度」
        const int len = m_messages[m_streamFlushRow].content.length();
        m_streamFlushTimer.setInterval(streamFlushIntervalMsFor(len));
        m_streamFlushTimer.start();
    });
}

int ChatModel::rowCount(const QModelIndex &parent) const
{
    Q_UNUSED(parent)
    return m_messages.count();
}

QVariant ChatModel::data(const QModelIndex &index, int role) const
{
    if (index.row() < 0 || index.row() >= m_messages.count())
        return QVariant();

    const ChatMessage &msg = m_messages[index.row()];
    switch (role) {
    case RoleRole:
        return msg.role;
    case ContentRole:
        return msg.content;
    case TimestampRole:
        return msg.timestamp.toString(QStringLiteral("hh:mm:ss"));
    case MsgTypeRole:
        return msg.msgType;
    case ToolNameRole:
        return msg.toolName;
    case ToolArgsRole:
        return msg.toolArgs;
    case ToolCallIdRole:
        return msg.toolCallId;
    case IsErrorRole:
        return msg.isError;
    case ToolResultTextRole:
        return msg.toolResultText;
    case HasToolResultRole:
        return msg.hasToolResult;
    case IsCancelledRole:
        return msg.isCancelled;
    case IsStreamingRole:
        return msg.isStreaming;
    case IsIntermediateRole:
        return msg.isIntermediate;
    case ArtifactsRole:
        return msg.artifacts;
    case QuestionIdRole:
        return msg.questionId;
    case QuestionTextRole:
        return msg.questionText;
    case QuestionHeaderRole:
        return msg.questionHeader;
    case QuestionOptionsRole:
        return msg.questionOptions;
    case QuestionMultiRole:
        return msg.questionMulti;
    case QuestionAllowTextRole:
        return msg.questionAllowText;
    case QuestionStatusRole:
        return msg.questionStatus;
    case QuestionAnswerRole:
        return msg.questionAnswer;
    }
    return QVariant();
}

QHash<int, QByteArray> ChatModel::roleNames() const
{
    return {{RoleRole, "msgRole"},
            {ContentRole, "content"},
            {TimestampRole, "timestamp"},
            {MsgTypeRole, "msgType"},
            {ToolNameRole, "toolName"},
            {ToolArgsRole, "toolArgs"},
            {ToolCallIdRole, "toolCallId"},
            {IsErrorRole, "isError"},
            {ToolResultTextRole, "toolResultText"},
            {HasToolResultRole, "hasToolResult"},
            {IsCancelledRole, "isCancelled"},
            {IsStreamingRole, "isStreaming"},
            {IsIntermediateRole, "isIntermediate"},
            {ArtifactsRole, "artifacts"},
            {QuestionIdRole, "questionId"},
            {QuestionTextRole, "questionText"},
            {QuestionHeaderRole, "questionHeader"},
            {QuestionOptionsRole, "questionOptions"},
            {QuestionMultiRole, "questionMulti"},
            {QuestionAllowTextRole, "questionAllowText"},
            {QuestionStatusRole, "questionStatus"},
            {QuestionAnswerRole, "questionAnswer"}};
}

// ── 文本消息 ─────────────────────────────────────────────────────────

namespace {

/// 本轮对话中最近一条助手文本行（遇到 user 行即视为上一轮）。
/// 网关会把同一条 assistant 消息的文本分两次送达（先流式增量、后补一条
/// 完整快照），两次之间可能插进 toolCall 卡片；只比对紧邻一行会漏掉这种
/// 重复，所以这里跨过工具卡片找本轮最后一条文本。
int lastAssistantTextRowInTurn(const QVector<ChatMessage> &messages)
{
    for (int i = messages.size() - 1; i >= 0; --i) {
        const ChatMessage &m = messages.at(i);
        if (m.role == QLatin1String("user"))
            return -1;
        if (m.msgType == QLatin1String("text") && m.role == QLatin1String("assistant"))
            return i;
    }
    return -1;
}

/// 已渲染过的同一段文本再次到达时（迟到快照 / 重复事件），不应再插入第二行。
bool isDuplicateAssistantText(const QVector<ChatMessage> &messages, const QString &content)
{
    const QString incoming = content.trimmed();
    if (incoming.isEmpty())
        return false;
    const int row = lastAssistantTextRowInTurn(messages);
    return row >= 0 && messages.at(row).content.trimmed() == incoming;
}

} // namespace

void ChatModel::addMessage(const QString &role, const QString &content)
{
    // A stop can be followed by the gateway's final full snapshot. If that
    // snapshot is already the last assistant row, it must not create a
    // second visually identical message.
    if (role == QLatin1String("assistant") && !content.isEmpty() && !m_messages.isEmpty()) {
        const ChatMessage &last = m_messages.constLast();
        if (last.msgType == QLatin1String("text") && last.role == QLatin1String("assistant")
            && !last.isStreaming && last.content == content)
            return;
        // 工具卡片会把同一条消息的文本和工具调用拆开，迟到的完整文本快照
        // 需要和本轮已渲染的文本比较，否则会出现两段一模一样的正文。
        if (isDuplicateAssistantText(m_messages, content))
            return;
    }

    const int idx = m_messages.count();
    beginInsertRows(QModelIndex(), idx, idx);
    ChatMessage msg;
    msg.role = role;
    msg.content = role == QLatin1String("user") ? chatDisplayContent(content) : content;
    msg.timestamp = QDateTime::currentDateTime();
    msg.msgType = QStringLiteral("text");
    msg.isError = false;
    m_messages.append(msg);
    endInsertRows();
    emit countChanged();
}

// ── 工具调用 ─────────────────────────────────────────────────────────

void ChatModel::addToolCall(const QString &toolName,
                            const QString &toolArgs,
                            const QString &toolCallId)
{
    if (!toolCallId.isEmpty()) {
        for (const ChatMessage &message : m_messages) {
            if (message.msgType == QLatin1String("toolCall") && message.isCancelled
                && message.toolCallId == toolCallId)
                return;
        }
    }

    // 工具调用之前的助手文本属于「工具间中间输出」，标记为斜体显示。
    // 跳过相邻的 toolCall / toolResult 行（并行工具调用），只标记紧邻的那条助手文本。
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        const ChatMessage &m = m_messages[i];
        if (m.msgType == QStringLiteral("toolCall") || m.msgType == QStringLiteral("toolResult")) {
            continue;
        }
        if (m.msgType == QStringLiteral("text") && m.role == QStringLiteral("assistant")
            && !m.isIntermediate) {
            m_messages[i].isIntermediate = true;
            const QModelIndex midx = index(i);
            emit dataChanged(midx, midx, {IsIntermediateRole});
        }
        break;
    }

    // 事件乱序或丢事件时，结果可能先于调用到达（孤立 toolResult）。
    // 找到同 id（或同名、无 id）的孤儿就地升级成 toolCall，避免并排再插一张空卡。
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        ChatMessage &orphan = m_messages[i];
        if (orphan.msgType != QStringLiteral("toolResult"))
            continue;
        const bool idMatch = !toolCallId.isEmpty() && orphan.toolCallId == toolCallId;
        const bool nameMatch = toolCallId.isEmpty() && !toolName.isEmpty()
                               && orphan.toolName == toolName;
        if (!idMatch && !nameMatch)
            continue;
        orphan.msgType = QStringLiteral("toolCall");
        orphan.role = QStringLiteral("assistant");
        orphan.toolResultText = orphan.content;
        orphan.content.clear();
        orphan.toolName = toolName;
        orphan.toolArgs = toolArgs;
        orphan.toolCallId = toolCallId;
        orphan.hasToolResult = true;
        const QModelIndex orphanIdx = index(i);
        emit dataChanged(orphanIdx, orphanIdx,
                         {MsgTypeRole, RoleRole, ContentRole, ToolNameRole, ToolArgsRole,
                          ToolCallIdRole, ToolResultTextRole, HasToolResultRole, IsErrorRole,
                          IsCancelledRole});
        emit toolCallChanged(i, messages().at(i).toMap());
        emit messagePayloadChanged();
        return;
    }

    const int idx = m_messages.count();
    beginInsertRows(QModelIndex(), idx, idx);
    ChatMessage msg;
    msg.role = QStringLiteral("assistant");
    msg.content = QString();
    msg.timestamp = QDateTime::currentDateTime();
    msg.msgType = QStringLiteral("toolCall");
    msg.toolName = toolName;
    msg.toolArgs = toolArgs;
    msg.toolCallId = toolCallId;
    msg.isError = false;
    msg.hasToolResult = false;
    msg.toolResultText.clear();
    m_messages.append(msg);
    endInsertRows();
    emit countChanged();
}

// ── 工具结果 ─────────────────────────────────────────────────────────

void ChatModel::appendToolResult(const QString &toolName,
                                 const QString &content,
                                 const QString &toolCallId)
{
    if (content.isEmpty())
        return;

    for (int i = m_messages.count() - 1; i >= 0; --i) {
        ChatMessage &msg = m_messages[i];
        if (toolCallId.isEmpty() && msg.role == QLatin1String("user"))
            break;
        if (msg.msgType != QLatin1String("toolCall"))
            continue;
        const bool idMatches = !toolCallId.isEmpty() && msg.toolCallId == toolCallId;
        const bool nameMatches = toolCallId.isEmpty() && !toolName.isEmpty()
                                 && msg.toolName == toolName;
        // A late progress event after explicit cancellation must not recreate
        // the just-closed card as a second, apparently running tool call.
        if ((idMatches && msg.hasToolResult) || (nameMatches && msg.isCancelled))
            return;
        if (!idMatches && !(nameMatches && !msg.hasToolResult))
            continue;

        // 网关可能发送 delta，也可能发送不断增长的完整快照。
        QString delta;
        if (content.startsWith(msg.toolResultText)) {
            delta = content.mid(msg.toolResultText.length());
            msg.toolResultText = content;
        } else if (!msg.toolResultText.endsWith(content)) {
            delta = content;
            msg.toolResultText += content;
        }

        if (!delta.isEmpty())
            emit toolResultFlushed(i, delta);
        emit messagePayloadChanged();
        return;
    }

    if (toolCallId.isEmpty() && toolName.isEmpty())
        return;

    // 少数网关不发 start，首个 update 也应立即创建执行中卡片。
    addToolCall(toolName, QString(), toolCallId);
    appendToolResult(toolName, content, toolCallId);
}

void ChatModel::addToolResult(const QString &toolName,
                              const QString &content,
                              const QString &toolCallId,
                              bool isError)
{
    // Some gateways omit the ID on tool events. Match the latest pending or
    // cancelled call of that name in the current turn in that case.
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        ChatMessage &msg = m_messages[i];
        if (toolCallId.isEmpty() && msg.role == QLatin1String("user"))
            break;
        if (msg.msgType != QLatin1String("toolCall"))
            continue;
        const bool matches = toolCallId.isEmpty()
            ? !toolName.isEmpty() && msg.toolName == toolName
                && (!msg.hasToolResult || msg.isCancelled)
            : msg.toolCallId == toolCallId;
        if (!matches)
            continue;

        setToolResult(msg, content, isError);
        const QModelIndex idx = index(i);
        emit dataChanged(idx, idx, {IsErrorRole, ToolResultTextRole, HasToolResultRole,
                                    IsCancelledRole});
        emit messagePayloadChanged();
        emit toolCallChanged(i, messages().at(i).toMap());
        return;
    }

    const int idx = m_messages.count();
    beginInsertRows(QModelIndex(), idx, idx);
    ChatMessage msg;
    msg.role = QStringLiteral("tool");
    msg.content = content;
    msg.timestamp = QDateTime::currentDateTime();
    msg.msgType = QStringLiteral("toolResult");
    msg.toolName = toolName;
    msg.toolCallId = toolCallId;
    setToolResult(msg, content, isError);
    m_messages.append(msg);
    endInsertRows();
    emit countChanged();
}

// ── 追加/修改 ────────────────────────────────────────────────────────

void ChatModel::appendToLastMessage(const QString &text)
{
    if (m_messages.isEmpty())
        return;
    const int last = m_messages.count() - 1;
    m_messages[last].content += text;
    const QModelIndex idx = index(last);
    emit dataChanged(idx, idx, {ContentRole});
    emit messagePayloadChanged();
}

void ChatModel::cancelPendingToolCalls()
{
    bool changed = false;
    const QString cancellationText = QStringLiteral("已由用户终止");
    int lastUserRow = -1;
    for (int i = m_messages.size() - 1; i >= 0; --i) {
        if (m_messages.at(i).role == QLatin1String("user")) {
            lastUserRow = i;
            break;
        }
    }
    for (int i = lastUserRow + 1; i < m_messages.size(); ++i) {
        ChatMessage &msg = m_messages[i];
        if (msg.msgType != QLatin1String("toolCall") || msg.hasToolResult)
            continue;

        msg.hasToolResult = true;
        msg.isCancelled = true;
        if (msg.toolResultText.isEmpty())
            msg.toolResultText = cancellationText;
        else
            msg.toolResultText += QLatin1Char('\n') + cancellationText;
        const QModelIndex idx = index(i);
        emit dataChanged(idx, idx, {ToolResultTextRole, HasToolResultRole, IsCancelledRole});
        emit toolCallChanged(i, messages().at(i).toMap());
        changed = true;
    }
    if (changed)
        emit messagePayloadChanged();
}

void ChatModel::clear()
{
    m_streamFlushTimer.stop();
    m_streamFlushRow = -1;
    m_streamDirty = false;
    m_streamPending.clear();
    const bool wasStreaming = m_streaming;
    m_streaming = false;
    beginResetModel();
    m_messages.clear();
    endResetModel();
    emit countChanged();
    if (wasStreaming)
        emit isStreamingChanged();
}

bool ChatModel::hasToolCallId(const QString &toolCallId) const
{
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        if (m_messages[i].msgType == QStringLiteral("toolCall")
            && m_messages[i].toolCallId == toolCallId) {
            return true;
        }
    }
    return false;
}

bool ChatModel::hasGatewayInterruptedToolResult() const
{
    // 网关在工具执行期间被重启时，服务端会补一条合成的中断结果
    // （session-interrupted-tool-repair.ts）。这类 run 已经不存在了，
    // 任务状态必须跟着结束，否则侧边栏会一直转圈。
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        const ChatMessage &msg = m_messages.at(i);
        if (msg.msgType != QStringLiteral("toolCall") || !msg.hasToolResult)
            continue;
        if (msg.toolResultText.contains(QStringLiteral("[openclaw]"))
            && msg.toolResultText.contains(QStringLiteral("没有拿到结果"))) {
            return true;
        }
    }
    return false;
}

bool ChatModel::hasQuestionId(const QString &toolCallId) const
{
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        if (m_messages[i].msgType == QStringLiteral("question")
            && m_messages[i].questionId == toolCallId) {
            return true;
        }
    }
    return false;
}

void ChatModel::addQuestion(const QString &toolCallId,
                            const QString &question,
                            const QVariantList &options,
                            bool multi,
                            bool allowText,
                            const QString &header)
{
    // 提问卡也是过程的一部分：它前面的助手文本属于中间说明，不当作最终回答。
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        const ChatMessage &m = m_messages[i];
        if (m.msgType == QStringLiteral("toolCall") || m.msgType == QStringLiteral("toolResult")
            || m.msgType == QStringLiteral("question")) {
            continue;
        }
        if (m.msgType == QStringLiteral("text") && m.role == QStringLiteral("assistant")
            && !m.isIntermediate) {
            m_messages[i].isIntermediate = true;
            const QModelIndex midx = index(i);
            emit dataChanged(midx, midx, {IsIntermediateRole});
        }
        break;
    }

    const int idx = m_messages.count();
    beginInsertRows(QModelIndex(), idx, idx);
    ChatMessage msg;
    msg.role = QStringLiteral("assistant");
    msg.timestamp = QDateTime::currentDateTime();
    msg.msgType = QStringLiteral("question");
    msg.questionId = toolCallId;
    msg.questionText = question;
    msg.questionHeader = header;
    msg.questionOptions = options;
    msg.questionMulti = multi;
    msg.questionAllowText = allowText;
    msg.questionStatus = QStringLiteral("pending");
    msg.isError = false;
    m_messages.append(msg);
    endInsertRows();
    emit countChanged();
    emit messagePayloadChanged();
}

void ChatModel::resolveQuestion(const QString &toolCallId,
                                const QString &status,
                                const QString &answer)
{
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        ChatMessage &msg = m_messages[i];
        if (msg.msgType != QStringLiteral("question") || msg.questionId != toolCallId)
            continue;
        msg.questionStatus = status.isEmpty() ? QStringLiteral("answered") : status;
        msg.questionAnswer = answer;
        const QModelIndex idx = index(i);
        emit dataChanged(idx, idx, {QuestionStatusRole, QuestionAnswerRole});
        emit messagePayloadChanged();
        return;
    }
}

void ChatModel::resolveQuestionFromContent(const QString &toolCallId,
                                           const QString &content)
{
    QString status = QStringLiteral("answered");
    QString answer = content;
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(content.toUtf8(), &parseError);
    if (parseError.error == QJsonParseError::NoError && document.isObject()) {
        const QJsonObject object = document.object();
        const QString reported = object.value(QStringLiteral("status")).toString();
        if (!reported.isEmpty())
            status = reported;
        answer = formatQuestionAnswer(object.value(QStringLiteral("answer")));
    }
    if (status == QLatin1String("skipped") && answer.isEmpty())
        answer = QStringLiteral("已跳过");
    if (status == QLatin1String("timeout") && answer.isEmpty())
        answer = QStringLiteral("等待超时");
    if (status == QLatin1String("aborted") && answer.isEmpty())
        answer = QStringLiteral("已取消");
    if (answer.isEmpty())
        answer = content;
    resolveQuestion(toolCallId, status, answer);
}

QVariantList ChatModel::messages() const
{
    QVariantList out;
    out.reserve(m_messages.count());
    for (const ChatMessage &msg : m_messages) {
        QVariantMap item;
        item.insert(QStringLiteral("msgRole"), msg.role);
        item.insert(QStringLiteral("content"), msg.content);
        item.insert(QStringLiteral("timestamp"), msg.timestamp.toString(QStringLiteral("hh:mm:ss")));
        item.insert(QStringLiteral("msgType"), msg.msgType);
        item.insert(QStringLiteral("toolName"), msg.toolName);
        item.insert(QStringLiteral("toolArgs"), msg.toolArgs);
        item.insert(QStringLiteral("toolCallId"), msg.toolCallId);
        item.insert(QStringLiteral("isError"), msg.isError);
        item.insert(QStringLiteral("toolResultText"), msg.toolResultText);
        item.insert(QStringLiteral("hasToolResult"), msg.hasToolResult);
        item.insert(QStringLiteral("isCancelled"), msg.isCancelled);
        item.insert(QStringLiteral("isStreaming"), msg.isStreaming);
        item.insert(QStringLiteral("isIntermediate"), msg.isIntermediate);
        item.insert(QStringLiteral("artifacts"), msg.artifacts);
        item.insert(QStringLiteral("questionId"), msg.questionId);
        item.insert(QStringLiteral("questionText"), msg.questionText);
        item.insert(QStringLiteral("questionHeader"), msg.questionHeader);
        item.insert(QStringLiteral("questionOptions"), msg.questionOptions);
        item.insert(QStringLiteral("questionMulti"), msg.questionMulti);
        item.insert(QStringLiteral("questionAllowText"), msg.questionAllowText);
        item.insert(QStringLiteral("questionStatus"), msg.questionStatus);
        item.insert(QStringLiteral("questionAnswer"), msg.questionAnswer);
        out.append(item);
    }
    return out;
}

QVariantList ChatModel::pendingQuestions() const
{
    QVariantList out;
    for (const ChatMessage &msg : m_messages) {
        if (msg.msgType != QLatin1String("question"))
            continue;
        const QString status = msg.questionStatus.toLower();
        if (!status.isEmpty() && status != QLatin1String("pending"))
            continue;
        QVariantMap item;
        item.insert(QStringLiteral("questionId"), msg.questionId);
        item.insert(QStringLiteral("questionText"), msg.questionText);
        item.insert(QStringLiteral("questionHeader"), msg.questionHeader);
        item.insert(QStringLiteral("questionOptions"), msg.questionOptions);
        item.insert(QStringLiteral("questionMulti"), msg.questionMulti);
        item.insert(QStringLiteral("questionAllowText"), msg.questionAllowText);
        item.insert(QStringLiteral("questionStatus"), msg.questionStatus);
        out.append(item);
    }
    return out;
}

bool ChatModel::setArtifactsForLastAssistant(const QVariantList &artifacts)
{
    if (artifacts.isEmpty())
        return false;

    int fallback = -1;
    for (int i = m_messages.count() - 1; i >= 0; --i) {
        ChatMessage &msg = m_messages[i];
        if (msg.role != QLatin1String("assistant") || msg.msgType != QLatin1String("text")) {
            continue;
        }
        // 上下文压缩后网关会在末尾追加一条内容为 "compaction" 的提示行（页面渲染成分隔线）。
        // 它不可能承载产物：挂上去就看不见了。
        if (msg.content.trimmed().compare(QStringLiteral("compaction"), Qt::CaseInsensitive) == 0)
            continue;
        if (fallback < 0)
            fallback = i;
        if (msg.isIntermediate)
            continue;
        msg.artifacts = artifacts;
        m_detectedArtifactsContent = msg.content;
        m_detectedArtifacts = artifacts;
        const QModelIndex idx = index(i);
        emit dataChanged(idx, idx, {ArtifactsRole});
        emit messagePayloadChanged();
        return true;
    }
    if (fallback < 0)
        return false;

    m_messages[fallback].artifacts = artifacts;
    m_detectedArtifactsContent = m_messages[fallback].content;
    m_detectedArtifacts = artifacts;
    const QModelIndex idx = index(fallback);
    emit dataChanged(idx, idx, {ArtifactsRole});
    emit messagePayloadChanged();
    return true;
}

void ChatModel::mergeHistorySnapshot(const QVariantList &messages)
{
    ChatModel snapshot;
    snapshot.loadHistory(messages);
    // 快照已把结果配对进 toolCall；删掉此前残留的孤儿 toolResult，避免同一结果出现两张卡。
    for (int row = m_messages.size() - 1; row >= 0; --row) {
        if (m_messages.at(row).msgType != QStringLiteral("toolResult"))
            continue;
        const QString orphanId = m_messages.at(row).toolCallId;
        if (orphanId.isEmpty())
            continue;
        bool covered = false;
        for (const ChatMessage &incoming : snapshot.m_messages) {
            if (incoming.msgType == QStringLiteral("toolCall")
                && incoming.toolCallId == orphanId) {
                covered = true;
                break;
            }
        }
        if (!covered)
            continue;
        beginRemoveRows(QModelIndex(), row, row);
        m_messages.removeAt(row);
        endRemoveRows();
        if (m_streamFlushRow > row)
            --m_streamFlushRow;
        emit countChanged();
    }

    auto sameMessage = [](const ChatMessage &left, const ChatMessage &right) {
        if (left.msgType != right.msgType || left.role != right.role)
            return false;
        if (left.msgType == QLatin1String("toolCall")) {
            if (!left.toolCallId.isEmpty() && !right.toolCallId.isEmpty())
                return left.toolCallId == right.toolCallId;
            return left.toolName == right.toolName && left.toolArgs == right.toolArgs;
        }
        if (left.msgType == QLatin1String("question"))
            return !left.questionId.isEmpty() && left.questionId == right.questionId;
        if (left.msgType == QLatin1String("text")) {
            if (left.content == right.content)
                return true;
            // A live assistant row can be ahead of or behind the last persisted snapshot.
            return left.role == QLatin1String("assistant")
                && (left.isStreaming || right.isStreaming)
                && (!left.content.isEmpty() || !right.content.isEmpty())
                && (left.content.startsWith(right.content)
                    || right.content.startsWith(left.content));
        }
        return left.toolCallId == right.toolCallId
            && left.toolName == right.toolName && left.content == right.content;
    };

    auto updateFromSnapshot = [this](int row, const ChatMessage &incoming) {
        if (row < 0 || row >= m_messages.size())
            return false;
        ChatMessage &current = m_messages[row];
        if (current.msgType == QLatin1String("toolCall")
            && incoming.msgType == QLatin1String("toolCall")) {
            const bool isCancelled = current.isCancelled || incoming.isCancelled;
            const QString resultText = !incoming.toolResultText.isEmpty()
                && (isCancelled || incoming.toolResultText.size() >= current.toolResultText.size())
                ? incoming.toolResultText : current.toolResultText;
            const bool hasResult = current.hasToolResult || incoming.hasToolResult;
            const bool isError = !isCancelled && (current.isError || incoming.isError);
            if (current.toolArgs.isEmpty())
                current.toolArgs = incoming.toolArgs;
            const bool changed = current.toolResultText != resultText
                || current.hasToolResult != hasResult || current.isError != isError
                || current.isCancelled != isCancelled;
            current.toolResultText = resultText;
            current.hasToolResult = hasResult;
            current.isError = isError;
            current.isCancelled = isCancelled;
            if (changed) {
                const QModelIndex idx = index(row);
                emit dataChanged(idx, idx,
                                 {IsErrorRole, ToolResultTextRole, HasToolResultRole, IsCancelledRole,
                                  ToolArgsRole});
                emit toolCallChanged(row, this->messages().at(row).toMap());
                emit messagePayloadChanged();
            }
            return changed;
        }

        bool changed = false;
        if (current.msgType == QLatin1String("text") && current.isStreaming
            && incoming.content.startsWith(current.content)) {
            const QString accumulated = current.content
                + (m_streamFlushRow == row ? m_streamPending : QString());
            if (incoming.content.startsWith(accumulated))
                appendStreamChunk(incoming.content.mid(accumulated.size()));
        } else if (current.msgType == QLatin1String("text") && !current.isStreaming
                   && incoming.content.startsWith(current.content)
                   && current.content != incoming.content) {
            current.content = incoming.content;
            changed = true;
        }
        if (current.msgType == QLatin1String("text")
            && current.isIntermediate != incoming.isIntermediate) {
            current.isIntermediate = incoming.isIntermediate;
            changed = true;
        }
        if (current.artifacts != incoming.artifacts && !incoming.artifacts.isEmpty()) {
            current.artifacts = incoming.artifacts;
            changed = true;
        }
        if (current.msgType == QLatin1String("question")
            && (current.questionStatus != incoming.questionStatus
                || current.questionAnswer != incoming.questionAnswer)) {
            current.questionStatus = incoming.questionStatus;
            current.questionAnswer = incoming.questionAnswer;
            changed = true;
        }
        if (changed) {
            const QModelIndex idx = index(row);
            emit dataChanged(idx, idx, {ContentRole, IsIntermediateRole, ArtifactsRole,
                                        QuestionStatusRole, QuestionAnswerRole});
            emit messagePayloadChanged();
        }
        return changed;
    };

    int cursor = 0;
    bool foundExistingAnchor = m_messages.isEmpty();
    for (const ChatMessage &incoming : snapshot.m_messages) {
        int match = -1;
        const int searchStart = foundExistingAnchor ? cursor : 0;
        for (int row = searchStart; row < m_messages.size(); ++row) {
            if (sameMessage(m_messages.at(row), incoming)) {
                match = row;
                break;
            }
        }
        if (match >= 0) {
            foundExistingAnchor = true;
            updateFromSnapshot(match, incoming);
            cursor = match + 1;
            continue;
        }
        // chat.history can return a larger tail window than the one originally
        // loaded. Ignore its older prefix until it overlaps the live model.
        if (!foundExistingAnchor)
            continue;

        // Do not append a duplicate of a live row that has not yet reached the
        // persisted history tail, including a streamed assistant answer.
        bool alreadyPresent = false;
        for (const ChatMessage &current : m_messages) {
            if (sameMessage(current, incoming)) {
                alreadyPresent = true;
                break;
            }
        }
        if (alreadyPresent)
            continue;

        int insertAt = m_messages.size();
        // Preserve server order when a missed live event sits before a later
        // row that is already present in the model.
        for (int nextIncoming = cursor; nextIncoming < snapshot.m_messages.size();
             ++nextIncoming) {
            int nextExisting = -1;
            for (int row = cursor; row < m_messages.size(); ++row) {
                if (sameMessage(m_messages.at(row), snapshot.m_messages.at(nextIncoming))) {
                    nextExisting = row;
                    break;
                }
            }
            if (nextExisting >= 0) {
                insertAt = nextExisting;
                break;
            }
        }
        if (insertAt == m_messages.size()) {
            // Keep an empty local stream placeholder after server-persisted rows.
            while (insertAt > cursor && m_messages.at(insertAt - 1).isStreaming)
                --insertAt;
        }
        const int row = insertAt;
        beginInsertRows(QModelIndex(), row, row);
        m_messages.insert(row, incoming);
        endInsertRows();
        if (m_streamFlushRow >= row)
            ++m_streamFlushRow;
        emit countChanged();
        if (incoming.msgType == QLatin1String("toolCall"))
            emit toolCallChanged(row, this->messages().at(row).toMap());
        emit messagePayloadChanged();
        cursor = row + 1;
    }
}

void ChatModel::loadHistory(const QVariantList &messages)
{
    m_streamFlushTimer.stop();
    m_streamFlushRow = -1;
    m_streamDirty = false;
    m_streamPending.clear();
    const bool wasStreaming = m_streaming;
    m_streaming = false;

    beginResetModel();
    m_messages.clear();
    m_messages.reserve(messages.count());

    for (const QVariant &v : messages) {
        const QVariantMap m = v.toMap();
        const QString mtype = m.value(QStringLiteral("msgType")).toString();

        if (mtype == QLatin1String("toolCall")) {
            const QString toolName = m.value(QStringLiteral("toolName")).toString();
            const QString toolCallId = m.value(QStringLiteral("toolCallId")).toString();
            if (toolName == QLatin1String("ask_user")) {
                QString question;
                QString header;
                QVariantList options;
                bool multi = false;
                bool allowText = true;
                if (parseAskUserArgs(m.value(QStringLiteral("toolArgs")).toString(), &question,
                                     &options, &multi, &allowText, &header)) {
                    for (int i = m_messages.count() - 1; i >= 0; --i) {
                        const ChatMessage &prev = m_messages[i];
                        if (prev.msgType == QStringLiteral("toolCall")
                            || prev.msgType == QStringLiteral("toolResult")
                            || prev.msgType == QStringLiteral("question")) {
                            continue;
                        }
                        if (prev.msgType == QStringLiteral("text")
                            && prev.role == QStringLiteral("assistant")
                            && !prev.isIntermediate) {
                            m_messages[i].isIntermediate = true;
                        }
                        break;
                    }

                    ChatMessage questionMsg;
                    questionMsg.role = QStringLiteral("assistant");
                    questionMsg.timestamp = QDateTime::currentDateTime();
                    questionMsg.msgType = QStringLiteral("question");
                    questionMsg.questionId = toolCallId;
                    questionMsg.questionText = question;
                    questionMsg.questionHeader = header;
                    questionMsg.questionOptions = options;
                    questionMsg.questionMulti = multi;
                    questionMsg.questionAllowText = allowText;
                    questionMsg.questionStatus = QStringLiteral("pending");
                    questionMsg.isError = false;
                    m_messages.append(questionMsg);
                    continue;
                }
            }

            for (int i = m_messages.count() - 1; i >= 0; --i) {
                const ChatMessage &prev = m_messages[i];
                if (prev.msgType == QStringLiteral("toolCall")
                    || prev.msgType == QStringLiteral("toolResult")) {
                    continue;
                }
                if (prev.msgType == QStringLiteral("text")
                    && prev.role == QStringLiteral("assistant") && !prev.isIntermediate) {
                    m_messages[i].isIntermediate = true;
                }
                break;
            }

            ChatMessage msg;
            msg.role = QStringLiteral("assistant");
            msg.timestamp = QDateTime::currentDateTime();
            msg.msgType = QStringLiteral("toolCall");
            msg.toolName = m.value(QStringLiteral("toolName")).toString();
            msg.toolArgs = m.value(QStringLiteral("toolArgs")).toString();
            msg.toolCallId = m.value(QStringLiteral("toolCallId")).toString();
            msg.isError = false;
            msg.hasToolResult = false;
            m_messages.append(msg);
            continue;
        }

        if (mtype == QLatin1String("toolResult")) {
            const QString toolCallId = m.value(QStringLiteral("toolCallId")).toString();
            const QString toolName = m.value(QStringLiteral("toolName")).toString();
            const QString content = m.value(QStringLiteral("content")).toString();

            if (toolName == QLatin1String("ask_user")) {
                bool mergedQuestion = false;
                for (int i = m_messages.count() - 1; i >= 0; --i) {
                    if (m_messages[i].msgType != QStringLiteral("question")
                        || m_messages[i].questionId != toolCallId) {
                        continue;
                    }
                    QString status = QStringLiteral("answered");
                    QString answer = content;
                    QJsonParseError parseError;
                    const QJsonDocument document =
                        QJsonDocument::fromJson(content.toUtf8(), &parseError);
                    if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                        const QJsonObject object = document.object();
                        const QString reported =
                            object.value(QStringLiteral("status")).toString();
                        if (!reported.isEmpty())
                            status = reported;
                        answer = formatQuestionAnswer(object.value(QStringLiteral("answer")));
                    }
                    if (status == QLatin1String("skipped") && answer.isEmpty())
                        answer = QStringLiteral("已跳过");
                    if (status == QLatin1String("timeout") && answer.isEmpty())
                        answer = QStringLiteral("等待超时");
                    if (status == QLatin1String("aborted") && answer.isEmpty())
                        answer = QStringLiteral("已取消");
                    if (answer.isEmpty())
                        answer = content;
                    m_messages[i].questionStatus = status;
                    m_messages[i].questionAnswer = answer;
                    mergedQuestion = true;
                    break;
                }
                if (mergedQuestion)
                    continue;
            }

            bool merged = false;
            for (int i = m_messages.count() - 1; i >= 0; --i) {
                if (m_messages[i].msgType == QStringLiteral("toolCall")
                    && ((!toolCallId.isEmpty() && m_messages[i].toolCallId == toolCallId)
                        || (toolCallId.isEmpty() && !toolName.isEmpty()
                            && m_messages[i].toolCallId.isEmpty()
                            && m_messages[i].toolName == toolName
                            && !m_messages[i].hasToolResult))) {
                    setToolResult(m_messages[i], content,
                                  m.value(QStringLiteral("isError")).toBool());
                    merged = true;
                    break;
                }
            }
            if (merged)
                continue;

            if (toolCallId.isEmpty() && !toolName.isEmpty()) {
                for (int i = m_messages.count() - 1; i >= 0; --i) {
                    if (m_messages[i].msgType != QStringLiteral("toolCall")
                        || m_messages[i].toolCallId.isEmpty()
                        || m_messages[i].toolName != toolName) {
                        continue;
                    }
                    setToolResult(m_messages[i], content,
                                  m.value(QStringLiteral("isError")).toBool());
                    merged = true;
                    break;
                }
            }
            if (merged)
                continue;

            ChatMessage msg;
            msg.role = QStringLiteral("tool");
            msg.content = content;
            msg.timestamp = QDateTime::currentDateTime();
            msg.msgType = QStringLiteral("toolResult");
            msg.toolName = m.value(QStringLiteral("toolName")).toString();
            msg.toolCallId = toolCallId;
            setToolResult(msg, content, m.value(QStringLiteral("isError")).toBool());
            m_messages.append(msg);
            continue;
        }

        ChatMessage msg;
        msg.role = m.value(QStringLiteral("role")).toString();
        msg.content = msg.role == QLatin1String("user")
                          ? chatDisplayContent(m.value(QStringLiteral("content")).toString())
                          : m.value(QStringLiteral("content")).toString();

        // An aborted run can be represented once by the live stream and once
        // by its persisted final assistant record. Keep one visible copy when
        // history contains the same adjacent assistant message twice.
        if (msg.role == QLatin1String("assistant") && !msg.content.isEmpty()
            && !m_messages.isEmpty()) {
            const ChatMessage &previous = m_messages.constLast();
            if (previous.msgType == QLatin1String("text")
                && previous.role == QLatin1String("assistant") && previous.content == msg.content)
                continue;
        }
        msg.timestamp = QDateTime::currentDateTime();
        msg.msgType = QStringLiteral("text");
        msg.isError = false;
        msg.artifacts = m.value(QStringLiteral("artifacts")).toList();
        // 服务端历史行没有 artifacts 时，用客户端自己检测到的那份兜底，
        // 避免一次历史重载把已经显示出来的产物清单抹掉。
        if (msg.role == QLatin1String("assistant") && msg.artifacts.isEmpty()
            && !m_detectedArtifacts.isEmpty() && msg.content == m_detectedArtifactsContent) {
            msg.artifacts = m_detectedArtifacts;
        }
        m_messages.append(msg);
    }

    endResetModel();
    emit countChanged();
    if (wasStreaming)
        emit isStreamingChanged();
    emit messagePayloadChanged();
}

// ── Streaming ────────────────────────────────────────────────────────
//
// 设计要点（既要保留 Markdown 渲染、又要避免长文本流式时卡死）：
//
//   - 朴素 `text: content` + `textFormat: MarkdownText` 绑定：每次 dataChanged
//     都会触发 QTextDocument::setMarkdown(整段)，O(N) 全量 reparse + 全量 block layout，
//     长文本下单次重排就能在主线程同步阻塞数百毫秒到几秒，整窗 UI 卡死。
//
//   - 当前方案（增量 insert + 终态精排）：
//       * 流式期间：QML 端 textFormat = PlainText，且 bubbleText.text 不再 binding
//         到 content；ChatModel 在 flush 时通过 streamFlushed(row, delta) signal
//         把「自上次 flush 以来的新增片段」推给 QML，delegate 调用
//         TextEdit::insert(length, delta) 局部追加，QTextDocument 只对追加段做
//         增量 layout，不重排已有内容。
//       * 流式结束：emit dataChanged(ContentRole, IsStreamingRole) 让 QML 组件拿到
//         完整文本；组件会延迟做最终 Markdown 精排，超长内容则继续保留纯文本。
//       * m_messages[row].content 仍持有完整累积副本，便于 delegate 滚出滚回重建、
//         或之后 historyLoaded / 重新查看会话时一次性 onCompleted 注入完整文本。

int ChatModel::streamFlushIntervalMsFor(int contentLen)
{
    // 自适应节流：内容越长，单次 layout / 度量 / 粘底滚动越贵，间隔越宽。
    //   < ~7.5KB        → 30ms   （≈33Hz，逐字打字感）
    //   7.5KB ~ 250KB   → 线性放宽
    //   ≥ 250KB         → 1000ms （封顶，避免超长文本度量吃掉整帧）
    const int v = contentLen / 250;
    if (v < 30)
        return 30;
    if (v > 1000)
        return 1000;
    return v;
}

void ChatModel::beginStreaming()
{
    if (!m_streaming) {
        m_streaming = true;
        emit isStreamingChanged();
        const int idx = m_messages.count();
        beginInsertRows(QModelIndex(), idx, idx);
        ChatMessage msg;
        msg.role = QStringLiteral("assistant");
        msg.content = QString();
        msg.timestamp = QDateTime::currentDateTime();
        msg.msgType = QStringLiteral("text");
        msg.isError = false;
        msg.isStreaming = true;
        m_messages.append(msg);
        endInsertRows();
        emit countChanged();
    }
}

void ChatModel::flushStream()
{
    m_streamDirty = false;
    if (m_streamFlushRow < 0 || m_streamFlushRow >= m_messages.count()) {
        m_streamFlushRow = -1;
        m_streamPending.clear();
        return;
    }
    if (!m_streamPending.isEmpty()) {
        // 关键不变量：m_messages[row].content 始终等于「已经 emit 给 QML 的累积」，
        // 即 QML 端 bubbleText 应当已经显示的内容。pending 是「未 emit 的尾部」。
        // 这里先把 pending 合并进 content，再 emit；之后 onCompleted 用 content
        // 注入新建/回收重建的 delegate 时，与后续 streamFlushed 不会有重复区段。
        m_messages[m_streamFlushRow].content += m_streamPending;
        emit streamFlushed(m_streamFlushRow, m_streamPending);
        m_streamPending.clear();
    }
    // 流式期间不再广播 ContentRole：可见 delegate 已通过 streamFlushed(delta)
    // 命令式追加，滚出后重建的 delegate 会直接读取 model 中最新 content。
    // 等流式结束再一次性 emit ContentRole，避免 QML 每个 flush 都重新评估整段文本。
    emit messagePayloadChanged();
}

void ChatModel::appendStreamChunk(const QString &chunk)
{
    if (chunk.isEmpty())
        return;
    if (!m_streaming)
        beginStreaming();
    if (m_messages.isEmpty() || m_messages.last().role != QLatin1String("assistant")
        || m_messages.last().msgType != QLatin1String("text")) {
        // 上一条助手文本之后插了工具卡片（同一条 assistant 消息的 text + toolCall
        // 被拆成两行）：迟到的完整文本快照会落进「新建一行」分支，导致正文重复。
        // 本轮已渲染过同样内容就不再开新行。
        if (isDuplicateAssistantText(m_messages, chunk))
            return;
        const int idx = m_messages.count();
        beginInsertRows(QModelIndex(), idx, idx);
        ChatMessage msg;
        msg.role = QStringLiteral("assistant");
        msg.content = QString();
        msg.timestamp = QDateTime::currentDateTime();
        msg.msgType = QStringLiteral("text");
        msg.isError = false;
        msg.isStreaming = true;
        m_messages.append(msg);
        endInsertRows();
        emit countChanged();
    } else if (!m_messages.last().isStreaming) {
        m_messages.last().isStreaming = true;
        const QModelIndex idx = index(m_messages.count() - 1);
        emit dataChanged(idx, idx, {IsStreamingRole});
    }

    const int last = m_messages.count() - 1;

    // Some gateway versions label a cumulative assistant snapshot as a
    // delta. Normalize it against what has already reached the UI so a
    // stop/final event cannot duplicate the complete response.
    QString accumulated;
    if (m_streamFlushRow == last)
        accumulated = m_messages[last].content + m_streamPending;
    QString normalizedChunk = chunk;
    if (!accumulated.isEmpty()) {
        if (chunk == accumulated || accumulated.startsWith(chunk))
            return;
        if (chunk.startsWith(accumulated))
            normalizedChunk = chunk.mid(accumulated.length());
    }
    if (normalizedChunk.isEmpty())
        return;
    if (m_streamFlushRow >= 0 && m_streamFlushRow != last && m_streamFlushRow < m_messages.count()
        && !m_streamPending.isEmpty()) {
        // 切到新一行（如 toolCall 后又开始流式）：先把上一行尚未 emit 的残余 delta
        // 合并进上一行 content 并推送出去，否则 QML 端那一行末尾会缺最后一小段文字。
        m_messages[m_streamFlushRow].content += m_streamPending;
        emit streamFlushed(m_streamFlushRow, m_streamPending);
        const QModelIndex prevIdx = index(m_streamFlushRow);
        emit dataChanged(prevIdx, prevIdx, {ContentRole});
    }
    if (m_streamFlushRow != last) {
        m_streamPending.clear();
    }
    // 注意：content 不在这里追加，只在 flushStream / endStreaming 把 pending
    // 合并进去时才推进，确保 content == 「已 emit 给 QML 的累积」不变量。
    m_streamPending += normalizedChunk;
    m_streamFlushRow = last;
    m_streamDirty = true;

    // 节流间隔随内容长度自适应放宽，详见 streamFlushIntervalMsFor()。
    if (!m_streamFlushTimer.isActive()) {
        // 起跳节流：定时器空闲时第一个 chunk 立即可见，再开始节流窗口
        flushStream();
        // flushStream 已把 pending 合并进 content
        const int len = m_messages[last].content.length();
        m_streamFlushTimer.setInterval(streamFlushIntervalMsFor(len));
        m_streamFlushTimer.start();
    }
    // 定时器正在跑：仅累积，timeout 回调里会续期。
}

void ChatModel::endStreaming()
{
    if (!m_streaming)
        return;
    m_streaming = false;
    emit isStreamingChanged();
    m_streamFlushTimer.stop();
    m_streamDirty = false;
    if (m_messages.isEmpty()) {
        m_streamFlushRow = -1;
        m_streamPending.clear();
        return;
    }
    const int last = m_messages.count() - 1;
    // 关键顺序：先把残留 delta 合并进 content + 推给 QML，让 bubbleText insert 到末尾；
    // 之后再翻 IsStreamingRole：QML 端单 WebEngine 聊天区会用完整 content
    // 做最终 Markdown 渲染；流式阶段只追加纯文本 delta。
    if (m_streamFlushRow == last && !m_streamPending.isEmpty()) {
        m_messages[last].content += m_streamPending;
        emit streamFlushed(last, m_streamPending);
        m_streamPending.clear();
    }
    if (m_messages[last].isStreaming)
        m_messages[last].isStreaming = false;
    const QModelIndex idx = index(last);
    emit dataChanged(idx, idx, {ContentRole, IsStreamingRole});
    emit messagePayloadChanged();
    m_streamFlushRow = -1;
    m_streamPending.clear();
}

bool ChatModel::isStreaming() const
{
    return m_streaming;
}
