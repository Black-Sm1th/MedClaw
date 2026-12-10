#ifndef CHAT_MESSAGE_VISIBILITY_H
#define CHAT_MESSAGE_VISIBILITY_H

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

namespace ChatMessageVisibility {

inline QString stripSystemEventPrefix(const QString &text)
{
    if (!text.startsWith(QLatin1String("System: ")))
        return text;

    // OpenClaw prefixes every event line and separates the block from the prompt
    // with a blank line. Match the known headers in transcripts without a kind.
    static const QRegularExpression eventBlock(QStringLiteral(
        R"(\ASystem: \[\d{4}-\d{2}-\d{2}[ T]\d{2}:\d{2}:\d{2}(?:Z| [^\]\r\n]+)?\] )"
        R"((?:\[Post-compaction context refresh\]|Exec (?:completed|failed) \([a-z0-9-]{1,8}, )"
        R"((?:code -?\d+|signal [^\s)]+)\)(?: :: [^\r\n]*)?))"
        R"((?:\r?\nSystem:(?: [^\r\n]*)?)*(?:\r?\n\r?\n|(?:\r?\n)?\z))"));
    const QRegularExpressionMatch match = eventBlock.match(text);
    if (!match.hasMatch())
        return text;

    // A background wake can append its own prompt where user text would go.
    static const QRegularExpression backgroundPrompt(QStringLiteral(
        R"rx(\A(?:)rx"
        R"rx(Read HEARTBEAT\.md if it exists \(workspace context\)\. Follow it strictly\. )rx"
        R"rx(Do not infer or repeat old tasks from prior chats\. If nothing needs attention, reply HEARTBEAT_OK\.)rx"
        R"rx((?:\r?\nWhen reading HEARTBEAT\.md, use workspace file [^\r\n]+ \(exact case\)\. )rx"
        R"rx(Do not read docs/heartbeat\.md\.)?)rx"
        R"rx(|An async command you ran earlier has completed\. The result is shown in the system messages above\. )rx"
        R"rx((?:Handle the result internally\. Do not relay it to the user unless explicitly requested\.|)rx"
        R"rx(Please relay the command output to the user in a helpful way\. If the command succeeded, )rx"
        R"rx(share the relevant output\. If it failed, explain what went wrong\.))rx"
        R"rx()(?:(?:\r?\n){1,2}Current time: [^\r\n]+)?\z)rx"));
    const QString body = text.mid(match.capturedEnd());
    const QString trimmed = body.trimmed();
    return trimmed.isEmpty() || backgroundPrompt.match(trimmed).hasMatch() ? QString() : body;
}

inline QString userVisibleText(const QString &text)
{
    const QString body = stripSystemEventPrefix(text);
    const QString marker = QStringLiteral("\n用户任务：\n");
    const int markerIndex = body.indexOf(marker);
    if (markerIndex < 0)
        return body;

    const QString prefix = body.left(markerIndex);
    const bool isInjectedPrompt = prefix.contains(
                                      QStringLiteral("本任务的工作目录（也是输出文件目录）："))
                                  || prefix.startsWith(
                                      QStringLiteral("你是这个协作任务的主控 agent。"));
    if (!isInjectedPrompt)
        return body;

    return body.mid(markerIndex + marker.length()).trimmed();
}

inline bool isInternalMessage(const QJsonObject &message)
{
    if (message.value(QStringLiteral("role")).toString().trimmed().toLower()
        != QLatin1String("user"))
        return false;

    for (const QString &key : {QStringLiteral("provenance"), QStringLiteral("inputProvenance")}) {
        if (message.value(key).toObject().value(QStringLiteral("kind")).toString()
            == QLatin1String("inter_session"))
            return true;
    }

    QString text;
    bool hasNonTextContent = false;
    const QJsonValue content = message.value(QStringLiteral("content"));
    if (content.isString()) {
        text = content.toString();
    } else {
        for (const QJsonValue &block : content.toArray()) {
            const QJsonObject item = block.toObject();
            if (item.value(QStringLiteral("type")).toString() == QLatin1String("text"))
                text += item.value(QStringLiteral("text")).toString() + QLatin1Char('\n');
            else
                hasNonTextContent = true;
        }
    }
    if (text.isEmpty())
        text = message.value(QStringLiteral("text")).toString();
    const QString body = stripSystemEventPrefix(text);
    if (!hasNonTextContent && !text.isEmpty() && body.isEmpty())
        return true;
    text = body.trimmed();
    // Older histories omit provenance. Require the runtime envelope, not
    // words such as "subagent" that a real user may legitimately write.
    return (text.startsWith(QLatin1String("OpenClaw runtime context (internal):"))
            || text.startsWith(QLatin1String("[Internal task completion event]")))
        && text.contains(QLatin1String("<<<BEGIN_UNTRUSTED_CHILD_RESULT>>>"))
        && text.contains(QLatin1String("<<<END_UNTRUSTED_CHILD_RESULT>>>"));
}

/// Message kinds used by the gateway transcript contract for non-user-facing
/// system injections.
inline bool isHiddenSystemMessage(const QJsonObject &message)
{
    const QString kind = message.value(QStringLiteral("kind")).toString()
                             .trimmed().toLower();
    return kind == QLatin1String("system-event")
        || kind == QLatin1String("system-turn");
}

inline bool shouldHideMessage(const QJsonObject &message)
{
    return isInternalMessage(message) || isHiddenSystemMessage(message);
}

} // namespace ChatMessageVisibility
#endif
