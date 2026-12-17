/**
 * @file gateway_client.cpp
 * @brief WebSocket 主类（总大类） —— 实现
 *
 * 本文件实现 GatewayClient 的完整逻辑，按职责划分为以下区域：
 *   1. 构造 / 析构
 *   2. 属性访问器
 *   3. 连接生命周期（连接、断开、错误处理）
 *   4. 协议握手（challenge → connect → hello-ok）
 *   5. 入站消息分发（事件 / 响应路由）
 *   6. 出站请求发送（统一 RPC 接口）
 *   7. 业务方法（会话管理、历史加载、聊天发送）
 */
#include "gateway_client.h"
#include "gateway_recovery_probe.h"
#include "product_config.h"
#include "chat_message_visibility.h"
#include <QAbstractSocket>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QTextStream>
#include <algorithm>
#include <functional>
#include <limits>
#include <QVariantMap>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <shellapi.h>
#endif

namespace {

// A Gateway restart briefly makes the local port unavailable.  Treat that as a
// reconnect window first; only run the service-recovery script after repeated
// direct WebSocket attempts have failed.  This prevents normal config/tool/account
// restarts from being mistaken for a stopped Windows service.
constexpr int kLocalGatewayRecoveryFailureThreshold = 6;
constexpr int kLocalGatewayRestartGraceMs = 500;

QString knowledgeBaseDiagnosticUserTag(const QString &userId)
{
    if (userId.trimmed().isEmpty())
        return QStringLiteral("<none>");
    return QString::fromLatin1(QCryptographicHash::hash(
        userId.trimmed().toUtf8(), QCryptographicHash::Sha256).toHex().left(12));
}

QString knowledgeBaseDiagnosticDirectoryTag(const QString &dataDir)
{
    static const QRegularExpression userDirectoryPattern(
        QStringLiteral("/users/([0-9a-fA-F]{64})$"));
    const QRegularExpressionMatch match = userDirectoryPattern.match(
        dataDir.trimmed().replace(QLatin1Char('\\'), QLatin1Char('/')));
    return match.hasMatch() ? match.captured(1).left(12) : QStringLiteral("<unscoped>");
}

struct ElevatedGatewayRestartState {
    void *process = nullptr;
    bool commandFinished = false;
    bool commandSucceeded = false;
    bool completed = false;
    int elapsedMs = 0;
    int lastProgressLogMs = 0;
    bool hasPortState = false;
    bool lastPortListening = false;

    ~ElevatedGatewayRestartState()
    {
#ifdef Q_OS_WIN
        if (process)
            CloseHandle(static_cast<HANDLE>(process));
#endif
    }
};

QString sanitizeGatewayDiagnostic(QString text)
{
    static const QList<QRegularExpression> redactionPatterns{
        QRegularExpression(QString::fromLatin1(
            R"RX((?i)(\bBearer\s+)[^\s,;]+)RX")),
        QRegularExpression(QString::fromLatin1(
            R"RX((?i)(["']?\b(?:api[_-]?key|access[_-]?token|refresh[_-]?token|client[_-]?secret|authorization|password|secret|token)\b["']?\s*[:=]\s*)(?:"[^"]*"|'[^']*'|[^\s,;}]+))RX")),
        QRegularExpression(QString::fromLatin1(
            R"RX((?i)(--(?:api[-_]?key|access[-_]?token|refresh[-_]?token|client[-_]?secret|authorization|password|secret|token)(?:=|\s+))(?:"[^"]*"|'[^']*'|[^\s,;]+))RX")),
        QRegularExpression(QString::fromLatin1(
            R"RX((?i)()(?:sk-|tvly-)[A-Za-z0-9_-]{10,})RX"))
    };
    for (const QRegularExpression &pattern : redactionPatterns) {
        QRegularExpressionMatchIterator matches = pattern.globalMatch(text);
        QString redacted;
        qsizetype offset = 0;
        while (matches.hasNext()) {
            const QRegularExpressionMatch match = matches.next();
            redacted += text.mid(offset, match.capturedStart() - offset);
            redacted += match.captured(1) + QStringLiteral("[REDACTED]");
            offset = match.capturedEnd();
        }
        if (offset > 0)
            text = redacted + text.mid(offset);
    }
    return text;
}

QString gatewayEndpointForLog(const QString &url)
{
    const QUrl endpoint(url);
    // Never persist URL user info, paths, query parameters or fragments.
    return QStringLiteral("scheme=%1 host=%2 port=%3")
        .arg(endpoint.scheme(), endpoint.host()).arg(endpoint.port(18789));
}

QString gatewayErrorCodeForLog(const QString &code)
{
    static const QRegularExpression safeCode(QStringLiteral("^[A-Z][A-Z0-9_]{0,63}$"));
    return safeCode.match(code).hasMatch() ? code : QStringLiteral("<unspecified>");
}

bool shouldLogGatewayRetry(int failures)
{
    // Preserve the first recovery cycle, then limit indefinite reconnect noise.
    return failures <= kLocalGatewayRecoveryFailureThreshold || failures % 10 == 0;
}

void appendGatewayRecoveryLog(const QString &logPath, const QString &event,
                             const QString &details = QString())
{
    QDir().mkpath(QFileInfo(logPath).absolutePath());
    QFile file(logPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
        return;

    const QString timestamp = QDateTime::currentDateTime().toString(
        QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    QByteArray entry = QStringLiteral("%1 [AetherStudy] %2")
        .arg(timestamp, sanitizeGatewayDiagnostic(event)).toUtf8();
    const QString safeDetails = sanitizeGatewayDiagnostic(details).trimmed();
    if (!safeDetails.isEmpty()) {
        entry += QByteArrayLiteral("\n");
        entry += safeDetails.right(8192).toUtf8();
    }
    entry += QByteArrayLiteral("\n");
    file.write(entry);
}

QString gatewayServiceSnapshot()
{
#ifdef Q_OS_WIN
    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT systemDirectoryLength = GetSystemDirectoryW(
        systemDirectory, static_cast<UINT>(MAX_PATH));
    if (systemDirectoryLength == 0
        || systemDirectoryLength >= static_cast<UINT>(MAX_PATH)) {
        return QStringLiteral("GetSystemDirectoryW failed: %1").arg(GetLastError());
    }
    const QString program = QDir(QString::fromWCharArray(systemDirectory))
        .absoluteFilePath(QStringLiteral("sc.exe"));
    QProcess process;
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
    const QStringList queryArguments{
        QStringLiteral("queryex"), QStringLiteral("AetherClawGateway")
    };
    process.start(program, queryArguments);
    if (!process.waitForStarted(2000))
        return QStringLiteral("sc.exe queryex could not start: %1").arg(process.errorString());
    if (!process.waitForFinished(4000)) {
        process.kill();
        process.waitForFinished(1000);
        return QStringLiteral("sc.exe queryex timed out");
    }
    QString output = QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed();
    const QString error = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    if (output.isEmpty() && !error.isEmpty())
        output = error;
    if (output.isEmpty())
        output = QStringLiteral("sc.exe queryex returned no output");

    QProcess configProcess;
    configProcess.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
    configProcess.start(program,
        {QStringLiteral("qc"), QStringLiteral("AetherClawGateway")});
    if (configProcess.waitForStarted(2000) && configProcess.waitForFinished(4000)) {
        const QString config = QString::fromLocal8Bit(
            configProcess.readAllStandardOutput()).trimmed();
        if (!config.isEmpty())
            output += QStringLiteral("\nService configuration:\n%1").arg(config);
    } else if (configProcess.state() != QProcess::NotRunning) {
        configProcess.kill();
        configProcess.waitForFinished(1000);
        output += QStringLiteral("\nsc.exe qc timed out");
    }
    return output;
#else
    return QStringLiteral("service diagnostics are only available on Windows");
#endif
}

void logGatewayProcessStart(QProcess *process, const QString &program,
                            const QStringList &arguments,
                            const QString &workingDirectory,
                            const QString &logPath,
                            const QString &event)
{
    const QString safeArguments = sanitizeGatewayDiagnostic(arguments.join(QLatin1Char(' ')));
    appendGatewayRecoveryLog(logPath, event,
        QStringLiteral("program=%1 arguments=%2 workingDirectory=%3")
            .arg(program, safeArguments, workingDirectory));
    QObject::connect(process, &QProcess::started, process,
        [process, logPath, event]() {
            appendGatewayRecoveryLog(logPath, event + QStringLiteral(".process-started"),
                QStringLiteral("pid=%1").arg(process->processId()));
        });
    QObject::connect(process, &QProcess::errorOccurred, process,
        [process, logPath, event](QProcess::ProcessError error) {
            appendGatewayRecoveryLog(logPath, event + QStringLiteral(".process-error"),
                QStringLiteral("error=%1 detail=%2")
                    .arg(static_cast<int>(error)).arg(process->errorString()));
        });
    QObject::connect(process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), process,
        [logPath, event](int exitCode, QProcess::ExitStatus status) {
            appendGatewayRecoveryLog(logPath, event + QStringLiteral(".process-finished"),
                QStringLiteral("exitCode=%1 exitStatus=%2")
                    .arg(exitCode)
                    .arg(status == QProcess::NormalExit
                             ? QStringLiteral("normal") : QStringLiteral("crashed")));
        });
    process->start(program, arguments);
}

QString gatewayRuntimeLogInventory(const QString &stateDir)
{
    const QDir logDir(QDir(stateDir).absoluteFilePath(QStringLiteral("logs")));
    QFileInfoList logs = logDir.entryInfoList(
        {QStringLiteral("*.log")}, QDir::Files, QDir::Time);
    if (logs.isEmpty())
        return QStringLiteral("No *.log files found under %1").arg(logDir.absolutePath());

    QStringList entries;
    const qsizetype limit = std::min<qsizetype>(logs.size(), 8);
    for (qsizetype i = 0; i < limit; ++i) {
        const QFileInfo &info = logs.at(i);
        entries.append(QStringLiteral("%1 (%2 bytes, modified %3)")
            .arg(info.fileName())
            .arg(info.size())
            .arg(info.lastModified().toString(Qt::ISODate)));
    }
    return entries.join(QLatin1Char('\n'));
}

QString defaultOpenClawStateDir()
{
    QString stateDir = qEnvironmentVariable("OPENCLAW_STATE_DIR").trimmed();
    if (!stateDir.isEmpty())
        return stateDir;
    return QDir::home().absoluteFilePath(QStringLiteral(".openclaw"));
}

QString gatewayRuntimeLogTails(const QString &stateDir)
{
    const QDir logDir(QDir(stateDir).absoluteFilePath(QStringLiteral("logs")));
    const QFileInfoList logs = logDir.entryInfoList(
        {QStringLiteral("*.log")}, QDir::Files, QDir::Time);
    QStringList entries;
    for (const QFileInfo &info : logs) {
        if (info.fileName().compare(QStringLiteral("manual-start.log"),
                                    Qt::CaseInsensitive) == 0) {
            continue;
        }
        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        constexpr qint64 maxTailBytes = 65536;
        const qint64 fileSize = file.size();
        const qint64 offset = std::max<qint64>(0, fileSize - maxTailBytes);
        if (offset > 0 && !file.seek(offset))
            continue;
        QByteArray tail = file.read(maxTailBytes);
        QString contents = QString::fromUtf8(tail);
        if (offset > 0) {
            const qsizetype firstLine = contents.indexOf(QLatin1Char('\n'));
            contents = firstLine >= 0 ? contents.mid(firstLine + 1) : QString();
        }
        const QStringList allLines = contents.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QStringList lines;
        static const QRegularExpression diagnosticPattern(
            QStringLiteral("(?i)(error|fatal|exception|failed|crash|listen|port|unhandled|permission|denied|eaddr|spawn|exit code|exited)"));
        for (const QString &line : allLines) {
            if (diagnosticPattern.match(line).hasMatch())
                lines.append(line);
        }
        constexpr qsizetype maxLines = 30;
        if (lines.size() > maxLines)
            lines = lines.mid(lines.size() - maxLines);
        const QString safeTail = sanitizeGatewayDiagnostic(
            lines.join(QLatin1Char('\n'))).trimmed();
        if (!safeTail.isEmpty()) {
            entries.append(QStringLiteral("--- %1 (tail; %2 bytes) ---\n%3")
                .arg(info.fileName())
                .arg(fileSize)
                .arg(safeTail));
        }
        qsizetype accumulatedSize = 0;
        for (const QString &entry : entries)
            accumulatedSize += entry.size();
        if (accumulatedSize >= 12000)
            break;
    }
    return entries.isEmpty()
        ? QStringLiteral("No readable Gateway *.log tails found under %1")
              .arg(logDir.absolutePath())
        : entries.join(QLatin1Char('\n')).right(12000);
}

bool isLocalTcpPortListening(int port)
{
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, static_cast<quint16>(port));
    const bool connected = socket.waitForConnected(300);
    if (connected)
        socket.abort();
    return connected;
}

QHostAddress gatewayLoopbackAddress(const QString &url)
{
    return QUrl(url).host().compare(QStringLiteral("::1"), Qt::CaseInsensitive) == 0
        ? QHostAddress(QHostAddress::LocalHostIPv6)
        : QHostAddress(QHostAddress::LocalHost);
}

QString systemWindowsPowerShellPath()
{
#ifdef Q_OS_WIN
    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
        return {};
    return QDir(QString::fromWCharArray(systemDirectory)).absoluteFilePath(
        QStringLiteral("WindowsPowerShell/v1.0/powershell.exe"));
#else
    return {};
#endif
}

void *requestElevatedGatewayServiceRestart(const QString &logFile, QString *error)
{
#ifdef Q_OS_WIN
    SHELLEXECUTEINFOW executeInfo{};
    executeInfo.cbSize = sizeof(executeInfo);
    executeInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    executeInfo.lpVerb = L"runas";
    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT systemDirectoryLength = GetSystemDirectoryW(
        systemDirectory, static_cast<UINT>(std::size(systemDirectory)));
    if (systemDirectoryLength == 0
        || systemDirectoryLength >= static_cast<UINT>(MAX_PATH)) {
        if (error)
            *error = QStringLiteral("无法定位 Windows 系统目录，不能安全重启 Gateway 服务。");
        return nullptr;
    }
    const QString powerShellPath = QDir(QString::fromWCharArray(systemDirectory))
        .absoluteFilePath(QStringLiteral("WindowsPowerShell/v1.0/powershell.exe"));
    if (!QFileInfo(powerShellPath).isFile()) {
        if (error)
            *error = QStringLiteral("未找到 Windows PowerShell，无法重启 Gateway 服务。");
        return nullptr;
    }
    const std::wstring powerShellPathWide = powerShellPath.toStdWString();
    executeInfo.lpFile = powerShellPathWide.c_str();
    QString escapedLogFile = logFile;
    escapedLogFile.replace(QLatin1Char(0x27), QStringLiteral("''"));
    const QString script = QStringLiteral(
        "$ErrorActionPreference = 'Stop'; $logPath = '%1'; "
        "function Write-Diag([string]$message) { "
        "[System.IO.File]::AppendAllText($logPath, "
        "((Get-Date -Format 'yyyy-MM-dd HH:mm:ss.fff') + ' [AetherStudy] ' + $message + [Environment]::NewLine), "
        "[System.Text.UTF8Encoding]::new($false)) }; "
        "try { $svc = Get-CimInstance Win32_Service -Filter 'Name=''AetherClawGateway'''; "
        "if ($null -eq $svc) { throw 'Gateway service was not found' }; "
        "Write-Diag ('elevated.restart.begin state=' + $svc.State + ' pid=' + $svc.ProcessId + ' image=' + $svc.PathName); "
        "Restart-Service -Name 'AetherClawGateway' -Force; "
        "$svc = Get-CimInstance Win32_Service -Filter 'Name=''AetherClawGateway'''; "
        "Write-Diag ('elevated.restart.succeeded state=' + $svc.State + ' pid=' + $svc.ProcessId); exit 0 } "
        "catch { $safe = $_.Exception.Message -replace '(?i)(api[_-]?key|access[_-]?token|refresh[_-]?token|password|secret|authorization)(\\s*[:=]\\s*)[^\\s,;]+', '$1$2[REDACTED]'; "
        "Write-Diag ('elevated.restart.failed error=' + $safe); exit 1 }")
        .arg(escapedLogFile);
    const QByteArray scriptUtf16(
        reinterpret_cast<const char *>(script.utf16()),
        script.size() * static_cast<qsizetype>(sizeof(ushort)));
    const std::wstring parameters = QStringLiteral(
        "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass "
        "-EncodedCommand %1")
        .arg(QString::fromLatin1(scriptUtf16.toBase64())).toStdWString();
    executeInfo.lpParameters = parameters.c_str();
    executeInfo.nShow = SW_HIDE;
    if (!ShellExecuteExW(&executeInfo)) {
        const DWORD errorCode = GetLastError();
        if (error) {
            *error = errorCode == ERROR_CANCELLED
                ? QStringLiteral("用户取消了管理员授权，无法重启 Gateway 服务。")
                : QStringLiteral("无法请求管理员权限重启 Gateway 服务（Windows 错误 %1）。")
                      .arg(errorCode);
        }
        return nullptr;
    }
    return static_cast<void *>(executeInfo.hProcess);
#else
    if (error)
        *error = QStringLiteral("当前平台不支持自动重启本机 Gateway 服务。");
    return nullptr;
#endif
}

QString stripInternalPolicyBlocks(QString text)
{
    const QStringList tags{
        QStringLiteral("knowledge-base-policy"),
        QStringLiteral("workspace-policy"),
        QStringLiteral("template-parameters")
    };
    for (const QString &tag : tags) {
        const QString begin = QStringLiteral("<%1>").arg(tag);
        const QString end = QStringLiteral("</%1>").arg(tag);
        int beginPos = text.indexOf(begin);
        while (beginPos >= 0) {
            const int endPos = text.indexOf(end, beginPos + begin.size());
            text = endPos >= 0
                ? text.left(beginPos) + text.mid(endPos + end.size())
                : text.left(beginPos);
            beginPos = text.indexOf(begin);
        }
    }
    return text.trimmed();
}

QString wrapMessageWithWorkspacePolicy(const QString &message, const QString &outputDir)
{
    const QString dir = QDir::toNativeSeparators(QDir::cleanPath(outputDir));
    if (dir.isEmpty() || message.contains(QStringLiteral("<workspace-policy>")))
        return message;
    return QStringLiteral(
               "<workspace-policy>\n"
               "本次任务产物目录（绝对路径）：%1\n"
               "spawn 时把 IDENTITY 模板里的 <workspace> 替换为该路径。\n"
               "</workspace-policy>\n\n%2")
        .arg(dir, message);
}

void configureBackgroundProcess(QProcess *process)
{
#ifdef Q_OS_WIN
    process->setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) {
            args->flags |= CREATE_NO_WINDOW;
        });
#else
    Q_UNUSED(process)
#endif
}

QDir applicationInstallRoot()
{
    QDir installRoot(QCoreApplication::applicationDirPath());
    if (installRoot.dirName().compare(QStringLiteral("client"),
                                      Qt::CaseInsensitive) == 0) {
        installRoot.cdUp();
    }
    return installRoot;
}

QString defaultTaskWorkspaceRoot()
{
    QString dataRoot =
        QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (dataRoot.trimmed().isEmpty())
        dataRoot = QDir::homePath();
    return QDir(dataRoot).absoluteFilePath(ProductConfig::workspaceRootRelativePath());
}

QString resolvedBackendRoot()
{
    QString configured = qEnvironmentVariable("MEDCLAW_BACKEND_ROOT").trimmed();
    if (configured == QLatin1String("~")) {
        configured = QDir::homePath();
    } else if (configured.startsWith(QStringLiteral("~/"))
               || configured.startsWith(QStringLiteral("~\\"))) {
        configured = QDir(QDir::homePath()).filePath(configured.mid(2));
    }
    if (!configured.isEmpty())
        return QDir(configured).absolutePath();

    const QDir installRoot = applicationInstallRoot();
    const QStringList roots{
        installRoot.absoluteFilePath(QStringLiteral("runtime/backend")),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("runtime/backend")),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("../runtime/backend")),
        QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
            .absoluteFilePath(QStringLiteral("AetherStudy/runtime/backend")),
        QStringLiteral("D:/workspace/AetherStudy/runtime/backend"),
        QStringLiteral("C:/workspace/AetherStudy/runtime/backend"),
    };
    for (const QString &root : roots) {
        if (root.trimmed().isEmpty())
            continue;
        const QString script = QDir(root).filePath(
            QStringLiteral("scripts/medclaw-agent-install.mjs"));
        if (QFileInfo::exists(script))
            return QDir(root).absolutePath();
    }
    return installRoot.absoluteFilePath(QStringLiteral("runtime/backend"));
}

QString escapePowerShellSingleQuoted(const QString &s)
{
    QString out = s;
    out.replace(QLatin1Char('\''), QLatin1String("''"));
    return out;
}

QString normalizeGitCloneUrl(QString raw)
{
    raw = raw.trimmed();
    if (raw.isEmpty())
        return raw;
    if (raw.startsWith(QStringLiteral("git@")))
        return raw;
    if (!raw.toLower().contains(QStringLiteral("github.com")))
        return raw;
    const QUrl u(raw);
    if (!u.isValid())
        return raw;
    QString path = u.path();
    const int treePos = path.indexOf(QStringLiteral("/tree/"));
    if (treePos > 0)
        path = path.left(treePos);
    const int blobPos = path.indexOf(QStringLiteral("/blob/"));
    if (blobPos > 0)
        path = path.left(blobPos);
    QUrl clean = u;
    clean.setPath(path);
    clean.setQuery(QString());
    clean.setFragment(QString());
    return clean.toString();
}

QString agentWorkspaceSlug(QString name)
{
    name = name.trimmed().toLower();
    QString out;
    out.reserve(name.size());
    bool lastDash = false;
    for (const QChar ch : name) {
        if (ch.isLetterOrNumber()) {
            out.append(ch);
            lastDash = false;
        } else if (!lastDash) {
            out.append(QLatin1Char('-'));
            lastDash = true;
        }
    }
    while (out.startsWith(QLatin1Char('-')))
        out.remove(0, 1);
    while (out.endsWith(QLatin1Char('-')))
        out.chop(1);
    if (out.isEmpty())
        out = QStringLiteral("agent");
    return out.left(48);
}

const QString &defaultProjectColor()
{
    static const QString color = QStringLiteral("#73000000");
    return color;
}

QString normalizeProjectColor(QString color)
{
    color = color.trimmed().toUpper();
    const QStringList colors{
        defaultProjectColor(),
        QStringLiteral("#FF3D40"),
        QStringLiteral("#FF8D2F"),
        QStringLiteral("#56CA00"),
        QStringLiteral("#16B1FF"),
        QStringLiteral("#CA29FF")
    };
    for (const QString &allowed : colors) {
        if (color == allowed)
            return allowed;
    }
    return defaultProjectColor();
}

QVariantMap loadAgentIntro(const QString &agentId)
{
    const QString id = agentId.trimmed();
    if (id.isEmpty()
        || id == QLatin1String(".")
        || id == QLatin1String("..")
        || id.contains(QLatin1Char('/'))
        || id.contains(QLatin1Char('\\'))) {
        return {};
    }

    const QDir installRoot = applicationInstallRoot();
    const QStringList roots{
        resolvedBackendRoot(),
        installRoot.absoluteFilePath(QStringLiteral("runtime/backend")),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("runtime/backend")),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("../runtime/backend")),
        QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
            .absoluteFilePath(QStringLiteral("AetherStudy/runtime/backend")),
        QStringLiteral("D:/workspace/AetherStudy/runtime/backend"),
        QStringLiteral("C:/workspace/AetherStudy/runtime/backend"),
    };

    QString introPath;
    for (const QString &root : roots) {
        if (root.trimmed().isEmpty())
            continue;
        const QString candidate = QDir(root).filePath(
            QStringLiteral("config/agents/%1/intro.json").arg(id));
        if (QFileInfo::exists(candidate)) {
            introPath = candidate;
            break;
        }
    }
    if (introPath.isEmpty())
        return {};

    QFile introFile(introPath);
    if (!introFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning().noquote() << "[Gateway] failed to read agent intro:"
                             << introPath << introFile.errorString();
        return {};
    }

    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(introFile.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        qWarning().noquote() << "[Gateway] invalid agent intro:"
                             << introPath << parseError.errorString();
        return {};
    }

    return document.object().toVariantMap();
}

QString loadAgentDescription(const QString &agentId)
{
    return loadAgentIntro(agentId).value(QStringLiteral("description")).toString().trimmed();
}

QString normalizedToolName(QString toolName)
{
    toolName = toolName.trimmed().toLower();
    toolName.replace(QLatin1Char('.'), QLatin1Char('_'));
    toolName.replace(QLatin1Char('-'), QLatin1Char('_'));
    return toolName;
}

bool isCronToolName(const QString &toolName)
{
    const QString normalized = normalizedToolName(toolName);
    return normalized == QLatin1String("cron")
        || normalized == QLatin1String("cron_add");
}

QJsonObject parseToolArguments(const QString &toolArgs)
{
    const QString text = toolArgs.trimmed();
    if (text.isEmpty())
        return QJsonObject();

    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(text.toUtf8(), &error);
    if (error.error == QJsonParseError::NoError && document.isObject())
        return document.object();
    return QJsonObject();
}

bool cronToolRequestsAdd(const QString &toolName, const QJsonObject &args)
{
    const QString normalized = normalizedToolName(toolName);
    if (normalized == QLatin1String("cron_add"))
        return true;
    if (normalized != QLatin1String("cron"))
        return false;

    QString action = args.value(QStringLiteral("action")).toString();
    if (action.isEmpty())
        action = args.value(QStringLiteral("operation")).toString();
    if (action.isEmpty())
        action = args.value(QStringLiteral("op")).toString();
    if (action.isEmpty())
        action = args.value(QStringLiteral("method")).toString();
    action = action.trimmed().toLower();
    if (action == QLatin1String("add")
        || action == QLatin1String("create")
        || action == QLatin1String("schedule")) {
        return true;
    }

    // A few gateway versions omit action when the add schema is selected.
    return action.isEmpty()
        && (args.contains(QStringLiteral("schedule"))
            || args.contains(QStringLiteral("job"))
            || args.contains(QStringLiteral("name")));
}

QString cronJobIdFromToolValue(const QJsonValue &value, int depth = 0)
{
    if (depth > 6)
        return QString();

    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        for (const QString &key : {QStringLiteral("jobId"),
                                   QStringLiteral("job_id")}) {
            const QString id = object.value(key).toString().trimmed();
            if (!id.isEmpty())
                return id;
        }

        const QString id = object.value(QStringLiteral("id")).toString().trimmed();
        if (!id.isEmpty())
            return id;

        for (const QString &key : {QStringLiteral("job"),
                                   QStringLiteral("created"),
                                   QStringLiteral("result"),
                                   QStringLiteral("data"),
                                   QStringLiteral("payload")}) {
            const QString nested = cronJobIdFromToolValue(object.value(key), depth + 1);
            if (!nested.isEmpty())
                return nested;
        }

        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QString nested = cronJobIdFromToolValue(it.value(), depth + 1);
            if (!nested.isEmpty())
                return nested;
        }
        return QString();
    }

    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            const QString nested = cronJobIdFromToolValue(item, depth + 1);
            if (!nested.isEmpty())
                return nested;
        }
    } else if (value.isString()) {
        const QString text = value.toString().trimmed();
        if (text.startsWith(QLatin1Char('{'))
            || text.startsWith(QLatin1Char('['))) {
            QJsonParseError error;
            const QJsonDocument document =
                QJsonDocument::fromJson(text.toUtf8(), &error);
            if (error.error == QJsonParseError::NoError) {
                const QJsonValue nestedValue = document.isObject()
                    ? QJsonValue(document.object())
                    : QJsonValue(document.array());
                return cronJobIdFromToolValue(nestedValue, depth + 1);
            }
        }
    }
    return QString();
}

QString cronJobIdFromToolResult(const QString &toolResult)
{
    QString text = toolResult.trimmed();
    if (text.startsWith(QStringLiteral("```"))) {
        const int firstLineEnd = text.indexOf(QLatin1Char('\n'));
        const int closingFence = text.lastIndexOf(QStringLiteral("```"));
        if (firstLineEnd >= 0 && closingFence > firstLineEnd)
            text = text.mid(firstLineEnd + 1,
                            closingFence - firstLineEnd - 1).trimmed();
    }

    QJsonParseError error;
    QJsonDocument document =
        QJsonDocument::fromJson(text.toUtf8(), &error);
    if (error.error == QJsonParseError::NoError) {
        QString id = cronJobIdFromToolValue(document.isObject()
                                                 ? QJsonValue(document.object())
                                                 : QJsonValue(document.array()));
        if (!id.isEmpty())
            return id;
    }

    // Some tool adapters return a short human-readable confirmation instead
    // of the JSON job object. Keep this fallback constrained to confirmations.
    const QString lower = text.toLower();
    if (!lower.contains(QStringLiteral("creat"))
        && !lower.contains(QStringLiteral("schedul"))
        && !lower.contains(QStringLiteral("add"))) {
        return QString();
    }
    const QRegularExpression idPattern(
        QStringLiteral(R"re((?:job\s*)?(?:id)\s*[:=]\s*[\"']?([A-Za-z0-9][A-Za-z0-9._:-]*))re"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = idPattern.match(text);
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

bool cronToolResultLooksLikeAdd(const QString &toolResult)
{
    const QString text = toolResult.trimmed();
    const QString lower = text.toLower();
    if (lower.contains(QStringLiteral("creat"))
        || lower.contains(QStringLiteral("schedul"))
        || lower.contains(QStringLiteral("added"))) {
        return true;
    }

    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(text.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;
    const QJsonObject object = document.object();
    const QString action = object.value(QStringLiteral("action")).toString()
        .trimmed().toLower();
    return (object.contains(QStringLiteral("id"))
            && (object.contains(QStringLiteral("schedule"))
                || object.contains(QStringLiteral("payload"))))
        || object.contains(QStringLiteral("job"))
        || action == QLatin1String("add")
        || action == QLatin1String("create");
}

QString compactJsonValue(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();
    if (value.isObject())
        return QString::fromUtf8(
            QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    if (value.isArray())
        return QString::fromUtf8(
            QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact));
    return QString();
}

QString textFromToolContent(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();

    if (value.isArray()) {
        QStringList textParts;
        for (const QJsonValue &item : value.toArray()) {
            if (item.isObject()) {
                const QJsonObject object = item.toObject();
                const QString type = object.value(QStringLiteral("type"))
                                         .toString().trimmed().toLower();
                if (type == QLatin1String("text")
                    || type == QLatin1String("output_text")) {
                    const QString text = object.value(QStringLiteral("text"))
                                             .toString();
                    if (!text.isEmpty())
                        textParts.append(text);
                    continue;
                }
            }
            const QString nested = textFromToolContent(item);
            if (!nested.isEmpty())
                textParts.append(nested);
        }
        if (!textParts.isEmpty())
            return textParts.join(QLatin1Char('\n'));
        return QString();
    }

    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        for (const QString &key : {QStringLiteral("text"),
                                   QStringLiteral("result"),
                                   QStringLiteral("output"),
                                   QStringLiteral("content")}) {
            const QString nested = textFromToolContent(object.value(key));
            if (!nested.isEmpty())
                return nested;
        }
    }

    return compactJsonValue(value);
}

QJsonArray historyMessagesFromPayload(const QJsonObject &payload)
{
    for (const QString &key : {QStringLiteral("messages"),
                               QStringLiteral("items"),
                               QStringLiteral("data")}) {
        const QJsonArray messages = payload.value(key).toArray();
        if (!messages.isEmpty())
            return messages;
    }
    return QJsonArray();
}

bool isHistoryToolCallType(const QString &type)
{
    const QString normalized = type.trimmed().toLower();
    return normalized == QLatin1String("toolcall")
        || normalized == QLatin1String("tool_call")
        || normalized == QLatin1String("tooluse")
        || normalized == QLatin1String("tool_use")
        || normalized == QLatin1String("tool-use")
        || normalized == QLatin1String("functioncall")
        || normalized == QLatin1String("function_call");
}

QJsonObject historyToolArguments(const QJsonObject &object)
{
    for (const QString &key : {QStringLiteral("arguments"),
                               QStringLiteral("args"),
                               QStringLiteral("input")}) {
        const QJsonValue value = object.value(key);
        if (value.isObject())
            return value.toObject();
        if (value.isString())
            return parseToolArguments(value.toString());
    }
    return QJsonObject();
}

// ── 原生 agent.question.* 协议辅助 ──

qint64 agentQuestionJsonInt64(const QJsonValue &value, qint64 fallback = 0)
{
    if (value.isDouble())
        return static_cast<qint64>(value.toDouble());
    if (value.isString()) {
        bool ok = false;
        const qint64 parsed = value.toString().toLongLong(&ok);
        if (ok)
            return parsed;
    }
    return fallback;
}

QString agentQuestionOptionLabelAt(const QJsonObject &question, int index)
{
    const QJsonArray options = question.value(QStringLiteral("options")).toArray();
    if (index < 0 || index >= options.size())
        return QString();
    const QJsonValue value = options.at(index);
    if (value.isString())
        return value.toString();
    if (value.isObject())
        return value.toObject().value(QStringLiteral("label")).toString();
    return QString();
}

QString agentQuestionOptionLabels(const QJsonObject &question, const QJsonArray &indexes)
{
    QStringList labels;
    for (const QJsonValue &value : indexes) {
        const int index = value.toInt(-1);
        const QString label = agentQuestionOptionLabelAt(question, index);
        if (!label.isEmpty())
            labels.append(label);
        else if (index >= 0)
            labels.append(QStringLiteral("#%1").arg(index));
    }
    return labels.join(QStringLiteral("、"));
}

QVariantList agentQuestionOptionsFromJson(const QJsonArray &rawOptions)
{
    QVariantList options;
    options.reserve(rawOptions.size());
    for (const QJsonValue &value : rawOptions) {
        QVariantMap option;
        if (value.isString()) {
            option.insert(QStringLiteral("label"), value.toString());
        } else if (value.isObject()) {
            const QJsonObject entry = value.toObject();
            option.insert(QStringLiteral("label"),
                          entry.value(QStringLiteral("label")).toString());
            const QString description =
                entry.value(QStringLiteral("description")).toString();
            if (!description.isEmpty())
                option.insert(QStringLiteral("description"), description);
            if (entry.value(QStringLiteral("recommended")).toBool(false))
                option.insert(QStringLiteral("recommended"), true);
        } else {
            option.insert(QStringLiteral("label"), QString());
        }
        // 保留下标：wire 里的 optionIndexes 直接对应原 options 数组下标。
        options.append(option);
    }
    return options;
}

QString formatAgentQuestionHumanAnswer(const QJsonObject &question, const QJsonObject &answer)
{
    const QString kind = answer.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("option"))
        return agentQuestionOptionLabels(question, answer.value(QStringLiteral("optionIndexes")).toArray());
    if (kind == QLatin1String("custom"))
        return answer.value(QStringLiteral("text")).toString();
    return QString();
}

QString formatAgentQuestionTimeoutAnswer(const QJsonObject &question, const QJsonObject &answer)
{
    const QString kind = answer.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("timeout-default")) {
        const QString labels =
            agentQuestionOptionLabels(question, answer.value(QStringLiteral("optionIndexes")).toArray());
        return labels.isEmpty() ? QStringLiteral("超时，无默认答案")
                                : QStringLiteral("超时，自动选择：%1").arg(labels);
    }
    if (kind == QLatin1String("timeout-forced")) {
        const QString labels =
            agentQuestionOptionLabels(question, answer.value(QStringLiteral("optionIndexes")).toArray());
        return labels.isEmpty() ? QStringLiteral("超时，无默认答案")
                                : QStringLiteral("超时，强制选择：%1").arg(labels);
    }
    return QStringLiteral("超时，无默认答案");
}

QString formatAgentQuestionLogAnswer(const QJsonObject &decidedAnswer)
{
    const QString kind = decidedAnswer.value(QStringLiteral("kind")).toString();
    QStringList labels;
    for (const QJsonValue &value : decidedAnswer.value(QStringLiteral("labels")).toArray()) {
        const QString label = value.toString();
        if (!label.isEmpty())
            labels.append(label);
    }
    if (kind == QLatin1String("timeout-default"))
        return labels.isEmpty() ? QStringLiteral("超时，无默认答案")
                                : QStringLiteral("超时，自动选择：%1").arg(labels.join(QStringLiteral("、")));
    if (kind == QLatin1String("timeout-forced"))
        return labels.isEmpty() ? QStringLiteral("超时，无默认答案")
                                : QStringLiteral("超时，强制选择：%1").arg(labels.join(QStringLiteral("、")));
    return QStringLiteral("超时，无默认答案");
}

QVariantList agentQuestionVariantList(const QVariant &value)
{
    if (value.userType() == QMetaType::QVariantList)
        return value.toList();
    if (value.canConvert<QJsonArray>())
        return value.value<QJsonArray>().toVariantList();
    return value.toList();
}

QVariantMap buildAgentQuestionCardMap(const QString &requestId,
                                      int index,
                                      int count,
                                      const QJsonObject &question,
                                      const QString &sessionKey,
                                      qint64 createdAtMs,
                                      qint64 expiresAtMs)
{
    QVariantMap card;
    card.insert(QStringLiteral("cardId"), GatewayClient::agentQuestionCardId(requestId, index, count));
    card.insert(QStringLiteral("requestId"), requestId);
    card.insert(QStringLiteral("index"), index);
    card.insert(QStringLiteral("question"), question.value(QStringLiteral("question")).toString());
    card.insert(QStringLiteral("header"), question.value(QStringLiteral("header")).toString());
    card.insert(QStringLiteral("options"),
                agentQuestionOptionsFromJson(question.value(QStringLiteral("options")).toArray()));
    card.insert(QStringLiteral("multiSelect"),
                question.value(QStringLiteral("multiSelect")).toBool(false));
    // 原生协议没有 allow_text；自由输入始终可用。
    card.insert(QStringLiteral("allowText"), true);
    card.insert(QStringLiteral("sessionKey"), sessionKey);
    card.insert(QStringLiteral("createdAtMs"), createdAtMs);
    card.insert(QStringLiteral("expiresAtMs"), expiresAtMs);
    return card;
}

} // namespace

/// 帧类型常量：事件帧
static const QLatin1String T_EVENT("event");
/// 帧类型常量：请求帧
static const QLatin1String T_REQ("req");
/// 帧类型常量：响应帧
static const QLatin1String T_RES("res");

// ═══════════════════════════════════════════════════════════════════════
//  1. 构造 / 析构
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 构造函数
 *
 * 执行以下初始化步骤：
 *   1. 创建 QWebSocket 实例（子对象，自动随父对象销毁）
 *   2. 将 QWebSocket 的 4 个核心信号连接到本类的槽函数：
 *      - connected             → onConnected()         连接建立
 *      - disconnected          → onDisconnected()      连接断开
 *      - textMessageReceived   → onTextMessageReceived() 文本消息
 *      - error                 → onSocketError()       底层错误
 *   3. WsConfig 在自身构造时已自动生成 Ed25519 密钥对
 *   4. WsSession 初始无选中会话，仅在用户选择 agent 或首条消息自动建 agent 后才有 sessionKey
 */
GatewayClient::GatewayClient(QObject *parent)
    : QObject(parent)
    , m_socket(new QWebSocket(QString(),
                              QWebSocketProtocol::VersionLatest, this))
    , m_state(Disconnected)
    , m_agentFirstUserTitleDebounce(this)
    , m_sessionFirstUserTitleDebounce(this)
    // m_config、m_session、m_skill、m_scheduledTask 由各自默认构造函数初始化
{
    m_agentFirstUserTitleDebounce.setSingleShot(true);
    m_agentFirstUserTitleDebounce.setInterval(400);
    connect(&m_agentFirstUserTitleDebounce, &QTimer::timeout, this,
            &GatewayClient::flushAgentListFirstUserTitles);

    m_sessionFirstUserTitleDebounce.setSingleShot(true);
    m_sessionFirstUserTitleDebounce.setInterval(250);
    connect(&m_sessionFirstUserTitleDebounce, &QTimer::timeout, this,
            &GatewayClient::flushSessionListFirstUserTitles);

    m_visibleHistoryRefreshTimer.setInterval(1500);
    connect(&m_visibleHistoryRefreshTimer, &QTimer::timeout, this, [this]() {
        if (m_state != Connected)
            return;
        const QString viewKey = currentUiSessionKey();
        if (viewKey.isEmpty() || viewKey.contains(QStringLiteral(":cron:")))
            return;
        for (auto it = m_visibleHistoryRefreshReqSessions.cbegin();
             it != m_visibleHistoryRefreshReqSessions.cend(); ++it) {
            if (it.value() == viewKey)
                return;
        }
        for (auto it = m_toolResultRefreshReqSessions.cbegin();
             it != m_toolResultRefreshReqSessions.cend(); ++it) {
            if (it.value() == viewKey)
                return;
        }
        for (auto it = m_chatHistoryReqSessions.cbegin();
             it != m_chatHistoryReqSessions.cend(); ++it) {
            if (it.value() == viewKey)
                return;
        }
        const QString reqId = sendRequest(
            QStringLiteral("chat.history"),
            m_session.buildChatHistoryParams(viewKey));
        if (!reqId.isEmpty())
            m_visibleHistoryRefreshReqSessions.insert(reqId, viewKey);
    });

    m_toolResultRefreshTimer.setSingleShot(true);
    m_toolResultRefreshTimer.setInterval(300);
    connect(&m_toolResultRefreshTimer, &QTimer::timeout, this, [this]() {
        if (m_state != Connected) return;
        QString viewKey = m_currentViewSessionKey.trimmed();
        if (viewKey.isEmpty())
            viewKey = m_currentTaskSessionKey.trimmed();
        if (viewKey.isEmpty())
            viewKey = m_session.currentSessionKey().trimmed();
        if (viewKey.isEmpty())
            return;
        const QString reqId = sendRequest(
            QStringLiteral("chat.history"),
            m_session.buildChatHistoryParams(viewKey));
        m_toolResultRefreshReqSessions.insert(reqId, viewKey);
        QTimer::singleShot(900, this, [this, viewKey]() {
            if (m_state != Connected)
                return;
            QString currentView = m_currentViewSessionKey.trimmed();
            if (currentView.isEmpty())
                currentView = m_currentTaskSessionKey.trimmed();
            if (currentView != viewKey)
                return;
            const QString retryId = sendRequest(
                QStringLiteral("chat.history"),
                m_session.buildChatHistoryParams(viewKey));
            m_toolResultRefreshReqSessions.insert(retryId, viewKey);
        });
    });

    m_agentQuestionExpiryTimer.setSingleShot(true);
    connect(&m_agentQuestionExpiryTimer, &QTimer::timeout, this,
            &GatewayClient::processExpiredAgentQuestions);

    m_agentQuestionLogRefreshTimer.setSingleShot(true);
    m_agentQuestionLogRefreshTimer.setInterval(300);
    connect(&m_agentQuestionLogRefreshTimer, &QTimer::timeout, this, [this]() {
        refreshAgentQuestionLog();
    });

    m_socket->setMaxAllowedIncomingFrameSize(std::numeric_limits<quint64>::max());
    m_socket->setMaxAllowedIncomingMessageSize(std::numeric_limits<quint64>::max());

    // ── 连接 QWebSocket 信号到本类槽函数 ──
    connect(m_socket, &QWebSocket::connected,
            this, &GatewayClient::onConnected);
    connect(m_socket, &QWebSocket::disconnected,
            this, &GatewayClient::onDisconnected);
    connect(m_socket, &QWebSocket::textMessageReceived,
            this, &GatewayClient::onTextMessageReceived);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    connect(m_socket, &QWebSocket::errorOccurred,
            this, &GatewayClient::onSocketError);
#else
    connect(m_socket,
            QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error),
            this, &GatewayClient::onSocketError);
#endif
    connect(m_socket, &QWebSocket::binaryMessageReceived, this, [=](const QByteArray &data) {
        QString json = QString::fromUtf8(data);
        qDebug() << "收到完整二进制消息，字节数：" << data.size();
    });
    connect(m_socket, &QWebSocket::textFrameReceived, this, [=](const QString &frame, bool isLastFrame) {
        qDebug() << "收到文本分片，长度：" << frame.size() << "是否最后一片：" << isLastFrame;
    });
    connect(m_socket, &QWebSocket::binaryFrameReceived, this, [=](const QByteArray &frame, bool isLastFrame) {
        qDebug() << "收到二进制分片，长度：" << frame.size() << "是否最后一片：" << isLastFrame;
    });

    initTaskSessionDb();
    loadTaskSessionListFromDb();
}

/**
 * @brief 析构函数 —— 关闭 WebSocket 连接并释放资源
 *
 * QWebSocket 作为本对象的子对象，会在 QObject 树销毁时自动 delete。
 * 此处显式 close() 确保 WebSocket 正常关闭握手。
 */
GatewayClient::~GatewayClient()
{
    m_userRequestedDisconnect = true;
    m_autoReconnectFailureCount = 0;
    m_socket->close();
}

// ═══════════════════════════════════════════════════════════════════════
//  2. 属性访问器
// ═══════════════════════════════════════════════════════════════════════

int GatewayClient::connectionState() const { return m_state; }

void GatewayClient::setChatRunning(bool running)
{
    if (m_chatRunning == running)
        return;
    m_chatRunning = running;
    emit chatRunningChanged();
}

void GatewayClient::updateChatRunningForCurrentSession()
{
    QString key = m_currentViewSessionKey.trimmed();
    if (key.isEmpty())
        key = m_currentTaskSessionKey.trimmed();
    if (key.isEmpty())
        key = m_session.currentSessionKey().trimmed();

    setChatRunning(!key.isEmpty() && m_chatRunningSessionKeys.contains(key));
}

bool GatewayClient::controllerRunning() const
{
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    if (taskKey.isEmpty())
        return false;

    // The picker indicator is bound directly to this property. A terminal
    // task status must win over a stale live-run key, which can remain after
    // the completion event has already updated the task record.
    const QString taskStatus = taskSessionInfoByKey(taskKey)
                                   .value(QStringLiteral("taskStatus")).toString();
    if (taskStatus == QLatin1String("completed")
        || taskStatus == QLatin1String("failed")
        || taskStatus == QLatin1String("cancelled")
        || taskStatus == QLatin1String("aborted")) {
        return false;
    }

    return !m_controllerCompletedTaskSessionKeys.contains(taskKey)
        && m_chatRunningSessionKeys.contains(taskKey);
}

QString GatewayClient::serverUrl() const { return m_config.serverUrl(); }

QString GatewayClient::gatewayHttpBaseUrl() const
{
    QUrl u(m_config.serverUrl());
    const QString sch = u.scheme();
    if (sch == QStringLiteral("ws"))
        u.setScheme(QStringLiteral("http"));
    else if (sch == QStringLiteral("wss"))
        u.setScheme(QStringLiteral("https"));
    u.setPath(QString());
    u.setQuery(QString());
    u.setFragment(QString());
    QString s = u.toString();
    while (s.endsWith(QLatin1Char('/')))
        s.chop(1);
    return s;
}

QString GatewayClient::gatewayAuthToken() const
{
    return m_config.token();
}

void GatewayClient::setTaskSessionUserId(const QString &userId)
{
    const QString normalized = userId.trimmed();
    if (m_taskSessionUserId == normalized)
        return;

    m_taskSessionUserId = normalized;
    m_pendingCronToolCalls.clear();
    m_runningTaskSessionKeys.clear();
    m_controllerCompletedTaskSessionKeys.clear();
    m_chatRunningSessionKeys.clear();
    setChatRunning(false);
    clearActiveAgentContext();
    emit taskSessionUserChanged();
    loadTaskSessionListFromDb();
    loadCronJobOwnershipFromDb();
}

/// 将连接状态枚举转换为用户可读的中文描述
QString GatewayClient::statusText() const
{
    switch (m_state) {
    case Disconnected: return QStringLiteral("\u5df2\u65ad\u5f00");     // 已断开
    case Connecting:   return QStringLiteral("\u8fde\u63a5\u4e2d...");   // 连接中...
    case Handshaking:  return QStringLiteral("\u63e1\u624b\u4e2d...");   // 握手中...
    case Connected:    return QStringLiteral("\u5df2\u8fde\u63a5");     // 已连接
    }
    return QStringLiteral("\u672a\u77e5"); // 未知
}

/// 委托给 WsSession 获取会话列表
QVariantList GatewayClient::sessions() const
{
    return m_session.sessions();
}

/// 委托给 WsSession 获取当前会话 key
QString GatewayClient::currentSessionKey() const
{
    return m_session.currentSessionKey();
}

QString GatewayClient::currentTaskSessionKey() const
{
    return m_currentTaskSessionKey;
}

QString GatewayClient::currentTaskWorkspace() const
{
    const QString key = m_currentTaskSessionKey.trimmed();
    if (key.isEmpty())
        return QString();
    return taskSessionInfoByKey(key).value(QStringLiteral("workspace")).toString();
}

QString GatewayClient::currentViewSessionKey() const
{
    return m_currentViewSessionKey;
}

QVariantList GatewayClient::collaborationParticipants() const
{
    QVariantList out;
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    if (taskKey.isEmpty())
        return out;

    const QVariantMap controllerSession = sessionInfoByKey(taskKey);
    const QString controllerAgentId = agentIdFromSessionKey(taskKey);
    const QVariantMap controllerAgent = agentInfoById(controllerAgentId);
    const QString currentViewKey = m_currentViewSessionKey.trimmed();
    const QString taskStatus = taskSessionInfoByKey(taskKey)
                                  .value(QStringLiteral("taskStatus")).toString();
    const bool taskIsTerminal = taskStatus == QLatin1String("completed")
        || taskStatus == QLatin1String("failed")
        || taskStatus == QLatin1String("cancelled")
        || taskStatus == QLatin1String("aborted");
    QSet<QString> seenAgentIds;
    QSet<QString> seenSessionKeys;
    if (!controllerAgentId.isEmpty())
        seenAgentIds.insert(controllerAgentId);
    seenSessionKeys.insert(taskKey);

    QVariantMap controller;
    controller[QStringLiteral("sessionKey")] = taskKey;
    controller[QStringLiteral("agentId")] = controllerAgentId;
    const QString controllerAgentName =
        controllerAgent.value(QStringLiteral("name")).toString();
    controller[QStringLiteral("title")] =
        displayNameForSession(controllerSession).isEmpty()
            ? (controllerAgentName.isEmpty() ? controllerAgentId : controllerAgentName)
            : displayNameForSession(controllerSession);
    controller[QStringLiteral("role")] = QStringLiteral("controller");
    controller[QStringLiteral("roleLabel")] = QStringLiteral("\u4e3b\u63a7");
    controller[QStringLiteral("isController")] = true;
    controller[QStringLiteral("isPending")] = false;
    const bool rootRunning = !taskIsTerminal
        && (m_runningTaskSessionKeys.contains(taskKey)
            || m_chatRunningSessionKeys.contains(taskKey));
    controller[QStringLiteral("isRunning")] = rootRunning;
    controller[QStringLiteral("isCompleted")] = !rootRunning;
    controller[QStringLiteral("identity")] =
        controllerAgent.value(QStringLiteral("identity"));
    if (!controllerAgent.value(QStringLiteral("name")).toString().isEmpty())
        controller[QStringLiteral("agentName")] =
            controllerAgent.value(QStringLiteral("name")).toString();
    out.append(controller);

    const auto preferParticipant = [&currentViewKey](const QVariantMap &candidate,
                                                      const QVariantMap &existing) {
        const bool candidateRunning =
            candidate.value(QStringLiteral("isRunning")).toBool();
        const bool existingRunning =
            existing.value(QStringLiteral("isRunning")).toBool();
        if (candidateRunning != existingRunning)
            return candidateRunning;

        const bool candidateViewed =
            candidate.value(QStringLiteral("sessionKey")).toString() == currentViewKey;
        const bool existingViewed =
            existing.value(QStringLiteral("sessionKey")).toString() == currentViewKey;
        if (candidateViewed != existingViewed)
            return candidateViewed;

        const qint64 candidateUpdated =
            candidate.value(QStringLiteral("updatedAt")).toLongLong();
        const qint64 existingUpdated =
            existing.value(QStringLiteral("updatedAt")).toLongLong();
        if (candidateUpdated != existingUpdated)
            return candidateUpdated > existingUpdated;
        return candidate.value(QStringLiteral("startedAt")).toLongLong()
            > existing.value(QStringLiteral("startedAt")).toLongLong();
    };

    const QVariantList sess = m_session.sessions();
    for (const QVariant &v : sess) {
        const QVariantMap s = v.toMap();
        const QString key = s.value(QStringLiteral("sessionKey")).toString();
        if (key.isEmpty() || seenSessionKeys.contains(key))
            continue;
        if (!sessionBelongsToTask(s, taskKey))
            continue;

        const QString aid = agentIdFromSessionKey(key);
        if (aid.isEmpty() || aid == controllerAgentId)
            continue;
        const QVariantMap agent = agentInfoById(aid);
        const QString agentName = agent.value(QStringLiteral("name")).toString();
        QVariantMap row;
        row[QStringLiteral("sessionKey")] = key;
        row[QStringLiteral("agentId")] = aid;
        row[QStringLiteral("title")] =
            displayNameForSession(s).isEmpty()
                ? (agentName.isEmpty() ? aid : agentName)
                : displayNameForSession(s);
        row[QStringLiteral("agentName")] = agentName.isEmpty() ? aid : agentName;
        QString role = s.value(QStringLiteral("subagentRole")).toString();
        if (role.isEmpty())
            role = QStringLiteral("leaf");
        row[QStringLiteral("role")] = role;
        row[QStringLiteral("roleLabel")] = QStringLiteral("\u5b50 Agent");
        row[QStringLiteral("isController")] = false;
        row[QStringLiteral("identity")] = agent.value(QStringLiteral("identity"));
        const qint64 startedAt = s.value(QStringLiteral("startedAt")).toLongLong();
        const qint64 updatedAt = s.value(QStringLiteral("updatedAt")).toLongLong();
        row[QStringLiteral("startedAt")] = QVariant(static_cast<qlonglong>(startedAt));
        row[QStringLiteral("updatedAt")] = QVariant(static_cast<qlonglong>(updatedAt));

        const QString sessionState =
            (s.value(QStringLiteral("status")).toString() + QLatin1Char(' ')
             + s.value(QStringLiteral("state")).toString()).trimmed().toLower();
        QVariantMap hinted;
        for (const QVariant &hintValue : m_collaborationChildSessionHints) {
            const QVariantMap candidate = hintValue.toMap();
            if (candidate.value(QStringLiteral("agentId")).toString() != aid
                || candidate.value(QStringLiteral("sessionKey")).toString() != key) {
                continue;
            }
            if (candidate.value(QStringLiteral("spawnedBy")).toString() == taskKey
                || candidate.value(QStringLiteral("parentSessionKey")).toString() == taskKey) {
                hinted = candidate;
                break;
            }
        }
        const bool matchingHint =
            hinted.value(QStringLiteral("sessionKey")).toString() == key;
        bool isRunning = false;
        if (matchingHint && hinted.contains(QStringLiteral("isRunning"))) {
            isRunning = hinted.value(QStringLiteral("isRunning")).toBool();
        } else if (s.contains(QStringLiteral("isRunning"))) {
            isRunning = s.value(QStringLiteral("isRunning")).toBool();
        } else if (s.contains(QStringLiteral("running"))) {
            isRunning = s.value(QStringLiteral("running")).toBool();
        } else if (s.contains(QStringLiteral("active"))) {
            isRunning = s.value(QStringLiteral("active")).toBool();
        } else {
            isRunning = sessionState == QLatin1String("running")
                || sessionState == QLatin1String("active")
                || sessionState == QLatin1String("starting")
                || sessionState == QLatin1String("queued");
        }
        const bool explicitlyComplete =
            s.value(QStringLiteral("completed")).toBool()
            || s.value(QStringLiteral("aborted")).toBool()
            || s.value(QStringLiteral("completedAt")).toLongLong() > 0
            || s.value(QStringLiteral("endedAt")).toLongLong() > 0
            || sessionState.contains(QLatin1String("complete"))
            || sessionState.contains(QLatin1String("finished"))
            || sessionState.contains(QLatin1String("done"))
            || sessionState.contains(QLatin1String("failed"))
            || sessionState.contains(QLatin1String("aborted"));
        const bool chatRunning = m_chatRunningSessionKeys.contains(key);
        if (taskIsTerminal)
            isRunning = false;
        else if (matchingHint && hinted.contains(QStringLiteral("isRunning")))
            isRunning = hinted.value(QStringLiteral("isRunning")).toBool();
        else if (explicitlyComplete)
            isRunning = false;
        else
            isRunning = isRunning || chatRunning;
        row[QStringLiteral("isPending")] = false;
        row[QStringLiteral("isRunning")] = isRunning;
        row[QStringLiteral("isCompleted")] = !isRunning;

        // Only show one row per agent. Prefer the live session, then the one
        // the user is viewing, then the most recently updated session.
        int existingIndex = -1;
        for (int i = 1; i < out.size(); ++i) {
            if (out.at(i).toMap().value(QStringLiteral("agentId")).toString() == aid) {
                existingIndex = i;
                break;
            }
        }
        if (existingIndex >= 0) {
            const QVariantMap existing = out.at(existingIndex).toMap();
            if (preferParticipant(row, existing))
                out[existingIndex] = row;
            seenSessionKeys.insert(key);
            continue;
        }

        out.append(row);
        seenAgentIds.insert(aid);
        seenSessionKeys.insert(key);
    }

    const QVariantMap taskRow = taskSessionInfoByKey(taskKey);
    QStringList selectedAgents = taskSessionAgentIds(taskRow);
    // Expert teams declare their full roster in subagents.allowAgents. Most
    // of those agents do not have a session until the controller summons
    // them, so include the configured roster as pending participants.
    for (const QString &configuredId : m_agentSubagentsById.value(controllerAgentId)) {
        const QString aid = configuredId.trimmed();
        if (!aid.isEmpty() && !selectedAgents.contains(aid))
            selectedAgents.append(aid);
    }
    for (const QString &aidRaw : selectedAgents) {
        const QString aid = aidRaw.trimmed();
        if (aid.isEmpty() || seenAgentIds.contains(aid))
            continue;

        const QVariantMap agent = agentInfoById(aid);
        const QString agentName = agent.value(QStringLiteral("name")).toString();
        const QVariantMap hinted = collaborationChildHintForAgent(aid, taskKey);
        QVariantMap row;
        const QString hintedSessionKey =
            hinted.value(QStringLiteral("sessionKey")).toString();
        const QString selectedSessionKey = hintedSessionKey.isEmpty() ? taskKey : hintedSessionKey;
        const QVariantMap childSession = sessionInfoByKey(selectedSessionKey);
        const QString childState =
            (childSession.value(QStringLiteral("status")).toString() + QLatin1Char(' ')
             + childSession.value(QStringLiteral("state")).toString()).trimmed().toLower();
        const bool childExplicitlyComplete =
            childSession.value(QStringLiteral("completed")).toBool()
            || childSession.value(QStringLiteral("aborted")).toBool()
            || childSession.value(QStringLiteral("completedAt")).toLongLong() > 0
            || childSession.value(QStringLiteral("endedAt")).toLongLong() > 0
            || childState.contains(QLatin1String("complete"))
            || childState.contains(QLatin1String("finished"))
            || childState.contains(QLatin1String("done"))
            || childState.contains(QLatin1String("failed"))
            || childState.contains(QLatin1String("aborted"));
        const bool childChatRunning = m_chatRunningSessionKeys.contains(selectedSessionKey);
        const bool isChildRunning = !taskIsTerminal && (!hinted.isEmpty()
            ? ((!childExplicitlyComplete
                || hinted.value(QStringLiteral("isRunning")).toBool())
               && (hinted.value(QStringLiteral("isRunning"), true).toBool()
                   || childChatRunning))
            : !childExplicitlyComplete && (childChatRunning
                || childState == QLatin1String("running")
                || childState == QLatin1String("active")
                || childState == QLatin1String("starting")
                || childState == QLatin1String("queued")));
        row[QStringLiteral("sessionKey")] =
            selectedSessionKey;
        row[QStringLiteral("agentId")] = aid;
        row[QStringLiteral("title")] = agentName.isEmpty() ? aid : agentName;
        row[QStringLiteral("agentName")] = agentName.isEmpty() ? aid : agentName;
        row[QStringLiteral("role")] =
            hinted.isEmpty() ? QStringLiteral("selected") : QStringLiteral("leaf");
        row[QStringLiteral("roleLabel")] =
            hinted.isEmpty() ? QStringLiteral("\u5f85\u521b\u5efa")
                             : QStringLiteral("\u6267\u884c\u4e2d");
        row[QStringLiteral("isController")] = false;
        row[QStringLiteral("isPending")] = hinted.isEmpty();
        row[QStringLiteral("isRunning")] = isChildRunning;
        row[QStringLiteral("isCompleted")] = !isChildRunning && !hinted.isEmpty();
        row[QStringLiteral("identity")] = agent.value(QStringLiteral("identity"));
        row[QStringLiteral("startedAt")] = hinted.isEmpty()
            ? QVariant(static_cast<qlonglong>(std::numeric_limits<qint64>::max()))
            : hinted.value(QStringLiteral("startedAt"));
        row[QStringLiteral("updatedAt")] = hinted.isEmpty()
            ? QVariant(static_cast<qlonglong>(0))
            : hinted.value(QStringLiteral("updatedAt"));
        out.append(row);
        seenAgentIds.insert(aid);
    }

    // An expert can dynamically choose its own sub-agents. Those agents are
    // intentionally absent from task_sessions.agents, so merge live spawn
    // hints independently of the old preselected collaboration list.
    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap hinted = value.toMap();
        const QString spawnedBy =
            hinted.value(QStringLiteral("spawnedBy")).toString().trimmed();
        const QString parent =
            hinted.value(QStringLiteral("parentSessionKey")).toString().trimmed();
        if (spawnedBy != taskKey && parent != taskKey)
            continue;
        const QString aid =
            hinted.value(QStringLiteral("agentId")).toString().trimmed();
        const QString childKey =
            hinted.value(QStringLiteral("sessionKey")).toString().trimmed();
        if (aid.isEmpty() || childKey.isEmpty()
            || seenSessionKeys.contains(childKey))
            continue;

        const QVariantMap agent = agentInfoById(aid);
        const QString agentName = agent.value(QStringLiteral("name")).toString();
        QVariantMap row;
        row[QStringLiteral("sessionKey")] = childKey;
        row[QStringLiteral("agentId")] = aid;
        row[QStringLiteral("title")] = agentName.isEmpty() ? aid : agentName;
        row[QStringLiteral("agentName")] = agentName.isEmpty() ? aid : agentName;
        row[QStringLiteral("role")] = QStringLiteral("leaf");
        row[QStringLiteral("roleLabel")] = QStringLiteral("\u6267\u884c\u4e2d");
        row[QStringLiteral("isController")] = false;
        row[QStringLiteral("isPending")] = false;
        row[QStringLiteral("isRunning")] = !taskIsTerminal
            && hinted.value(QStringLiteral("isRunning"), true).toBool();
        row[QStringLiteral("isCompleted")] =
            !row.value(QStringLiteral("isRunning")).toBool();
        row[QStringLiteral("identity")] = agent.value(QStringLiteral("identity"));
        row[QStringLiteral("startedAt")] = hinted.value(QStringLiteral("startedAt"));
        row[QStringLiteral("updatedAt")] = hinted.value(QStringLiteral("updatedAt"));
        int existingIndex = -1;
        for (int i = 1; i < out.size(); ++i) {
            if (out.at(i).toMap().value(QStringLiteral("agentId")).toString() == aid) {
                existingIndex = i;
                break;
            }
        }
        if (existingIndex >= 0) {
            if (preferParticipant(row, out.at(existingIndex).toMap()))
                out[existingIndex] = row;
            seenSessionKeys.insert(childKey);
            continue;
        }

        out.append(row);
        seenAgentIds.insert(aid);
        seenSessionKeys.insert(childKey);
    }

    if (out.size() > 1) {
        std::sort(out.begin() + 1, out.end(), [](const QVariant &a, const QVariant &b) {
            const QVariantMap ma = a.toMap();
            const QVariantMap mb = b.toMap();
            const qint64 ta = ma.value(QStringLiteral("startedAt")).toLongLong();
            const qint64 tb = mb.value(QStringLiteral("startedAt")).toLongLong();
            if (ta != tb)
                return ta < tb;
            return ma.value(QStringLiteral("sessionKey")).toString()
                < mb.value(QStringLiteral("sessionKey")).toString();
        });
    }

    return out;
}

/// 委托给 WsSkill 获取技能列表
QVariantList GatewayClient::skillList() const
{
    return m_skill.skillList();
}

/// 委托给 WsScheduledTask 获取任务列表
QVariantList GatewayClient::cronJobs() const
{
    QVariantList pinnedJobs;
    QVariantList regularJobs;
    if (m_taskSessionUserId.isEmpty())
        return regularJobs;
    for (const QVariant &v : m_scheduledTask.jobList()) {
        QVariantMap job = v.toMap();
        const QString jobId = job.value(QStringLiteral("id")).toString().trimmed();
        if (!m_currentUserCronJobIds.contains(jobId))
            continue;
        const bool pinned = m_currentUserPinnedCronJobIds.contains(jobId);
        job[QStringLiteral("pinned")] = pinned;
        if (pinned)
            pinnedJobs.append(job);
        else
            regularJobs.append(job);
    }
    pinnedJobs.append(regularJobs);
    return pinnedJobs;
}

/// 委托给 WsScheduledTask 获取 cron 服务状态
QVariantMap GatewayClient::cronServiceStatus() const
{
    QVariantMap status = m_scheduledTask.cronStatus();
    status[QStringLiteral("jobCount")] = cronJobs().size();
    return status;
}

/// 获取当前 agent 身份信息
QVariantMap GatewayClient::agentIdentity() const
{
    return m_agentIdentity;
}

/// 获取 agent 列表
QVariantList GatewayClient::agentList() const
{
    return m_agentList;
}

QVariantList GatewayClient::taskSessionList() const
{
    QVariantList rows;
    for (const QVariant &value : m_taskSessionList) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("project_id")).toString().trimmed().isEmpty())
            rows.append(row);
    }
    for (int i = 0; i < rows.size(); ++i) {
        QVariantMap row = rows.at(i).toMap();
        const QString key = row.value(QStringLiteral("session_id")).toString();
        const bool isRunning = m_runningTaskSessionKeys.contains(key)
            || (key == m_currentTaskSessionKey.trimmed()
                && hasRunningCollaborationChildren(key));
        row[QStringLiteral("isRunning")] = isRunning;
        rows[i] = row;
    }
    return rows;
}

QVariantList GatewayClient::projectList() const
{
    return m_projectList;
}

QString GatewayClient::currentProjectId() const
{
    return m_currentProjectId;
}

QString GatewayClient::currentProjectTitle() const
{
    return projectInfoById(m_currentProjectId)
        .value(QStringLiteral("title")).toString();
}

QString GatewayClient::currentProjectWorkspace() const
{
    return projectInfoById(m_currentProjectId)
        .value(QStringLiteral("workspace")).toString();
}

/// 获取默认 agent ID
QString GatewayClient::defaultAgentId() const
{
    return m_defaultAgentId;
}

/// 获取可用模型列表
QVariantList GatewayClient::modelList() const { return m_modelList; }

QVariantList GatewayClient::skillMarketFolders() const { return m_skillMarketFolders; }

bool GatewayClient::skillInstallBusy() const { return m_skillInstallBusy; }

/// 获取当前会话的模型信息
QVariantMap GatewayClient::currentModel() const { return m_currentModel; }

QString GatewayClient::pendingSessionModelId() const
{
    return m_pendingSessionModelId;
}

QVariantList GatewayClient::mcpList() const
{
    return m_mcpList;
}

QVariantList GatewayClient::toolList() const
{
    return m_tools.toolList();
}

QVariantList GatewayClient::docxTemplates() const { return m_docxTemplates; }

bool GatewayClient::docxTemplatesLoading() const { return m_docxTemplatesLoading; }

bool GatewayClient::toolInstallBusy() const { return m_toolInstallBusy; }
bool GatewayClient::toolPolicyBusy() const { return !m_pendingToolPolicyIds.isEmpty(); }
int GatewayClient::toolInstallProgress() const { return m_toolInstallProgress; }
QString GatewayClient::toolInstallMessage() const { return m_toolInstallMessage; }
QString GatewayClient::toolInstallingId() const { return m_toolInstallingId; }
bool GatewayClient::agentInstallBusy() const { return m_agentInstallBusy; }
int GatewayClient::agentInstallProgress() const { return m_agentInstallProgress; }
QString GatewayClient::agentInstallMessage() const { return m_agentInstallMessage; }
QString GatewayClient::agentInstallingId() const { return m_agentInstallingId; }

/// 设置连接状态并通知 QML 属性绑定系统
void GatewayClient::setState(ConnectionState state)
{
    if (m_state != state) {
        m_state = state;
        if (m_state != Connected && m_docxTemplatesLoading) {
            m_docxTemplatesLoading = false;
            emit docxTemplatesLoadStateChanged();
        }
        emit connectionStateChanged();
    }
    if (m_state == Connected) {
        if (!currentUiSessionKey().isEmpty())
            m_visibleHistoryRefreshTimer.start();
    } else {
        m_visibleHistoryRefreshTimer.stop();
    }
}

/// 委托给 WsSession 切换会话；切换本身只读，不触发 sessions.patch
void GatewayClient::setCurrentSessionKey(const QString &key)
{
    if (!m_session.setCurrentSessionKey(key))
        return;
    setCurrentTaskSessionKeyInternal(key);
    setCurrentViewSessionKeyInternal(key);
    if (m_state == Connected && !m_session.currentSessionKey().trimmed().isEmpty()) {
        if (!m_pendingSessionModelId.isEmpty())
            patchSessionModel(m_pendingSessionModelId);
        else
            patchSessionModel(QString());
    }
    emit currentSessionChanged();
}

void GatewayClient::clearActiveAgentContext(bool clearModelSelection)
{
    m_pendingAgentCreateForChat = false;
    m_pendingFirstChatMessage.clear();
    m_pendingBootstrapChatMessage.clear();
    m_pendingCollaborationAgentIds.clear();
    m_collaborationChildSessionHints.clear();
    emit collaborationParticipantsChanged();
    if (clearModelSelection && !m_pendingSessionModelId.isEmpty()) {
        m_pendingSessionModelId.clear();
        emit pendingSessionModelIdChanged();
    }
    if (m_session.setCurrentSessionKey(QString()))
        emit currentSessionChanged();
    setCurrentTaskSessionKeyInternal(QString());
    setCurrentViewSessionKeyInternal(QString());
    if (clearModelSelection)
        setCurrentProjectIdInternal(QString());
}

void GatewayClient::setPendingCollaborationAgents(const QVariantList &agentIds)
{
    QStringList next;
    for (const QVariant &v : agentIds) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty() && !next.contains(id))
            next.append(id);
    }
    if (m_pendingCollaborationAgentIds == next)
        return;
    m_pendingCollaborationAgentIds = next;
    emit collaborationParticipantsChanged();
}

QVariantList GatewayClient::pendingCollaborationAgentIds() const
{
    QVariantList out;
    for (const QString &id : m_pendingCollaborationAgentIds)
        out.append(id);
    return out;
}

bool GatewayClient::initTaskSessionDb()
{
    if (m_taskSessionDbReady)
        return true;

    QDir dbDir(QStringLiteral("AppData/config"));
    if (!dbDir.exists())
        QDir().mkpath(dbDir.path());

    const QString connName = QStringLiteral("medclaw_task_sessions");
    if (QSqlDatabase::contains(connName))
        m_taskSessionDb = QSqlDatabase::database(connName);
    else
        m_taskSessionDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
    m_taskSessionDb.setDatabaseName(dbDir.filePath(QStringLiteral("task_sessions.db")));

    if (!m_taskSessionDb.open()) {
        qWarning().noquote() << "[TaskSessionDb] open failed:"
                             << m_taskSessionDb.lastError().text();
        return false;
    }

    QSqlQuery q(m_taskSessionDb);
    const bool ok = q.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS task_sessions ("
        "user_id TEXT NOT NULL,"
        "session_id TEXT NOT NULL,"
        "workspace TEXT NOT NULL DEFAULT '',"
        "title TEXT NOT NULL DEFAULT '',"
        "created_at INTEGER NOT NULL,"
        "updated_at INTEGER NOT NULL,"
        "deleted_at INTEGER,"
        "agents_json TEXT NOT NULL DEFAULT '[]',"
        "pinned INTEGER NOT NULL DEFAULT 0,"
        "status TEXT NOT NULL DEFAULT 'completed',"
        "is_read INTEGER NOT NULL DEFAULT 1,"
        "PRIMARY KEY (user_id, session_id)"
        ")"));
    if (!ok) {
        qWarning().noquote() << "[TaskSessionDb] create table failed:"
                             << q.lastError().text();
        return false;
    }
    bool hasUserId = false;
    int userIdPkOrder = 0;
    int sessionIdPkOrder = 0;
    if (q.exec(QStringLiteral("PRAGMA table_info(task_sessions)"))) {
        while (q.next()) {
            const QString columnName = q.value(1).toString();
            const int pkOrder = q.value(5).toInt();
            if (columnName == QLatin1String("user_id")) {
                hasUserId = true;
                userIdPkOrder = pkOrder;
            } else if (columnName == QLatin1String("session_id")) {
                sessionIdPkOrder = pkOrder;
            }
        }
    }

    // Migrate the original session_id-only schema. Old rows deliberately remain
    // unassigned so an existing local history is never exposed to a new account.
    if (!hasUserId || userIdPkOrder != 1 || sessionIdPkOrder != 2) {
        if (!m_taskSessionDb.transaction()) {
            qWarning().noquote() << "[TaskSessionDb] cannot start migration:"
                                 << m_taskSessionDb.lastError().text();
            return false;
        }
        QSqlQuery migration(m_taskSessionDb);
        const bool createOk = migration.exec(QStringLiteral(
            "CREATE TABLE task_sessions_migrating ("
            "user_id TEXT NOT NULL,"
            "session_id TEXT NOT NULL,"
            "workspace TEXT NOT NULL DEFAULT '',"
            "title TEXT NOT NULL DEFAULT '',"
            "created_at INTEGER NOT NULL,"
            "updated_at INTEGER NOT NULL,"
            "deleted_at INTEGER,"
            "agents_json TEXT NOT NULL DEFAULT '[]',"
            "pinned INTEGER NOT NULL DEFAULT 0,"
            "status TEXT NOT NULL DEFAULT 'completed',"
            "is_read INTEGER NOT NULL DEFAULT 1,"
            "PRIMARY KEY (user_id, session_id)"
            ")"));
        const QString sourceUserId = hasUserId ? QStringLiteral("COALESCE(user_id, '')")
                                                : QStringLiteral("''");
        const bool copyOk = createOk && migration.exec(QStringLiteral(
            "INSERT INTO task_sessions_migrating "
            "(user_id, session_id, workspace, title, created_at, updated_at, deleted_at, agents_json) "
            "SELECT %1, session_id, workspace, title, created_at, updated_at, deleted_at, agents_json "
            "FROM task_sessions").arg(sourceUserId));
        const bool replaceOk = copyOk
            && migration.exec(QStringLiteral("DROP TABLE task_sessions"))
            && migration.exec(QStringLiteral("ALTER TABLE task_sessions_migrating RENAME TO task_sessions"));
        if (!replaceOk || !m_taskSessionDb.commit()) {
            qWarning().noquote() << "[TaskSessionDb] schema migration failed:"
                                 << migration.lastError().text();
            m_taskSessionDb.rollback();
            return false;
        }
    }
    q.exec(QStringLiteral("DROP INDEX IF EXISTS idx_task_sessions_visible"));
    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_task_sessions_user_visible "
        "ON task_sessions(user_id, deleted_at, updated_at)"));

    bool hasProjectId = false;
    if (q.exec(QStringLiteral("PRAGMA table_info(task_sessions)"))) {
        while (q.next()) {
            if (q.value(1).toString() == QLatin1String("project_id")) {
                hasProjectId = true;
                break;
            }
        }
    }
    if (!hasProjectId
        && !q.exec(QStringLiteral(
            "ALTER TABLE task_sessions "
            "ADD COLUMN project_id TEXT NOT NULL DEFAULT ''"))) {
        qWarning().noquote() << "[TaskSessionDb] add project_id failed:"
                             << q.lastError().text();
        return false;
    }
    bool hasPinned = false;
    if (q.exec(QStringLiteral("PRAGMA table_info(task_sessions)"))) {
        while (q.next()) {
            if (q.value(1).toString() == QLatin1String("pinned")) {
                hasPinned = true;
                break;
            }
        }
    }
    if (!hasPinned
        && !q.exec(QStringLiteral(
            "ALTER TABLE task_sessions "
            "ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0"))) {
        qWarning().noquote() << "[TaskSessionDb] add pinned failed:"
                             << q.lastError().text();
        return false;
    }
    bool hasStatus = false;
    bool hasIsRead = false;
    if (q.exec(QStringLiteral("PRAGMA table_info(task_sessions)"))) {
        while (q.next()) {
            const QString columnName = q.value(1).toString();
            hasStatus = hasStatus || columnName == QLatin1String("status");
            hasIsRead = hasIsRead || columnName == QLatin1String("is_read");
        }
    }
    if (!hasStatus
        && !q.exec(QStringLiteral(
            "ALTER TABLE task_sessions "
            "ADD COLUMN status TEXT NOT NULL DEFAULT 'completed'"))) {
        qWarning().noquote() << "[TaskSessionDb] add status failed:"
                             << q.lastError().text();
        return false;
    }
    if (!hasIsRead
        && !q.exec(QStringLiteral(
            "ALTER TABLE task_sessions "
            "ADD COLUMN is_read INTEGER NOT NULL DEFAULT 1"))) {
        qWarning().noquote() << "[TaskSessionDb] add is_read failed:"
                             << q.lastError().text();
        return false;
    }
    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_task_sessions_project "
        "ON task_sessions(user_id, project_id, deleted_at, updated_at)"));

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS projects ("
            "user_id TEXT NOT NULL,"
            "project_id TEXT NOT NULL,"
            "title TEXT NOT NULL,"
            "workspace TEXT NOT NULL,"
            "color TEXT NOT NULL DEFAULT '#73000000',"
            "pinned INTEGER NOT NULL DEFAULT 0,"
            "created_at INTEGER NOT NULL,"
            "updated_at INTEGER NOT NULL,"
            "deleted_at INTEGER,"
            "PRIMARY KEY (user_id, project_id)"
            ")"))) {
        qWarning().noquote() << "[TaskSessionDb] create projects failed:"
                             << q.lastError().text();
        return false;
    }
    bool projectsHasColor = false;
    bool projectsHasPinned = false;
    if (q.exec(QStringLiteral("PRAGMA table_info(projects)"))) {
        while (q.next()) {
            const QString columnName = q.value(1).toString();
            if (columnName == QLatin1String("color"))
                projectsHasColor = true;
            else if (columnName == QLatin1String("pinned"))
                projectsHasPinned = true;
        }
    }
    if (!projectsHasColor
        && !q.exec(QStringLiteral(
            "ALTER TABLE projects "
            "ADD COLUMN color TEXT NOT NULL DEFAULT '#73000000'"))) {
        qWarning().noquote() << "[TaskSessionDb] add project color failed:"
                             << q.lastError().text();
        return false;
    }
    if (!projectsHasPinned
        && !q.exec(QStringLiteral(
            "ALTER TABLE projects "
            "ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0"))) {
        qWarning().noquote() << "[TaskSessionDb] add project pinned failed:"
                             << q.lastError().text();
        return false;
    }
    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_projects_user_visible "
        "ON projects(user_id, deleted_at, updated_at)"));

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS cron_jobs ("
            "user_id TEXT NOT NULL,"
            "job_id TEXT NOT NULL,"
            "created_at INTEGER NOT NULL,"
            "updated_at INTEGER NOT NULL,"
            "deleted_at INTEGER,"
            "pinned INTEGER NOT NULL DEFAULT 0,"
            "PRIMARY KEY (user_id, job_id)"
            ")"))) {
        qWarning().noquote() << "[TaskSessionDb] create cron_jobs failed:"
                             << q.lastError().text();
        return false;
    }
    bool cronJobsHasPinned = false;
    if (q.exec(QStringLiteral("PRAGMA table_info(cron_jobs)"))) {
        while (q.next()) {
            if (q.value(1).toString() == QLatin1String("pinned")) {
                cronJobsHasPinned = true;
                break;
            }
        }
    }
    if (!cronJobsHasPinned
        && !q.exec(QStringLiteral(
            "ALTER TABLE cron_jobs "
            "ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0"))) {
        qWarning().noquote() << "[TaskSessionDb] add cron pinned failed:"
                             << q.lastError().text();
        return false;
    }
    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_cron_jobs_user_visible "
        "ON cron_jobs(user_id, deleted_at, updated_at)"));
    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS task_session_input_files ("
            "user_id TEXT NOT NULL,"
            "session_id TEXT NOT NULL,"
            "files_json TEXT NOT NULL DEFAULT '[]',"
            "updated_at INTEGER NOT NULL,"
            "PRIMARY KEY (user_id, session_id)"
            ")"))) {
        qWarning().noquote() << "[TaskSessionDb] create input files table failed:"
                             << q.lastError().text();
        return false;
    }
    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS task_session_artifacts ("
            "user_id TEXT NOT NULL,"
            "session_id TEXT NOT NULL,"
            "artifacts_json TEXT NOT NULL DEFAULT '[]',"
            "updated_at INTEGER NOT NULL,"
            "PRIMARY KEY (user_id, session_id)"
            ")"))) {
        qWarning().noquote() << "[TaskSessionDb] create artifacts table failed:"
                             << q.lastError().text();
        return false;
    }
    m_taskSessionDbReady = true;
    return true;
}

void GatewayClient::rememberCurrentSessionInputFiles(const QVariantList &files)
{
    if (!files.isEmpty())
        replaceCurrentSessionInputFiles(currentSessionInputFiles() + files);
}

bool GatewayClient::replaceCurrentSessionInputFiles(const QVariantList &files)
{
    const QString sessionKey = currentUiSessionKey();
    if (sessionKey.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return false;

    QVariantList merged;
    QSet<QString> seen;
    for (const QVariant &value : files) {
        QVariantMap file = value.toMap();
        QString path = file.value(QStringLiteral("path")).toString().trimmed();
        if (path.isEmpty())
            path = file.value(QStringLiteral("fileUrl")).toString().trimmed();
        if (path.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive))
            path = QUrl(path).toLocalFile();
        if (path.isEmpty())
            continue;
        path = QDir::cleanPath(path);
        const QString key = path.toLower();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        file.insert(QStringLiteral("path"), path);
        if (!file.contains(QStringLiteral("folder")))
            file.insert(QStringLiteral("folder"), file.value(QStringLiteral("isDir")).toBool());
        if (file.value(QStringLiteral("name")).toString().isEmpty())
            file.insert(QStringLiteral("name"), QFileInfo(path).fileName());
        if (!file.contains(QStringLiteral("extension")))
            file.insert(QStringLiteral("extension"), QFileInfo(path).suffix().toLower());
        merged.append(file);
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO task_session_input_files "
        "(user_id, session_id, files_json, updated_at) VALUES (?, ?, ?, ?)"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(sessionKey);
    q.addBindValue(QString::fromUtf8(
        QJsonDocument::fromVariant(merged).toJson(QJsonDocument::Compact)));
    q.addBindValue(QDateTime::currentMSecsSinceEpoch());
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] save input files failed:"
                             << q.lastError().text();
        return false;
    }
    return true;
}

QVariantList GatewayClient::currentSessionInputFiles()
{
    const QString sessionKey = currentUiSessionKey();
    if (sessionKey.isEmpty() || m_taskSessionUserId.isEmpty()
            || !initTaskSessionDb()) {
        return QVariantList();
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "SELECT files_json FROM task_session_input_files "
        "WHERE user_id=? AND session_id=?"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(sessionKey);
    if (!q.exec() || !q.next())
        return QVariantList();
    return QJsonDocument::fromJson(q.value(0).toByteArray()).toVariant().toList();
}

void GatewayClient::rememberInputFilesFromHistory(const QVariantList &history)
{
    // 仅为没有本地记录的旧会话回填。已有记录（包括 []）以用户编辑后的列表为准。
    const QString key = currentUiSessionKey();
    if (history.isEmpty() || key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;
    QSqlQuery existing(m_taskSessionDb);
    existing.prepare(QStringLiteral(
        "SELECT 1 FROM task_session_input_files WHERE user_id=? AND session_id=?"));
    existing.addBindValue(m_taskSessionUserId);
    existing.addBindValue(key);
    if (!existing.exec() || existing.next())
        return;

    static const QRegularExpression quotedLocalPath(QStringLiteral(
        R"re("((?:[A-Za-z]:[\\/]|\\\\|/)[^"\r\n]+)")re"));
    QVariantList files;
    for (const QVariant &value : history) {
        const QVariantMap message = value.toMap();
        if (message.value(QStringLiteral("role")).toString() != QLatin1String("user"))
            continue;
        const QString content = stripInternalPolicyBlocks(
            message.value(QStringLiteral("content")).toString());
        QRegularExpressionMatchIterator matches = quotedLocalPath.globalMatch(content);
        while (matches.hasNext()) {
            const QString path = QDir::cleanPath(matches.next().captured(1));
            if (path.isEmpty())
                continue;
            const QFileInfo info(path);
            if (!info.exists())
                continue;
            QVariantMap file;
            file.insert(QStringLiteral("name"), info.fileName().isEmpty() ? path : info.fileName());
            file.insert(QStringLiteral("path"), path);
            file.insert(QStringLiteral("folder"), info.isDir());
            file.insert(QStringLiteral("extension"), info.suffix().toLower());
            files.append(file);
        }
    }
    if (!files.isEmpty())
        replaceCurrentSessionInputFiles(files);
}

void GatewayClient::persistSessionArtifacts(const QString &sessionKey,
                                            const QVariantList &messages)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    QVariantList records;
    QHash<QByteArray, int> occurrences;
    for (const QVariant &value : messages) {
        const QVariantMap message = value.toMap();
        const QString role = message.value(QStringLiteral("msgRole"),
                                           message.value(QStringLiteral("role"))).toString();
        const QString type = message.value(QStringLiteral("msgType"),
                                           QStringLiteral("text")).toString();
        if (role != QLatin1String("assistant") || type != QLatin1String("text"))
            continue;
        const QByteArray digest = QCryptographicHash::hash(
            message.value(QStringLiteral("content")).toString().toUtf8(),
            QCryptographicHash::Sha256).toHex();
        const int occurrence = occurrences.value(digest) + 1;
        occurrences.insert(digest, occurrence);
        const QVariantList artifacts = message.value(QStringLiteral("artifacts")).toList();
        if (artifacts.isEmpty())
            continue;
        QVariantMap record;
        record.insert(QStringLiteral("contentHash"), QString::fromLatin1(digest));
        record.insert(QStringLiteral("occurrence"), occurrence);
        record.insert(QStringLiteral("artifacts"), artifacts);
        records.append(record);
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO task_session_artifacts "
        "(user_id, session_id, artifacts_json, updated_at) VALUES (?, ?, ?, ?)"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    q.addBindValue(QString::fromUtf8(
        QJsonDocument::fromVariant(records).toJson(QJsonDocument::Compact)));
    q.addBindValue(QDateTime::currentMSecsSinceEpoch());
    if (!q.exec())
        qWarning().noquote() << "[TaskSessionDb] save artifacts failed:"
                             << q.lastError().text();
}

void GatewayClient::persistDetectedArtifacts(const QString &sessionKey,
                                             const QVariantList &artifacts)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || artifacts.isEmpty() || m_taskSessionUserId.isEmpty()
        || !initTaskSessionDb()) {
        return;
    }

    QVariantList records;
    QSqlQuery read(m_taskSessionDb);
    read.prepare(QStringLiteral(
        "SELECT artifacts_json FROM task_session_artifacts "
        "WHERE user_id=? AND session_id=?"));
    read.addBindValue(m_taskSessionUserId);
    read.addBindValue(key);
    if (read.exec() && read.next()) {
        records = QJsonDocument::fromJson(read.value(0).toByteArray())
                      .toVariant().toList();
    }

    QVariantMap pending;
    pending.insert(QStringLiteral("pendingLatest"), true);
    pending.insert(QStringLiteral("artifacts"), artifacts);
    records.append(pending);

    QSqlQuery write(m_taskSessionDb);
    write.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO task_session_artifacts "
        "(user_id, session_id, artifacts_json, updated_at) VALUES (?, ?, ?, ?)"));
    write.addBindValue(m_taskSessionUserId);
    write.addBindValue(key);
    write.addBindValue(QString::fromUtf8(
        QJsonDocument::fromVariant(records).toJson(QJsonDocument::Compact)));
    write.addBindValue(QDateTime::currentMSecsSinceEpoch());
    if (!write.exec())
        qWarning().noquote() << "[TaskSessionDb] save detected artifacts failed:"
                             << write.lastError().text();
}

QVariantList GatewayClient::restoreSessionArtifacts(const QString &sessionKey,
                                                     const QVariantList &history)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return history;

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "SELECT artifacts_json FROM task_session_artifacts "
        "WHERE user_id=? AND session_id=?"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec() || !q.next())
        return history;

    const QVariantList records =
        QJsonDocument::fromJson(q.value(0).toByteArray()).toVariant().toList();
    QHash<QString, QVariantList> artifactsByMessage;
    QList<QVariantList> pendingLatestArtifacts;
    for (const QVariant &value : records) {
        const QVariantMap record = value.toMap();
        if (record.value(QStringLiteral("pendingLatest")).toBool()) {
            pendingLatestArtifacts.append(
                record.value(QStringLiteral("artifacts")).toList());
            continue;
        }
        const QString recordKey = record.value(QStringLiteral("contentHash")).toString()
            + QLatin1Char('#') + QString::number(record.value(QStringLiteral("occurrence")).toInt());
        artifactsByMessage.insert(recordKey,
                                  record.value(QStringLiteral("artifacts")).toList());
    }

    QVariantList restored = history;
    QHash<QByteArray, int> occurrences;
    for (int i = 0; i < restored.size(); ++i) {
        QVariantMap message = restored.at(i).toMap();
        if (message.value(QStringLiteral("role")).toString() != QLatin1String("assistant")
                || message.value(QStringLiteral("msgType"), QStringLiteral("text")).toString()
                    != QLatin1String("text")) {
            continue;
        }
        const QByteArray digest = QCryptographicHash::hash(
            message.value(QStringLiteral("content")).toString().toUtf8(),
            QCryptographicHash::Sha256).toHex();
        const int occurrence = occurrences.value(digest) + 1;
        occurrences.insert(digest, occurrence);
        const QString recordKey = QString::fromLatin1(digest)
            + QLatin1Char('#') + QString::number(occurrence);
        const QVariantList artifacts = artifactsByMessage.value(recordKey);
        if (!artifacts.isEmpty()) {
            message.insert(QStringLiteral("artifacts"), artifacts);
            restored[i] = message;
        }
    }
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    const bool hideUntilComplete = !taskKey.isEmpty()
        && key == taskKey
        && !collaborationTaskFullyComplete(taskKey);
    if (hideUntilComplete) {
        for (int i = 0; i < restored.size(); ++i) {
            QVariantMap message = restored.at(i).toMap();
            if (!message.contains(QStringLiteral("artifacts")))
                continue;
            message.remove(QStringLiteral("artifacts"));
            restored[i] = message;
        }
        return restored;
    }
    if (!pendingLatestArtifacts.isEmpty()) {
        // pendingLatest 只是「产物已检测到、但对应 assistant 消息尚未落进历史」时的
        // 兜底，只能补给最新那条真实 assistant 文本。不能从后往前逐条补给更早的
        // 消息：最新消息若已由 hash 记录拿到产物，后面的旧消息就会被错挂上一轮的产物。
        for (int i = restored.size() - 1; i >= 0; --i) {
            QVariantMap message = restored.at(i).toMap();
            if (message.value(QStringLiteral("role")).toString() != QLatin1String("assistant")
                || message.value(QStringLiteral("msgType"), QStringLiteral("text")).toString()
                    != QLatin1String("text")) {
                continue;
            }
            // 上下文压缩追加的 "compaction" 提示行不是真消息（页面渲染成分隔线），
            // 产物挂到它上面就永远看不见了。
            if (message.value(QStringLiteral("content")).toString().trimmed()
                    .compare(QStringLiteral("compaction"), Qt::CaseInsensitive) == 0)
                continue;
            if (message.value(QStringLiteral("content")).toString().trimmed().isEmpty())
                continue;
            if (message.value(QStringLiteral("artifacts")).toList().isEmpty()) {
                message.insert(QStringLiteral("artifacts"),
                               pendingLatestArtifacts.constLast());
                restored[i] = message;
            }
            break;
        }
    }
    return restored;
}

void GatewayClient::loadTaskSessionListFromDb()
{
    if (!initTaskSessionDb())
        return;

    if (m_taskSessionUserId.isEmpty()) {
        m_taskSessionList.clear();
        m_projectList.clear();
        emit taskSessionListChanged();
        emit projectListChanged();
        emit currentTaskWorkspaceChanged();
        return;
    }

    QVariantList rows;
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
            "SELECT session_id, workspace, title, created_at, updated_at, "
            "deleted_at, agents_json, project_id, pinned, status, is_read "
            "FROM task_sessions "
            "WHERE user_id=? AND deleted_at IS NULL "
            "ORDER BY pinned DESC, updated_at DESC, created_at DESC"));
    q.addBindValue(m_taskSessionUserId);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] load failed:"
                             << q.lastError().text();
        return;
    }

    while (q.next()) {
        QVariantMap row;
        row[QStringLiteral("session_id")] = q.value(0).toString();
        row[QStringLiteral("sessionKey")] = q.value(0).toString();
        row[QStringLiteral("workspace")] = q.value(1).toString();
        row[QStringLiteral("title")] = q.value(2).toString();
        row[QStringLiteral("created_at")] =
            QVariant(static_cast<qlonglong>(q.value(3).toLongLong()));
        row[QStringLiteral("updated_at")] =
            QVariant(static_cast<qlonglong>(q.value(4).toLongLong()));
        if (!q.value(5).isNull()) {
            row[QStringLiteral("deleted_at")] =
                QVariant(static_cast<qlonglong>(q.value(5).toLongLong()));
        }
        const QString agentsJson = q.value(6).toString();
        row[QStringLiteral("agents_json")] = agentsJson;
        QVariantList agents;
        for (const QString &id : agentListFromJson(agentsJson))
            agents.append(id);
        row[QStringLiteral("agents")] = agents;
        if (!agents.isEmpty())
            row[QStringLiteral("agentId")] = agents.first().toString();
        row[QStringLiteral("project_id")] = q.value(7).toString();
        row[QStringLiteral("pinned")] = q.value(8).toBool();
        row[QStringLiteral("taskStatus")] = q.value(9).toString();
        row[QStringLiteral("isUnread")] = !q.value(10).toBool();
        rows.append(row);
    }

    m_taskSessionList = rows;
    emit taskSessionListChanged();
    loadProjectListFromDb();
    emit currentTaskWorkspaceChanged();
}

void GatewayClient::loadProjectListFromDb()
{
    if (!initTaskSessionDb())
        return;

    if (m_taskSessionUserId.isEmpty()) {
        m_projectList.clear();
        emit projectListChanged();
        return;
    }

    QVariantList projects;
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "SELECT project_id, title, workspace, color, pinned, created_at, updated_at "
        "FROM projects WHERE user_id=? AND deleted_at IS NULL "
        "ORDER BY pinned DESC, updated_at DESC, created_at DESC"));
    q.addBindValue(m_taskSessionUserId);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] load projects failed:"
                             << q.lastError().text();
        return;
    }

    while (q.next()) {
        QVariantMap project;
        const QString projectId = q.value(0).toString();
        project[QStringLiteral("project_id")] = projectId;
        project[QStringLiteral("title")] = q.value(1).toString();
        project[QStringLiteral("workspace")] = q.value(2).toString();
        project[QStringLiteral("color")] = normalizeProjectColor(q.value(3).toString());
        project[QStringLiteral("pinned")] = q.value(4).toBool();
        project[QStringLiteral("created_at")] =
            QVariant(static_cast<qlonglong>(q.value(5).toLongLong()));
        project[QStringLiteral("updated_at")] =
            QVariant(static_cast<qlonglong>(q.value(6).toLongLong()));

        QVariantList sessions;
        for (const QVariant &value : m_taskSessionList) {
            QVariantMap session = value.toMap();
            if (session.value(QStringLiteral("project_id")).toString() != projectId)
                continue;
            const QString key = session.value(QStringLiteral("session_id")).toString();
            session[QStringLiteral("isRunning")] =
                m_runningTaskSessionKeys.contains(key);
            sessions.append(session);
        }
        project[QStringLiteral("sessions")] = sessions;
        project[QStringLiteral("session_count")] = sessions.size();
        projects.append(project);
    }

    m_projectList = projects;
    emit projectListChanged();
    emit currentProjectChanged();
}

void GatewayClient::upsertTaskSessionLocal(const QString &sessionKey,
                                           const QString &workspace,
                                           const QString &title,
                                           const QStringList &agentIds,
                                           qint64 createdAt,
                                           qint64 updatedAt,
                                           const QString &projectId)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (createdAt <= 0) createdAt = now;
    if (updatedAt <= 0) updatedAt = createdAt;

    QString workspaceValue = workspace;
    if (workspaceValue.isNull())
        workspaceValue = QStringLiteral("");
    workspaceValue = workspaceValue.trimmed();
    if (workspaceValue.isNull())
        workspaceValue = QStringLiteral("");

    QString titleValue = title;
    if (titleValue.isNull())
        titleValue = QStringLiteral("");
    titleValue = titleValue.trimmed();
    if (titleValue.isNull())
        titleValue = QStringLiteral("");

    QString agentsJson = agentsJsonFromList(agentIds);
    if (agentsJson.isNull() || agentsJson.trimmed().isEmpty())
        agentsJson = QStringLiteral("[]");

    QString projectIdValue = projectId.trimmed();
    if (projectIdValue.isNull())
        projectIdValue = QStringLiteral("");

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET "
        "workspace=?,"
        "title=CASE WHEN title='' THEN ? ELSE title END,"
        "updated_at=?,"
        "deleted_at=NULL,"
        "agents_json=?,"
        "project_id=CASE WHEN ?='' THEN project_id ELSE ? END "
        "WHERE user_id=? AND session_id=?"));
    q.addBindValue(QVariant(workspaceValue));
    q.addBindValue(QVariant(titleValue));
    q.addBindValue(QVariant(static_cast<qlonglong>(updatedAt)));
    q.addBindValue(agentsJson);
    q.addBindValue(projectIdValue);
    q.addBindValue(projectIdValue);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] update failed:"
                             << q.lastError().text();
        return;
    }

    if (q.numRowsAffected() <= 0) {
        QSqlQuery ins(m_taskSessionDb);
        ins.prepare(QStringLiteral(
            "INSERT INTO task_sessions "
            "(user_id, session_id, workspace, title, created_at, updated_at, deleted_at, agents_json, project_id) "
            "VALUES (?, ?, ?, ?, ?, ?, NULL, ?, ?)"));
        ins.addBindValue(m_taskSessionUserId);
        ins.addBindValue(QVariant(key));
        ins.addBindValue(QVariant(workspaceValue));
        ins.addBindValue(QVariant(titleValue));
        ins.addBindValue(QVariant(static_cast<qlonglong>(createdAt)));
        ins.addBindValue(QVariant(static_cast<qlonglong>(updatedAt)));
        ins.addBindValue(agentsJson);
        ins.addBindValue(projectIdValue);
        if (!ins.exec()) {
            qWarning().noquote() << "[TaskSessionDb] insert failed:"
                                 << ins.lastError().text();
            return;
        }
    }

    loadTaskSessionListFromDb();
    if (!projectIdValue.isEmpty()) {
        QSqlQuery projectQuery(m_taskSessionDb);
        projectQuery.prepare(QStringLiteral(
            "UPDATE projects SET updated_at=? "
            "WHERE user_id=? AND project_id=? AND deleted_at IS NULL"));
        projectQuery.addBindValue(
            QVariant(static_cast<qlonglong>(updatedAt)));
        projectQuery.addBindValue(m_taskSessionUserId);
        projectQuery.addBindValue(projectIdValue);
        if (projectQuery.exec())
            loadProjectListFromDb();
    }
    if (m_currentTaskSessionKey.trimmed() == key)
        emit currentTaskWorkspaceChanged();
    qDebug().noquote() << "[TaskSessionDb] upsert ok"
                       << "session=" << key
                       << "workspace=" << workspaceValue
                       << "title=" << titleValue
                       << "rows=" << m_taskSessionList.size();
}

void GatewayClient::touchTaskSessionLocal(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET updated_at=? "
        "WHERE user_id=? AND session_id=? AND deleted_at IS NULL"));
    q.addBindValue(QVariant(static_cast<qlonglong>(QDateTime::currentMSecsSinceEpoch())));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] touch failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() > 0)
        loadTaskSessionListFromDb();
}

void GatewayClient::softDeleteTaskSessionLocal(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;
    m_runningTaskSessionKeys.remove(key);

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET deleted_at=?, updated_at=? "
        "WHERE user_id=? AND session_id=?"));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] soft delete failed:"
                             << q.lastError().text();
        return;
    }
    loadTaskSessionListFromDb();
}

QVariantMap GatewayClient::taskSessionInfoByKey(const QString &sessionKey) const
{
    const QString key = sessionKey.trimmed();
    for (const QVariant &v : m_taskSessionList) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("session_id")).toString() == key)
            return row;
    }
    return QVariantMap();
}

QVariantMap GatewayClient::projectInfoById(const QString &projectId) const
{
    const QString id = projectId.trimmed();
    for (const QVariant &value : m_projectList) {
        const QVariantMap project = value.toMap();
        if (project.value(QStringLiteral("project_id")).toString() == id)
            return project;
    }
    return QVariantMap();
}

void GatewayClient::setCurrentProjectIdInternal(const QString &projectId)
{
    const QString id = projectId.trimmed();
    if (m_currentProjectId == id)
        return;
    m_currentProjectId = id;
    emit currentProjectChanged();
}

QString GatewayClient::createProject(const QString &title,
                                     const QString &workspace,
                                     const QString &color)
{
    const QString normalizedTitle = title.trimmed();
    if (m_taskSessionUserId.isEmpty()) {
        emit errorOccurred(QStringLiteral("请先登录后再创建项目"));
        return QString();
    }
    if (normalizedTitle.isEmpty()) {
        emit errorOccurred(QStringLiteral("请输入项目名称"));
        return QString();
    }
    if (!initTaskSessionDb())
        return QString();

    const QString projectColor = normalizeProjectColor(color);

    const QString projectId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QString projectWorkspace = workspace.trimmed();
    if (projectWorkspace.isEmpty()) {
        const QString folderName = QStringLiteral("%1-%2")
            .arg(agentWorkspaceSlug(normalizedTitle), projectId.left(8));
        projectWorkspace = QDir(defaultTaskWorkspaceRoot())
            .absoluteFilePath(QStringLiteral("projects/%1").arg(folderName));
    }
    projectWorkspace = prepareTaskWorkspace(projectWorkspace);
    if (projectWorkspace.isEmpty())
        return QString();

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "INSERT INTO projects "
        "(user_id, project_id, title, workspace, color, created_at, updated_at, deleted_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, NULL)"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(projectId);
    q.addBindValue(normalizedTitle);
    q.addBindValue(projectWorkspace);
    q.addBindValue(projectColor);
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] create project failed:"
                             << q.lastError().text();
        emit errorOccurred(QStringLiteral("项目创建失败"));
        return QString();
    }

    loadProjectListFromDb();
    return projectId;
}

void GatewayClient::setProjectPinned(const QString &projectId, bool pinned)
{
    const QString id = projectId.trimmed();
    if (id.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE projects SET pinned=? "
        "WHERE user_id=? AND project_id=? AND deleted_at IS NULL"));
    q.addBindValue(pinned ? 1 : 0);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(id);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] set project pinned failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() > 0)
        loadProjectListFromDb();
}

void GatewayClient::renameProject(const QString &projectId, const QString &title)
{
    const QString id = projectId.trimmed();
    const QString normalizedTitle = title.trimmed();
    if (id.isEmpty() || normalizedTitle.isEmpty()
        || m_taskSessionUserId.isEmpty() || !initTaskSessionDb()) {
        return;
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE projects SET title=? "
        "WHERE user_id=? AND project_id=? AND deleted_at IS NULL"));
    q.addBindValue(normalizedTitle);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(id);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] rename project failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() > 0)
        loadProjectListFromDb();
}

void GatewayClient::updateProjectColor(const QString &projectId, const QString &color)
{
    const QString id = projectId.trimmed();
    if (id.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE projects SET color=?, updated_at=? "
        "WHERE user_id=? AND project_id=? AND deleted_at IS NULL"));
    q.addBindValue(normalizeProjectColor(color));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(id);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] update project color failed:"
                             << q.lastError().text();
        emit errorOccurred(QStringLiteral("项目颜色修改失败"));
        return;
    }

    loadProjectListFromDb();
}

void GatewayClient::deleteProject(const QString &projectId)
{
    const QString id = projectId.trimmed();
    if (id.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    const bool deletingCurrent = m_currentProjectId == id;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_taskSessionDb.transaction()) {
        emit errorOccurred(QStringLiteral("无法删除项目"));
        return;
    }

    QSqlQuery projectQuery(m_taskSessionDb);
    projectQuery.prepare(QStringLiteral(
        "UPDATE projects SET deleted_at=?, updated_at=? "
        "WHERE user_id=? AND project_id=?"));
    projectQuery.addBindValue(QVariant(static_cast<qlonglong>(now)));
    projectQuery.addBindValue(QVariant(static_cast<qlonglong>(now)));
    projectQuery.addBindValue(m_taskSessionUserId);
    projectQuery.addBindValue(id);

    QSqlQuery sessionQuery(m_taskSessionDb);
    sessionQuery.prepare(QStringLiteral(
        "UPDATE task_sessions SET deleted_at=?, updated_at=? "
        "WHERE user_id=? AND project_id=? AND deleted_at IS NULL"));
    sessionQuery.addBindValue(QVariant(static_cast<qlonglong>(now)));
    sessionQuery.addBindValue(QVariant(static_cast<qlonglong>(now)));
    sessionQuery.addBindValue(m_taskSessionUserId);
    sessionQuery.addBindValue(id);

    if (!projectQuery.exec() || !sessionQuery.exec()
        || !m_taskSessionDb.commit()) {
        m_taskSessionDb.rollback();
        emit errorOccurred(QStringLiteral("项目删除失败"));
        return;
    }

    if (deletingCurrent) {
        clearActiveAgentContext();
        emit historyLoaded(QVariantList());
    }
    loadTaskSessionListFromDb();
}

bool GatewayClient::openProjectFolder(const QString &projectId) const
{
    const QString workspace = projectInfoById(projectId)
        .value(QStringLiteral("workspace")).toString().trimmed();
    if (workspace.isEmpty())
        return false;
    return QDesktopServices::openUrl(QUrl::fromLocalFile(workspace));
}

void GatewayClient::beginProjectChat(const QString &projectId)
{
    const QString id = projectId.trimmed();
    if (projectInfoById(id).isEmpty()) {
        emit errorOccurred(QStringLiteral("项目不存在或已被删除"));
        return;
    }
    clearActiveAgentContext(false);
    setCurrentProjectIdInternal(id);
    emit historyLoaded(QVariantList());
}

void GatewayClient::clearProjectSelection()
{
    if (!m_currentTaskSessionKey.trimmed().isEmpty())
        return;
    setCurrentProjectIdInternal(QString());
}

QStringList GatewayClient::taskSessionAgentIds(const QVariantMap &row) const
{
    QStringList ids;
    const QVariantList agents = row.value(QStringLiteral("agents")).toList();
    for (const QVariant &v : agents) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty() && !ids.contains(id))
            ids.append(id);
    }
    if (ids.isEmpty()) {
        const QString aid = row.value(QStringLiteral("agentId")).toString().trimmed();
        if (!aid.isEmpty())
            ids.append(aid);
    }
    return ids;
}

void GatewayClient::setTaskSessionRunning(const QString &sessionKey, bool running)
{
    setTaskSessionState(sessionKey,
                        running ? QStringLiteral("running")
                                : QStringLiteral("completed"));
}

void GatewayClient::setTaskSessionFailed(const QString &sessionKey)
{
    setTaskSessionState(sessionKey, QStringLiteral("failed"));
}

void GatewayClient::setTaskSessionCancelled(const QString &sessionKey)
{
    setTaskSessionState(sessionKey, QStringLiteral("cancelled"));
}

void GatewayClient::setTaskSessionAborted(const QString &sessionKey)
{
    setTaskSessionState(sessionKey, QStringLiteral("aborted"));
}

bool GatewayClient::hasRunningCollaborationChildren(const QString &taskSessionKey) const
{
    const QString taskKey = taskSessionKey.trimmed();
    if (taskKey.isEmpty())
        return false;

    for (const QVariant &value : m_session.sessions()) {
        const QVariantMap session = value.toMap();
        const QString childKey = session.value(QStringLiteral("sessionKey")).toString();
        if (childKey.isEmpty() || !sessionBelongsToTask(session, taskKey))
            continue;

        const QString aid = agentIdFromSessionKey(childKey);
        if (aid == agentIdFromSessionKey(taskKey))
            continue;
        const QVariantMap hint = collaborationChildHintForAgent(aid, taskKey);
        const bool matchingHint =
            hint.value(QStringLiteral("sessionKey")).toString() == childKey;
        const QString sessionState =
            (session.value(QStringLiteral("status")).toString() + QLatin1Char(' ')
             + session.value(QStringLiteral("state")).toString()).trimmed().toLower();
        const bool explicitlyComplete =
            session.value(QStringLiteral("completed")).toBool()
            || session.value(QStringLiteral("aborted")).toBool()
            || session.value(QStringLiteral("completedAt")).toLongLong() > 0
            || session.value(QStringLiteral("endedAt")).toLongLong() > 0
            || sessionState.contains(QLatin1String("complete"))
            || sessionState.contains(QLatin1String("finished"))
            || sessionState.contains(QLatin1String("done"))
            || sessionState.contains(QLatin1String("failed"))
            || sessionState.contains(QLatin1String("aborted"));

        bool isRunning = false;
        if (matchingHint && hint.contains(QStringLiteral("isRunning"))) {
            isRunning = hint.value(QStringLiteral("isRunning")).toBool();
        } else if (session.contains(QStringLiteral("isRunning"))) {
            isRunning = session.value(QStringLiteral("isRunning")).toBool();
        } else if (session.contains(QStringLiteral("running"))) {
            isRunning = session.value(QStringLiteral("running")).toBool();
        } else if (session.contains(QStringLiteral("active"))) {
            isRunning = session.value(QStringLiteral("active")).toBool();
        } else {
            isRunning = sessionState == QLatin1String("running")
                || sessionState == QLatin1String("active")
                || sessionState == QLatin1String("starting")
                || sessionState == QLatin1String("queued");
        }
        if (matchingHint && hint.contains(QStringLiteral("isRunning")))
            isRunning = hint.value(QStringLiteral("isRunning")).toBool();
        else if (explicitlyComplete)
            isRunning = false;
        else if (m_chatRunningSessionKeys.contains(childKey))
            isRunning = true;
        if (isRunning)
            return true;
    }

    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap child = value.toMap();
        const QString parent = child.value(QStringLiteral("parentSessionKey")).toString();
        const QString spawnedBy = child.value(QStringLiteral("spawnedBy")).toString();
        const QString childKey = child.value(QStringLiteral("sessionKey")).toString();
        if ((parent == taskKey || spawnedBy == taskKey)
            && !childKey.isEmpty()
            && (child.value(QStringLiteral("isRunning"), true).toBool()
                || (!child.contains(QStringLiteral("isRunning"))
                    && m_chatRunningSessionKeys.contains(childKey)))) {
            return true;
        }
    }
    return false;
}

bool GatewayClient::isCollaborationChildSessionForTask(
    const QString &childSessionKey, const QString &taskSessionKey) const
{
    const QString childKey = childSessionKey.trimmed();
    const QString taskKey = taskSessionKey.trimmed();
    if (childKey.isEmpty() || taskKey.isEmpty() || childKey == taskKey)
        return false;

    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap child = value.toMap();
        if (child.value(QStringLiteral("sessionKey")).toString().trimmed() != childKey)
            continue;
        if (child.value(QStringLiteral("parentSessionKey")).toString().trimmed() == taskKey
            || child.value(QStringLiteral("spawnedBy")).toString().trimmed() == taskKey) {
            return true;
        }
    }

    if (sessionBelongsToTask(sessionInfoByKey(childKey), taskKey))
        return true;

    const QString eventAgentId = agentIdFromSessionKey(childKey);
    const QString controllerAgentId = agentIdFromSessionKey(taskKey);
    if (eventAgentId.isEmpty() || eventAgentId == controllerAgentId)
        return false;

    const QVariantMap task = taskSessionInfoByKey(taskKey);
    if (taskSessionAgentIds(task).contains(eventAgentId))
        return true;
    return m_agentSubagentsById.value(controllerAgentId).contains(eventAgentId);
}

void GatewayClient::markCollaborationChildTerminal(
    const QString &childSessionKey, const QString &taskSessionKey)
{
    const QString eventKey = childSessionKey.trimmed();
    const QString taskKey = taskSessionKey.trimmed();
    if (eventKey.isEmpty() || taskKey.isEmpty())
        return;

    const QString eventAgentId = agentIdFromSessionKey(eventKey);
    int targetIndex = -1;
    int sameAgentCount = 0;
    for (int i = 0; i < m_collaborationChildSessionHints.size(); ++i) {
        const QVariantMap child = m_collaborationChildSessionHints.at(i).toMap();
        if (child.value(QStringLiteral("parentSessionKey")).toString().trimmed() != taskKey
            && child.value(QStringLiteral("spawnedBy")).toString().trimmed() != taskKey) {
            continue;
        }
        if (child.value(QStringLiteral("sessionKey")).toString().trimmed() == eventKey) {
            targetIndex = i;
            break;
        }
        if (!eventAgentId.isEmpty()
            && child.value(QStringLiteral("agentId")).toString().trimmed() == eventAgentId) {
            targetIndex = i;
            ++sameAgentCount;
        }
    }
    if (targetIndex < 0
        || (sameAgentCount > 1
            && m_collaborationChildSessionHints.at(targetIndex).toMap()
                   .value(QStringLiteral("sessionKey")).toString().trimmed() != eventKey)) {
        return;
    }

    QVariantMap child = m_collaborationChildSessionHints.at(targetIndex).toMap();
    const QString actualChildKey =
        child.value(QStringLiteral("sessionKey")).toString().trimmed();
    if (!actualChildKey.isEmpty())
        m_chatRunningSessionKeys.remove(actualChildKey);
    child[QStringLiteral("isRunning")] = false;
    child[QStringLiteral("updatedAt")] = QVariant(
        static_cast<qlonglong>(QDateTime::currentMSecsSinceEpoch()));
    m_collaborationChildSessionHints[targetIndex] = child;
    emit collaborationParticipantsChanged();
}

void GatewayClient::syncCollaborationTaskStatus(const QString &sessionKey)
{
    QString taskKey = sessionKey.trimmed();
    if (taskKey.isEmpty())
        return;
    if (taskSessionInfoByKey(taskKey).isEmpty()) {
        for (const QVariant &value : m_collaborationChildSessionHints) {
            const QVariantMap child = value.toMap();
            if (child.value(QStringLiteral("sessionKey")).toString() != taskKey)
                continue;
            taskKey = child.value(QStringLiteral("parentSessionKey")).toString().trimmed();
            if (taskKey.isEmpty())
                taskKey = child.value(QStringLiteral("spawnedBy")).toString().trimmed();
            break;
        }
    }
    if (taskKey.isEmpty())
        return;

    const QVariantMap task = taskSessionInfoByKey(taskKey);
    const QString taskStatus = task.value(QStringLiteral("taskStatus")).toString();
    const bool controllerRunning = m_chatRunningSessionKeys.contains(taskKey)
        && !m_controllerCompletedTaskSessionKeys.contains(taskKey);
    const bool childRunning = hasRunningCollaborationChildren(taskKey);
    const bool shouldRun = childRunning || controllerRunning;
    const bool isRunning = task.value(QStringLiteral("taskStatus")).toString()
        == QLatin1String("running");
    if (!shouldRun && !isRunning) {
        if (taskStatus == QLatin1String("running"))
            setTaskSessionRunning(taskKey, false);
        m_chatRunningSessionKeys.remove(taskKey);
        updateChatRunningForCurrentSession();
        if ((taskStatus == QLatin1String("completed")
             || taskStatus == QLatin1String("failed")
             || taskStatus == QLatin1String("cancelled")
             || taskStatus == QLatin1String("aborted"))
            && currentUiSessionKey() == taskKey) {
            setChatRunning(false);
        }
        return;
    }
    if (shouldRun == isRunning) {
        updateChatRunningForCurrentSession();
        if ((taskStatus == QLatin1String("completed")
             || taskStatus == QLatin1String("failed")
             || taskStatus == QLatin1String("cancelled")
             || taskStatus == QLatin1String("aborted"))
            && currentUiSessionKey() == taskKey) {
            setChatRunning(false);
        }
        return;
    }

    setTaskSessionRunning(taskKey, shouldRun);
    updateChatRunningForCurrentSession();
}

void GatewayClient::setTaskSessionState(const QString &sessionKey,
                                        const QString &status)
{
    const QString key = sessionKey.trimmed();
    const QVariantMap current = taskSessionInfoByKey(key);
    if (key.isEmpty() || current.isEmpty())
        return;

    QString normalizedStatus = status.trimmed().toLower();
    if (normalizedStatus != QLatin1String("running")
        && normalizedStatus != QLatin1String("failed")
        && normalizedStatus != QLatin1String("cancelled")
        && normalizedStatus != QLatin1String("aborted")) {
        normalizedStatus = QStringLiteral("completed");
    }
    const QString currentStatus =
        current.value(QStringLiteral("taskStatus"), QStringLiteral("completed"))
            .toString();
    // Late completion events (including collaboration status refreshes) must
    // not erase the fact that the user stopped this task. A new run explicitly
    // moves the status back to running.
    if (normalizedStatus == QLatin1String("completed")
        && (currentStatus == QLatin1String("cancelled")
            || currentStatus == QLatin1String("aborted"))) {
        normalizedStatus = currentStatus;
    }
    const bool hasCollaborators =
        !taskSessionAgentIds(current).isEmpty()
        || !m_agentSubagentsById.value(agentIdFromSessionKey(key)).isEmpty()
        || std::any_of(
            m_collaborationChildSessionHints.cbegin(),
            m_collaborationChildSessionHints.cend(),
            [&key](const QVariant &value) {
                const QVariantMap child = value.toMap();
                return child.value(QStringLiteral("parentSessionKey")).toString() == key
                    || child.value(QStringLiteral("spawnedBy")).toString() == key;
            });
    const bool controllerTerminalAlreadySeen =
        m_controllerCompletedTaskSessionKeys.contains(key);
    if (normalizedStatus == QLatin1String("completed") && hasCollaborators
        && !controllerTerminalAlreadySeen
        && hasRunningCollaborationChildren(key))
        normalizedStatus = QStringLiteral("running");

    QString viewedKey = m_currentViewSessionKey.trimmed();
    if (viewedKey.isEmpty())
        viewedKey = m_currentTaskSessionKey.trimmed();
    const bool isViewedTask = m_currentTaskSessionKey.trimmed() == key;
    const bool isRead = normalizedStatus != QLatin1String("completed")
        || viewedKey == key
        || isViewedTask;
    const bool running = normalizedStatus == QLatin1String("running");
    const bool wasControllerCompleted =
        m_controllerCompletedTaskSessionKeys.contains(key);
    const bool completedChanged =
        m_controllerCompletedTaskSessionKeys.contains(key)
            != (normalizedStatus == QLatin1String("completed"));
    if (normalizedStatus == QLatin1String("completed"))
        m_controllerCompletedTaskSessionKeys.insert(key);
    else if (running && !controllerTerminalAlreadySeen
             && m_chatRunningSessionKeys.contains(key))
        m_controllerCompletedTaskSessionKeys.remove(key);
    const bool stateChanged =
        currentStatus != normalizedStatus
        || current.value(QStringLiteral("isUnread")).toBool() == isRead
        || m_runningTaskSessionKeys.contains(key) != running
        || wasControllerCompleted !=
            m_controllerCompletedTaskSessionKeys.contains(key);
    if (!stateChanged && !completedChanged)
        return;

    if (running)
        m_runningTaskSessionKeys.insert(key);
    else
        m_runningTaskSessionKeys.remove(key);

    if (!m_taskSessionUserId.isEmpty() && initTaskSessionDb()) {
        QSqlQuery q(m_taskSessionDb);
        q.prepare(QStringLiteral(
            "UPDATE task_sessions SET status=?, is_read=? "
            "WHERE user_id=? AND session_id=? AND deleted_at IS NULL"));
        q.addBindValue(normalizedStatus);
        q.addBindValue(isRead ? 1 : 0);
        q.addBindValue(m_taskSessionUserId);
        q.addBindValue(key);
        if (!q.exec()) {
            qWarning().noquote() << "[TaskSessionDb] update status failed:"
                                 << q.lastError().text();
        }
    }
    loadTaskSessionListFromDb();
    emit collaborationParticipantsChanged();
    if (normalizedStatus == QLatin1String("completed")) {
        m_controllerCompletedTaskSessionKeys.insert(key);
        updateChatRunningForCurrentSession();
    }
    if (!running) {
        // Notify the collaboration picker after the controller or last child stops.
        maybeShowControllerProducts();
    }
}

void GatewayClient::markControllerTaskTerminal(const QString &taskSessionKey)
{
    const QString taskKey = taskSessionKey.trimmed();
    if (taskKey.isEmpty())
        return;

    m_controllerCompletedTaskSessionKeys.insert(taskKey);
    m_chatRunningSessionKeys.remove(taskKey);
    if (!hasRunningCollaborationChildren(taskKey)) {
        for (auto it = m_chatRunningSessionKeys.begin();
             it != m_chatRunningSessionKeys.end();) {
            if (isCollaborationChildSessionForTask(*it, taskKey))
                it = m_chatRunningSessionKeys.erase(it);
            else
                ++it;
        }
        for (int i = 0; i < m_collaborationChildSessionHints.size(); ++i) {
            QVariantMap child = m_collaborationChildSessionHints.at(i).toMap();
            if (child.value(QStringLiteral("parentSessionKey")).toString().trimmed()
                    != taskKey
                && child.value(QStringLiteral("spawnedBy")).toString().trimmed()
                    != taskKey) {
                continue;
            }
            child[QStringLiteral("isRunning")] = false;
            child[QStringLiteral("updatedAt")] = QVariant(
                static_cast<qlonglong>(QDateTime::currentMSecsSinceEpoch()));
            m_collaborationChildSessionHints[i] = child;
        }
    }
    setTaskSessionState(taskKey, QStringLiteral("completed"));
    updateChatRunningForCurrentSession();
    emit collaborationParticipantsChanged();
    emit taskSessionListChanged();
}

void GatewayClient::markTaskSessionRead(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    const QVariantMap current = taskSessionInfoByKey(key);
    if (key.isEmpty() || current.isEmpty()
        || !current.value(QStringLiteral("isUnread")).toBool()
        || m_taskSessionUserId.isEmpty() || !initTaskSessionDb()) {
        return;
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET is_read=1 "
        "WHERE user_id=? AND session_id=? AND deleted_at IS NULL"));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] mark read failed:"
                             << q.lastError().text();
        return;
    }
    loadTaskSessionListFromDb();
}

void GatewayClient::updateTaskSessionRuntimeFromEvent(const QJsonObject &payload)
{
    const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
    const QString phase = data.value(QStringLiteral("phase")).toString(
        payload.value(QStringLiteral("phase")).toString()).trimmed().toLower();
    const QString subEvent = payload.value(QStringLiteral("event"))
                                 .toString().trimmed().toLower();
    const QString dataType = data.value(QStringLiteral("type"))
                                 .toString().trimmed().toLower();
    const QString stream = payload.value(QStringLiteral("stream"))
                               .toString().trimmed().toLower();
    // 上下文压缩是内部过程（stream=compaction），它的 phase=start/end 不是任务
    // 开始/结束；误判会清掉运行态、把任务标 completed、提前收产物快照。
    if (stream == QLatin1String("compaction"))
        return;
    const bool isToolStream = stream == QLatin1String("tool");
    const QString state = payload.value(QStringLiteral("state"))
                              .toString().trimmed().toLower();
    const QString dataState = data.value(QStringLiteral("state"))
                                  .toString().trimmed().toLower();
    const bool marksFailed = !isToolStream
        && (state == QLatin1String("failed")
        || state == QLatin1String("failure")
        || state == QLatin1String("error")
        || dataState == QLatin1String("failed")
        || dataState == QLatin1String("failure")
        || dataState == QLatin1String("error")
        || phase == QLatin1String("failed")
        || phase == QLatin1String("failure")
        || phase == QLatin1String("error")
        || subEvent.contains(QLatin1String("failed"))
        || subEvent.contains(QLatin1String("failure"))
        || subEvent.contains(QLatin1String("error")));
    const bool marksCancelled = !isToolStream
        && (state == QLatin1String("aborted")
        || state == QLatin1String("cancelled")
        || dataState == QLatin1String("aborted")
        || dataState == QLatin1String("cancelled")
        || phase == QLatin1String("aborted")
        || phase == QLatin1String("cancelled")
        || subEvent.contains(QLatin1String("abort"))
        || subEvent.contains(QLatin1String("cancel")));
    const bool marksComplete = !isToolStream && !marksFailed && !marksCancelled
        && (state == QLatin1String("complete")
        || state == QLatin1String("completed")
        || state == QLatin1String("done")
        || state == QLatin1String("finished")
        || dataState == QLatin1String("complete")
        || dataState == QLatin1String("completed")
        || dataState == QLatin1String("done")
        || dataState == QLatin1String("finished")
        || phase == QLatin1String("complete")
        || phase == QLatin1String("done")
        || phase == QLatin1String("end")
        || subEvent.contains(QLatin1String("complete"))
        || subEvent.contains(QLatin1String("done"))
        || subEvent.contains(QLatin1String("finish"))
        || subEvent.contains(QLatin1String("end")));
    const bool marksRunning = !isToolStream && !marksFailed && !marksCancelled
        && !marksComplete
        && (phase == QLatin1String("start")
            || data.contains(QStringLiteral("delta"))
            || subEvent.contains(QLatin1String("start"))
            || subEvent.contains(QLatin1String("delta"))
            || subEvent.contains(QLatin1String("chunk"))
            || dataType == QLatin1String("message_start"));
    if (!marksFailed && !marksCancelled && !marksComplete && !marksRunning)
        return;

    const QString eventKey = extractPayloadSessionKey(payload).trimmed();
    QString taskKey = taskSessionInfoByKey(eventKey).isEmpty() ? QString() : eventKey;

    // Events without an explicit task session key may be normalized to
    // agent:<id>:main. Match only the task controller agent; collaborator
    // events must not let a child completion stop its parent.
    if (taskKey.isEmpty() && (marksComplete || marksFailed || marksCancelled)
        && !eventKey.contains(QLatin1String(":subagent:"))
        && !eventKey.contains(QLatin1String(":acp:"))) {
        const QString agentId = agentIdFromSessionKey(eventKey);
        for (const QString &runningKey : m_runningTaskSessionKeys) {
            if (agentIdFromSessionKey(runningKey) != agentId)
                continue;
            const QVariantMap runningTask = taskSessionInfoByKey(runningKey);
            if (runningTask.isEmpty()) {
                continue;
            }
            if (!taskKey.isEmpty()) {
                taskKey.clear();
                break;
            }
            taskKey = runningKey;
        }
    }

    if (!taskKey.isEmpty()) {
        if (marksFailed) {
            m_chatRunningSessionKeys.remove(taskKey);
            updateChatRunningForCurrentSession();
            emit collaborationParticipantsChanged();
            markControllerTaskTerminal(taskKey);
            setTaskSessionFailed(taskKey);
        } else if (marksCancelled) {
            const QString currentStatus =
                taskSessionInfoByKey(taskKey).value(QStringLiteral("taskStatus")).toString();
            m_chatRunningSessionKeys.remove(taskKey);
            updateChatRunningForCurrentSession();
            emit collaborationParticipantsChanged();
            markControllerTaskTerminal(taskKey);
            if (currentStatus != QLatin1String("cancelled"))
                setTaskSessionAborted(taskKey);
        }
        else if (marksRunning) {
            m_controllerCompletedTaskSessionKeys.remove(taskKey);
            setTaskSessionRunning(taskKey, marksRunning);
            m_chatRunningSessionKeys.insert(taskKey);
            emit collaborationParticipantsChanged();
        }
        if (marksFailed || marksCancelled || marksComplete) {
            m_chatRunningSessionKeys.remove(taskKey);
            updateChatRunningForCurrentSession();
            emit collaborationParticipantsChanged();
            if (marksComplete) {
                markControllerTaskTerminal(taskKey);
                syncCollaborationTaskStatus(taskKey);
            }
        }
    }
    if (taskKey.isEmpty() && (marksComplete || marksFailed || marksCancelled)) {
        const QString parentKey = resolveArtifactTrackingKey(eventKey);
        if (!parentKey.isEmpty() && parentKey != eventKey) {
            markCollaborationChildTerminal(eventKey, parentKey);
            syncCollaborationTaskStatus(parentKey);
        }
    }

    // Child-agent events are not stored in task_sessions. Map them back to
    // the controller task so workspace snapshots still cover files written
    // after the user switches the visible expert identity.
    const QString artifactKey = resolveArtifactTrackingKey(
        taskKey.isEmpty() ? eventKey : taskKey);
    if (!artifactKey.isEmpty()) {
        if (marksRunning)
            beginArtifactTracking(artifactKey, false);
        else
            finishArtifactTracking(artifactKey);
    }
}

bool GatewayClient::isLocalOnlyCronTaskSession(const QString &sessionKey) const
{
    const QString key = sessionKey.trimmed();
    if (!key.contains(QStringLiteral(":cron:")))
        return false;
    if (taskSessionInfoByKey(key).isEmpty())
        return false;
    return sessionInfoByKey(key).isEmpty();
}

QString GatewayClient::cronJobIdFromSessionKey(const QString &sessionKey) const
{
    const QStringList parts = sessionKey.trimmed().split(QLatin1Char(':'));
    if (parts.size() >= 4 && parts.value(0) == QLatin1String("agent")
        && parts.value(2) == QLatin1String("cron"))
        return parts.mid(3).join(QLatin1Char(':')).trimmed();
    return QString();
}

void GatewayClient::softDeleteCronTaskSessionsForJob(const QString &jobId)
{
    const QString jid = jobId.trimmed();
    if (jid.isEmpty())
        return;
    const QString suffix = QStringLiteral(":cron:%1").arg(jid);
    QStringList keys;
    for (const QVariant &v : m_taskSessionList) {
        const QVariantMap row = v.toMap();
        const QString key = row.value(QStringLiteral("session_id")).toString();
        if (key.endsWith(suffix))
            keys.append(key);
    }
    for (const QString &key : keys)
        softDeleteTaskSessionLocal(key);
}

void GatewayClient::reconcileCronTaskSessionsWithJobs()
{
    QSet<QString> liveJobIds;
    for (const QVariant &v : m_scheduledTask.jobList()) {
        const QVariantMap job = v.toMap();
        const QString id = job.value(QStringLiteral("id")).toString().trimmed();
        if (id.isEmpty())
            continue;
        liveJobIds.insert(id);

        // Model-created cron jobs carry the originating task session key.
        // That key is already user-scoped in the local task_sessions table,
        // so it is a reliable migration path even when tool history was not
        // loaded in this client session.
        const QString sessionKey = job.value(QStringLiteral("sessionKey"))
                                       .toString().trimmed();
        if (!m_currentUserCronJobIds.contains(id)) {
            if (sessionKey.isEmpty()
                || taskSessionInfoByKey(sessionKey).isEmpty()) {
                continue;
            }
            upsertCronJobOwnershipLocal(id, m_taskSessionUserId);
            qDebug().noquote() << "[TaskSessionDb] cron job ownership recovered"
                               << "jobId=" << id
                               << "session=" << sessionKey;
        }

        // The UI-created cron.add path creates this local session immediately
        // from its pending request. Model-created jobs do not have that RPC
        // request in the desktop client, so create the same session once the
        // authoritative cron.list entry is available.
        if (!m_currentUserCronJobIds.contains(id))
            continue;
        QString agentId = job.value(QStringLiteral("agentId"))
                              .toString().trimmed();
        if (agentId.isEmpty())
            agentId = agentIdFromSessionKey(sessionKey);
        if (agentId.isEmpty())
            continue;

        const QString cronSessionKey =
            QStringLiteral("agent:%1:cron:%2").arg(agentId, id);
        if (taskSessionInfoByKey(cronSessionKey).isEmpty()) {
            createCronTaskSessionLocal(
                id, agentId,
                job.value(QStringLiteral("name")).toString(),
                job.value(QStringLiteral("workspace")).toString());
        }
    }

    QStringList staleKeys;
    for (const QVariant &v : m_taskSessionList) {
        const QVariantMap row = v.toMap();
        const QString key = row.value(QStringLiteral("session_id")).toString();
        const QString jobId = cronJobIdFromSessionKey(key);
        if (!jobId.isEmpty() && !liveJobIds.contains(jobId))
            staleKeys.append(key);
    }

    for (const QString &key : staleKeys)
        softDeleteTaskSessionLocal(key);

    const QSet<QString> ownedJobIds = m_currentUserCronJobIds;
    for (const QString &jobId : ownedJobIds) {
        if (!liveJobIds.contains(jobId))
            softDeleteCronJobOwnershipLocal(jobId);
    }
}

QString GatewayClient::taskTitleFromFirstMessage(const QString &message)
{
    QString title = stripInternalPolicyBlocks(message);
    title.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    if (title.length() > 120)
        title = title.left(117) + QStringLiteral("...");
    return title;
}

QString GatewayClient::agentsJsonFromList(const QStringList &agentIds)
{
    QJsonArray arr;
    QStringList seen;
    for (const QString &raw : agentIds) {
        const QString id = raw.trimmed();
        if (id.isEmpty() || seen.contains(id))
            continue;
        seen.append(id);
        arr.append(id);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QStringList GatewayClient::agentListFromJson(const QString &json)
{
    QStringList out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray())
        return out;
    for (const QJsonValue &v : doc.array()) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty() && !out.contains(id))
            out.append(id);
    }
    return out;
}

void GatewayClient::switchCollaborationViewSession(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    if (m_state != Connected || key.isEmpty())
        return;

    const bool isKnownController = (key == m_currentTaskSessionKey);
    bool isHintedChild = false;
    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap hinted = value.toMap();
        if (hinted.value(QStringLiteral("sessionKey")).toString() != key)
            continue;
        const QString spawnedBy =
            hinted.value(QStringLiteral("spawnedBy")).toString();
        const QString parent =
            hinted.value(QStringLiteral("parentSessionKey")).toString();
        if (spawnedBy == m_currentTaskSessionKey
            || parent == m_currentTaskSessionKey) {
            isHintedChild = true;
            break;
        }
    }
    const bool isKnownChild =
        sessionBelongsToTask(sessionInfoByKey(key), m_currentTaskSessionKey)
        || isHintedChild;
    if (!isKnownController && !isKnownChild) {
        emit errorOccurred(QStringLiteral("\u8be5\u4f1a\u8bdd\u4e0d\u5c5e\u4e8e\u5f53\u524d\u534f\u4f5c\u4efb\u52a1"));
        return;
    }

    const bool sessionChanged = currentUiSessionKey() != key;
    setCurrentViewSessionKeyInternal(key);
    beginViewHistoryLoad(key, sessionChanged);
    getAgentIdentity(key);
    m_viewHistoryRequestId = requestChatHistory(key);
    m_visibleHistoryRefreshTimer.start();
}

bool GatewayClient::mergeSessionHintsIntoAgentList()
{
    struct Best {
        qint64 updated = 0;   // 挑选该 agent 下最近活跃的会话（用于 startedAt / task- 时间）
        qint64 startedAt = 0; // 会话开始时间，侧栏展示（不用 updatedAt）
        QString sessionKey;
    };
    struct CronPick {
        qint64 updated = -1;
        qint64 startedAt = 0;
        QString sessionKey;
    };
    QHash<QString, Best> bestByAgent;
    QHash<QString, CronPick> bestCronByAgent;

    const QVariantList sess = m_session.sessions();
    for (const QVariant &v : sess) {
        const QVariantMap m = v.toMap();
        const QString key = m.value(QStringLiteral("sessionKey")).toString();
        if (!key.startsWith(QLatin1String("agent:")))
            continue;
        const QStringList parts = key.split(QLatin1Char(':'));
        if (parts.size() < 3)
            continue;
        const QString agentId = parts[1];
        if (agentId.isEmpty())
            continue;

        const qint64 updated =
            m.value(QStringLiteral("updatedAt")).toLongLong();
        const qint64 startedAt =
            m.value(QStringLiteral("startedAt")).toLongLong();

        Best &slot = bestByAgent[agentId];
        if (updated >= slot.updated) {
            slot.updated = updated;
            slot.startedAt = startedAt;
            slot.sessionKey = key;
        }

        // agent:<id>:cron:<uuid> — 定时任务会话
        if (parts.size() >= 4 && parts[2] == QLatin1String("cron")) {
            CronPick &cp = bestCronByAgent[agentId];
            if (updated >= cp.updated) {
                cp.updated = updated;
                cp.startedAt = startedAt;
                cp.sessionKey = key;
            }
        }
    }

    QVariantList next = m_agentList;
    bool changed = false;
    for (int i = 0; i < next.size(); ++i) {
        QVariantMap row = next.at(i).toMap();
        const QString id = row.value(QStringLiteral("id")).toString();
        const QString name = row.value(QStringLiteral("name")).toString();
        // 与 makeCronDedicatedAgentName 一致：「定时-」前缀的专用 agent 走 cron 会话
        const bool cronDedicatedAgent =
            name.startsWith(QStringLiteral("\u5b9a\u65f6-"));
        const CronPick cronPick = bestCronByAgent.value(id);
        const Best b = bestByAgent.value(id);

        const QString oldChatSk =
            row.value(QStringLiteral("chatSessionKey")).toString();
        const qint64 oldDisplayAt =
            row.value(QStringLiteral("activeSessionDisplayAt")).toLongLong();
        const QString oldTitle =
            row.value(QStringLiteral("activeSessionTitle")).toString();

        if (cronDedicatedAgent && !cronPick.sessionKey.isEmpty()) {
            row[QStringLiteral("chatSessionKey")] = cronPick.sessionKey;
            qint64 displayAt = cronPick.startedAt;
            if (displayAt <= 0)
                displayAt = cronPick.updated;
            if (displayAt <= 0 && id.startsWith(QLatin1String("task-"))) {
                bool ok = false;
                const qint64 parsed = id.mid(5).toLongLong(&ok);
                if (ok && parsed > Q_INT64_C(1000000000000))
                    displayAt = parsed;
            }
            if (cronPick.updated >= 0) {
                row[QStringLiteral("activeSessionDisplayAt")] =
                    QVariant(static_cast<qlonglong>(displayAt));
            }
        } else {
            if (!b.sessionKey.isEmpty())
                row[QStringLiteral("chatSessionKey")] = b.sessionKey;
            else
                row.remove(QStringLiteral("chatSessionKey"));
            qint64 displayAt = b.startedAt;
            if (displayAt <= 0 && id.startsWith(QLatin1String("task-"))) {
                bool ok = false;
                const qint64 parsed = id.mid(5).toLongLong(&ok);
                if (ok && parsed > Q_INT64_C(1000000000000))
                    displayAt = parsed;
            }
            if (b.updated == 0) {
                if (displayAt > 0) {
                    row[QStringLiteral("activeSessionDisplayAt")] =
                        QVariant(static_cast<qlonglong>(displayAt));
                } else {
                    row.remove(QStringLiteral("activeSessionDisplayAt"));
                }
            } else {
                row[QStringLiteral("activeSessionDisplayAt")] =
                    QVariant(static_cast<qlonglong>(displayAt));
            }
        }

        const QString newChatSk =
            row.value(QStringLiteral("chatSessionKey")).toString();
        const QString primarySk = newChatSk.trimmed().isEmpty()
            ? QStringLiteral("agent:%1:main").arg(id)
            : newChatSk.trimmed();
        const QString oldRowSk = row.value(QStringLiteral("sessionKey")).toString();
        row[QStringLiteral("sessionKey")] = primarySk;
        if (oldRowSk != primarySk)
            changed = true;

        if (oldChatSk != newChatSk
            || oldDisplayAt
                != row.value(QStringLiteral("activeSessionDisplayAt")).toLongLong()
            || oldTitle
                != row.value(QStringLiteral("activeSessionTitle")).toString()) {
            changed = true;
        }
        next[i] = row;
    }

    if (!changed) {
        clearPendingCollaborationSend();
        return false;
    }
    m_agentList = next;
    return true;
}

void GatewayClient::schedulePostStreamSidebarRefresh()
{
    if (m_state != Connected)
        return;
    const QString key = m_session.currentSessionKey();
    if (key.isEmpty())
        return;
    QTimer::singleShot(500, this, [this, key]() {
        if (m_state != Connected)
            return;
        refreshSessions();
        if (key.startsWith(QLatin1String("agent:"))) {
            const QStringList parts = key.split(QLatin1Char(':'));
            if (parts.size() >= 2 && !parts[1].isEmpty())
                refreshSidebarFirstUserTitleForAgent(parts[1]);
        }
    });
}

void GatewayClient::scheduleAgentListFirstUserTitles()
{
    if (m_state != Connected)
        return;
    m_agentFirstUserTitleDebounce.start();
}

void GatewayClient::flushAgentListFirstUserTitles()
{
    if (m_state != Connected)
        return;
    if (m_agentList.isEmpty())
        return;

    ++m_sidebarTitleBatchGen;
    const quint64 batch = m_sidebarTitleBatchGen;

    for (const QVariant &v : m_agentList) {
        const QVariantMap row = v.toMap();
        const QString aid = row.value(QStringLiteral("id")).toString();
        if (aid.isEmpty())
            continue;
        const QString sk = resolveChatSessionKeyForAgentId(aid);
        const QString reqId =
            sendRequest(QStringLiteral("chat.history"),
                        m_session.buildChatHistoryParams(sk, 1000));
        m_sidebarTitleHistReqAgent.insert(reqId, aid);
        m_sidebarTitleHistReqBatch.insert(reqId, batch);
    }

    qDebug().noquote() << "[Gateway] sidebar first-user titles batch" << batch
                       << "agents=" << m_agentList.size();
}

void GatewayClient::scheduleSessionListFirstUserTitles()
{
    if (m_state != Connected)
        return;
    m_sessionFirstUserTitleDebounce.start();
}

void GatewayClient::flushSessionListFirstUserTitles()
{
    if (m_state != Connected)
        return;
    const QVariantList sessions = m_session.sessions();
    if (sessions.isEmpty())
        return;

    ++m_sessionTitleBatchGen;
    const quint64 batch = m_sessionTitleBatchGen;

    for (const QVariant &v : sessions) {
        const QVariantMap row = v.toMap();
        const QString sk = row.value(QStringLiteral("sessionKey")).toString().trimmed();
        if (sk.isEmpty())
            continue;
        const QString first = row.value(QStringLiteral("firstUserTitle")).toString().trimmed();
        if (!first.isEmpty())
            continue;
        const QString reqId =
            sendRequest(QStringLiteral("chat.history"),
                        m_session.buildChatHistoryParams(sk, 80));
        m_sessionTitleHistReqSession.insert(reqId, sk);
        m_sessionTitleHistReqBatch.insert(reqId, batch);
    }

    qDebug().noquote() << "[Gateway] session first-user titles batch" << batch
                       << "sessions=" << sessions.size();
}

void GatewayClient::refreshSessionFirstUserTitle(const QString &sessionKey)
{
    if (m_state != Connected)
        return;
    const QString sk = sessionKey.trimmed();
    if (sk.isEmpty())
        return;

    ++m_sessionTitleBatchGen;
    const quint64 batch = m_sessionTitleBatchGen;
    const QString reqId =
        sendRequest(QStringLiteral("chat.history"),
                    m_session.buildChatHistoryParams(sk, 80));
    m_sessionTitleHistReqSession.insert(reqId, sk);
    m_sessionTitleHistReqBatch.insert(reqId, batch);
}

void GatewayClient::refreshSidebarFirstUserTitleForAgent(const QString &agentId)
{
    if (m_state != Connected)
        return;
    const QString aid = agentId.trimmed();
    if (aid.isEmpty())
        return;

    ++m_sidebarTitleBatchGen;
    const quint64 batch = m_sidebarTitleBatchGen;
    const QString sk = resolveChatSessionKeyForAgentId(aid);
    const QString reqId =
        sendRequest(QStringLiteral("chat.history"),
                    m_session.buildChatHistoryParams(sk, 1000));
    m_sidebarTitleHistReqAgent.insert(reqId, aid);
    m_sidebarTitleHistReqBatch.insert(reqId, batch);
}

QString GatewayClient::firstUserMessageFromHistoryList(const QVariantList &history)
{
    for (const QVariant &v : history) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("role")).toString() != QLatin1String("user"))
            continue;
        const QString mt = m.value(QStringLiteral("msgType")).toString();
        if (mt == QLatin1String("toolCall") || mt == QLatin1String("toolResult"))
            continue;
        const QString t = stripInternalPolicyBlocks(
            m.value(QStringLiteral("content")).toString());
        if (!t.isEmpty())
            return t;
    }
    return QString();
}

void GatewayClient::setAgentListSidebarTitle(const QString &agentId, const QString &text)
{
    QString t = text;
    if (t.length() > 120)
        t = t.left(117) + QStringLiteral("...");

    QVariantList next = m_agentList;
    bool changed = false;
    for (int i = 0; i < next.size(); ++i) {
        QVariantMap row = next.at(i).toMap();
        if (row.value(QStringLiteral("id")).toString() != agentId)
            continue;
        const QString name = row.value(QStringLiteral("name")).toString();
        if (name.startsWith(QStringLiteral("\u5b9a\u65f6-")))
            return;
        const QString old = row.value(QStringLiteral("activeSessionTitle")).toString();
        if (old == t)
            return;
        row[QStringLiteral("activeSessionTitle")] = t;
        next[i] = row;
        changed = true;
        break;
    }
    if (changed) {
        m_agentList = next;
        emit agentListChanged();
    }
}

void GatewayClient::setCurrentTaskSessionKeyInternal(const QString &key)
{
    const QString trimmed = key.trimmed();
    if (!trimmed.isEmpty()) {
        setCurrentProjectIdInternal(
            taskSessionInfoByKey(trimmed)
                .value(QStringLiteral("project_id")).toString());
    }
    if (m_currentTaskSessionKey == trimmed)
        return;
    m_currentTaskSessionKey = trimmed;
    emit currentTaskSessionChanged();
    emit currentTaskWorkspaceChanged();
    emit collaborationParticipantsChanged();
}

void GatewayClient::setCurrentViewSessionKeyInternal(const QString &key)
{
    const QString trimmed = key.trimmed();
    if (m_currentViewSessionKey == trimmed)
        return;
    m_viewHistorySessionKey.clear();
    m_viewHistoryRequestId.clear();
    m_currentViewSessionKey = trimmed;
    emit currentViewSessionChanged();
    updateChatRunningForCurrentSession();
    if (m_state == Connected && !trimmed.isEmpty()) {
        m_visibleHistoryRefreshTimer.start();
        m_agentQuestionLogRefreshTimer.start();
    } else {
        m_visibleHistoryRefreshTimer.stop();
        if (m_state == Connected)
            m_agentQuestionLogRefreshTimer.stop();
    }
    if (m_state == Connected) {
        QTimer::singleShot(0, this, [this]() {
            if (m_state == Connected)
                syncPendingAgentQuestionsForCurrentSession();
        });
    }
}

QVariantMap GatewayClient::agentInfoById(const QString &agentId) const
{
    const QString aid = agentId.trimmed();
    if (aid.isEmpty())
        return QVariantMap();
    for (const QVariant &v : m_agentList) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("id")).toString() == aid)
            return row;
    }
    return QVariantMap();
}

QVariantMap GatewayClient::sessionInfoByKey(const QString &sessionKey) const
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty())
        return QVariantMap();
    for (const QVariant &v : m_session.sessions()) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("sessionKey")).toString() == key)
            return row;
    }
    return QVariantMap();
}

QString GatewayClient::displayNameForSession(const QVariantMap &session) const
{
    QString t = session.value(QStringLiteral("derivedTitle")).toString().trimmed();
    if (t.isEmpty())
        t = session.value(QStringLiteral("label")).toString().trimmed();
    if (t.isEmpty())
        t = session.value(QStringLiteral("displayName")).toString().trimmed();
    if (t.length() > 80)
        t = t.left(77) + QStringLiteral("...");
    return t;
}

QString GatewayClient::agentIdFromSessionKey(const QString &sessionKey) const
{
    const QStringList parts = sessionKey.trimmed().split(QLatin1Char(':'));
    if (parts.size() >= 2 && parts[0] == QLatin1String("agent"))
        return parts[1];
    return QString();
}

bool GatewayClient::sessionBelongsToTask(const QVariantMap &session,
                                         const QString &taskKey) const
{
    const QString normalizedTask = taskKey.trimmed();
    if (normalizedTask.isEmpty())
        return false;
    const QString spawnedBy =
        session.value(QStringLiteral("spawnedBy")).toString().trimmed();
    const QString parent =
        session.value(QStringLiteral("parentSessionKey")).toString().trimmed();
    if (spawnedBy == normalizedTask || parent == normalizedTask)
        return true;

    const QString key =
        session.value(QStringLiteral("sessionKey")).toString().trimmed();
    if (key.isEmpty() || key == normalizedTask)
        return false;
    if (key.contains(QLatin1String(":subagent:"))
        || key.contains(QLatin1String(":acp:"))) {
        const QStringList taskParts = normalizedTask.split(QLatin1Char(':'));
        const QStringList keyParts = key.split(QLatin1Char(':'));
        if (taskParts.size() >= 2 && keyParts.size() >= 2
            && taskParts[0] == keyParts[0] && taskParts[1] == keyParts[1]) {
            return parent == normalizedTask || spawnedBy == normalizedTask;
        }
    }
    return false;
}

QString GatewayClient::normalizeWorkspacePath(const QString &workspace) const
{
    const QString trimmed = workspace.trimmed();
    if (trimmed.isEmpty())
        return QString();
    return QDir(expandTildePath(trimmed)).absolutePath();
}

void GatewayClient::loadCronJobOwnershipFromDb()
{
    m_currentUserCronJobIds.clear();
    m_currentUserPinnedCronJobIds.clear();
    if (m_taskSessionUserId.isEmpty() || !initTaskSessionDb()) {
        emit cronJobsChanged();
        return;
    }

    // Upgrade path: older builds already stored cron task sessions per user.
    // Recover their job IDs before loading the explicit ownership table.
    for (const QVariant &v : m_taskSessionList) {
        const QString jobId = cronJobIdFromSessionKey(
            v.toMap().value(QStringLiteral("session_id")).toString());
        if (!jobId.isEmpty())
            upsertCronJobOwnershipLocal(jobId, m_taskSessionUserId);
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "SELECT job_id, pinned FROM cron_jobs "
        "WHERE user_id=? AND deleted_at IS NULL"));
    q.addBindValue(m_taskSessionUserId);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] load cron ownership failed:"
                             << q.lastError().text();
        emit cronJobsChanged();
        return;
    }
    while (q.next()) {
        const QString jobId = q.value(0).toString().trimmed();
        if (!jobId.isEmpty()) {
            m_currentUserCronJobIds.insert(jobId);
            if (q.value(1).toBool())
                m_currentUserPinnedCronJobIds.insert(jobId);
        }
    }
    emit cronJobsChanged();
    emit cronStatusChanged();
}

void GatewayClient::upsertCronJobOwnershipLocal(const QString &jobId,
                                                 const QString &userId)
{
    const QString jid = jobId.trimmed();
    const QString uid = userId.trimmed().isEmpty()
        ? m_taskSessionUserId : userId.trimmed();
    if (jid.isEmpty() || uid.isEmpty() || !initTaskSessionDb())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE cron_jobs SET updated_at=?, deleted_at=NULL "
        "WHERE user_id=? AND job_id=?"));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(uid);
    q.addBindValue(jid);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] upsert cron ownership failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() <= 0) {
        QSqlQuery insert(m_taskSessionDb);
        insert.prepare(QStringLiteral(
            "INSERT INTO cron_jobs "
            "(user_id, job_id, created_at, updated_at, deleted_at) "
            "VALUES (?, ?, ?, ?, NULL)"));
        insert.addBindValue(uid);
        insert.addBindValue(jid);
        insert.addBindValue(QVariant(static_cast<qlonglong>(now)));
        insert.addBindValue(QVariant(static_cast<qlonglong>(now)));
        if (!insert.exec()) {
            qWarning().noquote() << "[TaskSessionDb] insert cron ownership failed:"
                                 << insert.lastError().text();
            return;
        }
    }
    if (uid == m_taskSessionUserId)
        m_currentUserCronJobIds.insert(jid);
}

void GatewayClient::softDeleteCronJobOwnershipLocal(const QString &jobId)
{
    const QString jid = jobId.trimmed();
    if (jid.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE cron_jobs SET deleted_at=?, updated_at=? "
        "WHERE user_id=? AND job_id=?"));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(QVariant(static_cast<qlonglong>(now)));
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(jid);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] delete cron ownership failed:"
                             << q.lastError().text();
        return;
    }
    m_currentUserCronJobIds.remove(jid);
    m_currentUserPinnedCronJobIds.remove(jid);
}

void GatewayClient::setCronJobPinnedLocal(const QString &jobId, bool pinned)
{
    const QString jid = jobId.trimmed();
    if (jid.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE cron_jobs SET pinned=? "
        "WHERE user_id=? AND job_id=? AND deleted_at IS NULL"));
    q.addBindValue(pinned ? 1 : 0);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(jid);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] set cron pinned failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() <= 0)
        return;
    if (pinned)
        m_currentUserPinnedCronJobIds.insert(jid);
    else
        m_currentUserPinnedCronJobIds.remove(jid);
    emit cronJobsChanged();
}

bool GatewayClient::isCronJobOwnedByCurrentUser(const QString &jobId) const
{
    return !m_taskSessionUserId.isEmpty()
        && m_currentUserCronJobIds.contains(jobId.trimmed());
}

QString GatewayClient::prepareTaskWorkspace(const QString &workspace)
{
    QString target = normalizeWorkspacePath(workspace);
    if (target.isEmpty()) {
        const QString workspaceRoot = defaultTaskWorkspaceRoot();
        target = QDir(workspaceRoot).absoluteFilePath(
            QStringLiteral("%1").arg(
                QDateTime::currentDateTime().toString(
                    QStringLiteral("yyyy-MM-dd-HH-mm-ss"))));
    }

    target = QDir::cleanPath(target);
    if (!QDir(target).exists() && !QDir().mkpath(target)) {
        emit errorOccurred(QStringLiteral("无法创建工作目录：%1").arg(target));
        return QString();
    }
    return QDir(target).absolutePath();
}

QString GatewayClient::prepareCronWorkspace(const QString &workspace)
{
    if (!workspace.trimmed().isEmpty())
        return prepareTaskWorkspace(workspace);

    const QString workspaceRoot = defaultTaskWorkspaceRoot();
    const QString target = QDir(workspaceRoot).absoluteFilePath(
        QStringLiteral("cron-%1").arg(
            QDateTime::currentDateTime().toString(
                QStringLiteral("yyyy-MM-dd-HH-mm-ss"))));
    if (!QDir(target).exists() && !QDir().mkpath(target)) {
        emit errorOccurred(QStringLiteral("无法创建定时任务工作目录：%1").arg(target));
        return QString();
    }
    return QDir(target).absolutePath();
}

QString GatewayClient::buildCollaborationPrompt(
    const QString &userMessage,
    const QStringList &participantAgentIds) const
{
    QStringList lines;
    if (!participantAgentIds.isEmpty()) {
        lines << QStringLiteral("\u4f60\u662f\u8fd9\u4e2a\u534f\u4f5c\u4efb\u52a1\u7684\u4e3b\u63a7 agent\u3002");
        lines << QStringLiteral("\u8bf7\u5148\u7406\u89e3\u7528\u6237\u4efb\u52a1\uff0c\u7136\u540e\u4f7f\u7528 sessions_spawn \u4e3a\u4e0b\u5217\u534f\u4f5c agent \u521b\u5efa\u5b50\u4efb\u52a1\u3002");
        lines << QStringLiteral("sessions_spawn \u53c2\u6570\u5efa\u8bae\uff1aruntime=\"subagent\", mode=\"session\", cleanup=\"keep\", agentId=\u76ee\u6807 agent id, task=\u5206\u914d\u7ed9\u8be5 agent \u7684\u5177\u4f53\u4efb\u52a1\u3002");
    }
    if (!participantAgentIds.isEmpty()) {
        lines << QStringLiteral("\u8bf7\u7b49\u5f85\u6240\u6709\u5b50 agent \u5b8c\u6210\u540e\uff0c\u7efc\u5408\u4ed6\u4eec\u7684\u7ed3\u679c\u7ed9\u51fa\u6700\u7ec8\u56de\u590d\u3002");
        lines << QStringLiteral("");
        lines << QStringLiteral("\u534f\u4f5c agent\uff1a");
        for (const QString &aid : participantAgentIds) {
            const QVariantMap a = agentInfoById(aid);
            const QString name = a.value(QStringLiteral("name")).toString();
            if (name.isEmpty() || name == aid)
                lines << QStringLiteral("- %1").arg(aid);
            else
                lines << QStringLiteral("- %1 (%2)").arg(aid, name);
        }
    }
    if (lines.isEmpty())
        return userMessage;
    lines << QStringLiteral("");
    lines << QStringLiteral("\u7528\u6237\u4efb\u52a1\uff1a");
    lines << userMessage;
    return lines.join(QLatin1Char('\n'));
}

QJsonObject GatewayClient::buildConfigWithSubagentAllowAgents(
    const QJsonObject &fullConfig,
    const QString &controllerAgentId,
    const QStringList &participantAgentIds,
    bool *changed) const
{
    if (changed)
        *changed = false;
    const QString controllerId = controllerAgentId.trimmed();
    if (controllerId.isEmpty())
        return QJsonObject();

    QStringList targets;
    for (const QString &id : participantAgentIds) {
        const QString t = id.trimmed();
        if (!t.isEmpty() && t != controllerId && !targets.contains(t))
            targets.append(t);
    }
    if (targets.isEmpty())
        return fullConfig;

    QJsonObject result = fullConfig;
    QJsonObject agentsObj = result.value(QStringLiteral("agents")).toObject();
    QJsonArray list = agentsObj.value(QStringLiteral("list")).toArray();

    int idx = -1;
    for (int i = 0; i < list.size(); ++i) {
        if (list.at(i).toObject().value(QStringLiteral("id")).toString().trimmed()
            == controllerId) {
            idx = i;
            break;
        }
    }

    QJsonObject agentEntry;
    if (idx >= 0)
        agentEntry = list.at(idx).toObject();
    else
        agentEntry[QStringLiteral("id")] = controllerId;

    QJsonObject subagents = agentEntry.value(QStringLiteral("subagents")).toObject();
    QJsonArray allowArr = subagents.value(QStringLiteral("allowAgents")).toArray();

    QSet<QString> normalizedExisting;
    bool allowAny = false;
    for (const QJsonValue &v : allowArr) {
        const QString raw = v.toString().trimmed();
        if (raw == QLatin1String("*"))
            allowAny = true;
        if (!raw.isEmpty())
            normalizedExisting.insert(raw.toLower());
    }
    bool didChange = false;
    if (!allowAny) {
        for (const QString &target : targets) {
            const QString normalized = target.toLower();
            if (normalizedExisting.contains(normalized))
                continue;
            allowArr.append(target);
            normalizedExisting.insert(normalized);
            didChange = true;
        }
    }

    subagents[QStringLiteral("allowAgents")] = allowArr;
    agentEntry[QStringLiteral("subagents")] = subagents;
    if (idx >= 0)
        list[idx] = agentEntry;
    else
        list.append(agentEntry);

    if (!didChange)
        return fullConfig;

    agentsObj[QStringLiteral("list")] = list;
    result[QStringLiteral("agents")] = agentsObj;
    if (changed)
        *changed = true;
    return result;
}

void GatewayClient::stashPendingCollaborationSend(
    const QString &controllerSessionKey,
    const QString &controllerAgentId,
    const QStringList &participantAgentIds,
    const QString &userMessage,
    const QString &businessWorkspace)
{
    m_pendingCollabControllerSessionKey = controllerSessionKey.trimmed();
    m_pendingCollabControllerAgentId = controllerAgentId.trimmed();
    m_pendingCollabParticipantAgentIds = participantAgentIds;
    m_pendingCollabUserMessage = userMessage;
    m_pendingCollabBusinessWorkspace = businessWorkspace.trimmed();
}

void GatewayClient::clearPendingCollaborationSend()
{
    m_pendingCollabControllerSessionKey.clear();
    m_pendingCollabControllerAgentId.clear();
    m_pendingCollabParticipantAgentIds.clear();
    m_pendingCollabUserMessage.clear();
    m_pendingCollabBusinessWorkspace.clear();
    m_pendingCollabAwaitingConfigGet = false;
}

bool GatewayClient::maybeConfigureSubagentAllowAgents(
    const QString &controllerSessionKey,
    const QString &controllerAgentId,
    const QStringList &participantAgentIds,
    const QString &userMessage,
    const QString &businessWorkspace)
{
    QStringList targets;
    for (const QString &id : participantAgentIds) {
        const QString t = id.trimmed();
        if (!t.isEmpty() && t != controllerAgentId && !targets.contains(t))
            targets.append(t);
    }
    if (targets.isEmpty())
        return false;

    stashPendingCollaborationSend(controllerSessionKey, controllerAgentId,
                                  targets, userMessage, businessWorkspace);

    if (m_lastConfigSnapshot.isEmpty()) {
        m_pendingCollabAwaitingConfigGet = true;
        refreshMcpList();
        return true;
    }

    bool changed = false;
    const QJsonObject cfg = buildConfigWithSubagentAllowAgents(
        m_lastConfigSnapshot, controllerAgentId, targets, &changed);
    if (cfg.isEmpty()) {
        setTaskSessionFailed(controllerSessionKey);
        clearPendingCollaborationSend();
        emit errorOccurred(QStringLiteral("\u65e0\u6cd5\u6784\u5efa\u534f\u4f5c Agent \u6743\u9650\u914d\u7f6e"));
        return true;
    }
    if (!changed)
        return false;

    m_lastConfigSnapshot = cfg;
    QJsonObject reqParams;
    reqParams[QStringLiteral("raw")] =
        QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact));
    if (!m_configSnapshotHash.isEmpty())
        reqParams[QStringLiteral("baseHash")] = m_configSnapshotHash;

    const QString reqId = sendConfigMutation(QStringLiteral("config.set"), reqParams);
    m_collabAllowConfigSetReqIds.insert(reqId);
    qDebug().noquote() << "[Gateway] update subagents.allowAgents controller="
                       << controllerAgentId << "targets=" << targets;
    return true;
}

void GatewayClient::sendPendingCollaborationChatNow()
{
    if (m_pendingCollabControllerSessionKey.trimmed().isEmpty()
        || m_pendingCollabUserMessage.trimmed().isEmpty()) {
        setTaskSessionFailed(m_pendingCollabControllerSessionKey);
        clearPendingCollaborationSend();
        return;
    }

    const QString controllerKey = m_pendingCollabControllerSessionKey;
    const QString controllerId = m_pendingCollabControllerAgentId;
    const QString title = taskTitleFromFirstMessage(m_pendingCollabUserMessage);
    const QString businessWorkspace = m_pendingCollabBusinessWorkspace;
    const QString msg = buildCollaborationPrompt(
        m_pendingCollabUserMessage, m_pendingCollabParticipantAgentIds);
    clearPendingCollaborationSend();

    if (m_localOnlyTaskSessionKeys.contains(controllerKey)) {
        m_pendingCreatedSessionMessages.insert(controllerKey, msg);
        const QString reqId = sendRequest(
            QStringLiteral("sessions.create"),
            buildSessionsCreateParams(controllerKey, controllerId,
                                      title, QString(), m_pendingSessionModelId));
        m_pendingSessionsCreateReqSession.insert(reqId, controllerKey);
        if (!m_pendingSessionModelId.isEmpty()) {
            m_pendingSessionModelId.clear();
            emit pendingSessionModelIdChanged();
        }
        return;
    }

    patchSessionOutputDirBeforeSend(controllerKey, businessWorkspace, msg);
}

QJsonObject GatewayClient::buildSessionsCreateParams(
    const QString &sessionKey,
    const QString &agentId,
    const QString &label,
    const QString &task,
    const QString &model) const
{
    QJsonObject params;
    const QString key = sessionKey.trimmed();
    const QString aid = agentId.trimmed();
    if (!key.isEmpty())
        params[QStringLiteral("key")] = key;
    if (!aid.isEmpty())
        params[QStringLiteral("agentId")] = aid;
    Q_UNUSED(label)
    const QString t = task.trimmed();
    if (!t.isEmpty())
        params[QStringLiteral("task")] = t;
    const QString modelRef = qualifyModelRef(model.trimmed());
    if (!modelRef.isEmpty())
        params[QStringLiteral("model")] = modelRef;
    return params;
}

void GatewayClient::patchSessionOutputDirBeforeSend(
    const QString &sessionKey,
    const QString &sessionOutputDir,
    const QString &message)
{
    const QString key = sessionKey.trimmed();
    const QString outputDir = normalizeWorkspacePath(sessionOutputDir);
    if (key.isEmpty())
        return;
    if (outputDir.isEmpty() && m_pendingSessionModelId.isEmpty()) {
        sendChatMessageNow(key, message);
        return;
    }

    QJsonObject params;
    params[QStringLiteral("key")] = key;
    if (!outputDir.isEmpty())
        params[QStringLiteral("sessionOutputDir")] = outputDir;
    // Gate chat.send on the model override too, avoiding a race when the
    // user selects a model immediately before sending a message.
    if (!m_pendingSessionModelId.isEmpty())
        params[QStringLiteral("model")] = qualifyModelRef(m_pendingSessionModelId);
    const QString reqId = sendRequest(QStringLiteral("sessions.patch"), params);

    PendingSessionOutputPatch pending;
    pending.sessionKey = key;
    pending.message = message;
    m_pendingSessionOutputPatches.insert(reqId, pending);
    qDebug().noquote() << "[Gateway] sessions.patch sessionOutputDir:"
                       << outputDir << "session:" << key;
}

void GatewayClient::sendChatMessageNow(const QString &sessionKey,
                                       const QString &message)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || message.trimmed().isEmpty())
        return;
    QString outputDir = normalizeWorkspacePath(
        taskSessionInfoByKey(key).value(QStringLiteral("workspace")).toString());
    if (outputDir.isEmpty()) {
        outputDir = normalizeWorkspacePath(
            sessionInfoByKey(key).value(QStringLiteral("sessionOutputDir")).toString());
    }
    const QString outbound = wrapMessageWithWorkspacePolicy(message, outputDir);
    const QJsonObject params = m_session.buildChatSendParams(outbound, key);
    const QString runId = params.value(QStringLiteral("idempotencyKey")).toString().trimmed();
    const QString reqId = sendRequest(QStringLiteral("chat.send"), params);
    m_chatSendReqSession.insert(reqId, key);
    m_chatSendReqMessage.insert(reqId, message);
    m_activeChatRunId = runId;
    m_activeChatSessionKey = key;
    m_recentlyAbortedChatSessionKey.clear();
    m_chatRunningSessionKeys.insert(key);
    if (!taskSessionInfoByKey(key).isEmpty())
        m_controllerCompletedTaskSessionKeys.remove(key);
    updateChatRunningForCurrentSession();
    if (!taskSessionInfoByKey(key).isEmpty())
        setTaskSessionRunning(key, true);
    beginArtifactTracking(key, true);
}

bool GatewayClient::shouldIgnoreArtifactPath(const QString &relativePath)
{
    const QString path = QDir::fromNativeSeparators(relativePath);
    const QString name = QFileInfo(path).fileName();
    return path == QLatin1String(".git")
        || path.startsWith(QLatin1String(".git/"))
        || path == QLatin1String(".medclaw")
        || path.startsWith(QLatin1String(".medclaw/"))
        || path == QLatin1String("node_modules")
        || path.startsWith(QLatin1String("node_modules/"))
        || name.startsWith(QLatin1String("~$"))
        || name.endsWith(QLatin1String(".tmp"), Qt::CaseInsensitive)
        || name.endsWith(QLatin1String(".lock"), Qt::CaseInsensitive);
}

GatewayClient::WorkspaceSnapshot GatewayClient::snapshotWorkspace(
    const QString &workspace) const
{
    WorkspaceSnapshot snapshot;
    const QDir root(workspace);
    if (!root.exists())
        return snapshot;

    QStringList pendingDirs{root.absolutePath()};
    const int maxTrackedFiles = 10000;
    while (!pendingDirs.isEmpty() && snapshot.size() < maxTrackedFiles) {
        const QDir dir(pendingDirs.takeLast());
        const QFileInfoList entries = dir.entryInfoList(
            QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
            QDir::Name | QDir::DirsFirst);
        for (const QFileInfo &info : entries) {
            const QString relativePath = QDir::fromNativeSeparators(
                root.relativeFilePath(info.absoluteFilePath()));
            if (shouldIgnoreArtifactPath(relativePath))
                continue;
            if (info.isDir()) {
                pendingDirs.append(info.absoluteFilePath());
                continue;
            }
            WorkspaceFileState state;
            state.size = info.size();
            state.modifiedMs = info.lastModified().toMSecsSinceEpoch();
            state.absolutePath = info.absoluteFilePath();
            snapshot.insert(relativePath, state);
            if (snapshot.size() >= maxTrackedFiles)
                break;
        }
    }
    return snapshot;
}

GatewayClient::WorkspaceSnapshot GatewayClient::snapshotWorkspaces(
    const QStringList &workspaces) const
{
    WorkspaceSnapshot snapshot;
    for (const QString &workspace : workspaces) {
        const WorkspaceSnapshot part = snapshotWorkspace(workspace);
        for (auto it = part.constBegin(); it != part.constEnd(); ++it)
            snapshot.insert(it.value().absolutePath, it.value());
    }
    return snapshot;
}

QString GatewayClient::resolveArtifactTrackingKey(const QString &sessionKey) const
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty())
        return QString();
    if (!taskSessionInfoByKey(key).isEmpty())
        return key;

    auto parentFromPair = [this](const QString &spawnedBy,
                                 const QString &parent) -> QString {
        if (!spawnedBy.isEmpty() && !taskSessionInfoByKey(spawnedBy).isEmpty())
            return spawnedBy;
        if (!parent.isEmpty() && !taskSessionInfoByKey(parent).isEmpty())
            return parent;
        return QString();
    };

    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap hinted = value.toMap();
        if (hinted.value(QStringLiteral("sessionKey")).toString().trimmed() != key)
            continue;
        const QString parent = parentFromPair(
            hinted.value(QStringLiteral("spawnedBy")).toString().trimmed(),
            hinted.value(QStringLiteral("parentSessionKey")).toString().trimmed());
        if (!parent.isEmpty())
            return parent;
    }

    const QVariantMap session = sessionInfoByKey(key);
    const QString parent = parentFromPair(
        session.value(QStringLiteral("spawnedBy")).toString().trimmed(),
        session.value(QStringLiteral("parentSessionKey")).toString().trimmed());
    if (!parent.isEmpty())
        return parent;

    const QString currentTask = m_currentTaskSessionKey.trimmed();
    if (!currentTask.isEmpty()
        && (key == currentTask || sessionBelongsToTask(session, currentTask))) {
        return currentTask;
    }
    return key;
}

QString GatewayClient::workspaceForArtifactSession(const QString &sessionKey) const
{
    const QStringList workspaces = workspacesForArtifactSession(sessionKey);
    return workspaces.isEmpty() ? QString() : workspaces.constFirst();
}

QStringList GatewayClient::workspacesForArtifactSession(const QString &sessionKey) const
{
    QStringList workspaces;
    auto add = [&](const QString &raw) {
        const QString path = normalizeWorkspacePath(raw);
        if (path.isEmpty() || workspaces.contains(path, Qt::CaseInsensitive))
            return;
        if (!QDir(path).exists())
            return;
        workspaces.append(path);
    };

    const QString key = sessionKey.trimmed();
    const QString trackingKey = resolveArtifactTrackingKey(key);
    add(taskSessionInfoByKey(trackingKey).value(QStringLiteral("workspace")).toString());
    add(taskSessionInfoByKey(m_currentTaskSessionKey)
            .value(QStringLiteral("workspace")).toString());
    add(sessionInfoByKey(trackingKey).value(QStringLiteral("sessionOutputDir")).toString());
    add(sessionInfoByKey(key).value(QStringLiteral("sessionOutputDir")).toString());

    // Imaging specialists write into the orchestrator/agent workspace
    // (e.g. ~/.openclaw/workspace-imaging-orchestrator), not the task folder.
    const QStringList agentIds{
        agentIdFromSessionKey(trackingKey),
        agentIdFromSessionKey(key),
        agentIdFromSessionKey(m_currentTaskSessionKey),
    };
    QSet<QString> seenAgents;
    for (const QString &aid : agentIds) {
        if (aid.isEmpty() || seenAgents.contains(aid))
            continue;
        seenAgents.insert(aid);
        add(agentInfoById(aid).value(QStringLiteral("workspace")).toString());
        for (const QString &childId : m_agentSubagentsById.value(aid)) {
            const QString child = childId.trimmed();
            if (child.isEmpty() || seenAgents.contains(child))
                continue;
            seenAgents.insert(child);
            add(agentInfoById(child).value(QStringLiteral("workspace")).toString());
        }
    }

    for (const QVariant &value : m_collaborationChildSessionHints) {
        const QVariantMap hinted = value.toMap();
        const QString spawnedBy =
            hinted.value(QStringLiteral("spawnedBy")).toString().trimmed();
        const QString parent =
            hinted.value(QStringLiteral("parentSessionKey")).toString().trimmed();
        if (spawnedBy != trackingKey && parent != trackingKey
            && spawnedBy != m_currentTaskSessionKey
            && parent != m_currentTaskSessionKey)
            continue;
        const QString childAgent =
            hinted.value(QStringLiteral("agentId")).toString().trimmed();
        add(agentInfoById(childAgent).value(QStringLiteral("workspace")).toString());
        add(sessionInfoByKey(hinted.value(QStringLiteral("sessionKey")).toString())
                .value(QStringLiteral("sessionOutputDir")).toString());
    }
    return workspaces;
}

QString GatewayClient::desiredTaskOutputDir(const QString &sessionKey) const
{
    const QString trackingKey = resolveArtifactTrackingKey(sessionKey);
    QString dir = normalizeWorkspacePath(
        taskSessionInfoByKey(trackingKey).value(QStringLiteral("workspace")).toString());
    if (dir.isEmpty()) {
        dir = normalizeWorkspacePath(
            taskSessionInfoByKey(m_currentTaskSessionKey)
                .value(QStringLiteral("workspace")).toString());
    }
    if (dir.isEmpty()) {
        dir = normalizeWorkspacePath(
            sessionInfoByKey(trackingKey)
                .value(QStringLiteral("sessionOutputDir")).toString());
    }
    if (dir.isEmpty() || isOpenClawAgentWorkspace(dir))
        return QString();
    return dir;
}

bool GatewayClient::isOpenClawAgentWorkspace(const QString &path) const
{
    const QString normalized =
        QDir::fromNativeSeparators(normalizeWorkspacePath(path)).toLower();
    if (normalized.isEmpty())
        return false;
    if (normalized.contains(QLatin1String("/.openclaw/workspace")))
        return true;
    if (normalized.contains(QLatin1String("/workspace-imaging-")))
        return true;
    for (auto it = m_agentWorkspaceById.constBegin();
         it != m_agentWorkspaceById.constEnd(); ++it) {
        const QString agentDir =
            QDir::fromNativeSeparators(normalizeWorkspacePath(it.value())).toLower();
        if (agentDir.isEmpty())
            continue;
        if (normalized == agentDir || normalized.startsWith(agentDir + QLatin1Char('/')))
            return true;
    }
    return false;
}

void GatewayClient::ensureChildSessionOutputDir(const QString &childSessionKey,
                                                const QString &parentSessionKey)
{
    const QString child = childSessionKey.trimmed();
    if (child.isEmpty() || m_patchedChildOutputDirKeys.contains(child))
        return;
    const QString dest = desiredTaskOutputDir(
        parentSessionKey.trimmed().isEmpty() ? child : parentSessionKey);
    if (dest.isEmpty())
        return;
    m_patchedChildOutputDirKeys.insert(child);
    QJsonObject params;
    params[QStringLiteral("key")] = child;
    params[QStringLiteral("sessionOutputDir")] = dest;
    sendRequest(QStringLiteral("sessions.patch"), params);
    qDebug().noquote() << "[Gateway] child sessionOutputDir:" << dest
                       << "session:" << child;
}

void GatewayClient::syncSpawnedArtifactsIntoTaskWorkspace(const QString &sessionKey)
{
    const QString dest = desiredTaskOutputDir(sessionKey);
    if (dest.isEmpty())
        return;

    QStringList sources = workspacesForArtifactSession(sessionKey);
    QSet<QString> seen;
    int copied = 0;
    for (const QString &raw : sources) {
        const QString source = normalizeWorkspacePath(raw);
        if (source.isEmpty() || seen.contains(source.toLower()))
            continue;
        seen.insert(source.toLower());
        if (QDir::fromNativeSeparators(source).compare(
                QDir::fromNativeSeparators(dest), Qt::CaseInsensitive) == 0)
            continue;
        if (!isOpenClawAgentWorkspace(source))
            continue;
        const QString imagingSrc =
            QDir(source).absoluteFilePath(QStringLiteral("imaging"));
        if (!QDir(imagingSrc).exists())
            continue;
        const QString imagingDst =
            QDir(dest).absoluteFilePath(QStringLiteral("imaging"));
        if (copyDirectoryRecursive(imagingSrc, imagingDst))
            ++copied;
        else
            qWarning().noquote()
                << "[Gateway] failed to copy imaging artifacts from"
                << imagingSrc << "to" << imagingDst;
    }
    if (copied > 0) {
        qDebug().noquote() << "[Gateway] copied imaging artifacts into"
                           << dest << "from" << copied << "agent workspace(s)";
    }
}

QString GatewayClient::currentUiSessionKey() const
{
    QString key = m_currentViewSessionKey.trimmed();
    if (key.isEmpty())
        key = m_currentTaskSessionKey.trimmed();
    if (key.isEmpty())
        key = m_session.currentSessionKey().trimmed();
    return key;
}

bool GatewayClient::collaborationTaskFullyComplete(const QString &taskKey) const
{
    const QString key = taskKey.trimmed();
    if (key.isEmpty())
        return false;
    if (m_runningTaskSessionKeys.contains(key)
        || m_chatRunningSessionKeys.contains(key))
        return false;
    for (const QVariant &value : collaborationParticipants()) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("isController")).toBool())
            continue;
        // Roster agents that were never spawned must not block the expert
        // transcript forever.
        if (row.value(QStringLiteral("isPending")).toBool())
            continue;
        if (row.value(QStringLiteral("isRunning")).toBool())
            return false;
        // collaborationParticipants() already folds chatRunningSessionKeys
        // into isRunning unless the server/session hint explicitly reports
        // completion. Checking the raw key again here lets a stale marker
        // override that authoritative completed state forever.
    }
    return true;
}

void GatewayClient::maybeShowControllerProducts()
{
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    if (taskKey.isEmpty() || currentUiSessionKey() != taskKey)
        return;
    if (!collaborationTaskFullyComplete(taskKey))
        return;
    loadChatHistory(taskKey);
}

QVariantList GatewayClient::filterControllerHistory(const QVariantList &history) const
{
    QVariantList out;
    out.reserve(history.size());
    const bool showProducts = collaborationTaskFullyComplete(m_currentTaskSessionKey);
    for (const QVariant &value : history) {
        QVariantMap row = value.toMap();
        if (!showProducts && row.contains(QStringLiteral("artifacts")))
            row.remove(QStringLiteral("artifacts"));
        out.append(row);
    }
    return out;
}

bool GatewayClient::artifactResultsBelongToView(const QString &artifactSessionKey,
                                                const QString &viewSessionKey) const
{
    const QString sourceKey = artifactSessionKey.trimmed();
    const QString viewKey = viewSessionKey.trimmed();
    if (sourceKey.isEmpty() || viewKey.isEmpty())
        return false;

    const QString taskKey = m_currentTaskSessionKey.trimmed();
    const QString artifactKey = resolveArtifactTrackingKey(sourceKey);
    const bool viewingController = !taskKey.isEmpty() && viewKey == taskKey;
    if (viewingController) {
        if (sourceKey != viewKey && artifactKey != viewKey)
            return false;
        return collaborationTaskFullyComplete(viewKey);
    }

    return sourceKey == viewKey;
}

void GatewayClient::beginArtifactTracking(const QString &sessionKey, bool resetSnapshot)
{
    const QString key = resolveArtifactTrackingKey(sessionKey);
    // 先记开工时间：即使下面拿不到工作区、快照建不起来，收尾时还能按 mtime 兜底。
    if (!key.isEmpty())
        m_artifactTurnStartMs.insert(key, QDateTime::currentMSecsSinceEpoch());
    if (key.isEmpty()) {
        qWarning() << "[Gateway] artifact tracking skipped: session not resolvable"
                   << sessionKey;
        return;
    }
    const QStringList workspaces = workspacesForArtifactSession(key);
    if (workspaces.isEmpty()) {
        qWarning() << "[Gateway] artifact tracking skipped: no workspace for" << key;
        return;
    }

    auto trackingIt = m_artifactTrackingBySession.find(key);
    if (trackingIt != m_artifactTrackingBySession.end()) {
        if (!resetSnapshot)
            return;
        trackingIt->workspaces = workspaces;
        trackingIt->before = snapshotWorkspaces(workspaces);
        ++trackingIt->generation;
        qDebug() << "[Gateway] artifact tracking reset:" << key
                 << workspaces << trackingIt->before.size() << "files";
        return;
    }

    ArtifactTrackingState state;
    state.workspaces = workspaces;
    state.before = snapshotWorkspaces(workspaces);
    state.generation = 1;
    m_artifactTrackingBySession.insert(key, state);
    qDebug() << "[Gateway] artifact tracking started:" << key
             << workspaces << state.before.size() << "files";
}

void GatewayClient::finishArtifactTracking(const QString &sessionKey)
{
    const QString key = resolveArtifactTrackingKey(sessionKey);
    if (key.isEmpty()) {
        qWarning() << "[Gateway] artifact tracking finish skipped: session not resolvable"
                   << sessionKey;
        return;
    }
    const qint64 startMs = m_artifactTurnStartMs.value(key, 0);
    auto trackingIt = m_artifactTrackingBySession.find(key);
    if (trackingIt == m_artifactTrackingBySession.end()) {
        // 没有开工快照（客户端中途连上、事件漏收、会话不在任务列表里……），
        // 此时原来的实现是静默 return，界面就永远没有产物清单。改成按 mtime 补扫。
        const QStringList workspaces = workspacesForArtifactSession(key);
        qWarning() << "[Gateway] artifact tracking finished without start snapshot:"
                   << key << "workspaces" << workspaces.size() << "startMs" << startMs;
        if (workspaces.isEmpty() || startMs <= 0) {
            qWarning() << "[Gateway] artifact fallback unavailable for" << key;
            return;
        }
        QTimer::singleShot(2000, this, [this, key, workspaces, startMs]() {
            const QVariantList artifacts = artifactsModifiedSince(workspaces, startMs, key);
            if (!artifacts.isEmpty())
                emit artifactsDetected(key, artifacts);
            qDebug() << "[Gateway] artifact fallback finished:"
                     << artifacts.size() << "files (no start snapshot)";
        });
        return;
    }

    const ArtifactTrackingState tracking = trackingIt.value();
    const QStringList workspaces = tracking.workspaces;
    const WorkspaceSnapshot before = tracking.before;
    const quint64 generation = tracking.generation;
    // Keep the original snapshot until the next user turn. Child experts may
    // still be writing after the controller reports complete, especially if
    // the user switched identity mid-run.

    // External tools such as Chrome and Office can return before the final
    // output file is fully flushed to disk.
    QTimer::singleShot(2000, this, [this, key, workspaces, before, generation, startMs]() {
        const auto trackingIt = m_artifactTrackingBySession.constFind(key);
        if (trackingIt != m_artifactTrackingBySession.cend()
            && trackingIt->generation != generation) {
            return;
        }
        syncSpawnedArtifactsIntoTaskWorkspace(key);
        const QString dest = desiredTaskOutputDir(key);
        const bool destHasImaging = !dest.isEmpty()
            && QDir(QDir(dest).absoluteFilePath(QStringLiteral("imaging"))).exists();
        const WorkspaceSnapshot after = snapshotWorkspaces(workspaces);
        QVariantList artifacts;
        QStringList paths = after.keys();
        paths.sort(Qt::CaseInsensitive);
        for (const QString &absolutePath : paths) {
            const WorkspaceFileState state = after.value(absolutePath);
            if (destHasImaging && isOpenClawAgentWorkspace(state.absolutePath))
                continue;
            QString changeType = QStringLiteral("created");
            const auto oldIt = before.constFind(absolutePath);
            if (oldIt != before.cend()) {
                if (oldIt->size == state.size
                    && oldIt->modifiedMs == state.modifiedMs) {
                    continue;
                }
                changeType = QStringLiteral("modified");
            }
            const QFileInfo info(state.absolutePath);
            QVariantMap item;
            item.insert(QStringLiteral("name"), info.fileName());
            item.insert(QStringLiteral("path"), state.absolutePath);
            item.insert(QStringLiteral("relativePath"), info.fileName());
            item.insert(QStringLiteral("extension"), info.suffix().toLower());
            item.insert(QStringLiteral("size"), state.size);
            item.insert(QStringLiteral("changeType"), changeType);
            artifacts.append(item);
        }
        // 快照 diff 为空时按 mtime 补扫一次：产物确实写进了工作区、但写入发生在
        // 开工快照之前（或文件被原地覆盖成相同大小）时，diff 是看不见的。
        if (artifacts.isEmpty() && startMs > 0) {
            artifacts = artifactsModifiedSince(workspaces, startMs, key);
            if (!artifacts.isEmpty())
                qDebug() << "[Gateway] artifact tracking used mtime fallback:"
                         << artifacts.size() << "files";
        }
        if (!artifacts.isEmpty())
            emit artifactsDetected(key, artifacts);
        else
            qWarning() << "[Gateway] artifact tracking found no changed files in"
                       << workspaces;
        qDebug() << "[Gateway] artifact tracking finished:"
                 << artifacts.size() << "changed files";
        // 本轮变更已"消费"：把快照前移到当前状态，下一轮只比这之后的新变化。
        // 否则 before 一直停在第一轮开工时，同一批文件会被每轮重复判成"本轮改动"，
        // 挂到当轮消息上就表现为"产物总在最后一个对话下面显示"。
        auto stateIt = m_artifactTrackingBySession.find(key);
        if (stateIt != m_artifactTrackingBySession.end()
            && stateIt->generation == generation) {
            stateIt->before = after;
        }
    });
}

QVariantList GatewayClient::artifactsModifiedSince(const QStringList &workspaces,
                                                   qint64 sinceMs,
                                                   const QString &sessionKey) const
{
    QVariantList artifacts;
    if (workspaces.isEmpty() || sinceMs <= 0)
        return artifacts;

    const QString dest = desiredTaskOutputDir(sessionKey);
    const bool destHasImaging = !dest.isEmpty()
        && QDir(QDir(dest).absoluteFilePath(QStringLiteral("imaging"))).exists();
    // 容忍写入延迟与文件系统时间戳精度
    const qint64 floorMs = sinceMs - 5000;

    for (const QString &workspace : workspaces) {
        const WorkspaceSnapshot snapshot = snapshotWorkspace(workspace);
        QStringList paths = snapshot.keys();
        paths.sort(Qt::CaseInsensitive);
        for (const QString &absolutePath : paths) {
            if (artifacts.size() >= 200)
                return artifacts;
            const WorkspaceFileState state = snapshot.value(absolutePath);
            if (destHasImaging && isOpenClawAgentWorkspace(state.absolutePath))
                continue;
            if (state.modifiedMs < floorMs)
                continue;
            const QFileInfo info(state.absolutePath);
            QVariantMap item;
            item.insert(QStringLiteral("name"), info.fileName());
            item.insert(QStringLiteral("path"), state.absolutePath);
            item.insert(QStringLiteral("relativePath"), info.fileName());
            item.insert(QStringLiteral("extension"), info.suffix().toLower());
            item.insert(QStringLiteral("size"), state.size);
            item.insert(QStringLiteral("changeType"), QStringLiteral("created"));
            artifacts.append(item);
        }
    }
    return artifacts;
}

QString GatewayClient::resolveChatSessionKeyForAgentId(const QString &agentId) const
{
    const QString aid = agentId.trimmed();
    if (aid.isEmpty())
        return QString();
    for (const QVariant &v : m_agentList) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("id")).toString() != aid)
            continue;
        const QString csk =
            row.value(QStringLiteral("chatSessionKey")).toString().trimmed();
        if (!csk.isEmpty())
            return csk;
        break;
    }
    return QStringLiteral("agent:%1:main").arg(aid);
}

QString GatewayClient::makeCronDedicatedAgentName(const QString &taskTitle)
{
    Q_UNUSED(taskTitle)
    return QStringLiteral("main");
}

QString GatewayClient::cronDedicatedAgentDisplayName(const QString &taskTitle) const
{
    return makeCronDedicatedAgentName(taskTitle);
}

void GatewayClient::prepareCronJobWithDedicatedAgent(
    int scheduleKind,
    const QString &jobName,
    const QString &message,
    const QString &cronExpr,
    const QString &tz,
    int intervalSec,
    const QString &isoDateTime,
    const QString &workspace)
{
    if (m_state != Connected) {
        clearPendingCronDedicatedAgent();
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (m_taskSessionUserId.isEmpty()) {
        clearPendingCronDedicatedAgent();
        emit errorOccurred(QStringLiteral("请先登录后再创建定时任务"));
        return;
    }

    clearPendingCronDedicatedAgent();
    m_cronAwaitingDedicatedAgent = true;
    m_cronPendingScheduleKind = scheduleKind;
    m_cronPendingJobName = jobName;
    m_cronPendingMessage = message;
    m_cronPendingWorkspace = prepareCronWorkspace(workspace);
    if (m_cronPendingWorkspace.isEmpty()) {
        clearPendingCronDedicatedAgent();
        return;
    }

    switch (scheduleKind) {
    case 1:
        m_cronPendingCronExpr = cronExpr;
        m_cronPendingTz = tz.isEmpty() ? QStringLiteral("Asia/Shanghai") : tz;
        break;
    case 2:
        if (intervalSec <= 0) {
            clearPendingCronDedicatedAgent();
            emit errorOccurred(
                QStringLiteral("\u95f4\u9694\u5fc5\u987b\u5927\u4e8e 0 \u79d2"));
            return;
        }
        m_cronPendingEveryMs = intervalSec * 1000;
        break;
    case 3: {
        const QDateTime at = QDateTime::fromString(isoDateTime, Qt::ISODate);
        if (!at.isValid()) {
            clearPendingCronDedicatedAgent();
            emit errorOccurred(
                QStringLiteral("\u65e0\u6548\u7684\u65f6\u95f4\u683c\u5f0f: %1")
                    .arg(isoDateTime));
            return;
        }
        m_cronPendingAt = at;
        m_cronPendingDeleteAfterRun = false;
        break;
    }
    default:
        clearPendingCronDedicatedAgent();
        emit errorOccurred(
            QStringLiteral("\u65e0\u6548\u7684\u5b9a\u65f6\u7c7b\u578b"));
        return;
    }

    sendPendingCronAddWithAgentId(QStringLiteral("main"));
}

void GatewayClient::clearPendingCronDedicatedAgent()
{
    m_cronAwaitingDedicatedAgent = false;
    m_cronPendingScheduleKind = 0;
    m_cronPendingJobName.clear();
    m_cronPendingCronExpr.clear();
    m_cronPendingMessage.clear();
    m_cronPendingWorkspace.clear();
    m_cronPendingTz.clear();
    m_cronPendingEveryMs = 0;
    m_cronPendingAt = QDateTime();
    m_cronPendingDeleteAfterRun = false;
}

void GatewayClient::sendPendingCronAddWithAgentId(const QString &agentId)
{
    if (agentId.trimmed().isEmpty() || !m_cronAwaitingDedicatedAgent
        || m_cronPendingScheduleKind <= 0) {
        return;
    }

    const int kind = m_cronPendingScheduleKind;
    const QString jobName = m_cronPendingJobName;
    const QString cronExpr = m_cronPendingCronExpr;
    const QString message = m_cronPendingMessage;
    const QString workspace = m_cronPendingWorkspace;
    const QString tz = m_cronPendingTz.isEmpty() ? QStringLiteral("Asia/Shanghai")
                                                  : m_cronPendingTz;
    const int everyMs = m_cronPendingEveryMs;
    const QDateTime at = m_cronPendingAt;
    const bool deleteAfterRun = m_cronPendingDeleteAfterRun;

    clearPendingCronDedicatedAgent();

    QString payloadMessage = message;
    if (!workspace.isEmpty()) {
        payloadMessage = QStringLiteral(
            "\u672c\u5b9a\u65f6\u4efb\u52a1\u7684\u751f\u6210\u6587\u4ef6\u76ee\u5f55\uff1a%1\n"
            "\u5982\u679c\u9700\u8981\u521b\u5efa\u3001\u4fee\u6539\u6216\u4fdd\u5b58\u6587\u4ef6\uff0c\u5fc5\u987b\u4f7f\u7528\u4e0a\u9762\u8fd9\u4e2a\u7edd\u5bf9\u8def\u5f84\u4e0b\u7684\u6587\u4ef6\u8def\u5f84\uff1b"
            "\u4e0d\u8981\u628a\u751f\u6210\u6587\u4ef6\u5199\u5165 agent \u8eab\u4efd workspace\u3001\u5f53\u524d\u8fd0\u884c\u76ee\u5f55\u6216\u5176\u4ed6\u76ee\u5f55\u3002"
            "\u8be5\u76ee\u5f55\u53ea\u4f5c\u4e3a\u672c\u6b21\u4efb\u52a1\u7684\u8f93\u5165/\u8f93\u51fa\u5b58\u50a8\u7a7a\u95f4\uff0c\u4e0d\u662f agent \u8eab\u4efd workspace\u3002\n"
            "\u5199\u6587\u4ef6\u524d\u8bf7\u5148\u786e\u4fdd\u8be5\u76ee\u5f55\u5b58\u5728\u3002\n\n"
            "\u7528\u6237\u4efb\u52a1\uff1a\n%2")
            .arg(workspace, message);
    }

    QJsonObject cronParams;
    switch (kind) {
    case 1:
        cronParams = m_scheduledTask.buildAddCronJobParams(
            jobName, cronExpr, payloadMessage, tz,
            QStringLiteral("isolated"), false, agentId);
        break;
    case 2:
        if (everyMs > 0) {
            cronParams = m_scheduledTask.buildAddIntervalJobParams(
                jobName, everyMs, payloadMessage,
                QStringLiteral("isolated"), false, agentId);
        }
        break;
    case 3:
        if (at.isValid()) {
            cronParams = m_scheduledTask.buildAddOneTimeJobParams(
                jobName, at, payloadMessage, deleteAfterRun,
                QStringLiteral("isolated"), agentId);
        }
        break;
    default:
        break;
    }

    if (!cronParams.isEmpty()) {
        qDebug().noquote() << "[Gateway] cron.add bound to dedicated agent" << agentId
                           << "scheduleKind=" << kind;
        const QString reqId = sendRequest(QStringLiteral("cron.add"), cronParams);
        PendingCronTaskSession pending;
        pending.agentId = agentId.trimmed();
        pending.jobName = jobName.trimmed();
        pending.workspace = workspace;
        pending.userId = m_taskSessionUserId;
        m_pendingCronTaskSessions.insert(reqId, pending);
    }
}

void GatewayClient::createCronTaskSessionLocal(
    const QString &jobId,
    const QString &agentId,
    const QString &jobName,
    const QString &workspace)
{
    const QString jid = jobId.trimmed();
    const QString aid = agentId.trimmed();
    if (jid.isEmpty() || aid.isEmpty())
        return;

    const QString key = QStringLiteral("agent:%1:cron:%2").arg(aid, jid);
    const QString title = jobName.trimmed().isEmpty()
        ? QStringLiteral("\u5b9a\u65f6\u4efb\u52a1")
        : jobName.trimmed();
    const QString workspaceValue = workspace.trimmed();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    upsertTaskSessionLocal(key, workspaceValue, title, QStringList{ aid }, now, now);
    qDebug().noquote() << "[TaskSessionDb] cron task inserted"
                       << "jobId=" << jid
                       << "session=" << key
                       << "agent=" << aid
                       << "workspace=" << workspaceValue;
}

void GatewayClient::loadCronTaskConversationHistory(const QString &taskSessionKey)
{
    const QString key = taskSessionKey.trimmed();
    const QString jobId = cronJobIdFromSessionKey(key);
    if (key.isEmpty() || jobId.isEmpty()) {
        m_viewHistoryRequestId = requestChatHistory(key);
        return;
    }

    const QString reqId = sendRequest(
        QStringLiteral("cron.runs"), m_scheduledTask.buildRunsParams(jobId, 200));
    PendingCronRunsRequest pending;
    pending.taskSessionKey = key;
    pending.generation = m_cronHistoryGeneration;
    m_cronConversationRunsRequests.insert(reqId, pending);
}

void GatewayClient::startCronTaskHistoryMerge(const QString &taskSessionKey,
                                               const QVariantList &runs)
{
    const QString taskKey = taskSessionKey.trimmed();
    if (taskKey.isEmpty() || taskKey != m_currentTaskSessionKey
        || taskKey != m_currentViewSessionKey) {
        return;
    }

    const QString jobId = cronJobIdFromSessionKey(taskKey);
    QVariantList orderedRuns;
    QSet<QString> seenSessionKeys;
    for (const QVariant &value : runs) {
        const QVariantMap run = value.toMap();
        if (run.value(QStringLiteral("jobId")).toString().trimmed() != jobId)
            continue;

        QString sessionKey = run.value(QStringLiteral("sessionKey")).toString().trimmed();
        if (sessionKey.isEmpty()) {
            const QString sessionId =
                run.value(QStringLiteral("sessionId")).toString().trimmed();
            if (!sessionId.isEmpty())
                sessionKey = taskKey + QStringLiteral(":run:") + sessionId;
        }
        if (sessionKey.isEmpty() || seenSessionKeys.contains(sessionKey))
            continue;

        QVariantMap normalized = run;
        normalized[QStringLiteral("sessionKey")] = sessionKey;
        orderedRuns.append(normalized);
        seenSessionKeys.insert(sessionKey);
    }

    std::sort(orderedRuns.begin(), orderedRuns.end(),
              [](const QVariant &left, const QVariant &right) {
                  const QVariantMap a = left.toMap();
                  const QVariantMap b = right.toMap();
                  const qint64 aTime = a.value(QStringLiteral("runAtMs")).toLongLong();
                  const qint64 bTime = b.value(QStringLiteral("runAtMs")).toLongLong();
                  if (aTime != bTime)
                      return aTime < bTime;
                  return a.value(QStringLiteral("startedAt")).toString()
                      < b.value(QStringLiteral("startedAt")).toString();
              });

    if (orderedRuns.isEmpty()) {
        m_viewHistoryRequestId = requestChatHistory(taskKey);
        return;
    }

    ++m_cronHistoryGeneration;
    m_cronHistoryTaskSessionKey = taskKey;
    m_cronHistoryParts.clear();
    m_cronHistoryPending = orderedRuns.size();

    for (int i = 0; i < orderedRuns.size(); ++i) {
        const QString sessionKey = orderedRuns.at(i).toMap()
                                       .value(QStringLiteral("sessionKey"))
                                       .toString();
        const QString reqId = sendRequest(
            QStringLiteral("chat.history"),
            m_session.buildChatHistoryParams(sessionKey));
        PendingCronHistoryRequest pending;
        pending.generation = m_cronHistoryGeneration;
        pending.order = i;
        m_cronHistoryRequests.insert(reqId, pending);
    }
}

bool GatewayClient::completeCronTaskHistoryPart(const QString &requestId,
                                                const QVariantList &history, bool success)
{
    const auto it = m_cronHistoryRequests.find(requestId);
    if (it == m_cronHistoryRequests.end())
        return false;

    const PendingCronHistoryRequest pending = it.value();
    m_cronHistoryRequests.erase(it);
    if (pending.generation != m_cronHistoryGeneration)
        return true;

    if (!success) {
        const QString taskKey = m_cronHistoryTaskSessionKey;
        ++m_cronHistoryGeneration;
        m_cronHistoryPending = 0;
        m_cronHistoryParts.clear();
        if (taskKey == m_currentTaskSessionKey && taskKey == m_currentViewSessionKey) {
            m_viewHistorySessionKey.clear();
            m_viewHistoryRequestId.clear();
            emit historyLoadFailed(taskKey);
        }
        return true;
    }
    m_cronHistoryParts.insert(pending.order, history);
    if (m_cronHistoryPending > 0)
        --m_cronHistoryPending;
    if (m_cronHistoryPending > 0)
        return true;

    if (m_cronHistoryTaskSessionKey != m_currentTaskSessionKey
        || m_cronHistoryTaskSessionKey != m_currentViewSessionKey) {
        return true;
    }
    m_viewHistorySessionKey.clear();
    m_viewHistoryRequestId.clear();

    QVariantList merged;
    for (auto part = m_cronHistoryParts.cbegin();
         part != m_cronHistoryParts.cend(); ++part) {
        merged.append(part.value());
    }
    emit historyLoaded(merged);
    return true;
}

void GatewayClient::rememberCronToolCall(const QString &toolName,
                                          const QString &toolArgs,
                                          const QString &toolCallId)
{
    const QString callId = toolCallId.trimmed();
    if (callId.isEmpty() || !isCronToolName(toolName))
        return;

    PendingCronToolCall pending;
    bool hadPrevious = false;
    const auto previous = m_pendingCronToolCalls.constFind(callId);
    if (previous != m_pendingCronToolCalls.cend()) {
        pending = previous.value();
        hadPrevious = true;
    }
    pending.toolName = toolName.trimmed();
    if (pending.userId.isEmpty())
        pending.userId = m_taskSessionUserId.trimmed();
    pending.sessionKey = m_currentTaskSessionKey.trimmed();
    if (pending.sessionKey.isEmpty())
        pending.sessionKey = m_currentViewSessionKey.trimmed();
    if (pending.sessionKey.isEmpty())
        pending.sessionKey = m_session.currentSessionKey().trimmed();
    const QJsonObject parsedArgs = parseToolArguments(toolArgs);
    if (!parsedArgs.isEmpty() || pending.args.isEmpty())
        pending.args = parsedArgs;
    if (!hadPrevious || pending.seenAtMs <= 0)
        pending.seenAtMs = QDateTime::currentMSecsSinceEpoch();
    m_pendingCronToolCalls.insert(callId, pending);
    qDebug().noquote() << "[TaskSessionDb] tracking cron tool call"
                       << "name=" << pending.toolName
                       << "callId=" << callId
                       << "userId=" << pending.userId
                       << "hasArgs=" << !pending.args.isEmpty();
}

void GatewayClient::processCronToolHistory(const QJsonObject &payload)
{
    const QJsonArray messages = historyMessagesFromPayload(payload);
    if (messages.isEmpty())
        return;

    // The gateway redacts live tool result payloads at the default verbose
    // level. The transcript still contains the complete tool result, so use it
    // as the authoritative source for the created job ID.
    for (const QJsonValue &value : messages) {
        const QJsonObject message = value.toObject();
        const QString role = message.value(QStringLiteral("role"))
                                 .toString().trimmed().toLower();
        if (role != QLatin1String("assistant"))
            continue;

        const QJsonArray content = message.value(QStringLiteral("content"))
                                       .toArray();
        for (const QJsonValue &blockValue : content) {
            const QJsonObject block = blockValue.toObject();
            if (!isHistoryToolCallType(
                    block.value(QStringLiteral("type")).toString())) {
                continue;
            }
            const QString toolName = block.value(QStringLiteral("name"))
                                         .toString(
                                             block.value(QStringLiteral("toolName"))
                                                 .toString());
            const QString callId = block.value(QStringLiteral("id"))
                                       .toString(
                                           block.value(QStringLiteral("toolCallId"))
                                               .toString(
                                                   block.value(QStringLiteral("toolUseId"))
                                                       .toString()));
            const QJsonObject args = historyToolArguments(block);
            rememberCronToolCall(
                toolName,
                args.isEmpty() ? QString() : compactJsonValue(args),
                callId);
        }
    }

    for (const QJsonValue &value : messages) {
        const QJsonObject message = value.toObject();
        const QString role = message.value(QStringLiteral("role"))
                                 .toString().trimmed().toLower();
        if (role != QLatin1String("toolresult")
            && role != QLatin1String("tool_result")
            && role != QLatin1String("tool")) {
            continue;
        }

        const QString toolName = message.value(QStringLiteral("toolName"))
                                     .toString(
                                         message.value(QStringLiteral("name"))
                                             .toString());
        const QString callId = message.value(QStringLiteral("toolCallId"))
                                   .toString(
                                       message.value(QStringLiteral("toolUseId"))
                                           .toString(
                                               message.value(QStringLiteral("id"))
                                                   .toString()));
        QString resultText = textFromToolContent(
            message.value(QStringLiteral("content")));
        if (resultText.isEmpty())
            resultText = textFromToolContent(message.value(QStringLiteral("result")));
        if (resultText.isEmpty())
            resultText = textFromToolContent(message.value(QStringLiteral("output")));

        persistCronToolResult(toolName, resultText, callId,
                              message.value(QStringLiteral("isError"))
                                  .toBool(false));
    }
}

void GatewayClient::reconcilePendingCronToolCallsWithJobs()
{
    if (m_pendingCronToolCalls.isEmpty() || m_taskSessionUserId.isEmpty())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList expiredCallIds;
    for (auto it = m_pendingCronToolCalls.constBegin();
         it != m_pendingCronToolCalls.constEnd(); ++it) {
        if (it.value().seenAtMs > 0 && now - it.value().seenAtMs > 10 * 60 * 1000)
            expiredCallIds.append(it.key());
    }
    for (const QString &callId : expiredCallIds)
        m_pendingCronToolCalls.remove(callId);

    QStringList matchedCallIds;
    for (auto pendingIt = m_pendingCronToolCalls.constBegin();
         pendingIt != m_pendingCronToolCalls.constEnd(); ++pendingIt) {
        const PendingCronToolCall &pending = pendingIt.value();
        const QString userId = pending.userId.isEmpty()
            ? m_taskSessionUserId : pending.userId;
        if (userId != m_taskSessionUserId
            || !cronToolRequestsAdd(pending.toolName, pending.args)) {
            continue;
        }

        QJsonObject jobArgs = pending.args.value(QStringLiteral("job")).toObject();
        if (jobArgs.isEmpty())
            jobArgs = pending.args;
        const QString expectedName = jobArgs.value(QStringLiteral("name"))
                                         .toString().trimmed();
        const QJsonObject expectedSchedule =
            jobArgs.value(QStringLiteral("schedule")).toObject();
        const QJsonObject expectedPayload =
            jobArgs.value(QStringLiteral("payload")).toObject();
        const QString expectedMessage = expectedPayload.value(QStringLiteral("message"))
            .toString(expectedPayload.value(QStringLiteral("text")).toString()).trimmed();
        const QString expectedAgentId = jobArgs.value(QStringLiteral("agentId"))
                                            .toString().trimmed();

        QStringList candidateIds;
        for (const QVariant &value : m_scheduledTask.jobList()) {
            const QVariantMap job = value.toMap();
            const QString jobId = job.value(QStringLiteral("id"))
                                      .toString().trimmed();
            if (jobId.isEmpty() || m_currentUserCronJobIds.contains(jobId))
                continue;

            const qint64 createdAtMs = job.value(QStringLiteral("createdAtMs"))
                                           .toLongLong();
            if (createdAtMs > 0 && pending.seenAtMs > 0
                && createdAtMs + 5000 < pending.seenAtMs) {
                continue;
            }
            if (!expectedName.isEmpty()
                && job.value(QStringLiteral("name")).toString().trimmed()
                       != expectedName) {
                continue;
            }

            bool hasStableField = !expectedName.isEmpty();
            if (!expectedSchedule.isEmpty()) {
                const QString kind = expectedSchedule.value(QStringLiteral("kind"))
                                         .toString().trimmed();
                if (!kind.isEmpty()) {
                    hasStableField = true;
                    if (job.value(QStringLiteral("scheduleKind"))
                            .toString().trimmed() != kind) {
                        continue;
                    }
                }
                QString expectedExpr;
                if (kind == QLatin1String("cron"))
                    expectedExpr = expectedSchedule.value(QStringLiteral("expr"))
                                       .toString().trimmed();
                else if (kind == QLatin1String("every"))
                    expectedExpr = QString::number(
                        expectedSchedule.value(QStringLiteral("everyMs"))
                            .toVariant().toLongLong());
                else if (kind == QLatin1String("at"))
                    expectedExpr = expectedSchedule.value(QStringLiteral("at"))
                                       .toString().trimmed();
                if (!expectedExpr.isEmpty()) {
                    hasStableField = true;
                    if (job.value(QStringLiteral("scheduleExpr"))
                            .toString().trimmed() != expectedExpr) {
                        continue;
                    }
                }
                const QString expectedTz = expectedSchedule.value(QStringLiteral("tz"))
                                               .toString().trimmed();
                if (!expectedTz.isEmpty()
                    && job.value(QStringLiteral("scheduleTz"))
                           .toString().trimmed() != expectedTz) {
                    continue;
                }
            }
            if (!expectedMessage.isEmpty()) {
                hasStableField = true;
                if (job.value(QStringLiteral("payloadMessage"))
                        .toString().trimmed() != expectedMessage) {
                    continue;
                }
            }
            if (!expectedAgentId.isEmpty()) {
                hasStableField = true;
                if (job.value(QStringLiteral("agentId"))
                        .toString().trimmed() != expectedAgentId) {
                    continue;
                }
            }
            if (hasStableField)
                candidateIds.append(jobId);
        }

        // Only claim an unambiguous new job. This prevents an old unrelated
        // job with the same name from being assigned to the current account.
        if (candidateIds.size() != 1)
            continue;

        const QString jobId = candidateIds.first();
        upsertCronJobOwnershipLocal(jobId, m_taskSessionUserId);
        matchedCallIds.append(pendingIt.key());
        qDebug().noquote() << "[TaskSessionDb] cron tool task reconciled"
                           << "jobId=" << jobId
                           << "callId=" << pendingIt.key();
        emit cronJobAdded(jobId);
    }
    for (const QString &callId : matchedCallIds)
        m_pendingCronToolCalls.remove(callId);
}

void GatewayClient::persistCronToolResult(const QString &toolName,
                                          const QString &toolResult,
                                          const QString &toolCallId,
                                          bool isError)
{
    PendingCronToolCall pending;
    bool hasPending = false;
    const QString callId = toolCallId.trimmed();
    QString matchedCallId;
    if (!callId.isEmpty()) {
        const auto it = m_pendingCronToolCalls.constFind(callId);
        if (it != m_pendingCronToolCalls.cend()) {
            pending = it.value();
            hasPending = true;
            matchedCallId = callId;
        }
    }

    // Transcript adapters may rewrite or omit tool call IDs. If there is one
    // recent cron call waiting for a result, use it as fallback context.
    if (!hasPending) {
        qint64 newestSeenAt = 0;
        for (auto it = m_pendingCronToolCalls.constBegin();
             it != m_pendingCronToolCalls.constEnd(); ++it) {
            if (!isCronToolName(it.value().toolName)
                || (!toolName.isEmpty()
                    && normalizedToolName(it.value().toolName)
                           != normalizedToolName(toolName))) {
                continue;
            }
            if (!hasPending || it.value().seenAtMs >= newestSeenAt) {
                pending = it.value();
                hasPending = true;
                matchedCallId = it.key();
                newestSeenAt = it.value().seenAtMs;
            }
        }
    }

    if (!isCronToolName(toolName)
        && (!hasPending || !isCronToolName(pending.toolName))) {
        return;
    }

    if (isError) {
        if (!matchedCallId.isEmpty())
            m_pendingCronToolCalls.remove(matchedCallId);
        return;
    }

    const bool isAdd = hasPending
        ? cronToolRequestsAdd(pending.toolName, pending.args)
        : cronToolRequestsAdd(toolName, QJsonObject())
          || cronToolResultLooksLikeAdd(toolResult);
    if (!isAdd) {
        if (!matchedCallId.isEmpty())
            m_pendingCronToolCalls.remove(matchedCallId);
        return;
    }

    const QString jobId = cronJobIdFromToolResult(toolResult);
    if (jobId.isEmpty()) {
        // Keep the pending add until chat.history or cron.list provides the
        // full result. Live tool events commonly omit result at verbose=off.
        qDebug().noquote() << "[TaskSessionDb] cron add result has no job id"
                           << "callId=" << (matchedCallId.isEmpty()
                                                ? callId : matchedCallId)
                           << "resultLen=" << toolResult.size();
        return;
    }

    const QString userId = hasPending && !pending.userId.isEmpty()
        ? pending.userId : m_taskSessionUserId.trimmed();
    if (userId.isEmpty())
        return;

    const bool wasOwnedByCurrentUser = userId == m_taskSessionUserId
        && m_currentUserCronJobIds.contains(jobId);
    upsertCronJobOwnershipLocal(jobId, userId);
    if (!matchedCallId.isEmpty())
        m_pendingCronToolCalls.remove(matchedCallId);
    if (userId != m_taskSessionUserId || wasOwnedByCurrentUser)
        return;

    qDebug().noquote() << "[TaskSessionDb] cron tool task ownership inserted"
                       << "jobId=" << jobId
                       << "session=" << pending.sessionKey;
    emit cronJobsChanged();
    emit cronJobAdded(jobId);
    // The tool result is not a cron.add RPC response, so the normal cron event
    // may arrive later or be omitted by older gateways. Pull the authoritative
    // job object so the newly owned row can be rendered immediately.
    refreshCronJobs(true);
}

// ═══════════════════════════════════════════════════════════════════════
//  3. 连接生命周期
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 发起 WebSocket 连接
 *
 * 完整流程：
 *   1. 如果当前非 Disconnected，先关闭旧连接
 *   2. 清空握手 nonce 和所有 pending 请求（防止旧请求干扰新连接）
 *   3. 状态切换到 Connecting
 *   4. 调用 QWebSocket::open(url) 发起 TCP 连接 + WebSocket 升级
 *
 * 后续流程在 onConnected() 中继续。
 */
bool GatewayClient::isPackagedLocalGateway(const QString &url) const
{
#ifdef Q_OS_WIN
    const QUrl parsed(url);
    const QString host = parsed.host().trimmed().toLower();
    if (host != QStringLiteral("127.0.0.1")
        && host != QStringLiteral("localhost")
        && host != QStringLiteral("::1")) {
        return false;
    }
    // Packaged layouts always place the executable in an exact "client"
    // directory. Do not require the recovery script to exist here: a missing
    // script/runtime is damage that must reach the recovery error dialog and
    // recommend reinstalling, not silently degrade to endless reconnects.
    return QDir(QCoreApplication::applicationDirPath()).dirName().compare(
               QStringLiteral("client"), Qt::CaseInsensitive) == 0;
#else
    Q_UNUSED(url)
    return false;
#endif
}

void GatewayClient::logLocalGatewayEvent(const QString &url, const QString &event,
                                         const QString &details) const
{
    if (!isPackagedLocalGateway(url))
        return;
    const QString logPath = QDir(defaultOpenClawStateDir())
        .absoluteFilePath(QStringLiteral("logs/manual-start.log"));
    appendGatewayRecoveryLog(logPath, event,
        QStringLiteral("pid=%1 %2 %3")
            .arg(QCoreApplication::applicationPid())
            .arg(gatewayEndpointForLog(url), details));
}

void GatewayClient::openGatewayRecoveryLogDirectory()
{
    const QString logDir = QDir(defaultOpenClawStateDir()).absoluteFilePath(
        QStringLiteral("logs"));
    QDir().mkpath(logDir);
    QDesktopServices::openUrl(QUrl::fromLocalFile(logDir));
}

void GatewayClient::ensureLocalGatewayRunning(const QString &url, bool connectAfterRecovery)
{
    logLocalGatewayEvent(url, QStringLiteral("recovery.request"),
        QStringLiteral("connectAfter=%1 recoveryInProgress=%2 authenticated=%3 failures=%4")
            .arg(connectAfterRecovery).arg(m_gatewayRecoveryInProgress)
            .arg(m_localGatewayAvailable).arg(m_autoReconnectFailureCount));
    if (!isPackagedLocalGateway(url) || m_localGatewayAvailable) {
        if (connectAfterRecovery)
            beginGatewayConnection(url);
        return;
    }

    m_pendingGatewayConnectUrl = url;
    m_connectAfterGatewayRecovery = m_connectAfterGatewayRecovery || connectAfterRecovery;
    if (m_gatewayRecoveryInProgress)
        return;
    m_gatewayRecoveryInProgress = true;
    m_gatewayRecoveryOutput.clear();

    // Startup also calls this before login. Avoid invoking PowerShell at all
    // when a listener is already present; login will still perform the actual
    // WebSocket handshake and authentication.
    const int port = QUrl(url).port(18789);
    QElapsedTimer probeElapsed;
    probeElapsed.start();
    logLocalGatewayEvent(url, QStringLiteral("recovery.probe-start"),
        QStringLiteral("timeoutMs=800"));
    probeLocalGatewayPort(this, gatewayLoopbackAddress(url), static_cast<quint16>(port),
        [this, url, probeElapsed](bool listening) {
            logLocalGatewayEvent(url, QStringLiteral("recovery.probe-result"),
                QStringLiteral("listening=%1 elapsedMs=%2")
                    .arg(listening).arg(probeElapsed.elapsed()));
            if (listening) {
                completeLocalGatewayProbe(true);
                return;
            }
            startLocalGatewayRecovery(url);
        });
}

void GatewayClient::completeLocalGatewayProbe(bool listening)
{
    const QString pendingUrl = m_pendingGatewayConnectUrl;
    const bool shouldConnect = listening && m_connectAfterGatewayRecovery
        && !m_userRequestedDisconnect && !pendingUrl.isEmpty();
    logLocalGatewayEvent(pendingUrl, QStringLiteral("recovery.completed"),
        QStringLiteral("listening=%1 connectPending=%2 cancelled=%3 failures=%4")
            .arg(listening).arg(shouldConnect).arg(m_userRequestedDisconnect)
            .arg(m_autoReconnectFailureCount));
    m_pendingGatewayConnectUrl.clear();
    m_connectAfterGatewayRecovery = false;
    m_gatewayRecoveryInProgress = false;

    if (!shouldConnect)
        return;
    // An open port can belong to another application or a Gateway whose
    // WebSocket handshake is failing. Keep the existing exponential backoff
    // instead of spinning or restarting a service because TCP is open.
    if (m_autoReconnectFailureCount >= kLocalGatewayRecoveryFailureThreshold) {
        const int backoffStep = std::min(m_autoReconnectFailureCount - 1, 7);
        scheduleAutoReconnectConnect(pendingUrl, std::min(500 << backoffStep, 60000));
    } else {
        beginGatewayConnection(pendingUrl);
    }
}

void GatewayClient::startLocalGatewayRecovery(const QString &url)
{
    const QDir installRoot = applicationInstallRoot();
    const QString script = installRoot.absoluteFilePath(
        QStringLiteral("tools/start-backend.ps1"));
    const QString stateDir = defaultOpenClawStateDir();
    const int port = QUrl(url).port(18789);
    const QString recoveryLogDir = QDir(stateDir).absoluteFilePath(
        QStringLiteral("logs"));
    const QString recoveryLog = QDir(recoveryLogDir).absoluteFilePath(
        QStringLiteral("manual-start.log"));
    QDir().mkpath(recoveryLogDir);
    appendGatewayRecoveryLog(recoveryLog, QStringLiteral("recovery.begin"),
        QStringLiteral("%1 port=%2 installRoot=%3 stateDir=%4 service={\n%5\n} runtimeLogs={\n%6\n}")
            .arg(gatewayEndpointForLog(url))
            .arg(port)
            .arg(installRoot.absolutePath(), stateDir,
                 gatewayServiceSnapshot(), gatewayRuntimeLogInventory(stateDir)));
    QElapsedTimer recoveryElapsed;
    recoveryElapsed.start();

    auto *proc = new QProcess(this);
    configureBackgroundProcess(proc);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    proc->setWorkingDirectory(installRoot.absolutePath());
    const QString powerShellPath = systemWindowsPowerShellPath();
    proc->setProgram(powerShellPath);
    logLocalGatewayEvent(url, QStringLiteral("recovery.preflight"),
        QStringLiteral("powershell=%1 powershellExists=%2 script=%3 scriptExists=%4 workingDir=%5 workingDirExists=%6")
            .arg(powerShellPath).arg(QFileInfo(powerShellPath).isFile())
            .arg(script).arg(QFileInfo(script).isFile())
            .arg(installRoot.absolutePath()).arg(installRoot.exists()));
    const QStringList recoveryArguments{
        QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
        QStringLiteral("-NonInteractive"), QStringLiteral("-ExecutionPolicy"),
        QStringLiteral("Bypass"), QStringLiteral("-File"), script,
        QStringLiteral("-InstallRoot"), installRoot.absolutePath(),
        QStringLiteral("-StateDir"), stateDir,
        QStringLiteral("-Port"), QString::number(port)
    };

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc, recoveryLog]() {
        const QByteArray output = proc->readAllStandardOutput();
        m_gatewayRecoveryOutput.append(output);
        appendGatewayRecoveryLog(recoveryLog, QStringLiteral("recovery.script-output"),
                                QString::fromUtf8(output));
        constexpr qsizetype maxDiagnosticBytes = 32768;
        if (m_gatewayRecoveryOutput.size() > maxDiagnosticBytes)
            m_gatewayRecoveryOutput = m_gatewayRecoveryOutput.right(maxDiagnosticBytes);
    });

    const auto reportFailure = [this, proc, url, port, stateDir, recoveryLog,
                                recoveryElapsed](const QString &reason) {
        if (proc->property("gatewayRecoveryHandled").toBool())
            return;
        proc->setProperty("gatewayRecoveryHandled", true);
        if (proc->isOpen())
            m_gatewayRecoveryOutput.append(proc->readAllStandardOutput());
        // A service may have finished starting while PowerShell was launched or
        // failed. Recheck asynchronously before declaring a Gateway failure.
        probeLocalGatewayPort(this, gatewayLoopbackAddress(url), static_cast<quint16>(port),
            [this, proc, stateDir, recoveryLog, recoveryElapsed, reason](bool listening) {
                if (listening) {
                    appendGatewayRecoveryLog(recoveryLog,
                        QStringLiteral("recovery.failed-but-port-listening"), reason);
                    proc->deleteLater();
                    completeLocalGatewayProbe(true);
                    return;
                }
                m_gatewayRecoveryInProgress = false;
                m_localGatewayAvailable = false;
                m_connectAfterGatewayRecovery = false;
                m_pendingGatewayConnectUrl.clear();
                const QString logDir = QDir(stateDir).absoluteFilePath(QStringLiteral("logs"));
                appendGatewayRecoveryLog(recoveryLog, QStringLiteral("recovery.failed"),
                    QStringLiteral("elapsedMs=%1 reason=%2 service={\n%3\n} runtimeLogs={\n%4\n} diagnosticTails={\n%5\n}")
                        .arg(recoveryElapsed.elapsed())
                        .arg(reason, gatewayServiceSnapshot(),
                             gatewayRuntimeLogInventory(stateDir),
                             gatewayRuntimeLogTails(stateDir)));
                QString diagnostic = sanitizeGatewayDiagnostic(
                    QString::fromUtf8(m_gatewayRecoveryOutput)).trimmed();
                if (diagnostic.size() > 1800)
                    diagnostic = diagnostic.right(1800);
                const QString safeReason = sanitizeGatewayDiagnostic(reason);
                if (!diagnostic.isEmpty())
                    diagnostic = safeReason + QLatin1Char('\n') + diagnostic;
                else
                    diagnostic = safeReason;
                const QString message = QStringLiteral(
                    "本机 Gateway 服务启动失败。软件已经尝试自动启动或恢复服务，但服务仍不可用。"
                    "\n\n错误：%1"
                    "\n\n日志目录：%2"
                    "\n\n请先查看日志；如果服务或运行文件缺失、损坏，请重新安装 Aether study。")
                    .arg(diagnostic, QDir::toNativeSeparators(logDir));
                emit gatewayRecoveryFailed(message, logDir);
                emit errorOccurred(message);
                proc->deleteLater();
            });
    };

    connect(proc, &QProcess::errorOccurred, this,
            [proc, reportFailure](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            reportFailure(QStringLiteral("无法启动 Gateway 恢复脚本：%1")
                              .arg(proc->errorString()));
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, reportFailure, port, stateDir, recoveryLog, recoveryLogDir,
             recoveryElapsed](
                int exitCode, QProcess::ExitStatus exitStatus) {
        if (proc->property("gatewayRecoveryHandled").toBool())
            return;
        m_gatewayRecoveryOutput.append(proc->readAllStandardOutput());
        const bool portListeningAfterScript = isLocalTcpPortListening(port);
        appendGatewayRecoveryLog(recoveryLog, QStringLiteral("recovery.script-finished"),
            QStringLiteral("elapsedMs=%1 exitCode=%2 exitStatus=%3 port=%4 listening=%5 service={\n%6\n} runtimeLogs={\n%7\n}")
                .arg(recoveryElapsed.elapsed())
                .arg(exitCode)
                .arg(exitStatus == QProcess::NormalExit
                         ? QStringLiteral("normal") : QStringLiteral("crashed"))
                .arg(port)
                .arg(portListeningAfterScript ? QStringLiteral("true")
                                              : QStringLiteral("false"))
                .arg(gatewayServiceSnapshot(), gatewayRuntimeLogInventory(stateDir)));
        const QByteArray staleServiceMarker = QByteArrayLiteral(
            "Gateway service is already running; waiting for its existing listener.");
        const bool staleRunningService = m_gatewayRecoveryOutput.contains(
            staleServiceMarker);
        if ((exitStatus != QProcess::NormalExit || exitCode != 0)
            && !staleRunningService) {
            reportFailure(QStringLiteral("Gateway 恢复命令退出码：%1").arg(exitCode));
            return;
        }

        // A service manager can report Running while its child process has
        // stopped serving requests. The recovery script detects the open port
        // and logs this exact stale-service case; request an elevated restart
        // instead of showing a generic reinstall error after its 60s wait.
        if (staleRunningService && !portListeningAfterScript) {
            QString restartError;
            appendGatewayRecoveryLog(recoveryLog,
                QStringLiteral("service.restart.requested"),
                QStringLiteral("reason=service marked Running but port %1 is not listening service-before={\n%2\n}")
                    .arg(port).arg(gatewayServiceSnapshot()));
            void *nativeProcess = requestElevatedGatewayServiceRestart(
                recoveryLog, &restartError);
            if (!nativeProcess) {
                if (!restartError.isEmpty())
                    m_gatewayRecoveryOutput += QByteArrayLiteral("\n")
                        + restartError.toUtf8();
                appendGatewayRecoveryLog(recoveryLog,
                    QStringLiteral("service.restart.not-started"),
                    restartError.isEmpty()
                        ? QStringLiteral("ShellExecuteEx did not return a process handle")
                        : restartError);
                reportFailure(restartError.isEmpty()
                    ? QStringLiteral("无法请求管理员权限重启 Gateway 服务。")
                    : restartError);
                return;
            }

            const auto restartState =
                std::make_shared<ElevatedGatewayRestartState>();
            restartState->process = nativeProcess;
            appendGatewayRecoveryLog(recoveryLog,
                QStringLiteral("service.restart.elevation-started"),
                QStringLiteral("Waiting for administrator PowerShell and Gateway listener."));
            const QString initialDiagnostic = QString::fromUtf8(
                m_gatewayRecoveryOutput).trimmed();
            m_gatewayRecoveryInProgress = true;
            auto *restartTimer = new QTimer(this);
            restartTimer->setInterval(500);
            connect(restartTimer, &QTimer::timeout, this,
                    [this, proc, port, stateDir, recoveryLog, recoveryLogDir,
                     restartState, restartTimer, initialDiagnostic]() {
                const auto finishRestart = [this, proc, restartState, restartTimer,
                                            port, stateDir, recoveryLog, recoveryLogDir,
                                            initialDiagnostic](bool success) {
                    if (restartState->completed)
                        return;
                    restartState->completed = true;
                    restartTimer->stop();
                    restartTimer->deleteLater();
                    proc->setProperty("gatewayRecoveryHandled", true);
                    proc->deleteLater();
                    m_gatewayRecoveryInProgress = false;
                    appendGatewayRecoveryLog(recoveryLog,
                        success ? QStringLiteral("service.restart.recovered")
                                : QStringLiteral("service.restart.failed"),
                        QStringLiteral("elapsedMs=%1 commandFinished=%2 commandSucceeded=%3 port=%4 listening=%5 service-after={\n%6\n} runtimeLogs={\n%7\n} diagnosticTails={\n%8\n}")
                            .arg(restartState->elapsedMs)
                            .arg(restartState->commandFinished
                                     ? QStringLiteral("true") : QStringLiteral("false"))
                            .arg(restartState->commandSucceeded
                                     ? QStringLiteral("true") : QStringLiteral("false"))
                            .arg(port)
                            .arg(isLocalTcpPortListening(port)
                                     ? QStringLiteral("true") : QStringLiteral("false"))
                            .arg(gatewayServiceSnapshot(),
                                 gatewayRuntimeLogInventory(stateDir),
                                 success ? QString() : gatewayRuntimeLogTails(stateDir)));

                    if (success) {
                        m_autoReconnectFailureCount = 0;
                        completeLocalGatewayProbe(true);
                        return;
                    }

                    m_localGatewayAvailable = false;
                    m_connectAfterGatewayRecovery = false;
                    m_pendingGatewayConnectUrl.clear();
                    QString diagnostic = initialDiagnostic;
                    QFile logFile(QDir(stateDir).absoluteFilePath(
                        QStringLiteral("logs/manual-start.log")));
                    if (logFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
                        const QString logText = QString::fromUtf8(
                            logFile.readAll()).trimmed();
                        const int lastNewline = logText.lastIndexOf(QLatin1Char('\n'));
                        const int previousNewline = lastNewline > 0
                            ? logText.lastIndexOf(QLatin1Char('\n'), lastNewline - 1)
                            : -1;
                        if (previousNewline >= 0)
                            diagnostic += QLatin1Char('\n') + logText.mid(previousNewline + 1);
                    }
                    const QString message = QStringLiteral(
                        "本机 Gateway 服务无法恢复。请检查日志中的提权重启结果；"
                        "若已取消管理员授权，请重新尝试并允许重启服务。"
                        "\n\n错误：%1\n\n日志目录：%2")
                        .arg(diagnostic, QDir::toNativeSeparators(recoveryLogDir));
                    emit gatewayRecoveryFailed(message, recoveryLogDir);
                    emit errorOccurred(message);
                };

#ifdef Q_OS_WIN
                if (!restartState->commandFinished) {
                    const DWORD waitResult = WaitForSingleObject(
                        static_cast<HANDLE>(restartState->process), 0);
                    if (waitResult == WAIT_OBJECT_0) {
                        DWORD exitCode = 1;
                        if (GetExitCodeProcess(
                                static_cast<HANDLE>(restartState->process), &exitCode)) {
                            restartState->commandFinished = true;
                            restartState->commandSucceeded = exitCode == 0;
                            appendGatewayRecoveryLog(recoveryLog,
                                QStringLiteral("service.restart.command-finished"),
                                QStringLiteral("exitCode=%1").arg(exitCode));
                        }
                    } else if (waitResult == WAIT_FAILED) {
                        restartState->commandFinished = true;
                        restartState->commandSucceeded = false;
                        appendGatewayRecoveryLog(recoveryLog,
                            QStringLiteral("service.restart.wait-failed"),
                            QStringLiteral("GetLastError=%1").arg(GetLastError()));
                    }
                }
#endif
                const bool listening = isLocalTcpPortListening(port);
                restartState->elapsedMs += restartTimer->interval();
                if (!restartState->hasPortState
                    || listening != restartState->lastPortListening) {
                    restartState->hasPortState = true;
                    restartState->lastPortListening = listening;
                    appendGatewayRecoveryLog(recoveryLog,
                        QStringLiteral("service.restart.port-state"),
                        QStringLiteral("elapsedMs=%1 port=%2 listening=%3")
                            .arg(restartState->elapsedMs)
                            .arg(port)
                            .arg(listening ? QStringLiteral("true")
                                           : QStringLiteral("false")));
                } else if (restartState->elapsedMs
                           - restartState->lastProgressLogMs >= 5000) {
                    restartState->lastProgressLogMs = restartState->elapsedMs;
                    appendGatewayRecoveryLog(recoveryLog,
                        QStringLiteral("service.restart.waiting"),
                        QStringLiteral("elapsedMs=%1 port=%2 listening=%3")
                            .arg(restartState->elapsedMs)
                            .arg(port)
                            .arg(listening ? QStringLiteral("true")
                                           : QStringLiteral("false")));
                }
                if ((restartState->commandFinished
                     && !restartState->commandSucceeded)
                    || (restartState->commandFinished && listening)) {
                    finishRestart(restartState->commandSucceeded && listening);
                    return;
                }
                if (restartState->elapsedMs >= 90000) {
                    finishRestart(false);
                    return;
                }
            });
            restartTimer->start();
            return;
        }

        if (!portListeningAfterScript) {
            reportFailure(QStringLiteral("恢复脚本已退出，但 Gateway 端口 %1 未监听。")
                              .arg(port));
            return;
        }
        proc->setProperty("gatewayRecoveryHandled", true);
        proc->deleteLater();
        appendGatewayRecoveryLog(recoveryLog, QStringLiteral("recovery.succeeded"),
            QStringLiteral("elapsedMs=%1 port=%2 listening=%3 service={\n%4\n}")
                .arg(recoveryElapsed.elapsed())
                .arg(port)
                .arg(portListeningAfterScript ? QStringLiteral("true")
                                              : QStringLiteral("false"))
                .arg(gatewayServiceSnapshot()));
        m_autoReconnectFailureCount = 0;
        completeLocalGatewayProbe(true);
    });
    if (powerShellPath.isEmpty() || !QFileInfo(powerShellPath).isFile()) {
        reportFailure(QStringLiteral("未找到 Windows PowerShell：%1").arg(powerShellPath));
        return;
    }
    if (!QFileInfo(script).isFile()) {
        reportFailure(QStringLiteral("Gateway 恢复脚本不存在：%1").arg(script));
        return;
    }
    logGatewayProcessStart(proc, powerShellPath, recoveryArguments,
                           installRoot.absolutePath(), recoveryLog,
                           QStringLiteral("recovery.script"));
}

void GatewayClient::ensureLocalGatewayService(const QString &url)
{
    ensureLocalGatewayRunning(url, false);
}

void GatewayClient::connectToServer(const QString &url)
{
    m_userRequestedDisconnect = false;
    m_autoReconnectFailureCount = 0;
    logLocalGatewayEvent(url, QStringLiteral("connection.request"),
        QStringLiteral("recoveryInProgress=%1").arg(m_gatewayRecoveryInProgress));
    if (isPackagedLocalGateway(url) && m_gatewayRecoveryInProgress) {
        // Startup protection is already probing or starting the local service.
        // Join that operation rather than launching a second recovery.
        m_pendingGatewayConnectUrl = url;
        m_connectAfterGatewayRecovery = true;
        return;
    }
    m_pendingGatewayConnectUrl.clear();
    m_connectAfterGatewayRecovery = false;
    beginGatewayConnection(url);
}

void GatewayClient::beginGatewayConnection(const QString &url)
{
    ++m_gatewayConnectAttempt;
    m_lastConnectUnavailable = false;
    const bool fromAuto = m_connectFromAutoReconnect;
    m_connectFromAutoReconnect = false;
    const QUrl targetUrl(url);
    if (shouldLogGatewayRetry(m_autoReconnectFailureCount)) {
        logLocalGatewayEvent(url, QStringLiteral("connection.attempt"),
            QStringLiteral("attempt=%1 automatic=%2 failures=%3 previousState=%4")
                .arg(m_gatewayConnectAttempt).arg(fromAuto)
                .arg(m_autoReconnectFailureCount).arg(static_cast<int>(m_state)));
    }
    qInfo().noquote() << "[KB-INIT][Gateway] websocket connect attempt"
                      << "host=" << targetUrl.host()
                      << "port=" << targetUrl.port(-1)
                      << "autoReconnect=" << fromAuto
                      << "previousState=" << static_cast<int>(m_state);

    m_userRequestedDisconnect = false;
    m_visibleHistoryRefreshTimer.stop();
    m_visibleHistoryRefreshReqSessions.clear();
    m_toolResultRefreshReqSessions.clear();
    m_viewHistorySessionKey.clear();
    m_viewHistoryRequestId.clear();
    m_chatHistoryReqSessions.clear();
    m_cronConversationRunsRequests.clear();
    m_cronHistoryRequests.clear();
    ++m_cronHistoryGeneration;
    m_lastConnectedWsUrl = url;
    if (!fromAuto)
        m_autoReconnectFailureCount = 0;

    if (m_state != Disconnected) {
        m_skipAutoReconnectOnNextDisconnect = true;
        m_socket->close();
    }

    m_challengeNonce.clear();
    m_pendingRequests.clear();
    m_pendingCronToolCalls.clear();
    m_pendingCreatedSessionMessages.clear();
    m_pendingSessionOutputPatches.clear();
    m_patchedChildOutputDirKeys.clear();
    m_activeChatRunId.clear();
    m_activeChatSessionKey.clear();
    m_recentlyAbortedChatSessionKey.clear();
    m_chatRunningSessionKeys.clear();
    setChatRunning(false);
    m_pendingAgentCreateForChat = false;
    m_pendingFirstChatMessage.clear();
    m_pendingBootstrapChatMessage.clear();
    clearPendingCronDedicatedAgent();
    m_sidebarTitleHistReqAgent.clear();
    m_sidebarTitleHistReqBatch.clear();
    m_sessionTitleHistReqSession.clear();
    m_sessionTitleHistReqBatch.clear();
    m_chatSendReqSession.clear();
    m_chatSendReqMessage.clear();
    m_chatAbortReqSession.clear();
    m_agentFirstUserTitleDebounce.stop();
    m_sessionFirstUserTitleDebounce.stop();
    setState(Connecting);

    // ── 构造带 Origin 头的请求 ──
    // Gateway 会校验 Origin 是否在 controlUi.allowedOrigins 白名单中。
    // 将 ws:// → http://、wss:// → https://，拼接为 Origin 值。
    QUrl wsUrl(url);
    const QString scheme = (wsUrl.scheme() == QStringLiteral("wss"))
                           ? QStringLiteral("https") : QStringLiteral("http");
    const QString origin = QStringLiteral("%1://%2:%3")
                           .arg(scheme, wsUrl.host())
                           .arg(wsUrl.port(18789));

    QNetworkRequest request(wsUrl);
    request.setRawHeader("Origin", origin.toUtf8());

    qDebug() << "[Gateway][TRACE][OPEN]"
             << "socket=" << reinterpret_cast<quintptr>(m_socket)
             << "endpoint=" << gatewayEndpointForLog(url)
             << "origin=" << origin
             << "pendingBeforeOpen=" << m_pendingRequests.size();
    m_socket->open(request);
}

/**
 * @brief 主动断开连接
 *
 * 触发 QWebSocket 的正常关闭握手（发送 Close 帧）。
 * 关闭完成后 QWebSocket 会发射 disconnected 信号，
 * 由 onDisconnected() 完成状态清理。
 */
void GatewayClient::disconnectFromServer()
{
    m_userRequestedDisconnect = true;
    m_pendingGatewayConnectUrl.clear();
    m_connectAfterGatewayRecovery = false;
    m_autoReconnectFailureCount = 0;
    m_pendingReconnectDelayMs = 0;
    m_toolResultRefreshTimer.stop();
    m_toolResultRefreshReqSessions.clear();
    m_chatHistoryReqSessions.clear();
    m_toolResultRefreshReqSessions.clear();
    m_visibleHistoryRefreshReqSessions.clear();
    m_visibleHistoryRefreshTimer.stop();
    m_activeChatRunId.clear();
    setChatRunning(false);
    m_chatRunningSessionKeys.clear();
    if (m_skillInstallBusy) {
        m_skillInstallBusy = false;
        emit skillInstallBusyChanged();
    }
    m_socket->close();
}

void GatewayClient::abortChat(const QString &sessionKey)
{
    if (m_state != Connected)
        return;

    QString key = sessionKey.trimmed();
    if (key.isEmpty())
        key = m_activeChatSessionKey.trimmed();
    if (key.isEmpty())
        key = m_currentTaskSessionKey.trimmed();
    if (key.isEmpty())
        key = m_currentViewSessionKey.trimmed();
    if (key.isEmpty())
        key = m_session.currentSessionKey().trimmed();
    if (key.isEmpty())
        return;

    // Reflect the user's stop action immediately in the local task list;
    // the server's aborted event remains the authoritative cleanup path.
    emit chatAborted(key);
    setTaskSessionCancelled(key);
    m_chatRunningSessionKeys.remove(key);
    updateChatRunningForCurrentSession();

    QJsonObject params;
    params[QStringLiteral("sessionKey")] = key;
    if (!m_activeChatRunId.trimmed().isEmpty()
        && m_activeChatSessionKey.trimmed() == key) {
        params[QStringLiteral("runId")] = m_activeChatRunId.trimmed();
    }
    const QString reqId = sendRequest(QStringLiteral("chat.abort"), params);
    m_chatAbortReqSession.insert(reqId, key);
}

// ═══════════════════════════════════════════════════════════════════════
//  原生 agent.question.* 提问协议
// ═══════════════════════════════════════════════════════════════════════

QString GatewayClient::agentQuestionCardId(const QString &requestId, int index, int count)
{
    if (count <= 1)
        return requestId;
    return QStringLiteral("%1#%2").arg(requestId).arg(index);
}

QString GatewayClient::activeAgentQuestionSessionKey() const
{
    return currentUiSessionKey().trimmed();
}

bool GatewayClient::agentQuestionMatchesCurrentSession(const QString &sessionKey) const
{
    const QString requestKey = sessionKey.trimmed();
    if (requestKey.isEmpty())
        return true;
    const QString activeKey = activeAgentQuestionSessionKey();
    if (activeKey.isEmpty())
        return false;
    return requestKey == activeKey;
}

QVariantList GatewayClient::buildAgentQuestionCards(const QString &requestId,
                                                    const QJsonArray &questions,
                                                    const QString &sessionKey,
                                                    qint64 createdAtMs,
                                                    qint64 expiresAtMs) const
{
    QVariantList cards;
    const int count = questions.size();
    for (int i = 0; i < count; ++i) {
        cards.append(buildAgentQuestionCardMap(requestId,
                                               i,
                                               count,
                                               questions.at(i).toObject(),
                                               sessionKey,
                                               createdAtMs,
                                               expiresAtMs));
    }
    return cards;
}

void GatewayClient::handleAgentQuestionRequested(const QJsonObject &payload)
{
    const QString id = payload.value(QStringLiteral("id")).toString().trimmed();
    const QJsonObject request = payload.value(QStringLiteral("request")).toObject();
    const QJsonArray questions = request.value(QStringLiteral("questions")).toArray();
    if (id.isEmpty() || questions.isEmpty()) {
        qWarning().noquote()
            << "[Gateway][agent.question] requested ignored (missing id/questions)";
        return;
    }
    const QString sessionKey = request.value(QStringLiteral("sessionKey")).toString().trimmed();
    const QString agentId = request.value(QStringLiteral("agentId")).toString();
    const qint64 createdAtMs =
        agentQuestionJsonInt64(payload.value(QStringLiteral("createdAtMs")));
    const qint64 expiresAtMs =
        agentQuestionJsonInt64(payload.value(QStringLiteral("expiresAtMs")));
    const int count = questions.size();

    auto it = m_pendingAgentQuestions.find(id);
    if (it == m_pendingAgentQuestions.end()) {
        PendingAgentQuestion pending;
        pending.id = id;
        pending.sessionKey = sessionKey;
        pending.agentId = agentId;
        pending.createdAtMs = createdAtMs;
        pending.expiresAtMs = expiresAtMs;
        pending.questions = questions;
        m_pendingAgentQuestions.insert(id, pending);
    } else {
        const int oldCount = it->questions.size();
        for (int i = 0; i < oldCount; ++i) {
            const QString oldCardId = agentQuestionCardId(id, i, oldCount);
            m_agentQuestionCardRequest.remove(oldCardId);
            m_agentQuestionCardIndex.remove(oldCardId);
        }
        it->sessionKey = sessionKey;
        it->agentId = agentId;
        it->createdAtMs = createdAtMs;
        it->expiresAtMs = expiresAtMs;
        it->questions = questions;
        for (auto answerIt = it->answers.begin(); answerIt != it->answers.end();) {
            if (answerIt.key() < 0 || answerIt.key() >= count)
                answerIt = it->answers.erase(answerIt);
            else
                ++answerIt;
        }
    }
    for (int i = 0; i < count; ++i) {
        const QString cardId = agentQuestionCardId(id, i, count);
        m_agentQuestionCardRequest.insert(cardId, id);
        m_agentQuestionCardIndex.insert(cardId, i);
    }
    qInfo().noquote() << "[Gateway][agent.question] requested id=" << id
                      << "session=" << sessionKey
                      << "questions=" << count
                      << "expiresAtMs=" << expiresAtMs
                      << "matchesCurrent=" << agentQuestionMatchesCurrentSession(sessionKey);
    scheduleAgentQuestionExpiryTimer();
    if (!agentQuestionMatchesCurrentSession(sessionKey))
        return;

    const PendingAgentQuestion pending = m_pendingAgentQuestions.value(id);
    const QVariantList cards = buildAgentQuestionCards(id,
                                                       pending.questions,
                                                       pending.sessionKey,
                                                       pending.createdAtMs,
                                                       pending.expiresAtMs);
    QVariantList pendingCards;
    for (const QVariant &value : cards) {
        const QVariantMap card = value.toMap();
        if (!pending.answers.contains(card.value(QStringLiteral("index")).toInt()))
            pendingCards.append(card);
    }
    if (!pendingCards.isEmpty())
        emit agentQuestionRequested(id, sessionKey, pendingCards, createdAtMs, expiresAtMs);
}

bool GatewayClient::answerAgentQuestion(const QString &questionId,
                                        const QVariantMap &answer)
{
    const QString cardId = questionId.trimmed();
    const QString requestId = m_agentQuestionCardRequest.value(cardId);
    const int index = m_agentQuestionCardIndex.value(cardId, -1);
    if (requestId.isEmpty() || index < 0) {
        qWarning().noquote() << "[Gateway][agent.question] answer ignored (unknown card)"
                             << cardId;
        return false;
    }
    auto it = m_pendingAgentQuestions.find(requestId);
    if (it == m_pendingAgentQuestions.end()) {
        qWarning().noquote() << "[Gateway][agent.question] answer ignored (not pending)"
                             << requestId;
        return false;
    }
    PendingAgentQuestion &pending = it.value();
    if (pending.resolveSent) {
        qWarning().noquote() << "[Gateway][agent.question] answer ignored (already submitted)"
                             << requestId;
        return false;
    }
    if (index < 0 || index >= pending.questions.size())
        return false;

    const QJsonObject spec = pending.questions.at(index).toObject();
    const QJsonArray options = spec.value(QStringLiteral("options")).toArray();
    const bool multi = spec.value(QStringLiteral("multiSelect")).toBool(false);
    const QString kind = answer.value(QStringLiteral("kind")).toString().trimmed();
    QJsonObject wireAnswer;

    if (kind == QLatin1String("option")) {
        const QVariantList rawIndexes =
            agentQuestionVariantList(answer.value(QStringLiteral("optionIndexes")));
        QList<int> indexes;
        for (const QVariant &value : rawIndexes) {
            bool ok = false;
            const int idx = value.toInt(&ok);
            if (!ok || idx < 0 || idx >= options.size()) {
                qWarning().noquote() << "[Gateway][agent.question] invalid option index"
                                     << value << "for request" << requestId
                                     << "question" << index << "options" << options.size();
                return false;
            }
            if (!indexes.contains(idx))
                indexes.append(idx);
        }
        if (indexes.isEmpty()) {
            qWarning().noquote() << "[Gateway][agent.question] empty option answer rejected"
                                 << requestId << "question" << index;
            return false;
        }
        if (!multi && indexes.size() > 1) {
            qWarning().noquote()
                << "[Gateway][agent.question] single-select got multiple indexes; keeping first"
                << requestId << "question" << index;
            indexes = QList<int>{indexes.first()};
        }
        QJsonArray wireIndexes;
        for (int idx : indexes)
            wireIndexes.append(idx);
        wireAnswer.insert(QStringLiteral("kind"), QStringLiteral("option"));
        wireAnswer.insert(QStringLiteral("optionIndexes"), wireIndexes);
    } else if (kind == QLatin1String("custom")) {
        const QString text = answer.value(QStringLiteral("text")).toString();
        const bool skipped = answer.value(QStringLiteral("skipped")).toBool();
        if (text.trimmed().isEmpty() && !skipped) {
            qWarning().noquote()
                << "[Gateway][agent.question] empty custom answer rejected (not skipped)"
                << requestId << "question" << index;
            return false;
        }
        wireAnswer.insert(QStringLiteral("kind"), QStringLiteral("custom"));
        wireAnswer.insert(QStringLiteral("text"), text);
    } else {
        qWarning().noquote() << "[Gateway][agent.question] unsupported answer kind"
                             << kind << "for request" << requestId;
        return false;
    }

    pending.answers.insert(index, wireAnswer);
    qInfo().noquote() << "[Gateway][agent.question] answer stored id=" << requestId
                      << "index=" << index
                      << "answered=" << pending.answers.size()
                      << "/" << pending.questions.size();
    flushPendingAgentQuestionResolves();
    return true;
}

QVariantList GatewayClient::pendingAgentQuestions() const
{
    QVariantList out;
    for (auto it = m_pendingAgentQuestions.cbegin();
         it != m_pendingAgentQuestions.cend();
         ++it) {
        if (it->resolveSent)
            continue;
        if (!agentQuestionMatchesCurrentSession(it->sessionKey))
            continue;
        const int count = it->questions.size();
        for (int i = 0; i < count; ++i) {
            if (it->answers.contains(i))
                continue;
            out.append(buildAgentQuestionCardMap(it->id,
                                                 i,
                                                 count,
                                                 it->questions.at(i).toObject(),
                                                 it->sessionKey,
                                                 it->createdAtMs,
                                                 it->expiresAtMs));
        }
    }
    return out;
}

void GatewayClient::syncPendingAgentQuestionsForCurrentSession()
{
    if (m_pendingAgentQuestions.isEmpty())
        return;
    QStringList requestIds;
    for (auto it = m_pendingAgentQuestions.cbegin();
         it != m_pendingAgentQuestions.cend();
         ++it) {
        if (it->resolveSent)
            continue;
        if (!agentQuestionMatchesCurrentSession(it->sessionKey))
            continue;
        requestIds.append(it.key());
    }
    for (const QString &id : requestIds) {
        const PendingAgentQuestion pending = m_pendingAgentQuestions.value(id);
        const int count = pending.questions.size();
        QVariantList cards;
        for (int i = 0; i < count; ++i) {
            if (pending.answers.contains(i))
                continue;
            cards.append(buildAgentQuestionCardMap(id,
                                                   i,
                                                   count,
                                                   pending.questions.at(i).toObject(),
                                                   pending.sessionKey,
                                                   pending.createdAtMs,
                                                   pending.expiresAtMs));
        }
        if (!cards.isEmpty()) {
            emit agentQuestionRequested(id,
                                        pending.sessionKey,
                                        cards,
                                        pending.createdAtMs,
                                        pending.expiresAtMs);
        }
    }
}

void GatewayClient::flushPendingAgentQuestionResolves()
{
    if (m_state != Connected)
        return;
    QStringList requestIds;
    for (auto it = m_pendingAgentQuestions.cbegin();
         it != m_pendingAgentQuestions.cend();
         ++it) {
        if (it->resolveSent || it->questions.isEmpty())
            continue;
        if (it->answers.size() < it->questions.size())
            continue;
        requestIds.append(it.key());
    }
    for (const QString &id : requestIds) {
        auto it = m_pendingAgentQuestions.find(id);
        if (it == m_pendingAgentQuestions.end() || it->resolveSent)
            continue;
        PendingAgentQuestion &pending = it.value();
        QJsonArray answers;
        bool complete = true;
        for (int i = 0; i < pending.questions.size(); ++i) {
            if (!pending.answers.contains(i)) {
                complete = false;
                break;
            }
            answers.append(pending.answers.value(i));
        }
        if (!complete || answers.size() != pending.questions.size())
            continue;
        QJsonObject params;
        params.insert(QStringLiteral("id"), pending.id);
        params.insert(QStringLiteral("answers"), answers);
        const QString reqId = sendRequest(QStringLiteral("agent.question.resolve"), params);
        if (reqId.isEmpty())
            continue;
        pending.resolveSent = true;
        m_agentQuestionResolveReqIds.insert(reqId, pending.id);
        qInfo().noquote() << "[Gateway][agent.question] resolve sent id=" << pending.id
                          << "answers=" << answers.size();
    }
}

void GatewayClient::handleAgentQuestionResolved(const QJsonObject &payload)
{
    const QString id = payload.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty())
        return;
    const QJsonObject decision = payload.value(QStringLiteral("decision")).toObject();
    const QString decidedBy = decision.value(QStringLiteral("decidedBy")).toString();
    const QJsonArray answers = decision.value(QStringLiteral("answers")).toArray();
    const QJsonObject request = payload.value(QStringLiteral("request")).toObject();
    QJsonArray questions = request.value(QStringLiteral("questions")).toArray();
    const QString sessionKey = request.value(QStringLiteral("sessionKey")).toString().trimmed();
    const QString resolvedBy = payload.value(QStringLiteral("resolvedBy")).toString();
    const qint64 ts = agentQuestionJsonInt64(payload.value(QStringLiteral("ts")),
                                             QDateTime::currentMSecsSinceEpoch());

    PendingAgentQuestion pending;
    bool hadPending = false;
    auto it = m_pendingAgentQuestions.find(id);
    if (it != m_pendingAgentQuestions.end()) {
        pending = it.value();
        hadPending = true;
        m_pendingAgentQuestions.erase(it);
    }
    if (questions.isEmpty() && hadPending)
        questions = pending.questions;
    const QString effectiveSessionKey =
        sessionKey.isEmpty() && hadPending ? pending.sessionKey : sessionKey;
    const int count = questions.size();
    for (int i = 0; i < count; ++i) {
        const QString cardId = agentQuestionCardId(id, i, count);
        m_agentQuestionCardRequest.remove(cardId);
        m_agentQuestionCardIndex.remove(cardId);
    }
    if (count == 0) {
        qWarning().noquote() << "[Gateway][agent.question] resolved ignored (no specs)" << id;
        scheduleAgentQuestionExpiryTimer();
        return;
    }

    QVariantList results;
    for (int i = 0; i < count; ++i) {
        const QJsonObject question = questions.at(i).toObject();
        const QJsonObject answer =
            i < answers.size() ? answers.at(i).toObject() : QJsonObject();
        const QString kind = answer.value(QStringLiteral("kind")).toString();
        QString status;
        QString display;
        if (decidedBy == QLatin1String("timeout")
            || kind.startsWith(QLatin1String("timeout"))) {
            status = QStringLiteral("timeout");
            display = formatAgentQuestionTimeoutAnswer(question, answer);
        } else if (kind == QLatin1String("custom")
                   && answer.value(QStringLiteral("text")).toString().trimmed().isEmpty()) {
            status = QStringLiteral("skipped");
            display = QString();
        } else {
            status = QStringLiteral("answered");
            display = formatAgentQuestionHumanAnswer(question, answer);
        }
        QVariantMap row;
        row.insert(QStringLiteral("questionId"), agentQuestionCardId(id, i, count));
        row.insert(QStringLiteral("status"), status);
        row.insert(QStringLiteral("answer"), display);
        results.append(row);
    }
    qInfo().noquote() << "[Gateway][agent.question] resolved id=" << id
                      << "decidedBy=" << decidedBy
                      << "resolvedBy=" << resolvedBy
                      << "session=" << sessionKey;
    if (decidedBy == QLatin1String("timeout")
        && !effectiveSessionKey.isEmpty()
        && agentQuestionMatchesCurrentSession(effectiveSessionKey)) {
        // 该超时已经由 resolved 事件展示过，之后 log.get 不要再补一条重复结果行。
        m_resolvedAgentQuestionTimeoutKeys.insert(effectiveSessionKey + QLatin1Char('|') + id);
    }
    emit agentQuestionResolved(id, results, resolvedBy, ts);
    scheduleAgentQuestionExpiryTimer();
}

void GatewayClient::handleAgentQuestionResolveError(const QString &requestId,
                                                    const QString &error)
{
    const QString id = requestId.trimmed();
    if (id.isEmpty())
        return;
    PendingAgentQuestion pending;
    bool hadPending = false;
    auto it = m_pendingAgentQuestions.find(id);
    if (it != m_pendingAgentQuestions.end()) {
        pending = it.value();
        hadPending = true;
        m_pendingAgentQuestions.erase(it);
    }
    QStringList cardIds;
    if (hadPending) {
        const int count = pending.questions.size();
        for (int i = 0; i < count; ++i)
            cardIds.append(agentQuestionCardId(id, i, count));
    } else {
        for (auto cardIt = m_agentQuestionCardRequest.cbegin();
             cardIt != m_agentQuestionCardRequest.cend();
             ++cardIt) {
            if (cardIt.value() == id)
                cardIds.append(cardIt.key());
        }
        cardIds.sort();
    }
    for (const QString &cardId : cardIds) {
        m_agentQuestionCardRequest.remove(cardId);
        m_agentQuestionCardIndex.remove(cardId);
    }
    const bool expired =
        error.contains(QStringLiteral("unknown or expired"), Qt::CaseInsensitive)
        || error.contains(QStringLiteral("expired question"), Qt::CaseInsensitive);
    QVariantList results;
    for (const QString &cardId : cardIds) {
        QVariantMap row;
        row.insert(QStringLiteral("questionId"), cardId);
        row.insert(QStringLiteral("status"),
                   expired ? QStringLiteral("timeout") : QStringLiteral("error"));
        row.insert(QStringLiteral("answer"),
                   expired ? QStringLiteral("问题已过期或已被处理")
                           : (error.isEmpty() ? QStringLiteral("提交失败") : error));
        results.append(row);
    }
    qWarning().noquote() << "[Gateway][agent.question] resolve failed id=" << id
                         << "error=" << error;
    if (!results.isEmpty())
        emit agentQuestionResolveFailed(id, results, error);
    scheduleAgentQuestionExpiryTimer();
}

void GatewayClient::refreshAgentQuestionLog()
{
    if (m_state != Connected)
        return;
    const QString sessionKey = activeAgentQuestionSessionKey();
    if (sessionKey.isEmpty())
        return;
    for (auto it = m_agentQuestionLogReqSessions.cbegin();
         it != m_agentQuestionLogReqSessions.cend();
         ++it) {
        if (it.value() == sessionKey)
            return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionKey"), sessionKey);
    const qint64 last = m_agentQuestionLogLastQueryMs.value(sessionKey, 0);
    if (last > 0)
        params.insert(QStringLiteral("sinceMs"), last);
    const qint64 startedMs = QDateTime::currentMSecsSinceEpoch();
    const QString reqId = sendRequest(QStringLiteral("agent.question.log.get"), params);
    if (reqId.isEmpty())
        return;
    m_agentQuestionLogReqSessions.insert(reqId, sessionKey);
    m_agentQuestionLogReqStartedMs.insert(reqId, startedMs);
}

void GatewayClient::handleAgentQuestionLogResponse(const QString &requestId,
                                                   const QJsonObject &payload)
{
    const QString sessionKey = m_agentQuestionLogReqSessions.take(requestId);
    const qint64 startedMs = m_agentQuestionLogReqStartedMs.take(requestId);
    if (sessionKey.isEmpty())
        return;
    if (sessionKey != activeAgentQuestionSessionKey()) {
        // 查询期间用户切走了：不推进 sinceMs，等下次切回该会话再拉。
        return;
    }
    const QJsonArray rawEntries = payload.value(QStringLiteral("entries")).toArray();
    const qint64 previousLast = m_agentQuestionLogLastQueryMs.value(sessionKey, 0);
    if (startedMs > 0)
        m_agentQuestionLogLastQueryMs.insert(sessionKey, startedMs);
    if (!rawEntries.isEmpty())
        m_agentQuestionLogEmptyRetries.remove(sessionKey);

    QVariantList entries;
    for (const QJsonValue &value : rawEntries) {
        const QJsonObject entry = value.toObject();
        const QString entryId = entry.value(QStringLiteral("id")).toString().trimmed();
        if (entryId.isEmpty())
            continue;
        const QString recordId = entryId.section(QLatin1Char(':'), 0, 0);
        if (!recordId.isEmpty()
            && m_resolvedAgentQuestionTimeoutKeys.contains(
                sessionKey + QLatin1Char('|') + recordId)) {
            continue;
        }
        const QString dedupeKey = sessionKey + QLatin1Char('|') + entryId;
        if (m_seenAgentQuestionLogIds.contains(dedupeKey))
            continue;
        m_seenAgentQuestionLogIds.insert(dedupeKey);

        QVariantMap row;
        row.insert(QStringLiteral("questionId"),
                   QStringLiteral("timeout-log:") + dedupeKey);
        row.insert(QStringLiteral("question"),
                   entry.value(QStringLiteral("question")).toString());
        row.insert(QStringLiteral("header"),
                   entry.value(QStringLiteral("header")).toString());
        QVariantList options;
        for (const QJsonValue &labelValue :
             entry.value(QStringLiteral("optionLabels")).toArray()) {
            QVariantMap option;
            option.insert(QStringLiteral("label"), labelValue.toString());
            options.append(option);
        }
        row.insert(QStringLiteral("options"), options);
        row.insert(QStringLiteral("status"), QStringLiteral("timeout"));
        row.insert(QStringLiteral("answer"),
                   formatAgentQuestionLogAnswer(
                       entry.value(QStringLiteral("decidedAnswer")).toObject()));
        row.insert(QStringLiteral("sessionKey"), sessionKey);
        row.insert(QStringLiteral("requestedAtMs"),
                   agentQuestionJsonInt64(entry.value(QStringLiteral("requestedAtMs"))));
        row.insert(QStringLiteral("decidedAtMs"),
                   agentQuestionJsonInt64(entry.value(QStringLiteral("decidedAtMs"))));
        entries.append(row);
    }
    if (!entries.isEmpty())
        emit agentQuestionTimeoutLogReceived(sessionKey, entries);

    // 日志写入是 fire-and-forget，resolved 广播可能先于落盘；
    // 重连后查询为空时延迟补拉一次（每会话最多一次，避免空转）。
    if (rawEntries.isEmpty() && previousLast > 0) {
        const int retries = m_agentQuestionLogEmptyRetries.value(sessionKey, 0);
        if (retries < 1) {
            m_agentQuestionLogEmptyRetries.insert(sessionKey, retries + 1);
            QTimer::singleShot(2500, this, [this, sessionKey]() {
                if (m_state == Connected && activeAgentQuestionSessionKey() == sessionKey)
                    refreshAgentQuestionLog();
            });
        }
    }
}

void GatewayClient::scheduleAgentQuestionExpiryTimer()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 nextExpiry = 0;
    bool hasExpired = false;
    for (auto it = m_pendingAgentQuestions.cbegin();
         it != m_pendingAgentQuestions.cend();
         ++it) {
        if (it->expiresAtMs <= 0)
            continue;
        if (it->expiresAtMs <= now) {
            hasExpired = true;
            continue;
        }
        if (nextExpiry == 0 || it->expiresAtMs < nextExpiry)
            nextExpiry = it->expiresAtMs;
    }
    if (hasExpired) {
        m_agentQuestionExpiryTimer.stop();
        QTimer::singleShot(0, this, &GatewayClient::processExpiredAgentQuestions);
        return;
    }
    if (nextExpiry == 0) {
        m_agentQuestionExpiryTimer.stop();
        return;
    }
    const qint64 delay = qBound<qint64>(qint64(1), nextExpiry - now, qint64(60000));
    m_agentQuestionExpiryTimer.start(static_cast<int>(delay));
}

void GatewayClient::processExpiredAgentQuestions()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList expiredIds;
    for (auto it = m_pendingAgentQuestions.cbegin();
         it != m_pendingAgentQuestions.cend();
         ++it) {
        if (it->expiresAtMs > 0 && it->expiresAtMs <= now)
            expiredIds.append(it.key());
    }
    for (const QString &id : expiredIds) {
        auto it = m_pendingAgentQuestions.find(id);
        if (it == m_pendingAgentQuestions.end())
            continue;
        const PendingAgentQuestion pending = it.value();
        m_pendingAgentQuestions.erase(it);
        const int count = pending.questions.size();
        QVariantList results;
        for (int i = 0; i < count; ++i) {
            const QString cardId = agentQuestionCardId(id, i, count);
            m_agentQuestionCardRequest.remove(cardId);
            m_agentQuestionCardIndex.remove(cardId);
            QVariantMap row;
            row.insert(QStringLiteral("questionId"), cardId);
            row.insert(QStringLiteral("status"), QStringLiteral("timeout"));
            row.insert(QStringLiteral("answer"), QStringLiteral("等待超时"));
            results.append(row);
        }
        qInfo().noquote() << "[Gateway][agent.question] locally expired id=" << id
                          << "session=" << pending.sessionKey;
        if (!results.isEmpty() && agentQuestionMatchesCurrentSession(pending.sessionKey)) {
            if (!pending.sessionKey.isEmpty())
                m_resolvedAgentQuestionTimeoutKeys.insert(
                    pending.sessionKey + QLatin1Char('|') + id);
            emit agentQuestionResolved(id, results, QString(), now);
        }
    }
    scheduleAgentQuestionExpiryTimer();
}

/**
 * @brief WebSocket 连接建立成功回调
 *
 * 此时 TCP 连接和 WebSocket 协议升级均已完成。
 * 状态切换到 Handshaking，等待服务器下发 connect.challenge 事件。
 */
void GatewayClient::onConnected()
{
    if (shouldLogGatewayRetry(m_autoReconnectFailureCount)) {
        logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.transport-connected"),
            QStringLiteral("attempt=%1").arg(m_gatewayConnectAttempt));
    }
    qInfo().noquote() << "[KB-INIT][Gateway] websocket transport connected; waiting for protocol handshake";
    qDebug() << "[Gateway][TRACE][CONNECTED]"
             << "socket=" << reinterpret_cast<quintptr>(m_socket)
             << "pending=" << m_pendingRequests.size();
    setState(Handshaking);
}

/**
 * @brief WebSocket 连接断开回调（主动或被动断开均触发）
 *
 * 清理工作：
 *   1. 重置流式状态（WsSession）
 *   2. 清空所有 pending 请求（不再等待响应）
 *   3. 状态切换到 Disconnected
 */
void GatewayClient::scheduleAutoReconnectConnect(const QString &url, int delayMs)
{
    QTimer::singleShot(delayMs, this, [this, url]() {
        if (m_state != Disconnected)
            return;
        if (m_userRequestedDisconnect)
            return;
        m_connectFromAutoReconnect = true;
        // Auto-reconnect is deliberately a direct socket attempt.  connectToServer()
        // would see m_localGatewayAvailable == false immediately after a planned
        // Gateway restart and invoke start-backend.ps1 far too early.
        beginGatewayConnection(url);
    });
}

void GatewayClient::onDisconnected()
{
    qDebug() << "[Gateway][TRACE][DISCONNECTED]"
             << "socket=" << reinterpret_cast<quintptr>(m_socket)
             << "pendingBeforeClear=" << m_pendingRequests.size();
    const ConnectionState prevState = m_state;
    // On Windows QWebSocket can emit disconnected before errorOccurred. Its
    // error property is already set in that case, so do not rely solely on
    // onSocketError having run first.
    const QAbstractSocket::SocketError lastSocketError = m_socket->error();
    const bool connectionUnavailable = m_lastConnectUnavailable
        || lastSocketError == QAbstractSocket::ConnectionRefusedError
        || lastSocketError == QAbstractSocket::SocketTimeoutError;
    if (shouldLogGatewayRetry(m_autoReconnectFailureCount)) {
        logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.disconnected"),
            QStringLiteral("attempt=%1 previousState=%2 socketError=%3 unavailable=%4 requested=%5 message=%6")
                .arg(m_gatewayConnectAttempt).arg(static_cast<int>(prevState))
                .arg(static_cast<int>(lastSocketError)).arg(connectionUnavailable)
                .arg(m_userRequestedDisconnect).arg(m_socket->errorString()));
    }
    m_visibleHistoryRefreshTimer.stop();
    m_visibleHistoryRefreshReqSessions.clear();
    m_toolResultRefreshReqSessions.clear();
    m_chatHistoryReqSessions.clear();
    m_viewHistorySessionKey.clear();
    m_viewHistoryRequestId.clear();
    m_cronConversationRunsRequests.clear();
    m_cronHistoryRequests.clear();
    ++m_cronHistoryGeneration;
    qInfo().noquote() << "[KB-INIT][Gateway] websocket disconnected"
                      << "previousState=" << static_cast<int>(prevState)
                      << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                      << "awaitingRestart=" << m_knowledgeBaseAwaitingRestart
                      << "restartObserved=" << m_knowledgeBaseRestartObserved
                      << "socketError=" << m_socket->errorString();
    if (isPackagedLocalGateway(m_lastConnectedWsUrl))
        m_localGatewayAvailable = false;

    m_session.setStreaming(false);
    m_pendingRequests.clear();
    m_pendingCronToolCalls.clear();
    m_pendingCreatedSessionMessages.clear();
    m_pendingSessionOutputPatches.clear();
    m_patchedChildOutputDirKeys.clear();
    m_pendingToolPolicyConfigGetReqId.clear();
    m_pendingToolPolicyMutationReqId.clear();
    m_pendingFirstChatSessionCreateReqId.clear();
    m_pendingAgentCreateForChat = false;
    m_pendingFirstChatMessage.clear();
    if (!m_pendingSessionModelId.isEmpty()) {
        m_pendingSessionModelId.clear();
        emit pendingSessionModelIdChanged();
    }
    clearPendingCronDedicatedAgent();
    m_sidebarTitleHistReqAgent.clear();
    m_sidebarTitleHistReqBatch.clear();
    m_sessionTitleHistReqSession.clear();
    m_sessionTitleHistReqBatch.clear();
    m_chatSendReqSession.clear();
    m_chatSendReqMessage.clear();
    m_chatAbortReqSession.clear();
    m_agentQuestionResolveReqIds.clear();
    m_agentQuestionLogReqSessions.clear();
    m_agentQuestionLogReqStartedMs.clear();
    m_agentQuestionLogRefreshTimer.stop();
    m_activeChatRunId.clear();
    m_activeChatSessionKey.clear();
    m_recentlyAbortedChatSessionKey.clear();
    m_chatRunningSessionKeys.clear();
    setChatRunning(false);
    m_sessionFirstUserTitleDebounce.stop();
    m_agentFirstUserTitleDebounce.stop();

    if (!m_knowledgeBaseDesiredDataDir.isEmpty()) {
        m_pendingKnowledgeBaseConfigMutationReqId.clear();
        if (m_knowledgeBaseAwaitingRestart)
            m_knowledgeBaseRestartObserved = true;
        setKnowledgeBaseDataDirState(
            false, m_knowledgeBaseAwaitingRestart
                ? QStringLiteral("正在等待知识库服务恢复...")
                : QStringLiteral("正在连接当前用户的知识库..."));
    }

    setState(Disconnected);
    if (m_userRequestedDisconnect && toolPolicyBusy()) {
        if (m_toolInstallBusy)
            m_pendingToolPolicyAgentId.clear();
        else
            finishToolPolicy();
    }

    if (m_skipAutoReconnectOnNextDisconnect) {
        m_skipAutoReconnectOnNextDisconnect = false;
        return;
    }

    if (m_userRequestedDisconnect) {
        m_userRequestedDisconnect = false;
        m_autoReconnectFailureCount = 0;
        if (m_skillInstallBusy) {
            m_skillInstallBusy = false;
            emit skillInstallBusyChanged();
        }
        return;
    }

    const QString url = m_lastConnectedWsUrl.isEmpty()
        ? m_config.serverUrl() : m_lastConnectedWsUrl;
    if (url.trimmed().isEmpty()) {
        if (m_skillInstallBusy) {
            m_skillInstallBusy = false;
            emit skillInstallBusyChanged();
        }
        return;
    }

    int delayMs = 0;
    bool pendingDelayed = false;
    if (m_pendingReconnectDelayMs > 0) {
        delayMs = m_pendingReconnectDelayMs;
        m_pendingReconnectDelayMs = 0;
        pendingDelayed = true;
        qDebug().noquote() << "[Gateway] auto-reconnect (post shutdown delay) scheduled in"
                           << delayMs << "ms" << gatewayEndpointForLog(url);
    }

    if (prevState == Connected || pendingDelayed) {
        m_autoReconnectFailureCount = 0;
        if (!pendingDelayed)
            delayMs = isPackagedLocalGateway(url)
                ? kLocalGatewayRestartGraceMs : 0;
        logLocalGatewayEvent(url, QStringLiteral("connection.retry-scheduled"),
            QStringLiteral("delayMs=%1 failures=%2").arg(delayMs).arg(m_autoReconnectFailureCount));
        scheduleAutoReconnectConnect(url, delayMs);
        return;
    }

    if (prevState == Connecting || prevState == Handshaking) {
        if (m_autoReconnectFailureCount < std::numeric_limits<int>::max())
            m_autoReconnectFailureCount += 1;
        if (prevState == Connecting && connectionUnavailable
            && isPackagedLocalGateway(url)
            && m_autoReconnectFailureCount >= kLocalGatewayRecoveryFailureThreshold) {
            qWarning().noquote()
                << "[Gateway] local reconnect grace period exhausted after"
                << m_autoReconnectFailureCount
                << "failures; attempting Windows service recovery";
            logLocalGatewayEvent(url, QStringLiteral("connection.recovery-requested"),
                QStringLiteral("failures=%1 socketError=%2")
                    .arg(m_autoReconnectFailureCount).arg(static_cast<int>(lastSocketError)));
            ensureLocalGatewayRunning(url, true);
            return;
        }
        const int backoffStep = std::min(m_autoReconnectFailureCount - 1, 7);
        const int retryDelayMs = std::min(500 << backoffStep, 60000);
        qDebug().noquote() << "[Gateway] auto-reconnect retry in"
                           << retryDelayMs << "ms (failure"
                           << m_autoReconnectFailureCount << ")" << gatewayEndpointForLog(url);
        if (shouldLogGatewayRetry(m_autoReconnectFailureCount)) {
            logLocalGatewayEvent(url, QStringLiteral("connection.retry-scheduled"),
                QStringLiteral("delayMs=%1 failures=%2")
                    .arg(retryDelayMs).arg(m_autoReconnectFailureCount));
        }
        scheduleAutoReconnectConnect(url, retryDelayMs);
        return;
    }

    if (m_skillInstallBusy) {
        m_skillInstallBusy = false;
        emit skillInstallBusyChanged();
    }
}

/**
 * @brief WebSocket 底层错误回调
 *
 * 可能的错误场景：
 *   - 目标地址不可达（服务器未启动）
 *   - DNS 解析失败
 *   - TLS 握手失败（如果使用 wss://）
 *   - 连接超时
 */
void GatewayClient::onSocketError(QAbstractSocket::SocketError error)
{
    m_lastConnectUnavailable = error == QAbstractSocket::ConnectionRefusedError
        || error == QAbstractSocket::SocketTimeoutError;
    if (shouldLogGatewayRetry(m_autoReconnectFailureCount)) {
        logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.socket-error"),
            QStringLiteral("attempt=%1 state=%2 error=%3 unavailable=%4 message=%5")
                .arg(m_gatewayConnectAttempt).arg(static_cast<int>(m_state))
                .arg(static_cast<int>(error)).arg(m_lastConnectUnavailable)
                .arg(m_socket->errorString()));
    }
    qWarning() << "[Gateway][TRACE][SOCKET_ERROR]"
               << "socket=" << reinterpret_cast<quintptr>(m_socket)
               << "pending=" << m_pendingRequests.size()
               << "error=" << m_socket->errorString();
    emit errorOccurred(m_socket->errorString());
    // 不在此处 setState(Disconnected)，保留 Connecting/Handshaking/Connected
    // 供 onDisconnected 判断断线前阶段并走自动重连逻辑。
    // 少数情况下仅 error 不触发 disconnected，强制 abort 以统一进入 onDisconnected。
    if (m_socket->state() != QAbstractSocket::UnconnectedState)
        m_socket->abort();
    // Some Qt/Windows connection failures emit errorOccurred without a
    // disconnected signal. Ensure they still enter the existing retry path.
    const quint64 attempt = m_gatewayConnectAttempt;
    QTimer::singleShot(0, this, [this, attempt]() {
        if (m_gatewayConnectAttempt == attempt && m_state != Disconnected
            && m_socket->state() == QAbstractSocket::UnconnectedState) {
            onDisconnected();
        }
    });
}

// ═══════════════════════════════════════════════════════════════════════
//  4. 协议握手（challenge → connect → hello-ok）
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 发送 connect 握手请求
 *
 * 握手协议时序：
 *   ┌────────┐                    ┌─────────┐
 *   │ Client │                    │ Gateway │
 *   └───┬────┘                    └────┬────┘
 *       │     ──── WebSocket ────→     │  TCP + 升级
 *       │     ←── connect.challenge ── │  下发 nonce
 *       │     ──── connect req ────→   │  携带签名 device
 *       │     ←── res {ok:true} ─────  │  hello-ok
 *       │                              │
 *
 * 本方法在收到 connect.challenge 后被调用：
 *   1. 生成唯一 requestId
 *   2. 委托 WsConfig 构建含 Ed25519 签名的完整 params
 *   3. 组装 {type:"req", method:"connect"} 帧并发送
 */
void GatewayClient::sendConnectRequest()
{
    m_connectRequestId = nextRequestId();
    m_pendingRequests.insert(m_connectRequestId, QStringLiteral("connect"));

    // 由配置类构建包含设备签名的完整握手参数
    const QJsonObject params = m_config.buildConnectParams(m_challengeNonce);

    QJsonObject request;
    request[QStringLiteral("type")]   = QStringLiteral("req");
    request[QStringLiteral("id")]     = m_connectRequestId;
    request[QStringLiteral("method")] = QStringLiteral("connect");
    request[QStringLiteral("params")] = params;

    // The request contains an authentication token and a device signature.
    // Log the phase, never the raw handshake payload.
    qDebug() << "[Gateway] sending CONNECT handshake";

    // 发送时使用压缩格式以节省带宽
    const QByteArray json =
        QJsonDocument(request).toJson(QJsonDocument::Compact);
    m_socket->sendTextMessage(QString::fromUtf8(json));
}

// ═══════════════════════════════════════════════════════════════════════
//  5. 入站消息分发
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 入站消息总入口 —— 解析 JSON 并分发到对应处理函数
 *
 * OpenClaw 协议帧类型：
 *   - "event"  事件帧（服务器推送）→ handleEvent()
 *   - "res"    响应帧（RPC 应答）  → handleResponse()
 *   - 某些帧 type 为 "req" 但含 "ok" 字段 → 也视为响应
 *   - 无 "type" 但含 "event" 字段 → 视为事件（兼容处理）
 */
void GatewayClient::onTextMessageReceived(const QString &message)
{

    qDebug() << "=== 收到文本消息 ===";
    qDebug() << "长度 (字符数):" << message.length();
    qDebug() << "前 200 字符预览:" << sanitizeGatewayDiagnostic(message.left(20000));
    // ── 1. JSON 解析 ──
    QJsonParseError err;
     const QJsonDocument doc =
        QJsonDocument::fromJson(message.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "[Gateway] bad JSON:" << err.errorString();
        return;
    }

    const QJsonObject msg  = doc.object();
    const QString     type = msg.value(QStringLiteral("type")).toString();

    // ── 2. 按帧类型分发 ──
    if (type == T_EVENT) {
        handleEvent(msg);
        return;
    }
    if (type == T_RES
        || (type == T_REQ && msg.contains(QStringLiteral("ok")))) {
        handleResponse(msg);
        return;
    }
    // 兼容：某些帧没有 type 但有 event 字段
    if (msg.contains(QStringLiteral("event"))) {
        handleEvent(msg);
        return;
    }

    qDebug() << "[Gateway] unrecognised frame:" << message.left(400);
}

/**
 * @brief 处理入站事件帧
 *
 * 事件分类：
 *   ① connect.challenge：握手阶段，提取 nonce 后发送 connect 请求
 *   ② tick / heartbeat：心跳事件，当前直接忽略（预留给 WsScheduledTask）
 *   ③ agent / chat：业务事件，委托 WsSession::parseEvent() 解析
 *      并根据解析结果发射对应的 Qt 信号（streaming / chatMessage）
 *   ④ 其他：如有文本内容，作为完整消息发射
 */
void GatewayClient::emitToolCallEvent(const QString &toolName,
                                      const QString &toolArgs,
                                      const QString &toolCallId)
{
    if (toolName == QLatin1String("imaging_viewer")) {
        const QJsonObject call = parseToolArguments(toolArgs);
        const QString action = call.value(QStringLiteral("action")).toString().trimmed().toLower();
        QString path;
        if (action == QLatin1String("open") || action == QLatin1String("add")) {
            QJsonObject actionArgs;
            const QJsonValue rawArgs = call.value(QStringLiteral("args"));
            if (rawArgs.isObject()) {
                actionArgs = rawArgs.toObject();
            } else if (rawArgs.isString()) {
                actionArgs = parseToolArguments(rawArgs.toString());
            }
            path = actionArgs.value(QStringLiteral("path")).toString().trimmed();
            if (!path.isEmpty())
                emit viewerOpenRequested(path, action == QLatin1String("add"));
        }
        // screenshot/status/mask… 也可能碰上"上一次把它关掉了"：动作一起广播出去，
        // 客户端在阅片窗口不在时把最近一次影像重新打开；工具侧会等端点再发命令。
        emit viewerActionRequested(action, path);
    }
    emit toolCallReceived(toolName, toolArgs, toolCallId);
}

void GatewayClient::emitToolResultEvent(const QString &toolName,
                                        const QString &content,
                                        const QString &toolCallId,
                                        bool isError)
{
    emit toolResultReceived(toolName, content, toolCallId, isError);
}

void GatewayClient::handleEvent(const QJsonObject &msg)
{
    const QString     event   = msg.value(QStringLiteral("event")).toString();
    const QJsonObject payload = msg.value(QStringLiteral("payload")).toObject();

    // ── ① connect.challenge：握手阶段 ──
    if (event == QLatin1String("connect.challenge")) {
        logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.challenge-received"),
            QStringLiteral("attempt=%1").arg(m_gatewayConnectAttempt));
        m_challengeNonce = payload.value(QStringLiteral("nonce")).toString();
        qInfo() << "[KB-INIT][Gateway] protocol challenge received; sending connect request";
        sendConnectRequest();
        return;
    }

    // ── ② tick / heartbeat：心跳（当前忽略） ──
    if (event == QLatin1String("tick")
        || event == QLatin1String("heartbeat")) {
        return;
    }

    // 网关即将重启：payload.restartExpectedMs 为大致恢复时间，用于断线后延迟重连
    if (event == QLatin1String("shutdown")) {
        const int expected =
            payload.value(QStringLiteral("restartExpectedMs")).toInt(0);
        if (expected > 0) {
            m_pendingReconnectDelayMs = expected + 500;
            qDebug().noquote() << "[Gateway] shutdown event restartExpectedMs=" << expected
                               << "→ reconnect delay" << m_pendingReconnectDelayMs << "ms";
        }
        return;
    }

    if (event == QLatin1String("sessions.changed")) {
        rememberCollaborationChildSessionHint(payload);
        refreshSessions();
        return;
    }

    // ── 原生 agent.question.* 广播事件 ──
    if (event == QLatin1String("agent.question.requested")) {
        handleAgentQuestionRequested(payload);
        return;
    }
    if (event == QLatin1String("agent.question.resolved")) {
        handleAgentQuestionResolved(payload);
        return;
    }

    // ── ②.5 cron 事件：定时任务状态变更推送 ──
    if (event == QLatin1String("cron")) {
        qDebug() << "[Gateway] cron event:" << payload;
        emit cronStatusChanged();
        refreshCronJobs(true);
        return;
    }

    if (event == QLatin1String("agent") || event == QLatin1String("chat"))
        updateTaskSessionRuntimeFromEvent(payload);

    // chat.abort uses the WebChat-native event shape: state is on the
    // payload itself rather than data.phase. Handle it before the generic
    // parser, which intentionally ignores empty chat status updates.
    const QString chatState = payload.value(QStringLiteral("state")).toString().trimmed();
    const QString chatDataState = payload.value(QStringLiteral("data"))
                                       .toObject()
                                       .value(QStringLiteral("state"))
                                       .toString().trimmed();
    if (event == QLatin1String("chat")
        && (chatState.compare(QStringLiteral("aborted"), Qt::CaseInsensitive) == 0
            || chatDataState.compare(QStringLiteral("aborted"), Qt::CaseInsensitive) == 0)) {
        const QString eventKey = extractPayloadSessionKey(payload).trimmed();
        const QString abortedKey = eventKey.isEmpty()
            ? m_activeChatSessionKey : eventKey;
        const QString taskKey = taskSessionInfoByKey(abortedKey).isEmpty()
            ? resolveArtifactTrackingKey(abortedKey) : abortedKey;
        if (!taskKey.isEmpty() && taskKey != abortedKey) {
            markCollaborationChildTerminal(abortedKey, taskKey);
            syncCollaborationTaskStatus(taskKey);
        } else {
            if (taskSessionInfoByKey(abortedKey).value(QStringLiteral("taskStatus")).toString()
                != QLatin1String("cancelled")) {
                setTaskSessionAborted(abortedKey);
            }
            markControllerTaskTerminal(abortedKey);
            updateChatRunningForCurrentSession();
            syncCollaborationTaskStatus(abortedKey);
        }
        m_recentlyAbortedChatSessionKey = eventKey.isEmpty()
            ? m_activeChatSessionKey : eventKey;
        if (!eventAppliesToCurrentUiSession(payload))
            return;
        const QString runId = payload.value(QStringLiteral("runId")).toString().trimmed();
        if (runId.isEmpty() || runId == m_activeChatRunId)
            emit chatAborted(abortedKey);
        if (runId.isEmpty() || m_activeChatRunId.isEmpty() || runId == m_activeChatRunId) {
            if (m_session.isStreaming()) {
                m_session.setStreaming(false);
                emit streamingFinished();
            }
            if (runId.isEmpty() || runId == m_activeChatRunId) {
                m_activeChatRunId.clear();
                m_activeChatSessionKey.clear();
                updateChatRunningForCurrentSession();
            }
        }
        schedulePostStreamSidebarRefresh();
        return;
    }

    // ── 调试日志（前 50 条 agent/chat 事件） ──
    static int debugCount = 0;
    if (event == QLatin1String("agent")
        || event == QLatin1String("chat")
        || event == QLatin1String("session.tool")) {
        rememberCollaborationChildSessionHint(payload);
        ++debugCount;
        const QJsonObject data =
            payload.value(QStringLiteral("data")).toObject();
        const bool hasPayloadMessage =
            payload.value(QStringLiteral("message")).isObject();
        const QString subEvent =
            payload.value(QStringLiteral("event")).toString();
        const QString dataType =
            data.value(QStringLiteral("type")).toString();
        const bool toolRelated =
            subEvent.contains(QLatin1String("tool"), Qt::CaseInsensitive)
            || dataType.contains(QLatin1String("tool"), Qt::CaseInsensitive);
        if (debugCount <= 50 || toolRelated) {
            qDebug().noquote()
                << "[Gateway] EVT#" << debugCount << event << "|" << subEvent
                << "hasPayloadMessage=" << hasPayloadMessage
                << "data:" << QString::fromUtf8(
                       QJsonDocument(data).toJson(QJsonDocument::Compact))
                       .left(500);
        } else if (debugCount % 100 == 0) {
            qDebug().noquote()
                << "[Gateway] EVT#" << debugCount << event << "|" << subEvent
                << "hasPayloadMessage=" << hasPayloadMessage
                << "data: <suppressed>";
        }
    }

    // ══════════════════════════════════════════════════════════════
    //  session.tool 事件单独处理（用 stream=tool 格式，无 role 字段）
    //  直接走 parseEvent，跳过 handleStructuredChatEvent（永远不匹配）
    //  session key 检查用宽松模式：payload 无 key 时默认通过
    // ══════════════════════════════════════════════════════════════
    if (event == QLatin1String("session.tool")) {
        const bool viewingController = !m_currentTaskSessionKey.trimmed().isEmpty()
            && currentUiSessionKey() == m_currentTaskSessionKey;
        if (!eventAppliesToCurrentUiSession(payload, !viewingController))
            return;
        const WsEventResult tr = m_session.parseEvent(event, payload);
        if (tr.ignore) return;

        if (tr.isToolCall) {
            qDebug().noquote() << "[Gateway] session.tool → call:" << tr.toolName
                               << "id:" << tr.toolCallId;
            rememberCronToolCall(tr.toolName, tr.toolArgs, tr.toolCallId);
            emitToolCallEvent(tr.toolName, tr.toolArgs, tr.toolCallId);
            return;
        }
        if (tr.isToolUpdate) {
            emit toolUpdateReceived(tr.toolName, tr.content, tr.toolCallId);
            return;
        }
        if (tr.isToolResult) {
            qDebug().noquote() << "[Gateway] session.tool → result:" << tr.toolName
                               << "error:" << tr.toolIsError
                               << "contentLen:" << tr.content.length();
            refreshCollaborationSessionsAfterSpawn(tr.toolName, tr.content);
            persistCronToolResult(tr.toolName, tr.content,
                                  tr.toolCallId, tr.toolIsError);
            emitToolResultEvent(tr.toolName, tr.content,
                                tr.toolCallId, tr.toolIsError);
            m_toolResultRefreshTimer.start();
            return;
        }
        return;
    }

    // ══════════════════════════════════════════════════════════════
    //  agent/chat 事件优先做结构化消息解析
    //  有些模型 / 网关会在 agent 事件里直接附带完整 message 对象，
    //  其中 content 数组包含 text / toolCall / toolResult。
    //  为了兼容这两种情况，agent / chat 都先走一遍结构化解析，
    //  如果检测到工具调用/结果则直接返回，不再走流式 delta 逻辑。
    // ══════════════════════════════════════════════════════════════
    if (event == QLatin1String("chat") || event == QLatin1String("agent")) {
        if (!eventAppliesToCurrentUiSession(payload))
            return;
        if (handleStructuredChatEvent(payload))
            return;
    }

    // ── ③ 委托 WsSession 解析事件语义（流式 delta / phase） ──
    const WsEventResult r = m_session.parseEvent(event, payload);

    if (r.ignore)
        return;

    // ── 工具调用事件（由 parseEvent 从 data.type 检测到） ──
    if (r.isToolCall) {
        qDebug().noquote() << "[Gateway] tool call:" << r.toolName
                           << "id:" << r.toolCallId;
        rememberCronToolCall(r.toolName, r.toolArgs, r.toolCallId);
        emitToolCallEvent(r.toolName, r.toolArgs, r.toolCallId);
        return;
    }
    if (r.isToolUpdate) {
        emit toolUpdateReceived(r.toolName, r.content, r.toolCallId);
        return;
    }
    if (r.isToolResult) {
        qDebug().noquote() << "[Gateway] tool result:" << r.toolName
                           << "error:" << r.toolIsError
                           << "contentLen:" << r.content.length();
        refreshCollaborationSessionsAfterSpawn(r.toolName, r.content);
        persistCronToolResult(r.toolName, r.content,
                              r.toolCallId, r.toolIsError);
        emitToolResultEvent(r.toolName, r.content,
                            r.toolCallId, r.toolIsError);
        m_toolResultRefreshTimer.start();
        return;
    }

    // ── 根据解析结果处理 agent 事件 ──
    if (event == QLatin1String("agent")) {
        if (r.isStart) {
            const QString startedKey = extractPayloadSessionKey(payload).trimmed();
            if (!startedKey.isEmpty()
                && !taskSessionInfoByKey(startedKey).isEmpty()) {
                m_chatRunningSessionKeys.insert(startedKey);
                setTaskSessionRunning(startedKey, true);
            }
            if (!m_session.isStreaming()) {
                m_session.setStreaming(true);
                emit streamingStarted();
            }
            return;
        }
        if (r.isDelta && !r.content.isEmpty()) {
            const QString activeKey = extractPayloadSessionKey(payload).trimmed();
            if (!activeKey.isEmpty()
                && !taskSessionInfoByKey(activeKey).isEmpty()) {
                m_chatRunningSessionKeys.insert(activeKey);
                setTaskSessionRunning(activeKey, true);
            }
            if (!m_session.isStreaming()) {
                m_session.setStreaming(true);
                emit streamingStarted();
            }
            emit chatMessageReceived(
                QStringLiteral("assistant"), r.content, true);
            return;
        }
        if (r.isComplete) {
            const QString completedKey = extractPayloadSessionKey(payload).trimmed();
            // 发送时是用 m_activeChatSessionKey 置的"运行中"（见 sendChatMessageNow）。
            // 完成事件里的 sessionKey 未必与它相同（agent:xxx:main 与任务/视图 key 可能
            // 不同），只按事件 key 清除就会一直卡在"运行中"：输入框停在暂停按钮、
            // 「任务完成」永远不出现，而产物其实已经出来了。
            const QString sendKey = m_activeChatSessionKey.trimmed();
            if (!completedKey.isEmpty())
                m_chatRunningSessionKeys.remove(completedKey);
            const bool completedChildOfSend =
                !completedKey.isEmpty() && !sendKey.isEmpty()
                && isCollaborationChildSessionForTask(completedKey, sendKey);
            if (!sendKey.isEmpty() && sendKey != completedKey
                && !completedChildOfSend) {
                m_chatRunningSessionKeys.remove(sendKey);
            }
            QString viewedKey = m_currentViewSessionKey.trimmed();
            if (viewedKey.isEmpty())
                viewedKey = m_currentTaskSessionKey.trimmed();
            const bool suppressLateAbortComplete =
                !m_recentlyAbortedChatSessionKey.isEmpty()
                && m_recentlyAbortedChatSessionKey
                       == (completedKey.isEmpty() ? viewedKey : completedKey);
            if (m_session.isStreaming()) {
                m_session.setStreaming(false);
                emit streamingFinished();
            } else if (!suppressLateAbortComplete && !r.content.isEmpty()) {
                emit chatMessageReceived(r.role, r.content, false);
            }
            if (suppressLateAbortComplete)
                m_recentlyAbortedChatSessionKey.clear();
            if (!completedChildOfSend) {
                m_activeChatRunId.clear();
                m_activeChatSessionKey.clear();
            }
            updateChatRunningForCurrentSession();
            if (!completedKey.isEmpty())
                syncCollaborationTaskStatus(completedKey);
            if (!sendKey.isEmpty() && !completedChildOfSend)
                markControllerTaskTerminal(sendKey);
            if (!sendKey.isEmpty())
                syncCollaborationTaskStatus(sendKey);
            // 完成事件都处理完了还在"运行中"，说明 key 没对上——留日志便于定位
            if (chatRunning())
                qWarning() << "[Gateway] chat complete but still marked running:"
                           << m_chatRunningSessionKeys << "view"
                           << m_currentViewSessionKey << "task" << m_currentTaskSessionKey;
            m_toolResultRefreshTimer.start();
            schedulePostStreamSidebarRefresh();
            maybeShowControllerProducts();
            return;
        }
        if (!r.content.isEmpty()) {
            if (!m_session.isStreaming()) {
                m_session.setStreaming(true);
                emit streamingStarted();
            }
            emit chatMessageReceived(
                QStringLiteral("assistant"), r.content, true);
        }
        return;
    }

    // ── 处理 chat 事件（parseEvent 检测到的 delta/complete） ──
    if (event == QLatin1String("chat")) {
        if (r.isDelta && !r.content.isEmpty()) {
            if (!m_session.isStreaming()) {
                m_session.setStreaming(true);
                emit streamingStarted();
            }
            emit chatMessageReceived(
                QStringLiteral("assistant"), r.content, true);
            return;
        }
        if (r.isComplete) {
            const QString completedKey = extractPayloadSessionKey(payload).trimmed();
            // 发送时是用 m_activeChatSessionKey 置的"运行中"（见 sendChatMessageNow）。
            // 完成事件里的 sessionKey 未必与它相同（agent:xxx:main 与任务/视图 key 可能
            // 不同），只按事件 key 清除就会一直卡在"运行中"：输入框停在暂停按钮、
            // 「任务完成」永远不出现，而产物其实已经出来了。
            const QString sendKey = m_activeChatSessionKey.trimmed();
            if (!completedKey.isEmpty())
                m_chatRunningSessionKeys.remove(completedKey);
            const bool completedChildOfSend =
                !completedKey.isEmpty() && !sendKey.isEmpty()
                && isCollaborationChildSessionForTask(completedKey, sendKey);
            if (!sendKey.isEmpty() && sendKey != completedKey
                && !completedChildOfSend) {
                m_chatRunningSessionKeys.remove(sendKey);
            }
            QString viewedKey = m_currentViewSessionKey.trimmed();
            if (viewedKey.isEmpty())
                viewedKey = m_currentTaskSessionKey.trimmed();
            const bool suppressLateAbortComplete =
                !m_recentlyAbortedChatSessionKey.isEmpty()
                && m_recentlyAbortedChatSessionKey
                       == (completedKey.isEmpty() ? viewedKey : completedKey);
            if (m_session.isStreaming()) {
                m_session.setStreaming(false);
                emit streamingFinished();
            } else if (!suppressLateAbortComplete && !r.content.isEmpty()) {
                emit chatMessageReceived(r.role, r.content, false);
            }
            if (suppressLateAbortComplete)
                m_recentlyAbortedChatSessionKey.clear();
            if (!completedChildOfSend) {
                m_activeChatRunId.clear();
                m_activeChatSessionKey.clear();
            }
            m_toolResultRefreshTimer.start();
            updateChatRunningForCurrentSession();
            if (!completedKey.isEmpty())
                syncCollaborationTaskStatus(completedKey);
            if (!sendKey.isEmpty() && !completedChildOfSend)
                markControllerTaskTerminal(sendKey);
            if (!sendKey.isEmpty())
                syncCollaborationTaskStatus(sendKey);
            schedulePostStreamSidebarRefresh();
            maybeShowControllerProducts();
            return;
        }
        return;
    }

    // ── ④ 其他事件：如有内容，作为完整消息发射 ──
    if (!r.content.isEmpty())
        emit chatMessageReceived(r.role, r.content, false);
}

/**
 * @brief 处理入站响应帧
 *
 * 响应路由机制：
 *   - 每个出站请求的 requestId 在发送时记录到 m_pendingRequests
 *   - 响应到达时，通过 id 查找原始方法名（take = 查找 + 移除）
 *   - 根据方法名将 payload 分发给对应的子类解析方法
 */
void GatewayClient::handleResponse(const QJsonObject &msg)
{
    const QString     id      = msg.value(QStringLiteral("id")).toString();
    const bool        ok      = msg.value(QStringLiteral("ok")).toBool(false);
    const QJsonObject payload = msg.value(QStringLiteral("payload")).toObject();
    const QJsonValue  errVal  = msg.value(QStringLiteral("error"));
    const int pendingBeforeTake = m_pendingRequests.size();
    const QString methodInMap = m_pendingRequests.value(id);

    // 从 pending 映射中取出并移除此请求的方法名
    const QString method = m_pendingRequests.take(id);
    qDebug() << "[Gateway][TRACE][RECV]"
             << "socket=" << reinterpret_cast<quintptr>(m_socket)
             << "id=" << id
             << "ok=" << ok
             << "methodMatched=" << (methodInMap.isEmpty() ? QStringLiteral("<MISS>") : methodInMap)
             << "pendingBefore=" << pendingBeforeTake
             << "pendingAfter=" << m_pendingRequests.size();
    if (method.isEmpty()) {
        qWarning() << "[Gateway] response id not found in pending map:" << id
                   << "payload size:" << QJsonDocument(payload).toJson(QJsonDocument::Compact).size();
    }

    // ── 非 connect 请求的错误处理 ──
    if (!ok && id != m_connectRequestId) {
        QString errMsg;
        if (errVal.isObject())
            errMsg = errVal.toObject()
                         .value(QStringLiteral("message")).toString();
        if (errMsg.isEmpty() && errVal.isString())
            errMsg = errVal.toString();
        if (errMsg.isEmpty())
            errMsg = QStringLiteral("Request failed (ok=false)");
        qWarning() << "[Gateway] error" << method << "id=" << id << errMsg;
        if (method == QLatin1String("config.get")
            || id == m_pendingKnowledgeBaseConfigMutationReqId) {
            qWarning().noquote() << "[KB-INIT][Gateway] RPC failed"
                                 << "method=" << method
                                 << "requestId=" << id
                                 << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                                 << "error=" << errMsg;
        }

        if (method == QLatin1String("agent.question.resolve")) {
            const QString questionRequestId = m_agentQuestionResolveReqIds.take(id);
            handleAgentQuestionResolveError(questionRequestId, errMsg);
            return;
        }
        if (method == QLatin1String("agent.question.log.get")) {
            m_agentQuestionLogReqSessions.remove(id);
            m_agentQuestionLogReqStartedMs.remove(id);
            qWarning().noquote() << "[Gateway][agent.question] log.get failed:" << errMsg;
            return;
        }

        if (method == QLatin1String("agents.create") && !m_pendingCreateName.isEmpty()) {
            emit agentCreated(m_pendingCreateName, false, errMsg, false);
            m_pendingCreateName.clear();
            m_pendingCreateWorkspace.clear();
            m_pendingCreateIdentityMarkdown.clear();
            m_pendingAgentCreateForChat = false;
            m_pendingFirstChatMessage.clear();
            m_pendingFirstChatSessionCreateReqId.clear();
            m_pendingBootstrapChatMessage.clear();
            clearPendingCronDedicatedAgent();
        }
        if (method == QLatin1String("cron.add")) {
            m_pendingCronTaskSessions.remove(id);
        }
        if (method == QLatin1String("docxTemplates.list")) {
            m_docxTemplatesLoading = false;
            emit docxTemplatesLoadStateChanged();
        }
        if (method == QLatin1String("agents.delete") && !m_pendingDeleteId.isEmpty()) {
            emit agentDeleted(m_pendingDeleteId, false, errMsg);
            m_pendingDeleteId.clear();
        }
        if (method == QLatin1String("sessions.create")) {
            if (id == m_session.newSessionReqId())
                m_session.clearNewSessionReqId();
            if (id == m_pendingFirstChatSessionCreateReqId) {
                m_pendingFirstChatSessionCreateReqId.clear();
                m_pendingAgentCreateForChat = false;
                m_pendingFirstChatMessage.clear();
            }
        }

        const bool isSessionOutputDirPatch =
            method == QLatin1String("sessions.patch")
            && m_pendingSessionOutputPatches.contains(id);
        PendingSessionOutputPatch failedOutputPatch;
        if (isSessionOutputDirPatch) {
            failedOutputPatch = m_pendingSessionOutputPatches.take(id);
        }

        m_sidebarTitleHistReqAgent.remove(id);
        m_sidebarTitleHistReqBatch.remove(id);
        m_sessionTitleHistReqSession.remove(id);
        m_sessionTitleHistReqBatch.remove(id);
        const PendingCronRunsRequest failedCronRuns =
            m_cronConversationRunsRequests.take(id);
        if (!failedCronRuns.taskSessionKey.isEmpty()
            && failedCronRuns.generation == m_cronHistoryGeneration
            && failedCronRuns.taskSessionKey == m_currentTaskSessionKey
            && failedCronRuns.taskSessionKey == m_currentViewSessionKey) {
            m_viewHistoryRequestId = requestChatHistory(failedCronRuns.taskSessionKey);
        }
        completeCronTaskHistoryPart(id, QVariantList(), false);
        const QString failedChatSession = m_chatSendReqSession.take(id);
        m_toolResultRefreshReqSessions.remove(id);
        m_visibleHistoryRefreshReqSessions.remove(id);
        m_chatHistoryReqSessions.remove(id);
        if (id == m_viewHistoryRequestId && !m_viewHistorySessionKey.isEmpty()) {
            const QString failedSession = m_viewHistorySessionKey;
            m_viewHistorySessionKey.clear();
            m_viewHistoryRequestId.clear();
            if (failedSession == currentUiSessionKey())
                emit historyLoadFailed(failedSession);
        }
        if (method == QLatin1String("chat.history"))
            return;
        if (!failedChatSession.isEmpty()) {
            setTaskSessionFailed(failedChatSession);
            m_chatRunningSessionKeys.remove(failedChatSession);
            syncCollaborationTaskStatus(failedChatSession);
        }
        m_chatSendReqMessage.remove(id);

        if (m_chatAbortReqSession.contains(id)) {
            m_chatAbortReqSession.remove(id);
        }
        if (method == QLatin1String("chat.send")) {
            m_activeChatRunId.clear();
            m_activeChatSessionKey.clear();
            updateChatRunningForCurrentSession();
        }

        if (method == QLatin1String("config.patch")) {
            if (m_skillInstallBusy) {
                m_skillInstallBusy = false;
                emit skillInstallBusyChanged();
            }
        }
        if (id == m_pendingToolPolicyMutationReqId) {
            m_pendingToolPolicyMutationReqId.clear();
            if (!m_toolPolicyRetried && looksLikeConfigHashStaleError(errMsg)) {
                m_toolPolicyRetried = true;
                refreshPendingToolPolicy();
            } else {
                finishToolPolicy(errMsg);
            }
            return;
        }
        if (id == m_pendingToolPolicyConfigGetReqId) {
            finishToolPolicy(errMsg);
            return;
        }

        if (id == m_pendingKnowledgeBaseConfigMutationReqId) {
            m_pendingKnowledgeBaseConfigMutationReqId.clear();
            if (looksLikeConfigHashStaleError(errMsg)) {
                qWarning().noquote() << "[KB-INIT][Gateway] config.set baseHash stale; requesting a fresh config snapshot";
                m_knowledgeBaseConfigMutationAwaitingRetry = true;
            } else {
                m_knowledgeBaseConfigMutationAwaitingRetry = false;
                m_knowledgeBaseAwaitingRestart = false;
                m_knowledgeBaseRestartObserved = false;
                setKnowledgeBaseDataDirState(
                    false, QStringLiteral("知识库目录切换失败：%1").arg(errMsg));
            }
        }

        // sessions.patch 失败 → 清空"用户意图"，让下拉框回退到 currentModel
        // 显示真实的服务端状态，避免用户误以为切换成功
        if (method == QLatin1String("sessions.patch")
            && !isSessionOutputDirPatch
            && !m_pendingSessionModelId.isEmpty()) {
            m_pendingSessionModelId.clear();
            emit pendingSessionModelIdChanged();
        }

        if (looksLikeConfigHashStaleError(errMsg)
            && (method == QLatin1String("config.set")
                || method == QLatin1String("config.patch"))) {
            if (m_configHashRetryInFlight) {
                m_configHashRetryInFlight = false;
                m_configHashRetryAfterGet = false;
            } else if (!m_configHashRetryAfterGet) {
                m_configHashRetryAfterGet = true;
                qDebug() << "[Gateway] config hash stale; scheduling config.get + retry";
                refreshMcpList();
                return;
            }
        }

        if ((method == QLatin1String("config.set") || method == QLatin1String("config.patch"))
            && m_configHashRetryInFlight) {
            m_configHashRetryInFlight = false;
            m_configHashRetryAfterGet = false;
        }

        if (method == QLatin1String("config.set")
            && m_collabAllowConfigSetReqIds.remove(id)) {
            const QString failedTaskKey = m_pendingCollabControllerSessionKey;
            clearPendingCollaborationSend();
            setTaskSessionFailed(failedTaskKey);
        }

        if (method == QLatin1String("sessions.create")) {
            const QString key = m_pendingSessionsCreateReqSession.take(id);
            if (!key.isEmpty()) {
                m_pendingCreatedSessionMessages.remove(key);
                setTaskSessionRunning(key, false);
                m_localOnlyTaskSessionKeys.remove(key);
                softDeleteTaskSessionLocal(key);
            }
        }

        if (isSessionOutputDirPatch) {
            qWarning() << "[Gateway] sessionOutputDir unsupported; sending with local workspace tracking";
            sendChatMessageNow(failedOutputPatch.sessionKey,
                               failedOutputPatch.message);
            return;
        }

        emit errorOccurred(errMsg);
        return;
    }

    // ── connect 握手响应 ──
    if (id == m_connectRequestId) {
        if (!ok) {
            QString errMsg;
            QJsonObject errObject;
            QJsonObject details;
            if (errVal.isObject()) {
                errObject = errVal.toObject();
                details = errObject.value(QStringLiteral("details")).toObject();
                errMsg = errObject.value(QStringLiteral("message")).toString();
            }
            if (errMsg.isEmpty() && errVal.isString())
                errMsg = errVal.toString();

            QString errorCode = details.value(QStringLiteral("code")).toString().trimmed();
            if (errorCode.isEmpty())
                errorCode = errObject.value(QStringLiteral("code")).toString().trimmed();
            const QString authReason = details.value(QStringLiteral("authReason"))
                                           .toString().trimmed();
            const bool authRateLimited = errorCode == QLatin1String("AUTH_RATE_LIMITED")
                                         || authReason == QLatin1String("rate_limited");
            const bool authenticationFailure = authRateLimited
                || errorCode.startsWith(QLatin1String("AUTH_"))
                || errMsg.contains(QLatin1String("unauthorized"), Qt::CaseInsensitive);
            logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.handshake-rejected"),
                QStringLiteral("attempt=%1 code=%2 authenticationFailure=%3 rateLimited=%4")
                    .arg(m_gatewayConnectAttempt).arg(gatewayErrorCodeForLog(errorCode))
                    .arg(authenticationFailure).arg(authRateLimited));

            if (authRateLimited) {
                int retryDelayMs = details.value(QStringLiteral("retryAfterMs")).toInt();
                if (retryDelayMs <= 0) {
                    const qint64 retryAfterSeconds =
                        details.value(QStringLiteral("retryAfterSeconds")).toInt();
                    if (retryAfterSeconds > 0)
                        retryDelayMs = static_cast<int>(
                            std::min<qint64>(retryAfterSeconds * 1000,
                                             15 * 60 * 1000));
                }
                // Current gateways can omit retryAfter. Five minutes prevents
                // the old five-second loop from extending the limiter.
                if (retryDelayMs <= 0)
                    retryDelayMs = 5 * 60 * 1000;
                m_pendingReconnectDelayMs = std::clamp(retryDelayMs, 30000, 15 * 60 * 1000);
                qWarning() << "[Gateway] authentication rate limited; retry delayed by"
                           << m_pendingReconnectDelayMs << "ms";
            } else if (authenticationFailure) {
                // Invalid credentials cannot recover through repeated attempts.
                // A manual connection or application restart clears this flag.
                m_userRequestedDisconnect = true;
                qWarning() << "[Gateway] authentication failed; auto-reconnect paused";
            }
            qWarning().noquote() << "[KB-INIT][Gateway] protocol handshake rejected:" << sanitizeGatewayDiagnostic(errMsg);
            qWarning() << "[Gateway] connect failed:" << sanitizeGatewayDiagnostic(errMsg);
            emit errorOccurred(errMsg);
            m_socket->abort();
            return;
        }
        // 握手成功：切换到 Connected，自动加载所有初始数据
        qInfo() << "[KB-INIT][Gateway] protocol handshake complete";
        qDebug() << "[Gateway] handshake complete!";
        logLocalGatewayEvent(m_lastConnectedWsUrl, QStringLiteral("connection.handshake-succeeded"),
            QStringLiteral("attempt=%1").arg(m_gatewayConnectAttempt));
        m_autoReconnectFailureCount = 0;
        if (isPackagedLocalGateway(m_lastConnectedWsUrl))
            m_localGatewayAvailable = true;
        setState(Connected);
        if (m_skillInstallBusy) {
            m_skillInstallBusy = false;
            emit skillInstallBusyChanged();
        }
        refreshAgents();
        refreshSessions();
        refreshModels();
        refreshMcpList();
        refreshToolsCatalog(QString());
        refreshDocxTemplates();
        refreshSkillMarketFolders();
        if (toolPolicyBusy() && !m_toolInstallBusy)
            refreshPendingToolPolicy();
        // 重连后：把断线前已经凑齐答案但还没发出去的 resolve 补发；
        // 对当前会话补拉离线期间发生的超时裁决日志；并恢复仍待答的问题卡。
        flushPendingAgentQuestionResolves();
        syncPendingAgentQuestionsForCurrentSession();
        m_agentQuestionLogRefreshTimer.start();
        return;
    }

    // ── 业务响应路由 ──
    qDebug().noquote()
        << "[Gateway] <<" << method << "id=" << id
        << QString::fromUtf8(
               QJsonDocument(payload).toJson(QJsonDocument::Compact))
               .left(500);

    if (method == QLatin1String("agent.question.resolve")) {
        m_agentQuestionResolveReqIds.remove(id);
        return;
    }
    if (method == QLatin1String("agent.question.log.get")) {
        handleAgentQuestionLogResponse(id, payload);
        return;
    }

    // sessions.list 响应 → 委托 WsSession 解析
    if (method == QLatin1String("sessions.list")) {
        m_session.parseSessionsResponse(payload);
        // The list carries the effective model for each session. Use it when
        // the active session changes; explicit pending selections still win.
        if (m_pendingSessionModelId.isEmpty()) {
            const QVariantMap current = sessionInfoByKey(m_session.currentSessionKey());
            if (!current.isEmpty()
                && (current.contains(QStringLiteral("model"))
                    || current.contains(QStringLiteral("modelProvider")))) {
                m_currentModel.clear();
                m_currentModel[QStringLiteral("model")] =
                    current.value(QStringLiteral("model"));
                m_currentModel[QStringLiteral("modelProvider")] =
                    current.value(QStringLiteral("modelProvider"));
                emit currentModelChanged();
            }
        }
        emit sessionsChanged();
        if (!m_currentTaskSessionKey.trimmed().isEmpty())
            emit collaborationParticipantsChanged();
        if (mergeSessionHintsIntoAgentList())
            emit agentListChanged();
        // 不在此处拉侧栏首句：点击任务会 refreshSessions → 若这里全量 chat.history
        // 会对每个 agent 发请求并多次 agentListChanged，列表会像「每次刷新」。
        return;
    }

    // sessions.delete 响应 → 刷新列表
    if (method == QLatin1String("sessions.delete")) {
        qDebug() << "[Gateway] session deleted, refreshing list...";
        refreshSessions();
        emit collaborationParticipantsChanged();
        emit sessionCreated();
        return;
    }

    if (method == QLatin1String("sessions.create")) {
        QString key = m_pendingSessionsCreateReqSession.take(id);
        if (key.isEmpty())
            key = payload.value(QStringLiteral("key")).toString();
        if (!key.isEmpty()) {
            m_localOnlyTaskSessionKeys.remove(key);
            touchTaskSessionLocal(key);
            const QString pendingMessage =
                m_pendingCreatedSessionMessages.take(key);
            if (!pendingMessage.isEmpty()) {
                const QString outputDir = taskSessionInfoByKey(key)
                    .value(QStringLiteral("workspace")).toString();
                patchSessionOutputDirBeforeSend(key, outputDir, pendingMessage);
            }
        }
        refreshSessions();
        emit collaborationParticipantsChanged();
        emit sessionCreated();
        return;
    }

    // messages.list 响应 → 委托 WsSession 解析 + 发射历史加载信号
    if (method == QLatin1String("messages.list")) {
        if (!m_viewHistorySessionKey.isEmpty())
            return;
        int messageCount = payload.value(QStringLiteral("messages")).toArray().size();
        if (messageCount == 0)
            messageCount = payload.value(QStringLiteral("items")).toArray().size();
        if (messageCount == 0)
            messageCount = payload.value(QStringLiteral("data")).toArray().size();
        qDebug() << "[Gateway][TRACE][HISTORY]"
                 << "sessionKey=" << payload.value(QStringLiteral("sessionKey")).toString()
                 << "messages=" << messageCount
                 << "hasMore=" << payload.value(QStringLiteral("hasMore")).toBool(false)
                 << "nextCursor=" << payload.value(QStringLiteral("nextCursor")).toString();
        const QVariantList history =
            m_session.parseHistoryResponse(payload);
        const QString currentView = currentUiSessionKey();
        QVariantList visible = history;
        if (!currentView.isEmpty() && currentView == m_currentTaskSessionKey)
            visible = filterControllerHistory(history);
        emit historyLoaded(visible);
        return;
    }

    // agents.create 响应 → 创建成功，刷新列表
    if (method == QLatin1String("agents.create")) {
        const QString agentId = payload.value(QStringLiteral("agentId")).toString();

        m_pendingCreateName.clear();

        QString bootstrapMsg;
        if (m_pendingAgentCreateForChat) {
            m_pendingAgentCreateForChat = false;
            bootstrapMsg = m_pendingFirstChatMessage;
            m_pendingFirstChatMessage.clear();
        }

        const bool doBootstrap = !bootstrapMsg.isEmpty() && !agentId.isEmpty();

        if (!agentId.isEmpty()) {
            m_pendingProfileFullAgentId = agentId;
            m_expectingToolPolicyApplyForAgentId = agentId;
            refreshMcpList();
        }

        if (doBootstrap) {
            m_newAgentSidebarId    = agentId;
            m_newAgentSidebarTitle = bootstrapMsg.left(120);
            m_newAgentSidebarTs    = QDateTime::currentMSecsSinceEpoch();
            applyAgentSwitch(agentId, false);
        }

        if (!m_pendingCreateIdentityMarkdown.trimmed().isEmpty()) {
            QString ws = m_pendingCreateWorkspace.isEmpty()
                ? payload.value(QStringLiteral("workspace")).toString()
                : m_pendingCreateWorkspace;
            ws = expandTildePath(ws);
            QDir dir(ws);
            if (!dir.exists())
                dir.mkpath(QStringLiteral("."));
            QFile identityFile(dir.filePath(QStringLiteral("IDENTITY.md")));
            if (identityFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
                QTextStream ts(&identityFile);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
                ts.setCodec("UTF-8");
#endif
                ts << m_pendingCreateIdentityMarkdown;
                if (!m_pendingCreateIdentityMarkdown.endsWith(QLatin1Char('\n')))
                    ts << '\n';
                identityFile.close();
                qDebug().noquote() << "[Gateway] wrote custom IDENTITY.md:" << identityFile.fileName();
            } else {
                emit errorOccurred(QStringLiteral("\u65e0\u6cd5\u5199\u5165 IDENTITY.md: %1")
                    .arg(identityFile.errorString()));
            }
            m_pendingCreateIdentityMarkdown.clear();
        }

        qDebug() << "[Gateway] agents.create ok:" << agentId;
        emit agentCreated(agentId, true,
            QStringLiteral("agent \"%1\" \u521b\u5efa\u6210\u529f").arg(agentId),
            doBootstrap);
        refreshAgents();
        refreshSessions();

        if (doBootstrap) {
            // 延迟到 config.set（deny 列表）发送后再发 chat.send，
            // 否则首条消息处理时 deny 列表尚未生效
            m_pendingBootstrapChatMessage = bootstrapMsg;
        }
        m_pendingCreateWorkspace.clear();
        m_pendingCreateIdentityMarkdown.clear();

        // 在日志与 agentCreated 之后再发 cron.add，避免控制台顺序像「定时任务先于 agent」
        if (m_cronAwaitingDedicatedAgent) {
            if (!agentId.isEmpty())
                sendPendingCronAddWithAgentId(agentId);
            else
                clearPendingCronDedicatedAgent();
        }
        return;
    }

    // agents.delete 响应 → 删除成功，刷新列表
    if (method == QLatin1String("agents.delete")) {
        const QString agentId = payload.value(QStringLiteral("agentId")).toString();
        const int removedBindings =
            payload.value(QStringLiteral("removedBindings")).toInt(0);
        m_pendingDeleteId.clear();

        qDebug() << "[Gateway] agents.delete ok:" << agentId
                 << "removedBindings:" << removedBindings;
        emit agentDeleted(agentId, true,
            QStringLiteral("agent \"%1\" \u5df2\u5220\u9664").arg(agentId));
        refreshAgents();
        return;
    }

    if (method == QLatin1String("agents.update")) {
        const QString agentId = payload.value(QStringLiteral("agentId")).toString();
        qDebug() << "[Gateway] agents.update ok:" << agentId;
        refreshMcpList();
        refreshAgents();
        return;
    }

    // agents.list 响应 → 解析 agent 列表
    if (method == QLatin1String("agents.list")) {
        m_agentList.clear();
        m_defaultAgentId = payload.value(QStringLiteral("defaultId")).toString();
        const QString mainKey = payload.value(QStringLiteral("mainKey")).toString();

        const QJsonArray agents = payload.value(QStringLiteral("agents")).toArray();
        for (const QJsonValue &v : agents) {
            const QJsonObject a = v.toObject();
            const QString id = a.value(QStringLiteral("id")).toString();
            if (id.isEmpty()) continue;

            QString name = a.value(QStringLiteral("name")).toString();
            if (name.isEmpty()) name = id;

            QVariantMap entry;
            entry[QStringLiteral("id")]         = id;
            entry[QStringLiteral("name")]       = name;
            entry[QStringLiteral("sessionKey")] =
                QStringLiteral("agent:%1:main").arg(id);
            entry[QStringLiteral("isDefault")]  = (id == m_defaultAgentId);
            const QVariantMap intro = loadAgentIntro(id);
            entry[QStringLiteral("intro")] = intro;
            QString description = intro.value(QStringLiteral("description")).toString().trimmed();
            if (description.isEmpty())
                description = intro.value(QStringLiteral("intro")).toString().trimmed();
            entry[QStringLiteral("description")] = description;
            QString workspace = a.value(QStringLiteral("workspace")).toString().trimmed();
            if (workspace.isEmpty()) {
                const auto workspaceIt = m_agentWorkspaceById.constFind(id);
                if (workspaceIt != m_agentWorkspaceById.cend())
                    workspace = workspaceIt.value().trimmed();
                else if (id == m_defaultAgentId)
                    workspace = m_agentsDefaultWorkspace.trimmed();
            }
            entry[QStringLiteral("workspace")] = workspace;
            entry[QStringLiteral("identity")] =
                a.value(QStringLiteral("identity")).toObject().toVariantMap();
            QVariantList subagentIds;
            const QStringList configuredSubagents = m_agentSubagentsById.value(id);
            for (const QString &subagentId : configuredSubagents)
                subagentIds.append(subagentId);
            entry[QStringLiteral("subagents")] = subagentIds;

            m_agentList.append(entry);
        }

        qDebug() << "[Gateway] agents.list: found" << m_agentList.count()
                 << "agents, default:" << m_defaultAgentId
                 << "mainKey:" << mainKey;
        mergeSessionHintsIntoAgentList();

        if (!m_newAgentSidebarId.isEmpty()) {
            for (int i = 0; i < m_agentList.size(); ++i) {
                QVariantMap row = m_agentList[i].toMap();
                if (row.value(QStringLiteral("id")).toString() == m_newAgentSidebarId) {
                    if (!m_newAgentSidebarTitle.isEmpty())
                        row[QStringLiteral("activeSessionTitle")] = m_newAgentSidebarTitle;
                    if (m_newAgentSidebarTs > 0)
                        row[QStringLiteral("activeSessionDisplayAt")] =
                            QVariant(static_cast<qlonglong>(m_newAgentSidebarTs));
                    m_agentList[i] = row;
                    break;
                }
            }
            m_newAgentSidebarId.clear();
            m_newAgentSidebarTitle.clear();
            m_newAgentSidebarTs = 0;
        }

        // 侧栏「任务记录」：与网关 agents 数组顺序相反展示（新项在上 / 或符合产品期望的倒序）
        std::reverse(m_agentList.begin(), m_agentList.end());

        emit agentListChanged();
        if (!m_currentTaskSessionKey.trimmed().isEmpty())
            emit collaborationParticipantsChanged();
        scheduleAgentListFirstUserTitles();
        return;
    }

    // agent.identity.get 响应 → 解析身份并通知
    // 服务端 identity 不含 workspace，从 config.get 缓存的 agents.list 补全
    if (method == QLatin1String("agent.identity.get")) {
        m_agentIdentity = m_session.parseAgentIdentityResponse(payload);
        const QString aid =
            m_agentIdentity.value(QStringLiteral("agentId")).toString().trimmed();
        const QString ws = resolveWorkspacePathForAgentId(aid);
        if (!ws.isEmpty())
            m_agentIdentity.insert(QStringLiteral("workspace"), ws);
        emit agentIdentityChanged();
        return;
    }

    // chat.history 响应 → 侧栏首句预取 / 工具结果补拉 / 当前会话历史
    if (method == QLatin1String("chat.history")) {
        processCronToolHistory(payload);
        const QVariantList history =
            m_session.parseHistoryResponse(payload);

        if (completeCronTaskHistoryPart(id, history))
            return;

        const QString sidebarAgent = m_sidebarTitleHistReqAgent.take(id);
        const quint64 reqBatch = m_sidebarTitleHistReqBatch.take(id);
        const QString titleSession = m_sessionTitleHistReqSession.take(id);
        const quint64 titleReqBatch = m_sessionTitleHistReqBatch.take(id);

        if (!sidebarAgent.isEmpty()) {
            if (reqBatch == m_sidebarTitleBatchGen) {
                const QString first = firstUserMessageFromHistoryList(history);
                if (!first.isEmpty())
                    setAgentListSidebarTitle(sidebarAgent, first);
            }
            return;
        }

        if (!titleSession.isEmpty()) {
            if (titleReqBatch == m_sessionTitleBatchGen) {
                const QString first = firstUserMessageFromHistoryList(history);
                if (!first.isEmpty())
                    refreshSessions();
            }
            return;
        }

        // 工具结果补拉及可见会话轮询：只向当前会话发送合并快照，不重置模型
        const QString toolResultSession =
            m_toolResultRefreshReqSessions.take(id);
        const QString refreshSession =
            m_visibleHistoryRefreshReqSessions.take(id);
        if (!toolResultSession.isEmpty() || !refreshSession.isEmpty()) {
            const QString requestSession = !refreshSession.isEmpty()
                ? refreshSession : toolResultSession;
            const QString currentView = currentUiSessionKey();
            if (requestSession == currentView && m_viewHistorySessionKey != currentView) {
                QVariantList visible = history;
                if (currentView == m_currentTaskSessionKey)
                    visible = filterControllerHistory(history);
                visible = restoreSessionArtifacts(currentView, visible);
                emit conversationHistoryRefreshed(visible);
            }
            return;
        }

        const QString historySession = m_chatHistoryReqSessions.take(id);
        const QString currentView = currentUiSessionKey();
        if (historySession.isEmpty() || historySession != currentView)
            return;
        if (m_viewHistorySessionKey == currentView) {
            if (id != m_viewHistoryRequestId)
                return;
            m_viewHistorySessionKey.clear();
            m_viewHistoryRequestId.clear();
        }

        QVariantList visible = history;
        if (currentView == m_currentTaskSessionKey)
            visible = filterControllerHistory(history);
        emit historyLoaded(visible);
        return;
    }

    // skills.status 响应 → 委托 WsSkill 解析
    if (method == QLatin1String("skills.status")) {
        m_skill.parseSkillsStatusResponse(payload);
        emit skillListChanged();
        return;
    }

    // skills.update 响应 → 更新本地缓存并通知
    if (method == QLatin1String("skills.update")) {
        const QString key = m_skill.parseSkillUpdateResponse(payload);
        if (!key.isEmpty()) {
            emit skillListChanged();
            // 查找更新后的状态
            const QVariantList skills = m_skill.skillList();
            for (const QVariant &v : skills) {
                const QVariantMap s = v.toMap();
                if (s.value(QStringLiteral("skillKey")).toString() == key) {
                    emit skillUpdated(key,
                        s.value(QStringLiteral("enabled")).toBool());
                    break;
                }
            }
        }
        // 服务端会改写 openclaw.json（skills.entries），使 baseHash 变化；需刷新快照否则后续 config.set 会失败
        refreshMcpList();
        return;
    }

    // ── 定时任务相关响应 ──

    // cron.list 响应 → 委托 WsScheduledTask 解析
    if (method == QLatin1String("cron.list")) {
        m_scheduledTask.parseJobListResponse(payload);
        reconcilePendingCronToolCallsWithJobs();
        reconcileCronTaskSessionsWithJobs();
        emit cronJobsChanged();
        return;
    }

    // cron.status 响应
    if (method == QLatin1String("cron.status")) {
        m_scheduledTask.parseCronStatusResponse(payload);
        emit cronStatusChanged();
        return;
    }

    // cron.add 响应 → 新任务入缓存
    if (method == QLatin1String("cron.add")) {
        const QString jobId = m_scheduledTask.parseJobAddResponse(payload);
        if (!jobId.isEmpty()) {
            const PendingCronTaskSession pending =
                m_pendingCronTaskSessions.take(id);
            upsertCronJobOwnershipLocal(jobId, pending.userId);
            if (pending.userId == m_taskSessionUserId) {
                createCronTaskSessionLocal(jobId, pending.agentId, pending.jobName,
                                           pending.workspace);
            }
            emit cronJobsChanged();
            emit cronJobAdded(jobId);
        }
        return;
    }

    // cron.update 响应 → 更新缓存
    if (method == QLatin1String("cron.update")) {
        const QString jobId = m_scheduledTask.parseJobUpdateResponse(payload);
        if (!jobId.isEmpty()) {
            emit cronJobsChanged();
            emit cronJobUpdated(jobId);
        }
        return;
    }

    // cron.remove 响应 → 从缓存移除
    if (method == QLatin1String("cron.remove")) {
        const QString jobId = m_scheduledTask.lastOperatedJobId();
        if (m_scheduledTask.parseJobRemoveResponse(jobId, payload)) {
            softDeleteCronJobOwnershipLocal(jobId);
            softDeleteCronTaskSessionsForJob(jobId);
            emit cronJobsChanged();
            emit cronJobRemoved(jobId);
        }
        m_scheduledTask.clearLastOperatedJobId();
        return;
    }

    // cron.run 响应 → 手动触发结果
    if (method == QLatin1String("cron.run")) {
        m_scheduledTask.parseRunResponse(payload);
        const QString jobId = m_scheduledTask.lastOperatedJobId();
        if (!jobId.isEmpty())
            emit cronRunTriggered(jobId);
        m_scheduledTask.clearLastOperatedJobId();
        return;
    }

    // cron.runs 响应 → 执行记录
    if (method == QLatin1String("cron.runs")) {
        m_scheduledTask.parseRunsResponse(payload);
        QVariantList ownedRuns;
        for (const QVariant &v : m_scheduledTask.runList()) {
            const QString jobId =
                v.toMap().value(QStringLiteral("jobId")).toString().trimmed();
            if (m_currentUserCronJobIds.contains(jobId))
                ownedRuns.append(v);
        }
        const PendingCronRunsRequest cronRunsRequest =
            m_cronConversationRunsRequests.take(id);
        if (!cronRunsRequest.taskSessionKey.isEmpty()
            && cronRunsRequest.generation == m_cronHistoryGeneration) {
            startCronTaskHistoryMerge(cronRunsRequest.taskSessionKey, ownedRuns);
        }
        emit cronRunsLoaded(ownedRuns);
        return;
    }

    // tools.catalog → 展平工具组，并按当前 config 快照应用 tools 策略
    if (method == QLatin1String("tools.catalog")) {
        m_tools.parseToolsCatalogResponse(payload);
        if (!m_lastConfigSnapshot.isEmpty()) {
            QString aid = m_tools.catalogAgentId().trimmed();
            if (aid.isEmpty())
                aid = m_defaultAgentId;
            m_tools.applyToolPolicyFromConfig(m_lastConfigSnapshot, aid);
        }
        emit toolListChanged();
        return;
    }

    if (method == QLatin1String("docxTemplates.list")) {
        QVariantList templates;
        const QJsonArray rows = payload.value(QStringLiteral("templates")).toArray();
        for (const QJsonValue &value : rows) {
            const QJsonObject source = value.toObject();
            const QString templateId = source.value(QStringLiteral("id")).toString().trimmed();
            if (templateId.isEmpty() || templateId == QLatin1String("17"))
                continue;

            QString category = source.value(QStringLiteral("category")).toString().trimmed();
            category.remove(QLatin1Char(' '));
            QVariantMap row;
            row[QStringLiteral("id")] = templateId;
            row[QStringLiteral("name")] = source.value(QStringLiteral("name")).toString();
            row[QStringLiteral("category")] = category;
            row[QStringLiteral("description")] =
                source.value(QStringLiteral("description")).toString();
            row[QStringLiteral("detail")] = row.value(QStringLiteral("description"));
            row[QStringLiteral("introduction")] = source.value(QStringLiteral("introduction")).toString();
            if (row.value(QStringLiteral("introduction")).toString().isEmpty())
                row[QStringLiteral("introduction")] = source.value(QStringLiteral("intro")).toString();
            row[QStringLiteral("triggerScene")] = source.value(QStringLiteral("triggerScene")).toString();
            if (row.value(QStringLiteral("triggerScene")).toString().isEmpty())
                row[QStringLiteral("triggerScene")] = source.value(QStringLiteral("trigger_scene")).toString();
            row[QStringLiteral("structureFramework")] = source.value(QStringLiteral("structureFramework")).toString();
            if (row.value(QStringLiteral("structureFramework")).toString().isEmpty())
                row[QStringLiteral("structureFramework")] = source.value(QStringLiteral("structure_framework")).toString();
            if (row.value(QStringLiteral("structureFramework")).toString().isEmpty())
                row[QStringLiteral("structureFramework")] = source.value(QStringLiteral("structure")).toString();
            if (row.value(QStringLiteral("structureFramework")).toString().isEmpty())
                row[QStringLiteral("structureFramework")] = source.value(QStringLiteral("framework")).toString();
            row[QStringLiteral("previewUrl")] =
                source.value(QStringLiteral("previewUrl")).toString();
            templates.append(row);
        }
        m_docxTemplates = templates;
        m_docxTemplatesLoading = false;
        emit docxTemplatesChanged();
        emit docxTemplatesLoadStateChanged();
        qDebug() << "[Gateway] docxTemplates.list:" << templates.count() << "templates";
        return;
    }

    // config.get → 更新 baseHash 与 mcp.servers 列表
    if (method == QLatin1String("config.get")) {
        qInfo().noquote() << "[KB-INIT][Gateway] config.get response received"
                          << "requestId=" << id
                          << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                          << "hasHash=" << !payload.value(QStringLiteral("hash")).toString().trimmed().isEmpty();
        applyMcpListFromConfigGetPayload(payload);
        emit mcpListChanged();
        if (id == m_pendingToolPolicyConfigGetReqId) {
            m_pendingToolPolicyConfigGetReqId.clear();
            if (payload.value(QStringLiteral("hash")).toString().trimmed().isEmpty())
                finishToolPolicy(QStringLiteral("无法读取最新工具配置"));
            else if (m_toolPolicySaved)
                finishToolPolicy();
            else
                applyPendingToolPolicy();
        }
        refreshAgents();
        return;
    }

    // config.set → 全量写入成功；KB dataDir 仍需等待 Gateway 重启并重连确认
    if (method == QLatin1String("config.set")) {
        if (id == m_pendingToolPolicyMutationReqId) {
            m_pendingToolPolicyMutationReqId.clear();
            m_toolPolicySaved = true;
            refreshPendingToolPolicy();
            return;
        }
        m_configHashRetryInFlight = false;
        m_configHashRetryAfterGet = false;
        qDebug() << "[Gateway] config.set ok, follow-up config.get";
        const bool wasCollabAllowConfigSet = m_collabAllowConfigSetReqIds.remove(id);
        if (id == m_pendingKnowledgeBaseConfigMutationReqId) {
            qInfo().noquote() << "[KB-INIT][Gateway] config.set accepted; waiting for Gateway restart and reconnect"
                              << "requestId=" << id
                              << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId);
            m_pendingKnowledgeBaseConfigMutationReqId.clear();
            m_knowledgeBaseConfigMutationAwaitingRetry = false;
            setKnowledgeBaseDataDirState(
                false, QStringLiteral("正在重启知识库服务..."));
        }

        // config.set 已被服务端处理完毕，deny 列表已生效，
        // 此时可以安全地发出新 agent 的首条消息
        if (!m_pendingBootstrapChatMessage.isEmpty()) {
            const QString msg = m_pendingBootstrapChatMessage;
            m_pendingBootstrapChatMessage.clear();
            sendChatMessage(msg);
        }
        if (wasCollabAllowConfigSet)
            sendPendingCollaborationChatNow();
        refreshMcpList();
        return;
    }

    // config.patch → Gateway 可能重启，再拉一次快照以刷新 hash / 列表
    if (method == QLatin1String("config.patch")) {
        m_configHashRetryInFlight = false;
        m_configHashRetryAfterGet = false;
        qDebug() << "[Gateway] config.patch ok, follow-up config.get";
        refreshMcpList();
        return;
    }

    // models.list 响应 → 解析可用模型列表
    if (method == QLatin1String("models.list")) {
        m_modelList.clear();

        // 支持多种 payload 格式：payload.models[] / payload 自身为数组 / payload.items[]
        QJsonArray arr = payload.value(QStringLiteral("models")).toArray();
        if (arr.isEmpty())
            arr = msg.value(QStringLiteral("payload")).toArray();
        if (arr.isEmpty())
            arr = payload.value(QStringLiteral("items")).toArray();
        if (arr.isEmpty())
            arr = payload.value(QStringLiteral("data")).toArray();

        for (const QJsonValue &v : arr) {
            const QJsonObject m = v.toObject();
            const QString id = m.value(QStringLiteral("id")).toString();
            if (id.isEmpty()) continue;

            QVariantMap entry;
            entry[QStringLiteral("id")]            = id;
            entry[QStringLiteral("name")]          = m.value(QStringLiteral("name")).toString(id);
            entry[QStringLiteral("provider")]      = m.value(QStringLiteral("provider")).toString();
            entry[QStringLiteral("contextWindow")] = m.value(QStringLiteral("contextWindow")).toInt();
            m_modelList.append(entry);
        }

        qDebug() << "[Gateway] models.list:" << m_modelList.count() << "models";
        emit modelListChanged();
        return;
    }

    // sessions.patch 响应 → 更新当前会话模型信息
    if (method == QLatin1String("sessions.patch")) {
        const auto outputPatchIt = m_pendingSessionOutputPatches.constFind(id);
        if (outputPatchIt != m_pendingSessionOutputPatches.cend()) {
            const PendingSessionOutputPatch pending = outputPatchIt.value();
            m_pendingSessionOutputPatches.remove(id);
            qDebug().noquote() << "[Gateway] sessions.patch sessionOutputDir ok, session:"
                               << pending.sessionKey;
            sendChatMessageNow(pending.sessionKey, pending.message);
            return;
        }
        // The gateway returns session overrides in entry and the effective
        // choice in resolved (not as top-level model/modelProvider fields).
        // Keep top-level parsing for compatibility with older gateways.
        const QJsonObject entry = payload.value(QStringLiteral("entry")).toObject();
        const QJsonObject resolved = payload.value(QStringLiteral("resolved")).toObject();
        const QString modelOverride =
            entry.value(QStringLiteral("modelOverride")).toString(
                payload.value(QStringLiteral("modelOverride")).toString());
        const QString providerOverride =
            entry.value(QStringLiteral("providerOverride")).toString(
                payload.value(QStringLiteral("providerOverride")).toString());
        const QString runtimeModel =
            resolved.value(QStringLiteral("model")).toString(
                payload.value(QStringLiteral("model")).toString());
        const QString runtimeProvider =
            resolved.value(QStringLiteral("modelProvider")).toString(
                payload.value(QStringLiteral("modelProvider")).toString());

        QString effectiveModel    = modelOverride.isEmpty() ? runtimeModel : modelOverride;
        QString effectiveProvider = providerOverride.isEmpty() ? runtimeProvider : providerOverride;

        // modelOverride 可能本身就是 "provider/id"；拆出来便于 QML 比较。
        if (!effectiveModel.isEmpty()) {
            const int slashIdx = effectiveModel.indexOf(QLatin1Char('/'));
            if (slashIdx > 0 && effectiveProvider.isEmpty())
                effectiveProvider = effectiveModel.left(slashIdx);
            if (slashIdx > 0 && !effectiveProvider.isEmpty()
                && effectiveModel.startsWith(effectiveProvider + QLatin1Char('/'))) {
                effectiveModel = effectiveModel.mid(effectiveProvider.size() + 1);
            }
        }

        m_currentModel.clear();
        m_currentModel[QStringLiteral("model")]            = effectiveModel;
        m_currentModel[QStringLiteral("modelProvider")]    = effectiveProvider;
        m_currentModel[QStringLiteral("modelOverride")]    = modelOverride;
        m_currentModel[QStringLiteral("providerOverride")] = providerOverride;

        qDebug() << "[Gateway] sessions.patch →"
                 << effectiveProvider << "/" << effectiveModel
                 << "(override:" << providerOverride << "/" << modelOverride
                 << ", runtime:" << runtimeProvider << "/" << runtimeModel << ")";
        emit currentModelChanged();

        // 服务端已确认本次模型切换，清空 pending（用户意图），
        // 后续 syncIndexFromGateway 会回退到 currentModel 渲染。
        if (!m_pendingSessionModelId.isEmpty()) {
            m_pendingSessionModelId.clear();
            emit pendingSessionModelIdChanged();
        }
        return;
    }

    // 其余 chat.send：只更新当前 agent 侧栏首句标题
    if (method == QLatin1String("chat.abort")) {
        const QString abortedSession = m_chatAbortReqSession.take(id);
        setTaskSessionCancelled(abortedSession);
        m_chatRunningSessionKeys.remove(abortedSession);
        syncCollaborationTaskStatus(abortedSession);
        if (!abortedSession.isEmpty())
            m_recentlyAbortedChatSessionKey = abortedSession;
        if (abortedSession.isEmpty()
            || m_activeChatSessionKey.isEmpty()
            || abortedSession == m_activeChatSessionKey) {
            m_activeChatRunId.clear();
            m_activeChatSessionKey.clear();
            updateChatRunningForCurrentSession();
            if (m_session.isStreaming()) {
                m_session.setStreaming(false);
                emit streamingFinished();
            }
        }
        return;
    }

    if (method == QLatin1String("chat.send")) {
        const QString sentSession = m_chatSendReqSession.take(id);
        m_chatSendReqMessage.remove(id);
        const QString responseRunId = payload.value(QStringLiteral("runId")).toString().trimmed();
        if (!responseRunId.isEmpty())
            m_activeChatRunId = responseRunId;
        refreshSessions();
        const QString key = sentSession.isEmpty() ? m_session.currentSessionKey() : sentSession;
        touchTaskSessionLocal(key);
        if (key.startsWith(QLatin1String("agent:"))) {
            const QStringList parts = key.split(QLatin1Char(':'));
            if (parts.size() >= 2 && !parts[1].isEmpty())
                refreshSidebarFirstUserTitleForAgent(parts[1]);
        }
        refreshSessions();
        return;
    }
}

// ═══════════════════════════════════════════════════════════════════════
//  5.5 结构化 chat 消息解析
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 解析 chat 事件中的结构化消息（含 toolCall / toolResult）
 *
 * OpenClaw 在实时会话中，chat 事件的 payload.data 可能是：
 *
 *  情况A — 助手消息（可能含工具调用）:
 *    data.message.role = "assistant"
 *    data.message.content = [{type:"text", text:"..."}, {type:"toolCall", ...}]
 *  或直接：
 *    data.role = "assistant"
 *    data.content = [...]
 *
 *  情况B — 工具结果：
 *    data.message.role = "toolResult"
 *    data.message.toolCallId / toolName / content
 *  或直接：
 *    data.role = "toolResult"
 *
 * @return true 如果检测到并处理了结构化内容（toolCall 或 toolResult）
 */
bool GatewayClient::handleStructuredChatEvent(const QJsonObject &payload)
{
    const QJsonObject data = payload.value(QStringLiteral("data")).toObject();

    QJsonObject msg = data.value(QStringLiteral("message")).toObject();
    if (msg.isEmpty()) msg = data;
    if (msg.isEmpty()) msg = payload.value(QStringLiteral("message")).toObject();
    if (msg.isEmpty()) {
        const QJsonArray messages = payload.value(QStringLiteral("messages")).toArray();
        if (!messages.isEmpty())
            msg = messages.last().toObject();
    }

    QString role = msg.value(QStringLiteral("role")).toString();
    if (ChatMessageVisibility::shouldHideMessage(msg))
        return true;
    const QString roleNorm = role.trimmed().toLower();
    if (roleNorm.isEmpty()) return false;

    // The server persists a synthetic gateway-injected assistant record when
    // aborting a run. Consume it if it arrives as a live event as well; it is
    // transcript bookkeeping and must not become a second chat bubble.
    const QString injectedModel = msg.value(QStringLiteral("model")).toString().trimmed();
    const QString injectedProvider = msg.value(QStringLiteral("provider")).toString().trimmed();
    const QString injectedApi = msg.value(QStringLiteral("api")).toString().trimmed();
    if (roleNorm == QLatin1String("assistant")
        && injectedModel.compare(QStringLiteral("gateway-injected"), Qt::CaseInsensitive) == 0
        && (injectedProvider.compare(QStringLiteral("openclaw"), Qt::CaseInsensitive) == 0
            || injectedApi.compare(QStringLiteral("openai-responses"), Qt::CaseInsensitive) == 0)) {
        return true;
    }

    // ── toolResult 消息 ──
    if (roleNorm == QLatin1String("toolresult")
        || roleNorm == QLatin1String("tool_result")) {
        const QString tcId  = msg.value(QStringLiteral("toolCallId")).toString();
        const QString tName = msg.value(QStringLiteral("toolName")).toString();
        const bool isErr    = msg.value(QStringLiteral("isError")).toBool(false);

        QString resultText;
        const QJsonValue contentVal = msg.value(QStringLiteral("content"));
        if (contentVal.isArray()) {
            const QJsonArray cArr = contentVal.toArray();
            for (const QJsonValue &cv : cArr) {
                const QJsonObject co = cv.toObject();
                if (co.value(QStringLiteral("type")).toString() == QLatin1String("text")) {
                    if (!resultText.isEmpty()) resultText += QLatin1Char('\n');
                    resultText += co.value(QStringLiteral("text")).toString();
                }
            }
        } else {
            resultText = contentVal.toString();
        }

        // content 为空时尝试 output / result 等备选字段
        if (resultText.isEmpty()) {
            const QJsonValue outVal = msg.value(QStringLiteral("output"));
            if (outVal.isString())
                resultText = outVal.toString();
            else if (outVal.isObject())
                resultText = QString::fromUtf8(
                    QJsonDocument(outVal.toObject()).toJson(QJsonDocument::Compact));
        }
        if (resultText.isEmpty()) {
            const QJsonValue resVal = msg.value(QStringLiteral("result"));
            if (resVal.isString())
                resultText = resVal.toString();
            else if (resVal.isObject())
                resultText = QString::fromUtf8(
                    QJsonDocument(resVal.toObject()).toJson(QJsonDocument::Compact));
        }

        qDebug().noquote() << "[Gateway] chat → toolResult:" << tName
                           << "error:" << isErr
                           << "len:" << resultText.length();

        refreshCollaborationSessionsAfterSpawn(tName, resultText);

        if (m_session.isStreaming()) {
            m_session.setStreaming(false);
            emit streamingFinished();
        }
        persistCronToolResult(tName, resultText, tcId, isErr);
        emitToolResultEvent(tName, resultText, tcId, isErr);

        // 防抖补拉历史，原地合并完整 toolResult 文本
        m_toolResultRefreshTimer.start();
        return true;
    }

    // ── 检查 content 数组是否包含 toolCall ──
    const QJsonValue contentVal = msg.value(QStringLiteral("content"));
    if (!contentVal.isArray()) return false;

    const QJsonArray cArr = contentVal.toArray();
    bool hasToolCall = false;

    for (const QJsonValue &cv : cArr) {
        const QJsonObject co = cv.toObject();
        const QString ctype = co.value(QStringLiteral("type")).toString().trimmed().toLower();
        if (ctype == QLatin1String("toolcall")
            || ctype == QLatin1String("tool_call")
            || ctype == QLatin1String("tool-use")
            || ctype == QLatin1String("tool_use"))
            hasToolCall = true;
    }

    // 如果没有 toolCall，让常规流程处理（可能是纯文本 chat 事件）
    if (!hasToolCall) return false;

    // ── 有 toolCall：结束 streaming 并逐项发射信号 ──
    if (m_session.isStreaming()) {
        m_session.setStreaming(false);
        emit streamingFinished();
    }

    for (const QJsonValue &cv : cArr) {
        const QJsonObject co = cv.toObject();
        const QString ctype = co.value(QStringLiteral("type")).toString().trimmed().toLower();

        if (ctype == QLatin1String("toolcall")
            || ctype == QLatin1String("tool_call")
            || ctype == QLatin1String("tool-use")
            || ctype == QLatin1String("tool_use")) {
            const QString tcId  = co.value(QStringLiteral("id")).toString();
            const QString tName = co.value(QStringLiteral("name")).toString();
            QJsonObject args = co.value(QStringLiteral("arguments")).toObject();
            QString argsStr;
            if (!args.isEmpty()) {
                argsStr = QString::fromUtf8(
                    QJsonDocument(args).toJson(QJsonDocument::Compact));
            } else if (co.value(QStringLiteral("arguments")).isString()) {
                argsStr = co.value(QStringLiteral("arguments")).toString();
            }
            const QString fullArgsStr = argsStr;
            if (argsStr.length() > 1000)
                argsStr = argsStr.left(1000) + QStringLiteral("...");

            qDebug().noquote() << "[Gateway] chat → toolCall:" << tName
                               << "id:" << tcId;
            rememberCronToolCall(tName, fullArgsStr, tcId);
            // imaging_viewer 的 path 在参数里，不能截断。
            const bool keepFullArgs = tName == QLatin1String("imaging_viewer");
            emitToolCallEvent(tName, keepFullArgs ? fullArgsStr : argsStr, tcId);
        }
        // text 条目不在这里重复发射，因为流式 delta 已经推送过了
    }

    return true;
}

// ═══════════════════════════════════════════════════════════════════════
//  6. 出站请求发送
// ═══════════════════════════════════════════════════════════════════════

QString GatewayClient::nextRequestId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

/**
 * @brief 统一的 RPC 请求发送接口
 *
 * 帧格式：
 *   {
 *     "type": "req",
 *     "id": "<uuid>",
 *     "method": "<rpc-method>",
 *     "params": { ... }
 *   }
 */
QString GatewayClient::sendRequest(const QString &method,
                                    const QJsonObject &params)
{
    const QString reqId = nextRequestId();

    // 记录到 pending 映射，响应到达时通过 id 回查方法名
    m_pendingRequests.insert(reqId, method);

    QJsonObject request;
    request[QStringLiteral("type")]   = QStringLiteral("req");
    request[QStringLiteral("id")]     = reqId;
    request[QStringLiteral("method")] = method;
    request[QStringLiteral("params")] = params;

    // 为了调试方便，使用缩进格式打印
    const QByteArray debugJson =
        QJsonDocument(request).toJson(QJsonDocument::Indented);
    qDebug().noquote() << "=== 发送请求 (" << method << ") ===";
    qDebug().noquote() << QString::fromUtf8(debugJson);

    // 发送时使用压缩格式以节省带宽
    const QByteArray json =
        QJsonDocument(request).toJson(QJsonDocument::Compact);
    m_socket->sendTextMessage(QString::fromUtf8(json));

    return reqId;
}

QString GatewayClient::sendConfigMutation(const QString &method, const QJsonObject &params)
{
    m_stashedConfigMutationMethod = method;
    m_stashedConfigMutationParams = params;
    return sendRequest(method, params);
}

bool GatewayClient::looksLikeConfigHashStaleError(const QString &errMsg)
{
    return errMsg.contains(QLatin1String("config changed since last load"))
        || errMsg.contains(QLatin1String("re-run config.get"))
        || errMsg.contains(QLatin1String("config base hash"));
}

void GatewayClient::maybeRetryStashedConfigMutationAfterGet()
{
    if (!m_configHashRetryAfterGet || m_stashedConfigMutationMethod.isEmpty())
        return;
    m_configHashRetryAfterGet = false;
    QJsonObject p = m_stashedConfigMutationParams;
    if (!m_configSnapshotHash.isEmpty())
        p[QStringLiteral("baseHash")] = m_configSnapshotHash;
    m_configHashRetryInFlight = true;
    qDebug() << "[Gateway] retrying" << m_stashedConfigMutationMethod << "with fresh baseHash";
    m_stashedConfigMutationParams = p;
    const QString reqId = sendRequest(m_stashedConfigMutationMethod, p);
    if (m_knowledgeBaseConfigMutationAwaitingRetry
        && m_stashedConfigMutationMethod == QLatin1String("config.set")) {
        m_knowledgeBaseConfigMutationAwaitingRetry = false;
        m_pendingKnowledgeBaseConfigMutationReqId = reqId;
    }
    if (m_stashedConfigMutationMethod == QLatin1String("config.set")
        && !m_pendingCollabControllerSessionKey.trimmed().isEmpty())
        m_collabAllowConfigSetReqIds.insert(reqId);
}

// ═══════════════════════════════════════════════════════════════════════
//  7. 业务方法（QML 调用入口）
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 加载当前会话的历史消息
 *
 * 前置条件：已连接（Connected）。
 * 请求参数由 WsSession::buildLoadHistoryParams() 构建。
 */
void GatewayClient::loadHistory()
{
    if (m_state != Connected) return;
    if (m_session.currentSessionKey().trimmed().isEmpty())
        return;
    sendRequest(QStringLiteral("messages.list"),
                m_session.buildLoadHistoryParams());
}

void GatewayClient::clearInterruptedRunState(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty())
        return;
    const QVariantMap task = taskSessionInfoByKey(key);
    if (task.isEmpty())
        return;
    const bool markedRunning =
        task.value(QStringLiteral("taskStatus")).toString() == QLatin1String("running");
    if (!m_chatRunningSessionKeys.contains(key) && !markedRunning)
        return;
    // 网关在工具执行期间重启后不会再有 chat 终止事件；历史里那条合成中断结果
    // 就是这次 run 的终点，本地状态必须跟着落地，否则会永远转圈并轮询。
    m_chatRunningSessionKeys.remove(key);
    markControllerTaskTerminal(key);
    setTaskSessionFailed(key);
    updateChatRunningForCurrentSession();
    emit collaborationParticipantsChanged();
}

/**
 * @brief 刷新会话列表
 *
 * 前置条件：已连接。
 */
void GatewayClient::refreshSessions()
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("sessions.list"),
                m_session.buildListSessionsParams());
}

/**
 * @brief 创建新会话
 *
 * 向当前 Agent 发送 sessions.create 请求，在同一个 agent 下创建新的 session。
 * 响应到达后自动刷新会话列表并发射 sessionCreated 信号。
 */
void GatewayClient::createNewSession()
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QString currentKey = m_session.currentSessionKey().trimmed();
    QString agentId;
    if (currentKey.startsWith(QLatin1String("agent:")))
        agentId = currentKey.split(QLatin1Char(':')).value(1);
    if (agentId.trimmed().isEmpty())
        agentId = m_defaultAgentId.trimmed();
    if (agentId.trimmed().isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u8bf7\u5148\u5728\u4efb\u52a1\u8bb0\u5f55\u4e2d\u9009\u62e9 Agent"));
        return;
    }

    const QString model = m_pendingSessionModelId.isEmpty()
        ? QString() : qualifyModelRef(m_pendingSessionModelId);
    const QString key = QStringLiteral("agent:%1:dashboard:%2")
        .arg(agentId, QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QString reqId = sendRequest(
        QStringLiteral("sessions.create"),
        buildSessionsCreateParams(key, agentId, QStringLiteral("\u65b0\u5bf9\u8bdd"),
                                  QString(), model));
    m_session.setNewSessionReqId(reqId);
    m_pendingSessionsCreateReqSession.insert(reqId, key);
}

/**
 * @brief 删除指定会话
 * @param sessionKey 要删除的会话 key
 */
void GatewayClient::deleteSession(const QString &sessionKey)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    sendRequest(QStringLiteral("sessions.delete"),
                m_session.buildDeleteSessionParams(sessionKey));
}

void GatewayClient::deleteTaskSession(const QString &sessionKey)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty())
        return;

    softDeleteTaskSessionLocal(key);
    m_localOnlyTaskSessionKeys.remove(key);
    const QString cronJobId = cronJobIdFromSessionKey(key);

    if (m_currentTaskSessionKey == key) {
        clearActiveAgentContext();
        emit historyLoaded(QVariantList());
    }

    if (m_state == Connected) {
        if (!cronJobId.isEmpty()) {
            m_scheduledTask.setLastOperatedJobId(cronJobId);
            sendRequest(QStringLiteral("cron.remove"),
                        m_scheduledTask.buildRemoveParams(cronJobId));
        } else {
            sendRequest(QStringLiteral("sessions.delete"),
                        m_session.buildDeleteSessionParams(key));
        }
    }
}

void GatewayClient::setTaskSessionPinned(const QString &sessionKey, bool pinned)
{
    const QString key = sessionKey.trimmed();
    if (key.isEmpty() || m_taskSessionUserId.isEmpty() || !initTaskSessionDb())
        return;

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET pinned=? "
        "WHERE user_id=? AND session_id=? AND deleted_at IS NULL"));
    q.addBindValue(pinned ? 1 : 0);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] set pinned failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() > 0)
        loadTaskSessionListFromDb();
}

void GatewayClient::renameTaskSession(const QString &sessionKey,
                                      const QString &title)
{
    const QString key = sessionKey.trimmed();
    const QString normalizedTitle = title.trimmed();
    if (key.isEmpty() || normalizedTitle.isEmpty()
        || m_taskSessionUserId.isEmpty() || !initTaskSessionDb()) {
        return;
    }

    QSqlQuery q(m_taskSessionDb);
    q.prepare(QStringLiteral(
        "UPDATE task_sessions SET title=? "
        "WHERE user_id=? AND session_id=? AND deleted_at IS NULL"));
    q.addBindValue(normalizedTitle);
    q.addBindValue(m_taskSessionUserId);
    q.addBindValue(key);
    if (!q.exec()) {
        qWarning().noquote() << "[TaskSessionDb] rename failed:"
                             << q.lastError().text();
        return;
    }
    if (q.numRowsAffected() > 0)
        loadTaskSessionListFromDb();
}

bool GatewayClient::openTaskSessionFolder(const QString &sessionKey) const
{
    const QString workspace = taskSessionInfoByKey(sessionKey)
        .value(QStringLiteral("workspace")).toString().trimmed();
    if (workspace.isEmpty())
        return false;
    return QDesktopServices::openUrl(QUrl::fromLocalFile(workspace));
}

// ═══════════════════════════════════════════════════════════════════════
//  7. 技能管理
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 获取所有 Agent 列表
 *
 * 发送 agents.list RPC，响应在 handleResponse() 中解析。
 * 连接成功后自动调用一次。
 */
void GatewayClient::refreshAgents()
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("agents.list"), QJsonObject());
}

void GatewayClient::consumeAgentInstallOutput(const QByteArray &bytes, bool flush)
{
    m_agentInstallStdoutBuffer.append(bytes);
    while (true) {
        const int newline = m_agentInstallStdoutBuffer.indexOf('\n');
        if (newline < 0 && !flush)
            break;
        QByteArray line = newline >= 0
            ? m_agentInstallStdoutBuffer.left(newline)
            : m_agentInstallStdoutBuffer;
        if (newline >= 0)
            m_agentInstallStdoutBuffer.remove(0, newline + 1);
        else
            m_agentInstallStdoutBuffer.clear();
        line = line.trimmed();
        if (line.isEmpty()) {
            if (newline < 0)
                break;
            continue;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) {
            if (newline < 0)
                break;
            continue;
        }
        const QJsonObject event = doc.object();
        bool changed = false;
        if (event.value(QStringLiteral("pct")).isDouble()) {
            const int progress = qBound(0, event.value(QStringLiteral("pct")).toInt(), 100);
            if (progress > m_agentInstallProgress) {
                m_agentInstallProgress = progress;
                changed = true;
            }
        }
        const QString message = event.value(QStringLiteral("message")).toString().trimmed();
        if (!message.isEmpty() && message != m_agentInstallMessage) {
            m_agentInstallMessage = message;
            changed = true;
        }
        if (changed)
            emit agentInstallStateChanged();
        if (newline < 0)
            break;
    }
}

void GatewayClient::finishAgentInstall(bool success, const QString &message)
{
    const QString agentId = m_agentInstallingId;
    const QString resultMessage = message.trimmed().isEmpty()
        ? (success ? QStringLiteral("专家召唤完成") : QStringLiteral("专家召唤失败"))
        : message.trimmed();

    if (success)
        m_agentInstallProgress = 100;
    m_agentInstallMessage = resultMessage;

    m_agentInstallBusy = false;
    m_agentInstallingId.clear();
    m_agentInstallStdoutBuffer.clear();
    emit agentInstallStateChanged();
    emit agentInstallFinished(agentId, success, resultMessage);
    if (!success)
        emit errorOccurred(resultMessage);
}

void GatewayClient::summonAgent(const QString &agentId)
{
    const QString aid = agentId.trimmed();
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("尚未连接到服务器"));
        return;
    }
    if (aid.isEmpty()) {
        emit errorOccurred(QStringLiteral("agentId 不能为空"));
        return;
    }
    if (m_agentInstallBusy || toolPolicyBusy()) {
        emit errorOccurred(QStringLiteral("另一个安装任务正在进行，请稍候"));
        return;
    }

    const QDir installRoot = applicationInstallRoot();
    const QString backendRoot = resolvedBackendRoot();
    const QString scriptPath = QDir(backendRoot).filePath(
        QStringLiteral("scripts/medclaw-agent-install.mjs"));
    const QStringList nodeCandidates = {
        QDir(backendRoot).filePath(QStringLiteral("runtime/node/node.exe")),
        installRoot.absoluteFilePath(QStringLiteral("runtime/node/node.exe")),
        QDir(backendRoot).filePath(QStringLiteral("runtime/node/bin/node")),
        installRoot.absoluteFilePath(QStringLiteral("runtime/node/bin/node"))
    };
    QString nodePath;
    for (const QString &candidate : nodeCandidates) {
        if (QFileInfo::exists(candidate)) {
            nodePath = candidate;
            break;
        }
    }
    if (!QFileInfo::exists(scriptPath)) {
        emit errorOccurred(QStringLiteral("未找到专家安装脚本：%1")
            .arg(QDir::toNativeSeparators(scriptPath)));
        return;
    }
    if (nodePath.isEmpty()) {
        emit errorOccurred(QStringLiteral("未找到专家安装所需的内置 Node 运行时，后端目录：%1")
            .arg(QDir::toNativeSeparators(backendRoot)));
        return;
    }

    QString stateDir = defaultOpenClawStateDir();
    if (stateDir.isEmpty())
        stateDir = QDir(QDir::homePath()).filePath(QStringLiteral(".openclaw"));
    else if (stateDir.startsWith(QLatin1Char('~')))
        stateDir = expandTildePath(stateDir);

    m_agentInstallBusy = true;
    m_agentInstallProgress = 0;
    m_agentInstallMessage = QStringLiteral("专家召唤中...");
    m_agentInstallingId = aid;
    m_agentInstallStdoutBuffer.clear();
    emit agentInstallStateChanged();

    auto *proc = new QProcess(this);
    configureBackgroundProcess(proc);
    proc->setWorkingDirectory(backendRoot);
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
        consumeAgentInstallOutput(proc->readAllStandardOutput());
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
        if (!m_agentInstallBusy) {
            proc->deleteLater();
            return;
        }
        consumeAgentInstallOutput(proc->readAllStandardOutput(), true);
        const QString stderrText = QString::fromUtf8(proc->readAllStandardError()).trimmed();
        proc->deleteLater();
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            const QString detail = m_agentInstallMessage.trimmed().isEmpty()
                ? stderrText : m_agentInstallMessage;
            finishAgentInstall(false, detail);
            return;
        }
        finishAgentInstall(true, QStringLiteral("专家召唤完成"));
    });
    proc->start(nodePath, QStringList()
        << scriptPath << aid << QStringLiteral("--state-dir") << stateDir);
    if (!proc->waitForStarted(5000)) {
        const QString error = proc->errorString();
        proc->deleteLater();
        finishAgentInstall(false,
            QStringLiteral("无法启动专家安装脚本：%1").arg(error));
    }
}

/**
 * @brief 创建新 Agent（agents.create RPC）
 *
 * params: { name, workspace, emoji?, avatar? }
 * 服务端 normalizeAgentId(name) 生成 agentId
 */
void GatewayClient::createAgent(const QString &name,
                                 const QString &workspace,
                                 bool applyPendingToolSelection,
                                 const QString &identityMarkdown)
{
    if (!applyPendingToolSelection) {
        m_pendingNewAgentToolPolicySet = false;
        m_pendingNewAgentEnabledToolIds.clear();
        m_pendingNewAgentSkillPolicySet = false;
        m_pendingNewAgentSkillNames.clear();
        emit pendingNewAgentSkillPolicyChanged();
    }
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("\u5c1a\u672a\u8fde\u63a5"));
        return;
    }
    if (name.trimmed().isEmpty()) {
        emit agentCreated(name, false,
            QStringLiteral("name \u4e0d\u80fd\u4e3a\u7a7a"), false);
        return;
    }

    m_pendingCreateName = name;
    m_pendingCreateIdentityMarkdown = identityMarkdown;

    const QString requestedName = name.trimmed();
    Q_UNUSED(workspace)
    QString base = expandTildePath(m_agentsDefaultWorkspace).trimmed();
    if (base.isEmpty())
        base = QDir::currentPath();
    QDir baseDir(base);
    const QString root = baseDir.absoluteFilePath(QStringLiteral("../agent-workspaces"));
    const QString suffix = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    const QString requestWorkspace = QDir(root).filePath(
        QStringLiteral("%1-%2").arg(agentWorkspaceSlug(requestedName), suffix));
    const QString normalizedRequestWorkspace =
        QDir(expandTildePath(requestWorkspace)).absolutePath();
    for (auto it = m_agentWorkspaceById.cbegin(); it != m_agentWorkspaceById.cend(); ++it) {
        const QString existingWorkspace =
            QDir(expandTildePath(it.value())).absolutePath();
        if (!existingWorkspace.isEmpty() && existingWorkspace == normalizedRequestWorkspace) {
            emit agentCreated(name, false,
                QStringLiteral("workspace 已被 agent \"%1\" 使用，请选择其他工作空间")
                    .arg(it.key()),
                false);
            return;
        }
    }
    m_pendingCreateWorkspace = requestWorkspace;

    QJsonObject params;
    params[QStringLiteral("name")]      = requestedName;
    params[QStringLiteral("workspace")] = requestWorkspace;

    qDebug().noquote() << "[Gateway] agents.create:" << name
                       << "workspace:" << requestWorkspace
                       << QStringLiteral("(private)");
    sendRequest(QStringLiteral("agents.create"), params);
}

void GatewayClient::updateAgent(const QString &agentId,
                                 const QString &name,
                                 const QString &workspace,
                                 const QString &model)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("\u5c1a\u672a\u8fde\u63a5"));
        return;
    }

    const QString aid = agentId.trimmed();
    if (aid.isEmpty()) {
        emit errorOccurred(QStringLiteral("agentId \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }

    QJsonObject params;
    params[QStringLiteral("agentId")] = aid;
    const QString n = name.trimmed();
    if (!n.isEmpty())
        params[QStringLiteral("name")] = n;
    const QString ws = workspace.trimmed();
    if (!ws.isEmpty())
        params[QStringLiteral("workspace")] = ws;
    const QString m = model.trimmed();
    if (!m.isEmpty())
        params[QStringLiteral("model")] = m;

    qDebug().noquote() << "[Gateway] agents.update:" << aid
                       << "name:" << n
                       << "workspace:" << ws
                       << "model:" << m;
    sendRequest(QStringLiteral("agents.update"), params);
}

void GatewayClient::updateAgentIdentity(const QString &agentId,
                                         const QString &identityMarkdown)
{
    const QString aid = agentId.trimmed();
    if (aid.isEmpty()) {
        emit errorOccurred(QStringLiteral("agentId \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }

    QString ws = resolveWorkspacePathForAgentId(aid).trimmed();
    if (ws.isEmpty()) {
        emit errorOccurred(QStringLiteral("\u672a\u627e\u5230 agent \"%1\" \u7684\u8eab\u4efd\u76ee\u5f55").arg(aid));
        return;
    }

    ws = expandTildePath(ws);
    QDir dir(ws);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        emit errorOccurred(QStringLiteral("\u65e0\u6cd5\u521b\u5efa agent \u8eab\u4efd\u76ee\u5f55: %1").arg(ws));
        return;
    }

    QFile identityFile(dir.filePath(QStringLiteral("IDENTITY.md")));
    if (!identityFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        emit errorOccurred(QStringLiteral("\u65e0\u6cd5\u5199\u5165 IDENTITY.md: %1")
            .arg(identityFile.errorString()));
        return;
    }

    QTextStream ts(&identityFile);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    ts.setCodec("UTF-8");
#endif
    ts << identityMarkdown;
    if (!identityMarkdown.endsWith(QLatin1Char('\n')))
        ts << '\n';
    identityFile.close();

    qDebug().noquote() << "[Gateway] wrote IDENTITY.md for agent:" << aid
                       << identityFile.fileName();
    refreshAgents();
}

void GatewayClient::setPendingNewAgentToolSelection(const QVariantList &enabledToolIds)
{
    m_pendingNewAgentEnabledToolIds.clear();
    m_pendingNewAgentToolPolicySet = true;
    for (const QVariant &v : enabledToolIds) {
        const QString tid = v.toString().trimmed();
        if (!tid.isEmpty())
            m_pendingNewAgentEnabledToolIds.append(tid);
    }
}

void GatewayClient::setPendingNewAgentSkillSelection(const QVariantList &skillNames)
{
    m_pendingNewAgentSkillNames.clear();
    m_pendingNewAgentSkillPolicySet = true;
    for (const QVariant &v : skillNames) {
        const QString s = v.toString().trimmed();
        if (!s.isEmpty())
            m_pendingNewAgentSkillNames.append(s);
    }
    emit pendingNewAgentSkillPolicyChanged();
}

QVariantList GatewayClient::pendingNewAgentSkillNames() const
{
    QVariantList out;
    for (const QString &s : m_pendingNewAgentSkillNames)
        out.append(s);
    return out;
}

/**
 * @brief 删除 Agent（agents.delete RPC）
 *
 * params: { agentId, deleteFiles? }
 * "main" 不可删除（服务端会拒绝）
 */
void GatewayClient::deleteAgent(const QString &agentId, bool deleteFiles)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("\u5c1a\u672a\u8fde\u63a5"));
        return;
    }
    if (agentId.trimmed().isEmpty()) {
        emit agentDeleted(agentId, false,
            QStringLiteral("agentId \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }

    m_pendingDeleteId = agentId;

    QJsonObject params;
    params[QStringLiteral("agentId")]    = agentId.trimmed();
    params[QStringLiteral("deleteFiles")] = deleteFiles;

    qDebug().noquote() << "[Gateway] agents.delete:" << agentId
                       << "deleteFiles:" << deleteFiles;
    sendRequest(QStringLiteral("agents.delete"), params);
}

/**
 * @brief 获取所有技能状态
 *
 * 发送 skills.status RPC，响应在 handleResponse() 中由 WsSkill 解析。
 */
void GatewayClient::refreshSkills()
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("skills.status"),
                m_skill.buildSkillsStatusParams());
}

/**
 * @brief 启用或禁用指定技能
 * @param skillKey 技能标识
 * @param enabled  true=启用, false=禁用
 */
void GatewayClient::setSkillEnabled(const QString &skillKey, bool enabled)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    sendRequest(QStringLiteral("skills.update"),
                m_skill.buildSkillUpdateParams(skillKey, enabled));
}

QStringList GatewayClient::allSkillNamesFromStatus() const
{
    QStringList names;
    for (const QVariant &v : m_skill.skillList()) {
        const QVariantMap m = v.toMap();
        if (!m.value(QStringLiteral("enabled"), true).toBool())
            continue;
        QString n = m.value(QStringLiteral("name")).toString().trimmed();
        if (n.isEmpty())
            n = m.value(QStringLiteral("skillKey")).toString().trimmed();
        if (!n.isEmpty())
            names.append(n);
    }
    return names;
}

QStringList GatewayClient::selectedSkillNamesForAgent(const QString &agentId) const
{
    const QString aid = agentId.trimmed();
    const QStringList allNames = allSkillNamesFromStatus();
    if (aid.isEmpty())
        return allNames;

    const QJsonArray list =
        m_lastConfigSnapshot.value(QStringLiteral("agents")).toObject()
            .value(QStringLiteral("list")).toArray();
    QJsonObject agentEntry;
    bool found = false;
    for (const QJsonValue &jv : list) {
        const QJsonObject o = jv.toObject();
        if (o.value(QStringLiteral("id")).toString().trimmed() == aid) {
            agentEntry = o;
            found = true;
            break;
        }
    }
    if (!found)
        return allNames;

    const QJsonValue skVal = agentEntry.value(QStringLiteral("skills"));
    if (!agentEntry.contains(QStringLiteral("skills")) || skVal.isNull()
        || skVal.isUndefined()) {
        return allNames;
    }
    if (!skVal.isArray())
        return allNames;

    QStringList out;
    for (const QJsonValue &v : skVal.toArray()) {
        const QString s = v.toString().trimmed();
        if (!s.isEmpty())
            out.append(s);
    }
    return out;
}

void GatewayClient::setAgentSkillEnabled(const QString &agentId, const QString &skillName,
                                         bool enabled)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    QString aid = agentId.trimmed();
    if (aid.isEmpty())
        aid = m_defaultAgentId.trimmed();
    const QString skill = skillName.trimmed();
    if (skill.isEmpty()) {
        emit errorOccurred(QStringLiteral("skillName \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }
    if (aid.isEmpty()) {
        emit errorOccurred(
            QStringLiteral("\u65e0\u6cd5\u786e\u5b9a agent\uff0c\u8bf7\u5148\u9009\u4e2d\u4f1a\u8bdd\u6216 agent"));
        return;
    }
    if (m_configSnapshotHash.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u914d\u7f6e\u5feb\u7167\u672a\u52a0\u8f7d\uff0c\u8bf7\u5148\u5237\u65b0\u8fde\u63a5"));
        return;
    }
    if (m_lastConfigSnapshot.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u914d\u7f6e\u5feb\u7167\u672a\u52a0\u8f7d\uff0c\u8bf7\u5148\u5237\u65b0\u8fde\u63a5\u6216 MCP \u5217\u8868"));
        return;
    }
    const QStringList allNames = allSkillNamesFromStatus();
    if (allNames.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u6280\u80fd\u5217\u8868\u672a\u52a0\u8f7d\uff0c\u8bf7\u7a0d\u540e\u518d\u8bd5"));
        return;
    }
    const QJsonObject fullCfg =
        m_tools.buildFullConfigWithSkillToggle(m_lastConfigSnapshot, aid, allNames, skill, enabled);
    if (fullCfg.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u672a\u627e\u5230\u6307\u5b9a agent\uff0c\u65e0\u6cd5\u66f4\u65b0\u6280\u80fd\u5217\u8868"));
        return;
    }

    const QByteArray cfgJson = QJsonDocument(fullCfg).toJson(QJsonDocument::Compact);
    qDebug() << "[SkillSave] agentId=" << aid << "hash=" << m_configSnapshotHash
             << "configSize=" << cfgJson.size();

    QJsonObject reqParams;
    reqParams[QStringLiteral("raw")] = QString::fromUtf8(cfgJson);
    if (!m_configSnapshotHash.isEmpty())
        reqParams[QStringLiteral("baseHash")] = m_configSnapshotHash;

    sendConfigMutation(QStringLiteral("config.set"), reqParams);
}

QString GatewayClient::expandTildePath(const QString &path)
{
    QString p = path.trimmed();
    if (p.startsWith(QLatin1String("~/")))
        return QDir::homePath() + QLatin1Char('/') + p.mid(2);
    if (p == QLatin1String("~"))
        return QDir::homePath();
    return p;
}

bool GatewayClient::copyDirectoryRecursive(const QString &srcDir, const QString &dstDir)
{
    QDir src(srcDir);
    if (!src.exists())
        return false;
    if (!QDir().mkpath(dstDir))
        return false;
    const QFileInfoList list =
        src.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : list) {
        const QString dstPath = dstDir + QLatin1Char('/') + fi.fileName();
        if (fi.isDir()) {
            if (!copyDirectoryRecursive(fi.absoluteFilePath(), dstPath))
                return false;
        } else {
            if (QFile::exists(dstPath) && !QFile::remove(dstPath))
                return false;
            if (!QFile::copy(fi.absoluteFilePath(), dstPath))
                return false;
        }
    }
    return true;
}

void GatewayClient::addSkillFromZip(const QString &zipPathRaw)
{
    const QString zipNative = QDir::fromNativeSeparators(zipPathRaw.trimmed());
    QFileInfo zipInfo(zipNative);
    if (!zipInfo.exists() || !zipInfo.isFile()) {
        emit errorOccurred(QStringLiteral(
            "ZIP \u6587\u4ef6\u65e0\u6548\u6216\u4e0d\u5b58\u5728"));
        return;
    }
    if (zipInfo.suffix().compare(QStringLiteral("zip"), Qt::CaseInsensitive) != 0) {
        emit errorOccurred(QStringLiteral(
            "\u8bf7\u9009\u62e9 .zip \u6587\u4ef6"));
        return;
    }

    const QString dstRoot = expandTildePath(m_config.skillsStoragePath()).trimmed();
    if (dstRoot.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u672a\u914d\u7f6e\u6280\u80fd\u5b58\u653e\u8def\u5f84"));
        return;
    }
    if (!QDir().mkpath(dstRoot)) {
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u521b\u5efa\u6280\u80fd\u5b58\u653e\u76ee\u5f55"));
        return;
    }

    const QString zipName = zipInfo.fileName();
    const QString destZip = QDir(dstRoot).filePath(zipName);
    if (QFile::exists(destZip)) {
        if (!QFile::remove(destZip)) {
            emit errorOccurred(QStringLiteral(
                "\u65e0\u6cd5\u8986\u76d6\u5df2\u5b58\u5728\u7684 ZIP"));
            return;
        }
    }
    if (!QFile::copy(zipInfo.absoluteFilePath(), destZip)) {
        emit errorOccurred(QStringLiteral(
            "\u590d\u5236 ZIP \u5230\u6280\u80fd\u76ee\u5f55\u5931\u8d25"));
        return;
    }

    const QString extractDir = QDir(dstRoot).filePath(zipInfo.completeBaseName());
    if (QDir(extractDir).exists()) {
        if (!QDir(extractDir).removeRecursively()) {
            QFile::remove(destZip);
            emit errorOccurred(QStringLiteral(
                "\u65e0\u6cd5\u6e05\u7a7a\u76ee\u6807\u89e3\u538b\u76ee\u5f55"));
            return;
        }
    }
    if (!QDir().mkpath(extractDir)) {
        QFile::remove(destZip);
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u521b\u5efa\u89e3\u538b\u76ee\u5f55"));
        return;
    }

    auto *proc = new QProcess(this);
    configureBackgroundProcess(proc);
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                       this, [this, proc, destZip, extractDir](int exitCode,
                                                                QProcess::ExitStatus exitStatus) {
                           const QByteArray errBytes = proc->readAllStandardError();
                           const QByteArray outBytes = proc->readAllStandardOutput();
                           proc->deleteLater();
                           const QString msg =
                               QString::fromUtf8(errBytes + outBytes).trimmed();
                           if (exitCode != 0 || exitStatus != QProcess::NormalExit) {
                               QFile::remove(destZip);
                               QDir(extractDir).removeRecursively();
                               emit errorOccurred(msg.isEmpty()
                                                      ? QStringLiteral(
                                                            "\u89e3\u538b\u5931\u8d25")
                                                      : msg);
                               return;
                           }
                           refreshSkillMarketFolders();
                           if (m_state == Connected)
                               refreshSkills();
                       });

#ifdef Q_OS_WIN
    const QString ps =
        QStringLiteral("Expand-Archive -LiteralPath '%1' -DestinationPath '%2' -Force")
            .arg(escapePowerShellSingleQuoted(QDir::toNativeSeparators(destZip)),
                 escapePowerShellSingleQuoted(QDir::toNativeSeparators(extractDir)));
    proc->start(QStringLiteral("powershell"),
                  QStringList() << QStringLiteral("-NoProfile") << QStringLiteral("-NonInteractive")
                                << QStringLiteral("-Command") << ps);
#else
    proc->start(QStringLiteral("tar"),
                QStringList() << QStringLiteral("-xf") << destZip << QStringLiteral("-C")
                              << extractDir);
#endif
    if (!proc->waitForStarted(5000)) {
        proc->deleteLater();
        QFile::remove(destZip);
        QDir(extractDir).removeRecursively();
        emit errorOccurred(QStringLiteral("\u65e0\u6cd5\u542f\u52a8"));
    }
}

void GatewayClient::addSkillFromFolder(const QString &folderPathRaw)
{
    const QString src = QDir::fromNativeSeparators(folderPathRaw.trimmed());
    if (src.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u6587\u4ef6\u5939\u8def\u5f84\u65e0\u6548"));
        return;
    }
    const QFileInfo srcFi(src);
    if (!srcFi.exists() || !srcFi.isDir()) {
        emit errorOccurred(QStringLiteral(
            "\u6587\u4ef6\u5939\u4e0d\u5b58\u5728"));
        return;
    }
    const QString name = srcFi.fileName();
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")) {
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6548\u7684\u6587\u4ef6\u5939\u540d"));
        return;
    }

    const QString dstRoot = expandTildePath(m_config.skillsStoragePath()).trimmed();
    if (dstRoot.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u672a\u914d\u7f6e\u6280\u80fd\u5b58\u653e\u8def\u5f84"));
        return;
    }
    if (!QDir().mkpath(dstRoot)) {
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u521b\u5efa\u6280\u80fd\u5b58\u653e\u76ee\u5f55"));
        return;
    }

    const QString dst = QDir(dstRoot).filePath(name);
    if (QDir(dst).exists()) {
        if (!QDir(dst).removeRecursively()) {
            emit errorOccurred(QStringLiteral(
                "\u65e0\u6cd5\u6e05\u7a7a\u76ee\u6807\u76ee\u5f55"));
            return;
        }
    }

    if (!copyDirectoryRecursive(srcFi.absoluteFilePath(), dst)) {
        emit errorOccurred(QStringLiteral(
            "\u590d\u5236\u6587\u4ef6\u5939\u5931\u8d25"));
        return;
    }
    refreshSkillMarketFolders();
    if (m_state == Connected)
        refreshSkills();
}

void GatewayClient::addSkillFromGit(const QString &urlRaw)
{
    const QString url = normalizeGitCloneUrl(urlRaw);
    if (url.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u8bf7\u8f93\u5165\u6709\u6548\u7684\u4ed3\u5e93\u5730\u5740"));
        return;
    }

    const QString dstRoot = expandTildePath(m_config.skillsStoragePath()).trimmed();
    if (dstRoot.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u672a\u914d\u7f6e\u6280\u80fd\u5b58\u653e\u8def\u5f84"));
        return;
    }
    if (!QDir().mkpath(dstRoot)) {
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u521b\u5efa\u6280\u80fd\u5b58\u653e\u76ee\u5f55"));
        return;
    }

    auto *proc = new QProcess(this);
    configureBackgroundProcess(proc);
    QObject::connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                       this, [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
                           const QByteArray errBytes = proc->readAllStandardError();
                           const QByteArray outBytes = proc->readAllStandardOutput();
                           proc->deleteLater();
                           if (exitCode != 0 || exitStatus != QProcess::NormalExit) {
                               const QString msg =
                                   QString::fromUtf8(errBytes + outBytes).trimmed();
                               emit errorOccurred(msg.isEmpty()
                                                      ? QStringLiteral("git clone \u5931\u8d25")
                                                      : msg);
                               return;
                           }
                           refreshSkillMarketFolders();
                           if (m_state == Connected)
                               refreshSkills();
                       });

    proc->setProgram(QStringLiteral("git"));
    proc->setArguments(QStringList() << QStringLiteral("clone") << url);
    proc->setWorkingDirectory(dstRoot);
    proc->start();
    if (!proc->waitForStarted(5000)) {
        proc->deleteLater();
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u542f\u52a8 git\uff0c\u8bf7\u786e\u8ba4\u5df2\u5b89\u88c5 Git \u5e76\u5728 PATH \u4e2d"));
    }
}

void GatewayClient::refreshSkillMarketFolders()
{
    m_skillMarketFolders.clear();
    emit skillMarketFoldersChanged();
}

void GatewayClient::installSkillFromMarket(const QString &folderName)
{
    Q_UNUSED(folderName)
    emit errorOccurred(QStringLiteral("\u6280\u80fd\u5e02\u573a\u6570\u636e\u6e90\u5c1a\u672a\u63a5\u5165"));
}

// ═══════════════════════════════════════════════════════════════════════
//  8. 模型管理
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 获取可用模型列表
 *
 * 发送 models.list RPC，响应在 handleResponse() 中解析。
 * 连接成功后自动调用一次。
 */
void GatewayClient::refreshModels()
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("models.list"), QJsonObject());
}

/**
 * @brief 查询或设置当前会话的模型
 *
 * sessions.patch RPC：
 *   - modelId 为空 → params.model = null → 查询当前模型
 *   - modelId 非空 → params.model = "provider/id" → 切换到指定模型
 * 两种情况的响应都包含 modelProvider / model 字段。
 *
 * 关于 modelId 的格式：OpenClaw 网关要求 sessions.patch 的 model 必须是
 * "provider/id" 全限定 ref（例如 "custom-api-deepseek-com/deepseek-v4-pro"）。
 * 如果调用方传入的是裸 id（例如仅 "deepseek-v4-pro"），本函数会在 m_modelList
 * 中查找对应的 provider 并自动拼出全限定 ref；若调用方已经传入了带 "/" 前缀
 * 的全限定 ref，则原样发送。
 */
void GatewayClient::patchSessionModel(const QString &modelId)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("\u5c1a\u672a\u8fde\u63a5"));
        return;
    }

    if (modelId.trimmed().isEmpty()) {
        qDebug() << "[Gateway] patchSessionModel skipped empty modelId";
        return;
    }

    // 把外部传入的 modelId 解析为 "provider/id" 全限定形式：
    //   - 已经包含 provider 前缀 → 保留原值
    //   - 仅裸 id → 查 m_modelList 取 provider 拼出 "provider/id"
    const QString resolvedModelId = qualifyModelRef(modelId);

    // 只要用户显式选中了某个模型（resolvedModelId 非空），就立刻把它写进
    // m_pendingSessionModelId 表示"用户意图"。无论当前有没有 session，
    // 也无论服务端 sessions.patch 响应何时到达，下拉框侧都会优先用 pending
    // 渲染，避免点击瞬间因 m_currentModel 还停留在旧值/空值而被同步逻辑
    // 拉回旧位置或重置到第 0 项。pending 会在 sessions.patch 响应处理里
    // 被清空（详见 handleResponse 中的 "sessions.patch 响应" 分支）。
    if (!resolvedModelId.isEmpty()
        && m_pendingSessionModelId != resolvedModelId) {
        m_pendingSessionModelId = resolvedModelId;
        emit pendingSessionModelIdChanged();
    }

    if (m_session.currentSessionKey().trimmed().isEmpty()) {
        if (!resolvedModelId.isEmpty()) {
            qDebug().noquote() << "[Gateway] patchSessionModel deferred (no session), pending:"
                               << resolvedModelId;
        }
        return;
    }

    QJsonObject params;
    params[QStringLiteral("key")] = m_session.currentSessionKey();

    params[QStringLiteral("model")] = resolvedModelId;

    qDebug().noquote() << "[Gateway] sessions.patch model:"
                       << resolvedModelId
                       << "session:" << m_session.currentSessionKey();
    sendRequest(QStringLiteral("sessions.patch"), params);
}

/**
 * @brief 把模型 id 解析为 "provider/id" 全限定 ref
 *
 * 规则：
 *   - 入参为空 → 返回空
 *   - 入参已经含 "/" 且前缀能在 m_modelList 中匹配到某个 provider → 视为已全限定，原样返回
 *   - 入参为裸 id 且 m_modelList 中存在同名 id → 拼出 "provider/id"
 *   - 其他情况（找不到匹配 / provider 为空）→ 原样返回，让服务端自行匹配
 */
QString GatewayClient::qualifyModelRef(const QString &modelId) const
{
    const QString trimmed = modelId.trimmed();
    if (trimmed.isEmpty())
        return QString();

    // 若已经是 "provider/id" 形式且 provider 段在 m_modelList 中能找到，
    // 视作已全限定，避免重复前缀（兼容 nvidia/moonshotai/kimi-k2.5 等多级路径）
    const int slashIdx = trimmed.indexOf(QLatin1Char('/'));
    if (slashIdx > 0) {
        const QString head = trimmed.left(slashIdx);
        for (const QVariant &v : m_modelList) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("provider")).toString() == head)
                return trimmed;
        }
        // 没匹配到 provider 前缀也直接放行，由网关决定如何解析
        return trimmed;
    }

    // 裸 id：在 m_modelList 中查同名条目并拼接 provider
    for (const QVariant &v : m_modelList) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("id")).toString() != trimmed)
            continue;
        const QString provider =
            m.value(QStringLiteral("provider")).toString().trimmed();
        if (provider.isEmpty())
            return trimmed;
        return provider + QLatin1Char('/') + trimmed;
    }
    return trimmed;
}

// ═══════════════════════════════════════════════════════════════════════
//  9. Agent 切换
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 切换 Agent
 *
 * 依次发送三个 RPC：
 *   1. agent.identity.get  → 获取 agent 身份信息
 *   2. chat.history        → 获取聊天历史
 *   3. sessions.list       → 刷新会话列表
 */
void GatewayClient::switchAgent(const QString &agentId)
{
    applyAgentSwitch(agentId, true);
}

void GatewayClient::switchTaskSession(const QString &sessionKey)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }

    const QString key = sessionKey.trimmed();
    ++m_cronHistoryGeneration;
    m_cronHistoryTaskSessionKey.clear();
    m_cronHistoryParts.clear();
    m_cronHistoryPending = 0;
    if (key.isEmpty()) {
        clearActiveAgentContext();
        return;
    }

    const bool sessionChanged = currentUiSessionKey() != key;
    markTaskSessionRead(key);

    m_toolResultRefreshTimer.stop();
    m_pendingCollaborationAgentIds.clear();
    m_collaborationChildSessionHints.clear();
    emit collaborationParticipantsChanged();

    const QString agentId = agentIdFromSessionKey(key);
    m_session.setCurrentSessionKey(key);
    setCurrentTaskSessionKeyInternal(key);
    setCurrentViewSessionKeyInternal(key);
    beginViewHistoryLoad(key, sessionChanged);
    updateChatRunningForCurrentSession();
    emit currentSessionChanged();

    getAgentIdentity(key);
    const bool cronTaskRoot = key.contains(QStringLiteral(":cron:"))
        && !key.contains(QStringLiteral(":run:"));
    const bool localCronPlaceholder = isLocalOnlyCronTaskSession(key);
    if (cronTaskRoot) {
        loadCronTaskConversationHistory(key);
    } else if (localCronPlaceholder) {
        m_viewHistorySessionKey.clear();
        emit historyLoaded(QVariantList());
    } else {
        m_viewHistoryRequestId = requestChatHistory(key);
    }
    refreshSessions();
    if (localCronPlaceholder)
        patchSessionModel(QString());
    else if (!m_pendingSessionModelId.isEmpty())
        patchSessionModel(m_pendingSessionModelId);
    else
        patchSessionModel(QString());
    refreshToolsCatalog(agentId);
}

void GatewayClient::applyAgentSwitch(const QString &agentId, bool shouldLoadHistory)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (agentId.trimmed().isEmpty()) {
        clearActiveAgentContext();
        return;
    }

    if (agentId.trimmed() != m_expectingToolPolicyApplyForAgentId) {
        m_pendingNewAgentToolPolicySet = false;
        m_pendingNewAgentEnabledToolIds.clear();
        m_pendingNewAgentSkillPolicySet = false;
        m_pendingNewAgentSkillNames.clear();
        emit pendingNewAgentSkillPolicyChanged();
    }

    // 切换会话时取消未完成的工具结果补拉
    m_toolResultRefreshTimer.stop();

    const QString sessionKey = resolveChatSessionKeyForAgentId(agentId.trimmed());
    const bool sessionChanged = currentUiSessionKey() != sessionKey;

    qDebug().noquote() << "[Gateway] switchAgent:" << agentId
                       << "sessionKey:" << sessionKey
                       << "loadHistory:" << shouldLoadHistory;

    m_session.setCurrentSessionKey(sessionKey);
    setCurrentTaskSessionKeyInternal(sessionKey);
    setCurrentViewSessionKeyInternal(sessionKey);
    updateChatRunningForCurrentSession();
    emit currentSessionChanged();

    getAgentIdentity(sessionKey);
    if (shouldLoadHistory && !sessionKey.isEmpty()) {
        beginViewHistoryLoad(sessionKey, sessionChanged);
        m_viewHistoryRequestId = requestChatHistory(sessionKey);
    }
    refreshSessions();
    if (!m_pendingSessionModelId.isEmpty())
        patchSessionModel(m_pendingSessionModelId);
    refreshToolsCatalog(agentId.trimmed());
}

/**
 * @brief 获取 agent 身份信息
 */
void GatewayClient::getAgentIdentity(const QString &sessionKey)
{
    if (m_state != Connected) return;
    const QString key = sessionKey.isEmpty()
        ? m_session.currentSessionKey() : sessionKey;
    if (key.trimmed().isEmpty())
        return;
    sendRequest(QStringLiteral("agent.identity.get"),
                m_session.buildAgentIdentityParams(key));
}

/**
 * @brief 加载指定会话的聊天历史
 */
void GatewayClient::loadChatHistory(const QString &sessionKey, int limit)
{
    requestChatHistory(sessionKey, limit);
}

void GatewayClient::beginViewHistoryLoad(const QString &sessionKey, bool sessionChanged)
{
    // Responses from a previous visit to the same session must not replace
    // the result of the request started by this selection.
    for (auto *requests : { &m_chatHistoryReqSessions,
                            &m_visibleHistoryRefreshReqSessions,
                            &m_toolResultRefreshReqSessions }) {
        for (auto it = requests->begin(); it != requests->end();) {
            if (it.value() == sessionKey)
                it = requests->erase(it);
            else
                ++it;
        }
    }
    ++m_cronHistoryGeneration;
    m_cronHistoryTaskSessionKey.clear();
    m_cronHistoryParts.clear();
    m_cronHistoryPending = 0;
    m_viewHistorySessionKey = sessionKey;
    m_viewHistoryRequestId.clear();
    emit historyLoadStarted(sessionKey, sessionChanged);
}

QString GatewayClient::requestChatHistory(const QString &sessionKey, int limit)
{
    if (m_state != Connected) return QString();
    const QString key = sessionKey.isEmpty()
        ? m_session.currentSessionKey() : sessionKey;
    if (key.trimmed().isEmpty())
        return QString();
    const QString reqId = sendRequest(QStringLiteral("chat.history"),
                m_session.buildChatHistoryParams(key, limit));
    if (!reqId.isEmpty())
        m_chatHistoryReqSessions.insert(reqId, key);
    if (key == currentUiSessionKey() && m_state == Connected)
        m_visibleHistoryRefreshTimer.start();
    return reqId;
}

/**
 * @brief 发送聊天消息
 * @param message    用户输入的消息文本
 * @param sessionKey 目标会话 key（空则使用当前会话）
 * @param workspaceForNewAgent 兼容旧 QML 参数；当前无会话时会在默认/当前 agent 下创建 session
 *
 * 消息发送后，服务器会通过 event 帧推送 agent 的流式回复，
 * 由 handleEvent() → WsSession::parseEvent() 链路处理。
 */
void GatewayClient::sendChatMessage(const QString &message,
                                     const QString &sessionKey,
                                     const QString &workspaceForNewAgent)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QString trimmed = message.trimmed();
    if (trimmed.isEmpty())
        return;

    if (m_pendingAgentCreateForChat) {
        emit errorOccurred(QStringLiteral(
            "\u6b63\u5728\u521b\u5efa\u65b0\u4f1a\u8bdd\uff0c\u8bf7\u7a0d\u5019"));
        return;
    }

    const QString explicitKey = sessionKey.trimmed();
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    const QString activeKey = explicitKey.isEmpty()
        ? (taskKey.isEmpty() ? m_session.currentSessionKey().trimmed() : taskKey)
        : explicitKey;

    QStringList collaborationIds = m_pendingCollaborationAgentIds;
    collaborationIds.removeDuplicates();
    QString controllerAgentId;
    if (!collaborationIds.isEmpty())
        controllerAgentId = collaborationIds.first().trimmed();
    QStringList participantIds;
    for (int i = 1; i < collaborationIds.size(); ++i) {
        const QString id = collaborationIds.at(i).trimmed();
        if (!id.isEmpty() && id != controllerAgentId)
            participantIds.append(id);
    }

    QString outboundMessage = message;

    if (activeKey.isEmpty()) {
        if (controllerAgentId.isEmpty())
            controllerAgentId = QStringLiteral("main");

        const QString controllerKey = QStringLiteral("agent:%1:dashboard:%2")
            .arg(controllerAgentId,
                 QUuid::createUuid().toString(QUuid::WithoutBraces));
        QStringList taskAgents;
        taskAgents.append(controllerAgentId);
        for (const QString &pid : participantIds) {
            if (!pid.isEmpty() && !taskAgents.contains(pid))
                taskAgents.append(pid);
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const QString title = taskTitleFromFirstMessage(trimmed);
        const QVariantMap project = projectInfoById(m_currentProjectId);
        const QString projectId =
            project.value(QStringLiteral("project_id")).toString();
        const QString requestedWorkspace = projectId.isEmpty()
            ? workspaceForNewAgent
            : project.value(QStringLiteral("workspace")).toString();
        const QString businessWorkspace = prepareTaskWorkspace(requestedWorkspace);
        if (businessWorkspace.isEmpty())
            return;
        upsertTaskSessionLocal(controllerKey, businessWorkspace,
                               title, taskAgents, now, now, projectId);
        setTaskSessionRunning(controllerKey, true);
        m_localOnlyTaskSessionKeys.insert(controllerKey);

        m_session.setCurrentSessionKey(controllerKey);
        setCurrentTaskSessionKeyInternal(controllerKey);
        setCurrentViewSessionKeyInternal(controllerKey);
        emit currentSessionChanged();
        getAgentIdentity(controllerKey);
        refreshToolsCatalog(controllerAgentId);
        m_pendingCollaborationAgentIds.clear();
        emit collaborationParticipantsChanged();

        if (maybeConfigureSubagentAllowAgents(controllerKey, controllerAgentId,
                                              participantIds, trimmed,
                                              businessWorkspace))
            return;

        outboundMessage = buildCollaborationPrompt(trimmed, participantIds);
        m_pendingCreatedSessionMessages.insert(controllerKey, outboundMessage);
        const QString reqId = sendRequest(
            QStringLiteral("sessions.create"),
            buildSessionsCreateParams(controllerKey, controllerAgentId,
                                      title, QString(),
                                      m_pendingSessionModelId));
        m_pendingSessionsCreateReqSession.insert(reqId, controllerKey);
        if (!m_pendingSessionModelId.isEmpty()) {
            m_pendingSessionModelId.clear();
            emit pendingSessionModelIdChanged();
        }
        return;
    }

    {
        const QString controllerKey = activeKey;
        setTaskSessionRunning(controllerKey, true);
        QString controllerId = controllerAgentId;
        if (controllerId.isEmpty())
            controllerId = agentIdFromSessionKey(controllerKey);
        const QVariantMap taskRow = taskSessionInfoByKey(controllerKey);
        QString businessWorkspace = normalizeWorkspacePath(
            taskRow.value(QStringLiteral("workspace")).toString());
        if (businessWorkspace.isEmpty()) {
            businessWorkspace = normalizeWorkspacePath(
                sessionInfoByKey(controllerKey)
                    .value(QStringLiteral("sessionOutputDir")).toString());
        }
        m_pendingCollaborationAgentIds.clear();
        emit collaborationParticipantsChanged();
        if (!participantIds.isEmpty()
            && maybeConfigureSubagentAllowAgents(controllerKey, controllerId,
                                                 participantIds, trimmed,
                                                 businessWorkspace))
            return;
        outboundMessage = buildCollaborationPrompt(trimmed, participantIds);
        patchSessionOutputDirBeforeSend(controllerKey, businessWorkspace,
                                        outboundMessage);
        return;
    }
}

// ═══════════════════════════════════════════════════════════════════════
//  8. 定时任务管理（QML 调用入口）
// ═══════════════════════════════════════════════════════════════════════

/**
 * @brief 刷新定时任务列表
 * @param includeDisabled 是否包含已禁用的任务
 *
 * 发送 cron.list RPC，响应在 handleResponse() 中由 WsScheduledTask 解析。
 */
void GatewayClient::refreshCronJobs(bool includeDisabled)
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("cron.list"),
                m_scheduledTask.buildListParams(includeDisabled));
}

/**
 * @brief 获取 cron 服务状态
 *
 * 发送 cron.status RPC，响应在 handleResponse() 中解析。
 */
void GatewayClient::refreshCronStatus()
{
    if (m_state != Connected) return;
    sendRequest(QStringLiteral("cron.status"),
                m_scheduledTask.buildStatusParams());
}

/**
 * @brief 添加 cron 表达式定时任务
 * @param name      任务名称（如 "每日晨报"）
 * @param cronExpr  cron 表达式（如 "0 9 * * *" 表示每天 9 点）
 * @param message   触发时发送给 agent 的消息
 * @param tz        时区（默认 Asia/Shanghai）
 *
 * 常用 cron 表达式示例：
 *   "0 9 * * *"     每天 9:00
 *   "0 9 * * 1-5"   周一至周五 9:00
 *   "30 8,12 * * *"  每天 8:30 和 12:30
 *   "0 * /6 * * *"   每 6 小时
 */
void GatewayClient::addCronJob(const QString &name,
                                const QString &cronExpr,
                                const QString &message,
                                const QString &tz)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    prepareCronJobWithDedicatedAgent(
        1, name, message, cronExpr,
        tz.isEmpty() ? QStringLiteral("Asia/Shanghai") : tz, 0, QString());
}

/**
 * @brief 添加固定间隔定时任务
 * @param name        任务名称
 * @param intervalSec 执行间隔（秒），内部转换为毫秒
 * @param message     触发时发送给 agent 的消息
 */
void GatewayClient::addIntervalJob(const QString &name,
                                    int intervalSec,
                                    const QString &message)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (intervalSec <= 0) {
        emit errorOccurred(
            QStringLiteral("\u95f4\u9694\u5fc5\u987b\u5927\u4e8e 0 \u79d2"));
        return;
    }
    prepareCronJobWithDedicatedAgent(2, name, message, QString(), QString(),
                                     intervalSec, QString());
}

/**
 * @brief 添加一次性定时任务
 * @param name     任务名称
 * @param dateTime 执行时间（ISO 8601 格式，如 "2026-03-20T09:00:00"）
 * @param message  触发时发送给 agent 的消息
 *
 * 任务执行后自动删除。
 */
void GatewayClient::addOneTimeJob(const QString &name,
                                   const QString &dateTime,
                                   const QString &message)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QDateTime at = QDateTime::fromString(dateTime, Qt::ISODate);
    if (!at.isValid()) {
        emit errorOccurred(
            QStringLiteral("\u65e0\u6548\u7684\u65f6\u95f4\u683c\u5f0f: %1").arg(dateTime));
        return;
    }
    prepareCronJobWithDedicatedAgent(3, name, message, QString(), QString(), 0,
                                     dateTime);
}

/**
 * @brief 启用或禁用定时任务
 * @param jobId   任务 ID
 * @param enabled true=启用, false=禁用
 */
void GatewayClient::setCronJobEnabled(const QString &jobId, bool enabled)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (!isCronJobOwnedByCurrentUser(jobId)) {
        emit errorOccurred(QStringLiteral("无权修改该定时任务"));
        return;
    }
    sendRequest(QStringLiteral("cron.update"),
                m_scheduledTask.buildToggleEnabledParams(jobId, enabled));
}

void GatewayClient::setCronJobPinned(const QString &jobId, bool pinned)
{
    if (!isCronJobOwnedByCurrentUser(jobId)) {
        emit errorOccurred(QStringLiteral("无权修改该定时任务"));
        return;
    }
    setCronJobPinnedLocal(jobId, pinned);
}

/**
 * @brief 删除定时任务
 * @param jobId 要删除的任务 ID
 */
void GatewayClient::removeCronJob(const QString &jobId)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (!isCronJobOwnedByCurrentUser(jobId)) {
        emit errorOccurred(QStringLiteral("无权删除该定时任务"));
        return;
    }
    m_scheduledTask.setLastOperatedJobId(jobId);
    sendRequest(QStringLiteral("cron.remove"),
                m_scheduledTask.buildRemoveParams(jobId));
}

/**
 * @brief 手动触发定时任务立即执行一次
 * @param jobId 任务 ID
 *
 * 使用 force 模式，忽略调度时间限制。
 */
void GatewayClient::runCronJobNow(const QString &jobId)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (!isCronJobOwnedByCurrentUser(jobId)) {
        emit errorOccurred(QStringLiteral("无权执行该定时任务"));
        return;
    }
    m_scheduledTask.setLastOperatedJobId(jobId);
    sendRequest(QStringLiteral("cron.run"),
                m_scheduledTask.buildRunParams(jobId, QStringLiteral("force")));
}

void GatewayClient::updateCronJobContent(const QString &jobId,
                                         const QString &name,
                                         const QString &content,
                                         const QString &payloadKind,
                                         int scheduleKind,
                                         const QString &scheduleExpr,
                                         const QString &scheduleTz)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QString jid = jobId.trimmed();
    if (jid.isEmpty()) {
        emit errorOccurred(QStringLiteral("jobId \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }
    if (!isCronJobOwnedByCurrentUser(jid)) {
        emit errorOccurred(QStringLiteral("无权修改该定时任务"));
        return;
    }

    QJsonObject patch;
    if (!name.trimmed().isEmpty())
        patch[QStringLiteral("name")] = name.trimmed();

    QJsonObject payloadPatch;
    const QString pk = payloadKind.trimmed().toLower();
    if (pk == QLatin1String("systemevent")
        || pk == QLatin1String("system_event")) {
        payloadPatch[QStringLiteral("kind")] = QStringLiteral("systemEvent");
        payloadPatch[QStringLiteral("text")] = content;
    } else {
        payloadPatch[QStringLiteral("kind")] = QStringLiteral("agentTurn");
        payloadPatch[QStringLiteral("message")] = content;
    }
    patch[QStringLiteral("payload")] = payloadPatch;

    if (scheduleKind > 0 && !scheduleExpr.trimmed().isEmpty()) {
        QJsonObject sched;
        switch (scheduleKind) {
        case 1: {
            sched[QStringLiteral("kind")] = QStringLiteral("cron");
            sched[QStringLiteral("expr")] = scheduleExpr.trimmed();
            const QString tz = scheduleTz.trimmed().isEmpty()
                ? QStringLiteral("Asia/Shanghai") : scheduleTz.trimmed();
            sched[QStringLiteral("tz")] = tz;
            break;
        }
        case 2: {
            bool ok = false;
            const int ms = scheduleExpr.trimmed().toInt(&ok);
            if (ok && ms > 0) {
                sched[QStringLiteral("kind")] = QStringLiteral("every");
                sched[QStringLiteral("everyMs")] = ms;
            }
            break;
        }
        case 3: {
            sched[QStringLiteral("kind")] = QStringLiteral("at");
            sched[QStringLiteral("at")] = scheduleExpr.trimmed();
            break;
        }
        default:
            break;
        }
        if (!sched.isEmpty())
            patch[QStringLiteral("schedule")] = sched;
    }

    sendRequest(QStringLiteral("cron.update"),
                m_scheduledTask.buildUpdateParams(jid, patch));
}

/**
 * @brief 查询定时任务的执行记录
 * @param jobId 任务 ID（空则查询所有任务的记录）
 */
void GatewayClient::loadCronRuns(const QString &jobId)
{
    if (m_state != Connected) return;
    if (!jobId.trimmed().isEmpty() && !isCronJobOwnedByCurrentUser(jobId)) {
        emit errorOccurred(QStringLiteral("无权查看该定时任务记录"));
        return;
    }
    sendRequest(QStringLiteral("cron.runs"),
                m_scheduledTask.buildRunsParams(jobId));
}

void GatewayClient::rebuildMcpListFromConfigObject(const QJsonObject &config)
{
    m_mcpList.clear();
    const QJsonObject mcp = config.value(QStringLiteral("mcp")).toObject();
    const QJsonObject servers = mcp.value(QStringLiteral("servers")).toObject();
    QStringList keys;
    for (auto it = servers.begin(); it != servers.end(); ++it)
        keys.append(it.key());
    std::sort(keys.begin(), keys.end());
    for (const QString &key : keys) {
        if (key.isEmpty())
            continue;
        const QJsonObject s = servers.value(key).toObject();
        QVariantMap e;
        e[QStringLiteral("name")] = key;
        e[QStringLiteral("title")] = key;
        const QString url = s.value(QStringLiteral("url")).toString().trimmed();
        const QString cmd = s.value(QStringLiteral("command")).toString();
        const bool isHttp = !url.isEmpty();
        e[QStringLiteral("transportHttp")] = isHttp;
        e[QStringLiteral("url")] = url;
        e[QStringLiteral("command")] = cmd;
        QString desc = s.value(QStringLiteral("description")).toString();
        QStringList argLines;
        const QJsonArray args = s.value(QStringLiteral("args")).toArray();
        for (const QJsonValue &v : args)
            argLines.append(v.toString());
        e[QStringLiteral("argsText")] = argLines.join(QLatin1Char('\n'));

        // env → QVariantMap，供 QML 编辑预填
        const QJsonObject envObj = s.value(QStringLiteral("env")).toObject();
        QVariantMap envMap;
        for (auto eit = envObj.begin(); eit != envObj.end(); ++eit)
            envMap.insert(eit.key(), eit.value().toVariant());
        e[QStringLiteral("env")] = envMap;

        e[QStringLiteral("description")] = desc;
        if (desc.isEmpty()) {
            if (isHttp)
                desc = url;
            else {
                QStringList parts;
                if (!cmd.isEmpty())
                    parts.append(cmd);
                for (const QString &a : argLines) {
                    if (!a.isEmpty())
                        parts.append(a);
                }
                desc = parts.join(QLatin1Char(' '));
            }
        }
        e[QStringLiteral("desc")] = desc;
        e[QStringLiteral("icon")] = QStringLiteral("qrc:/images/skillIcon.png");
        m_mcpList.append(e);
    }
}

void GatewayClient::applyMcpListFromConfigGetPayload(const QJsonObject &payload)
{
    const QString h = payload.value(QStringLiteral("hash")).toString().trimmed();
    if (!h.isEmpty())
        m_configSnapshotHash = h;

    QJsonObject cfgRoot = payload.value(QStringLiteral("config")).toObject();
    if (cfgRoot.isEmpty())
        cfgRoot = payload.value(QStringLiteral("resolved")).toObject();
    if (cfgRoot.isEmpty()) {
        const QJsonValue parsed = payload.value(QStringLiteral("parsed"));
        if (parsed.isObject())
            cfgRoot = parsed.toObject();
    }
    m_lastConfigSnapshot = cfgRoot;

    rebuildMcpListFromConfigObject(m_lastConfigSnapshot);
    rebuildAgentWorkspaceMapFromConfigObject(m_lastConfigSnapshot);
    mergeWorkspaceIntoAgentIdentity();
    if (!m_currentTaskSessionKey.trimmed().isEmpty())
        emit collaborationParticipantsChanged();
    parseSettingsFromConfig();

    if (m_pendingCollabAwaitingConfigGet
        && !m_pendingCollabControllerSessionKey.trimmed().isEmpty()) {
        m_pendingCollabAwaitingConfigGet = false;
        const bool delayed = maybeConfigureSubagentAllowAgents(
            m_pendingCollabControllerSessionKey,
            m_pendingCollabControllerAgentId,
            m_pendingCollabParticipantAgentIds,
            m_pendingCollabUserMessage,
            m_pendingCollabBusinessWorkspace);
        if (!delayed)
            sendPendingCollaborationChatNow();
    }

    QString toolPolicyAgentId;
    if (!m_pendingProfileFullAgentId.isEmpty()) {
        const QString aid = m_pendingProfileFullAgentId;
        m_pendingProfileFullAgentId.clear();

        QStringList enabledIds;
        if (m_pendingNewAgentToolPolicySet) {
            enabledIds = m_pendingNewAgentEnabledToolIds;
            m_pendingNewAgentToolPolicySet = false;
            m_pendingNewAgentEnabledToolIds.clear();
        } else {
            for (const QVariant &tv : m_tools.toolList()) {
                const QString tid =
                    tv.toMap().value(QStringLiteral("toolId")).toString().trimmed();
                if (!tid.isEmpty())
                    enabledIds.append(tid);
            }
        }

        QJsonObject cfg = m_lastConfigSnapshot;
        cfg = m_tools.buildFullConfigWithBatchToolPolicy(cfg, aid, enabledIds);
        if (!cfg.isEmpty() && m_pendingNewAgentSkillPolicySet) {
            const QJsonObject withSkills = m_tools.buildFullConfigWithAgentSkillsAllowlist(
                cfg, aid, m_pendingNewAgentSkillNames);
            if (!withSkills.isEmpty()) {
                cfg = withSkills;
            } else {
                qWarning() << "[Gateway] buildFullConfigWithAgentSkillsAllowlist failed for new agent"
                           << aid;
            }
            m_pendingNewAgentSkillPolicySet = false;
            m_pendingNewAgentSkillNames.clear();
            emit pendingNewAgentSkillPolicyChanged();
        }
        if (!cfg.isEmpty()) {
            m_lastConfigSnapshot = cfg;
            const QByteArray cfgJson = QJsonDocument(cfg).toJson(QJsonDocument::Compact);
            QJsonObject reqParams;
            reqParams[QStringLiteral("raw")] = QString::fromUtf8(cfgJson);
            if (!m_configSnapshotHash.isEmpty())
                reqParams[QStringLiteral("baseHash")] = m_configSnapshotHash;
            sendConfigMutation(QStringLiteral("config.set"), reqParams);
            m_tools.batchSetLocalToolEnabled(enabledIds);
            toolPolicyAgentId = aid;
            qDebug() << "[Gateway] set tools.profile=full + deny for new agent" << aid
                     << "enabledCount=" << enabledIds.size();
        } else {
            qWarning() << "[Gateway] buildFullConfigWithBatchToolPolicy failed for new agent" << aid;
            if (m_pendingNewAgentSkillPolicySet) {
                m_pendingNewAgentSkillPolicySet = false;
                m_pendingNewAgentSkillNames.clear();
                emit pendingNewAgentSkillPolicyChanged();
            }
        }
        m_expectingToolPolicyApplyForAgentId.clear();
    }

    if (!m_tools.toolList().isEmpty()) {
        QString aid = toolPolicyAgentId.trimmed();
        if (aid.isEmpty()) {
            aid = m_tools.catalogAgentId().trimmed();
            if (aid.isEmpty())
                aid = m_defaultAgentId;
        }
        qDebug() << "[ConfigGet→ToolPolicy] applying policy for agent=" << aid
                 << "snapshotHash=" << m_configSnapshotHash;
        m_tools.applyToolPolicyFromConfig(m_lastConfigSnapshot, aid);
        emit toolListChanged();
    }

    // 如果刚才为新 agent 发送了 config.set（deny 列表），
    // 则 chat.send 必须延迟到 config.set 响应确认后再发，
    // 否则 gateway 可能并发处理导致 deny 未生效。
    // 仅在没有发出 config.set 的路径下直接发送。
    if (!toolPolicyAgentId.isEmpty()) {
        // config.set 已发出，m_pendingBootstrapChatMessage 保留不动，
        // 等 config.set 响应到达后再发送（见 config.set 响应处理分支）
    } else if (!m_pendingBootstrapChatMessage.isEmpty()) {
        const QString msg = m_pendingBootstrapChatMessage;
        m_pendingBootstrapChatMessage.clear();
        sendChatMessage(msg);
    }

    emit skillListChanged();

    maybeRetryStashedConfigMutationAfterGet();
    applyPendingKnowledgeBaseDataDir();
}

void GatewayClient::rebuildAgentWorkspaceMapFromConfigObject(
    const QJsonObject &root)
{
    m_agentWorkspaceById.clear();
    m_agentSubagentsById.clear();
    m_agentsDefaultWorkspace.clear();
    if (root.isEmpty())
        return;

    const QJsonObject agents = root.value(QStringLiteral("agents")).toObject();
    m_agentsDefaultWorkspace =
        agents.value(QStringLiteral("defaults")).toObject()
            .value(QStringLiteral("workspace")).toString().trimmed();

    const QJsonArray list = agents.value(QStringLiteral("list")).toArray();
    for (const QJsonValue &v : list) {
        const QJsonObject a = v.toObject();
        const QString id = a.value(QStringLiteral("id")).toString().trimmed();
        const QString ws = a.value(QStringLiteral("workspace")).toString().trimmed();
        if (!id.isEmpty() && !ws.isEmpty())
            m_agentWorkspaceById.insert(id, ws);
        if (!id.isEmpty()) {
            QStringList allowAgents;
            const QJsonArray configured =
                a.value(QStringLiteral("subagents")).toObject()
                    .value(QStringLiteral("allowAgents")).toArray();
            for (const QJsonValue &allowed : configured) {
                const QString subagentId = allowed.toString().trimmed();
                if (!subagentId.isEmpty() && !allowAgents.contains(subagentId))
                    allowAgents.append(subagentId);
            }
            if (!allowAgents.isEmpty())
                m_agentSubagentsById.insert(id, allowAgents);
        }
    }
}

QString GatewayClient::resolveWorkspacePathForAgentId(const QString &agentId) const
{
    const QString id = agentId.trimmed();
    if (id.isEmpty())
        return QString();
    auto it = m_agentWorkspaceById.constFind(id);
    if (it != m_agentWorkspaceById.cend() && !it.value().isEmpty())
        return it.value();
    return m_agentsDefaultWorkspace;
}

void GatewayClient::mergeWorkspaceIntoAgentIdentity()
{
    const QString aid =
        m_agentIdentity.value(QStringLiteral("agentId")).toString().trimmed();
    if (aid.isEmpty())
        return;
    const QString ws = resolveWorkspacePathForAgentId(aid);
    if (ws.isEmpty())
        return;
    m_agentIdentity.insert(QStringLiteral("workspace"), ws);
    emit agentIdentityChanged();
}

void GatewayClient::refreshMcpList()
{
    if (m_state != Connected) {
        if (!m_knowledgeBaseDataDirUserId.isEmpty()) {
            qInfo().noquote() << "[KB-INIT][Gateway] config.get not sent because Gateway is not connected"
                              << "connectionState=" << static_cast<int>(m_state)
                              << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId);
        }
        return;
    }
    const QString requestId = sendRequest(QStringLiteral("config.get"), QJsonObject());
    if (!m_knowledgeBaseDataDirUserId.isEmpty()) {
        qInfo().noquote() << "[KB-INIT][Gateway] config.get sent"
                          << "requestId=" << requestId
                          << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId);
    }
}

void GatewayClient::refreshDocxTemplates()
{
    if (m_state != Connected || m_docxTemplatesLoading)
        return;
    m_docxTemplatesLoading = true;
    emit docxTemplatesLoadStateChanged();
    sendRequest(QStringLiteral("docxTemplates.list"), QJsonObject());
}

QString GatewayClient::knowledgeBaseDataDirForUser(const QString &userId,
                                                    const QString &baseDataDir)
{
    const QByteArray digest = QCryptographicHash::hash(
        userId.trimmed().toUtf8(), QCryptographicHash::Sha256).toHex();
    QString base = baseDataDir.trimmed();
    base.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    base.remove(QRegularExpression(
        QStringLiteral("/users/[0-9a-fA-F]{64}$")));
    if (base.isEmpty())
        base = QStringLiteral("~/.openclaw/kb-data");
    return QStringLiteral("%1/users/%2")
        .arg(base, QString::fromLatin1(digest));
}

void GatewayClient::setKnowledgeBaseDataDirState(bool ready,
                                                  const QString &message)
{
    if (m_knowledgeBaseDataDirReady == ready
        && m_knowledgeBaseDataDirMessage == message) {
        return;
    }
    m_knowledgeBaseDataDirReady = ready;
    m_knowledgeBaseDataDirMessage = message;
    qInfo().noquote() << "[KB-INIT][Gateway] readiness state changed"
                      << "ready=" << ready
                      << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                      << "stage=" << (message.isEmpty() ? QStringLiteral("ready-or-idle") : message);
    emit knowledgeBaseDataDirStateChanged();
}

void GatewayClient::configureKnowledgeBaseForUser(const QString &userId)
{
    const QString normalizedUserId = userId.trimmed();
    qInfo().noquote() << "[KB-INIT][Gateway] configure requested"
                      << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(normalizedUserId)
                      << "connectionState=" << static_cast<int>(m_state);
    if (normalizedUserId.isEmpty()) {
        m_knowledgeBaseDataDirUserId.clear();
        m_knowledgeBaseDesiredDataDir.clear();
        m_pendingKnowledgeBaseConfigMutationReqId.clear();
        m_knowledgeBaseConfigMutationAwaitingRetry = false;
        m_knowledgeBaseAwaitingRestart = false;
        m_knowledgeBaseRestartObserved = false;
        setKnowledgeBaseDataDirState(false, QString());
        return;
    }

    if (normalizedUserId != m_knowledgeBaseDataDirUserId) {
        m_knowledgeBaseDataDirUserId = normalizedUserId;
        m_knowledgeBaseDesiredDataDir.clear();
        m_pendingKnowledgeBaseConfigMutationReqId.clear();
        m_knowledgeBaseConfigMutationAwaitingRetry = false;
        m_knowledgeBaseAwaitingRestart = false;
        m_knowledgeBaseRestartObserved = false;
    }

    setKnowledgeBaseDataDirState(
        false, m_knowledgeBaseAwaitingRestart
            ? QStringLiteral("正在确认重启后的知识库目录...")
            : QStringLiteral("正在初始化当前用户的知识库..."));
    if (m_state == Connected)
        refreshMcpList();
    else
        qInfo() << "[KB-INIT][Gateway] config snapshot deferred until websocket is connected";
}

void GatewayClient::applyPendingKnowledgeBaseDataDir()
{
    if (m_state != Connected || m_knowledgeBaseDataDirUserId.isEmpty()
        || m_lastConfigSnapshot.isEmpty() || m_configHashRetryAfterGet
        || m_configHashRetryInFlight) {
        if (!m_knowledgeBaseDataDirUserId.isEmpty()) {
            qInfo().noquote() << "[KB-INIT][Gateway] config snapshot not applied yet"
                              << "connectionState=" << static_cast<int>(m_state)
                              << "hasUser=" << !m_knowledgeBaseDataDirUserId.isEmpty()
                              << "hasSnapshot=" << !m_lastConfigSnapshot.isEmpty()
                              << "hashRetryAfterGet=" << m_configHashRetryAfterGet
                              << "hashRetryInFlight=" << m_configHashRetryInFlight;
        }
        return;
    }

    const QJsonObject plugins =
        m_lastConfigSnapshot.value(QStringLiteral("plugins")).toObject();
    const QJsonObject entries =
        plugins.value(QStringLiteral("entries")).toObject();
    const QJsonObject kbEntry = entries.value(QStringLiteral("kb")).toObject();
    const QString currentDataDir =
        kbEntry.value(QStringLiteral("config")).toObject()
            .value(QStringLiteral("dataDir")).toString().trimmed();
    if (m_knowledgeBaseDesiredDataDir.isEmpty()) {
        m_knowledgeBaseDesiredDataDir = knowledgeBaseDataDirForUser(
            m_knowledgeBaseDataDirUserId, currentDataDir);
    }
    qInfo().noquote() << "[KB-INIT][Gateway] comparing knowledge-base directories"
                      << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                      << "pluginEntryPresent=" << !kbEntry.isEmpty()
                      << "currentDirConfigured=" << !currentDataDir.isEmpty()
                      << "currentDirectoryTag=" << knowledgeBaseDiagnosticDirectoryTag(currentDataDir)
                      << "desiredDirectoryTag=" << knowledgeBaseDiagnosticDirectoryTag(m_knowledgeBaseDesiredDataDir)
                      << "currentMatchesDesired=" << (currentDataDir == m_knowledgeBaseDesiredDataDir)
                      << "awaitingRestart=" << m_knowledgeBaseAwaitingRestart
                      << "restartObserved=" << m_knowledgeBaseRestartObserved
                      << "mutationPending=" << !m_pendingKnowledgeBaseConfigMutationReqId.isEmpty()
                      << "retryPending=" << m_knowledgeBaseConfigMutationAwaitingRetry;

    if (currentDataDir == m_knowledgeBaseDesiredDataDir) {
        m_pendingKnowledgeBaseConfigMutationReqId.clear();
        if (m_knowledgeBaseAwaitingRestart
            && !m_knowledgeBaseRestartObserved) {
            qInfo() << "[KB-INIT][Gateway] desired directory matches, but restart has not been observed yet";
            setKnowledgeBaseDataDirState(
                false, QStringLiteral("正在重启知识库服务..."));
            return;
        }
        m_knowledgeBaseAwaitingRestart = false;
        m_knowledgeBaseRestartObserved = false;
        setKnowledgeBaseDataDirState(true, QString());
        qDebug().noquote() << "[Gateway][KB] dataDir ready:"
                           << m_knowledgeBaseDesiredDataDir;
        return;
    }

    if (!m_pendingKnowledgeBaseConfigMutationReqId.isEmpty()
        || m_knowledgeBaseConfigMutationAwaitingRetry) {
        qInfo().noquote() << "[KB-INIT][Gateway] directory update already pending"
                          << "requestId=" << m_pendingKnowledgeBaseConfigMutationReqId
                          << "retryPending=" << m_knowledgeBaseConfigMutationAwaitingRetry;
        return;
    }

    QJsonObject fullConfig = m_lastConfigSnapshot;
    QJsonObject fullPlugins =
        fullConfig.value(QStringLiteral("plugins")).toObject();
    QJsonObject fullEntries =
        fullPlugins.value(QStringLiteral("entries")).toObject();
    QJsonObject fullKbEntry =
        fullEntries.value(QStringLiteral("kb")).toObject();
    QJsonObject kbConfig =
        fullKbEntry.value(QStringLiteral("config")).toObject();
    kbConfig[QStringLiteral("dataDir")] = m_knowledgeBaseDesiredDataDir;
    fullKbEntry[QStringLiteral("config")] = kbConfig;
    fullEntries[QStringLiteral("kb")] = fullKbEntry;
    fullPlugins[QStringLiteral("entries")] = fullEntries;
    fullConfig[QStringLiteral("plugins")] = fullPlugins;

    QJsonObject params;
    params[QStringLiteral("raw")] = QString::fromUtf8(
        QJsonDocument(fullConfig).toJson(QJsonDocument::Compact));
    if (!m_configSnapshotHash.isEmpty())
        params[QStringLiteral("baseHash")] = m_configSnapshotHash;

    m_knowledgeBaseAwaitingRestart = true;
    m_knowledgeBaseRestartObserved = false;
    m_pendingKnowledgeBaseConfigMutationReqId =
        sendConfigMutation(QStringLiteral("config.set"), params);
    qInfo().noquote() << "[KB-INIT][Gateway] config.set sent"
                      << "requestId=" << m_pendingKnowledgeBaseConfigMutationReqId
                      << "kbUserTag=" << knowledgeBaseDiagnosticUserTag(m_knowledgeBaseDataDirUserId)
                      << "baseHashPresent=" << !m_configSnapshotHash.isEmpty();
    setKnowledgeBaseDataDirState(
        false, QStringLiteral("正在应用当前用户的知识库目录..."));
    qDebug().noquote() << "[Gateway][KB] switching dataDir to"
                       << m_knowledgeBaseDesiredDataDir;
}

void GatewayClient::refreshToolsCatalog(const QString &agentId)
{
    if (m_state != Connected)
        return;
    const QString useAgent =
        agentId.trimmed().isEmpty() ? m_defaultAgentId : agentId.trimmed();
    const QJsonObject params =
        m_tools.buildToolsCatalogParams(useAgent, true);
    sendRequest(QStringLiteral("tools.catalog"), params);
}

void GatewayClient::consumeToolInstallOutput(const QByteArray &bytes, bool flush)
{
    m_toolInstallStdoutBuffer.append(bytes);
    while (true) {
        const int newline = m_toolInstallStdoutBuffer.indexOf('\n');
        if (newline < 0 && !flush)
            break;
        QByteArray line = newline >= 0
            ? m_toolInstallStdoutBuffer.left(newline)
            : m_toolInstallStdoutBuffer;
        if (newline >= 0)
            m_toolInstallStdoutBuffer.remove(0, newline + 1);
        else
            m_toolInstallStdoutBuffer.clear();
        line = line.trimmed();
        if (line.isEmpty()) {
            if (newline < 0)
                break;
            continue;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (!doc.isObject()) {
            if (newline < 0)
                break;
            continue;
        }
        const QJsonObject event = doc.object();
        bool changed = false;
        if (event.value(QStringLiteral("pct")).isDouble()) {
            const int progress = qBound(0, event.value(QStringLiteral("pct")).toInt(), 100);
            if (progress > m_toolInstallProgress) {
                m_toolInstallProgress = progress;
                changed = true;
            }
        }
        const QString message = event.value(QStringLiteral("message")).toString().trimmed();
        if (!message.isEmpty() && message != m_toolInstallMessage) {
            m_toolInstallMessage = message;
            changed = true;
        }
        if (changed)
            emit toolInstallStateChanged();
        if (newline < 0)
            break;
    }
}

void GatewayClient::finishToolPolicy(const QString &errorMessage)
{
    m_pendingToolPolicyAgentId.clear();
    m_pendingToolPolicyIds.clear();
    m_pendingToolPolicyConfigGetReqId.clear();
    m_pendingToolPolicyMutationReqId.clear();
    m_pendingToolPlugins.clear();
    m_toolPolicyRetried = false;
    m_toolPolicySaved = false;
    emit toolPolicyBusyChanged();

    if (!errorMessage.isEmpty())
        emit errorOccurred(errorMessage);
}

void GatewayClient::refreshPendingToolPolicy()
{
    if (m_state == Connected)
        m_pendingToolPolicyConfigGetReqId = sendRequest(QStringLiteral("config.get"), {});
}

void GatewayClient::applyPendingToolPolicy()
{
    const QJsonObject fullConfig = m_tools.buildFullConfigWithToolToggles(
        m_lastConfigSnapshot, m_pendingToolPolicyAgentId, m_pendingToolPolicyIds,
        m_pendingToolPolicyEnabled);
    if (fullConfig.isEmpty()) {
        finishToolPolicy(QStringLiteral("未找到指定 Agent，无法更新工具状态"));
        return;
    }
    if (fullConfig == m_lastConfigSnapshot) {
        finishToolPolicy();
        return;
    }

    m_pendingToolPolicyMutationReqId = sendRequest(QStringLiteral("config.set"), {
        {QStringLiteral("raw"),
         QString::fromUtf8(QJsonDocument(fullConfig).toJson(QJsonDocument::Compact))},
        {QStringLiteral("baseHash"), m_configSnapshotHash},
    });
}

void GatewayClient::startNextToolPlugin(QProcess *process, const QString &scriptPath,
                                        const QString &stateDir)
{
    const ToolPluginInstall plugin = m_pendingToolPlugins.takeFirst();
    m_toolInstallingId = plugin.toolId;
    m_toolInstallProgress = 0;
    m_toolInstallMessage = QStringLiteral("正在准备安装工具...");
    m_toolInstallStdoutBuffer.clear();
    emit toolInstallStateChanged();
    process->setArguments({scriptPath, plugin.pluginId, QStringLiteral("--state-dir"), stateDir});
    process->start();
}

void GatewayClient::setAgentToolEnabled(const QString &agentId, const QString &toolId,
                                        bool enabled, const QString &pluginId)
{
    setAgentToolsEnabled(agentId, {QVariantMap{
        {QStringLiteral("toolId"), toolId},
        {QStringLiteral("pluginId"), pluginId},
    }}, enabled);
}

void GatewayClient::setAgentToolsEnabled(const QString &agentId, const QVariantList &tools,
                                         bool enabled)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("尚未连接到服务器"));
        return;
    }
    if (m_agentInstallBusy || toolPolicyBusy()) {
        emit errorOccurred(QStringLiteral("工具或专家正在更新，请稍候"));
        return;
    }
    const QString aid = agentId.trimmed();
    if (aid.isEmpty())
        return;

    QStringList toolIds;
    QMap<QString, QString> pluginTools;
    for (const QVariant &entry : tools) {
        const QVariantMap tool = entry.toMap();
        const QString toolId = tool.value(QStringLiteral("toolId")).toString().trimmed();
        if (toolId.isEmpty() || toolIds.contains(toolId))
            continue;
        toolIds.append(toolId);
        const QString pluginId = tool.value(QStringLiteral("pluginId")).toString().trimmed();
        if (enabled && !pluginId.isEmpty() && !pluginTools.contains(pluginId))
            pluginTools.insert(pluginId, toolId);
    }
    if (toolIds.isEmpty())
        return;

    QString backendRoot;
    QList<ToolPluginInstall> plugins;
    if (!pluginTools.isEmpty()) {
        backendRoot = resolvedBackendRoot();
        QFile catalog(QDir(backendRoot).filePath(QStringLiteral("python-skills.json")));
        if (!catalog.open(QIODevice::ReadOnly)) {
            emit errorOccurred(QStringLiteral("无法读取后端工具清单：%1")
                .arg(QDir::toNativeSeparators(catalog.fileName())));
            return;
        }
        const QJsonObject pythonPlugins = QJsonDocument::fromJson(catalog.readAll()).object();
        for (auto it = pluginTools.cbegin(); it != pluginTools.cend(); ++it) {
            if (pythonPlugins.contains(it.key()))
                plugins.append({it.key(), it.value()});
        }
    }

    QString scriptPath;
    QString nodePath;
    if (!plugins.isEmpty()) {
        scriptPath = QDir(backendRoot).filePath(QStringLiteral("scripts/medclaw-skill-install.mjs"));
        if (!QFileInfo::exists(scriptPath)) {
            emit errorOccurred(QStringLiteral("未找到工具安装脚本：%1")
                .arg(QDir::toNativeSeparators(scriptPath)));
            return;
        }
        const QDir installRoot = applicationInstallRoot();
        const QStringList nodeCandidates = {
            QDir(backendRoot).filePath(QStringLiteral("runtime/node/node.exe")),
            installRoot.absoluteFilePath(QStringLiteral("runtime/node/node.exe")),
            QDir(backendRoot).filePath(QStringLiteral("runtime/node/bin/node")),
            installRoot.absoluteFilePath(QStringLiteral("runtime/node/bin/node")),
        };
        for (const QString &candidate : nodeCandidates) {
            if (QFileInfo::exists(candidate)) {
                nodePath = candidate;
                break;
            }
        }
        if (nodePath.isEmpty()) {
            emit errorOccurred(QStringLiteral("未找到工具安装所需的内置 Node 运行时，后端目录：%1")
                .arg(QDir::toNativeSeparators(backendRoot)));
            return;
        }
    }

    m_pendingToolPolicyAgentId = aid;
    m_pendingToolPolicyIds = toolIds;
    m_pendingToolPolicyEnabled = enabled;
    emit toolPolicyBusyChanged();
    if (plugins.isEmpty()) {
        refreshPendingToolPolicy();
        return;
    }

    m_pendingToolPlugins = plugins;
    m_toolInstallBusy = true;
    QString stateDir = defaultOpenClawStateDir();
    if (stateDir.isEmpty())
        stateDir = QDir::home().filePath(QStringLiteral(".openclaw"));
    else if (stateDir.startsWith(QLatin1Char('~')))
        stateDir = expandTildePath(stateDir);

    auto *process = new QProcess(this);
    configureBackgroundProcess(process);
    process->setWorkingDirectory(backendRoot);
    process->setProgram(nodePath);
    const auto stopInstalling = [this, process]() {
        process->deleteLater();
        m_toolInstallBusy = false;
        m_toolInstallingId.clear();
        emit toolInstallStateChanged();
    };
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process]() {
        consumeToolInstallOutput(process->readAllStandardOutput());
    });
    connect(process, &QProcess::errorOccurred, this,
            [this, process, stopInstalling](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        const QString message = QStringLiteral("无法启动工具安装脚本：%1").arg(process->errorString());
        stopInstalling();
        finishToolPolicy(message);
    });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process, scriptPath, stateDir, stopInstalling](
                int exitCode, QProcess::ExitStatus exitStatus) {
        consumeToolInstallOutput(process->readAllStandardOutput(), true);
        const QString stderrText = QString::fromUtf8(process->readAllStandardError()).trimmed();
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            const QString detail = stderrText.isEmpty() ? m_toolInstallMessage : stderrText;
            const QString message = QStringLiteral("工具安装失败（%1）：%2").arg(m_toolInstallingId, detail);
            stopInstalling();
            finishToolPolicy(message);
            return;
        }
        if (!m_pendingToolPolicyAgentId.isEmpty() && !m_pendingToolPlugins.isEmpty()) {
            startNextToolPlugin(process, scriptPath, stateDir);
            return;
        }

        stopInstalling();
        if (m_pendingToolPolicyAgentId.isEmpty())
            finishToolPolicy();
        else
            refreshPendingToolPolicy();
    });
    startNextToolPlugin(process, scriptPath, stateDir);
}

void GatewayClient::batchSetAgentToolsEnabled(const QString &agentId,
                                               const QVariantList &enabledToolIds)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    if (m_agentInstallBusy) {
        emit errorOccurred(QStringLiteral("专家正在召唤中，请稍候"));
        return;
    }
    const QString aid = agentId.trimmed();
    if (aid.isEmpty()) {
        emit errorOccurred(QStringLiteral("agentId \u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }
    if (m_configSnapshotHash.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u914d\u7f6e\u5feb\u7167\u672a\u52a0\u8f7d\uff0c\u8bf7\u5148\u5237\u65b0\u8fde\u63a5"));
        return;
    }

    if (m_lastConfigSnapshot.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u914d\u7f6e\u5feb\u7167\u672a\u52a0\u8f7d\uff0c\u8bf7\u5148\u5237\u65b0\u8fde\u63a5"));
        return;
    }

    QStringList ids;
    for (const QVariant &v : enabledToolIds)
        ids.append(v.toString().trimmed());

    const QJsonObject fullCfg =
        m_tools.buildFullConfigWithBatchToolPolicy(m_lastConfigSnapshot, aid, ids);
    if (fullCfg.isEmpty()) {
        emit errorOccurred(QStringLiteral(
            "\u65e0\u6cd5\u6784\u5efa\u914d\u7f6e\uff0c\u8bf7\u68c0\u67e5 agentId"));
        return;
    }

    const QByteArray cfgJson = QJsonDocument(fullCfg).toJson(QJsonDocument::Compact);
    qDebug() << "[ToolSave] agentId=" << aid
             << "enabledCount=" << ids.size()
             << "hash=" << m_configSnapshotHash
             << "configSize=" << cfgJson.size();

    QJsonObject reqParams;
    reqParams[QStringLiteral("raw")] = QString::fromUtf8(cfgJson);
    if (!m_configSnapshotHash.isEmpty())
        reqParams[QStringLiteral("baseHash")] = m_configSnapshotHash;

    sendConfigMutation(QStringLiteral("config.set"), reqParams);

    m_tools.batchSetLocalToolEnabled(ids);
    emit toolListChanged();
}

void GatewayClient::applyMcpServer(bool isEdit,
                                   const QString &originalServerName,
                                   const QString &serverName,
                                   bool useHttp,
                                   const QString &stdioCommand,
                                   const QString &stdioArgsMultiline,
                                   const QString &httpUrl,
                                   const QString &description,
                                   const QString &envJson)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QString name = serverName.trimmed();
    if (name.isEmpty()) {
        emit errorOccurred(
            QStringLiteral("MCP \u670d\u52a1\u540d\u79f0\u4e0d\u80fd\u4e3a\u7a7a"));
        return;
    }
    QJsonObject serverObj;
    if (useHttp) {
        const QString u = httpUrl.trimmed();
        if (u.isEmpty()) {
            emit errorOccurred(
                QStringLiteral("\u8bf7\u586b\u5199 MCP \u670d\u52a1 URL"));
            return;
        }
        serverObj[QStringLiteral("url")] = u;
    } else {
        const QString c = stdioCommand.trimmed();
        if (c.isEmpty()) {
            emit errorOccurred(
                QStringLiteral("\u8bf7\u9009\u62e9\u6216\u586b\u5199\u542f\u52a8\u547d\u4ee4"));
            return;
        }
        serverObj[QStringLiteral("command")] = c;
        QJsonArray args;
        const QStringList lines = stdioArgsMultiline.split(QLatin1Char('\n'));
        for (QString ln : lines) {
            ln = ln.trimmed();
            if (!ln.isEmpty())
                args.append(ln);
        }
        if (!args.isEmpty())
            serverObj[QStringLiteral("args")] = args;
    }
    const QString d = description.trimmed();
    if (!d.isEmpty())
        serverObj[QStringLiteral("description")] = d;

    if (!envJson.trimmed().isEmpty()) {
        const QJsonDocument envDoc = QJsonDocument::fromJson(envJson.toUtf8());
        if (envDoc.isObject() && !envDoc.object().isEmpty())
            serverObj[QStringLiteral("env")] = envDoc.object();
    }

    QJsonObject serversPatch;
    const QString orig = originalServerName.trimmed();
    if (isEdit && !orig.isEmpty() && orig != name)
        serversPatch[orig] = QJsonValue(QJsonValue::Null);
    serversPatch[name] = serverObj;

    QJsonObject mcpObj;
    mcpObj[QStringLiteral("servers")] = serversPatch;
    QJsonObject rawTop;
    rawTop[QStringLiteral("mcp")] = mcpObj;

    QJsonObject params;
    params[QStringLiteral("raw")] =
        QString::fromUtf8(QJsonDocument(rawTop).toJson(QJsonDocument::Compact));
    if (!m_configSnapshotHash.isEmpty())
        params[QStringLiteral("baseHash")] = m_configSnapshotHash;

    sendConfigMutation(QStringLiteral("config.patch"), params);
}

void GatewayClient::removeMcpServer(const QString &serverName)
{
    if (m_state != Connected) {
        emit errorOccurred(
            QStringLiteral("\u5c1a\u672a\u8fde\u63a5\u5230\u670d\u52a1\u5668"));
        return;
    }
    const QString n = serverName.trimmed();
    if (n.isEmpty())
        return;

    QJsonObject serversPatch;
    serversPatch[n] = QJsonValue(QJsonValue::Null);
    QJsonObject mcpObj;
    mcpObj[QStringLiteral("servers")] = serversPatch;
    QJsonObject rawTop;
    rawTop[QStringLiteral("mcp")] = mcpObj;

    QJsonObject params;
    params[QStringLiteral("raw")] =
        QString::fromUtf8(QJsonDocument(rawTop).toJson(QJsonDocument::Compact));
    if (!m_configSnapshotHash.isEmpty())
        params[QStringLiteral("baseHash")] = m_configSnapshotHash;

    sendConfigMutation(QStringLiteral("config.patch"), params);
}

bool GatewayClient::saveTextToFile(const QString &localPath, const QString &content)
{
    const QString p = localPath.trimmed();
    if (p.isEmpty())
        return false;
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const QByteArray utf8 = content.toUtf8();
    return f.write(utf8) == utf8.size();
}

QString GatewayClient::extractPayloadSessionKey(const QJsonObject &payload) const
{
    auto pick = [](const QJsonObject &o) -> QString {
        const QString s = o.value(QStringLiteral("sessionKey")).toString().trimmed();
        return s;
    };

    QString sk = pick(payload);
    if (!sk.isEmpty())
        return sk;

    const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
    sk = pick(data);
    if (!sk.isEmpty())
        return sk;

    QString aid = payload.value(QStringLiteral("agentId")).toString().trimmed();
    if (aid.isEmpty())
        aid = data.value(QStringLiteral("agentId")).toString().trimmed();
    if (!aid.isEmpty())
        return QStringLiteral("agent:%1:main").arg(aid);

    return QString();
}

void GatewayClient::rememberCollaborationChildSessionHint(const QJsonObject &payload)
{
    const QString currentTaskKey = m_currentTaskSessionKey.trimmed();
    if (currentTaskKey.isEmpty())
        return;

    // sessions_spawn events normally carry the controller sessionKey at the
    // top level and the childSessionKey in a nested object or JSON text.  Read
    // child keys first; otherwise the controller key masks the new session
    // until sessions.list exposes it after the run has finished.
    QStringList childSessionKeys;
    QStringList explicitParentKeys;
    QStringList eventSessionKeys;
    const QRegularExpression childKeyInText(QStringLiteral(
        "[\\\"']childSessionKey[\\\"']\\s*:\\s*[\\\"']([^\\\"']+)[\\\"']"));
    std::function<void(const QJsonValue &, int)> visit;
    visit = [&](const QJsonValue &value, int depth) {
        if (depth > 8)
            return;
        if (value.isObject()) {
            const QJsonObject object = value.toObject();
            for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
                const QString field = it.key();
                const QString text = it.value().isString()
                    ? it.value().toString().trimmed() : QString();
                if (field == QLatin1String("childSessionKey") && !text.isEmpty())
                    childSessionKeys.append(text);
                else if ((field == QLatin1String("parentSessionKey")
                          || field == QLatin1String("spawnedBy")) && !text.isEmpty())
                    explicitParentKeys.append(text);
                else if ((field == QLatin1String("sessionKey")
                          || field == QLatin1String("key")) && !text.isEmpty())
                    eventSessionKeys.append(text);
                visit(it.value(), depth + 1);
            }
            return;
        }
        if (value.isArray()) {
            const QJsonArray array = value.toArray();
            for (const QJsonValue &item : array)
                visit(item, depth + 1);
            return;
        }
        if (!value.isString())
            return;
        const QString text = value.toString().trimmed();
        const QRegularExpressionMatch childMatch = childKeyInText.match(text);
        if (childMatch.hasMatch()) {
            const QString key = childMatch.captured(1).trimmed();
            if (!key.isEmpty() && !childSessionKeys.contains(key))
                childSessionKeys.append(key);
        }
        if (text.size() < 2 || text.size() > 1024 * 1024
            || (text.at(0) != QLatin1Char('{') && text.at(0) != QLatin1Char('[')))
            return;
        QJsonParseError parseError;
        const QJsonDocument document =
            QJsonDocument::fromJson(text.toUtf8(), &parseError);
        if (parseError.error == QJsonParseError::NoError)
            visit(document.isObject() ? QJsonValue(document.object())
                                      : QJsonValue(document.array()), depth + 1);
    };
    visit(QJsonValue(payload), 0);

    const QString taskKey = currentTaskKey;
    const QJsonObject eventData = payload.value(QStringLiteral("data")).toObject();
    const QString eventState = payload.value(QStringLiteral("state")).toString().trimmed().toLower();
    const QString eventDataState = eventData.value(QStringLiteral("state"))
                                       .toString().trimmed().toLower();
    const QString phase = eventData.value(QStringLiteral("phase")).toString(
        payload.value(QStringLiteral("phase")).toString()).trimmed().toLower();
    const QString subEvent = payload.value(QStringLiteral("event"))
                                 .toString().trimmed().toLower();
    const bool marksFailed = eventState == QLatin1String("failed")
        || eventState == QLatin1String("failure")
        || eventState == QLatin1String("error")
        || eventDataState == QLatin1String("failed")
        || eventDataState == QLatin1String("failure")
        || eventDataState == QLatin1String("error");
    const bool marksCancelled = eventState == QLatin1String("aborted")
        || eventState == QLatin1String("cancelled")
        || eventDataState == QLatin1String("aborted")
        || eventDataState == QLatin1String("cancelled");
    const bool marksComplete = !marksFailed && !marksCancelled
        && (eventState == QLatin1String("complete")
        || eventState == QLatin1String("completed")
        || eventState == QLatin1String("done")
        || eventState == QLatin1String("finished")
        || eventDataState == QLatin1String("complete")
        || eventDataState == QLatin1String("completed")
        || eventDataState == QLatin1String("done")
        || eventDataState == QLatin1String("finished")
        || phase == QLatin1String("complete")
        || phase == QLatin1String("done")
        || phase == QLatin1String("end")
        || subEvent.contains(QLatin1String("complete"))
        || subEvent.contains(QLatin1String("done"))
        || subEvent.contains(QLatin1String("finish"))
        || subEvent.contains(QLatin1String("end")));
    const bool marksRunning = !marksComplete && !marksFailed && !marksCancelled
        && (eventState == QLatin1String("running")
            || eventDataState == QLatin1String("running")
            || phase == QLatin1String("start")
            || eventData.contains(QStringLiteral("delta"))
            || subEvent.contains(QLatin1String("start"))
            || subEvent.contains(QLatin1String("delta"))
            || subEvent.contains(QLatin1String("chunk")));
    const bool hasLifecycleState = marksComplete || marksRunning;

    for (const QString &candidate : eventSessionKeys) {
        if ((candidate.contains(QLatin1String(":subagent:"))
             || candidate.contains(QLatin1String(":acp:")))
            && !childSessionKeys.contains(candidate)) {
            childSessionKeys.append(candidate);
        }
    }
    if (childSessionKeys.isEmpty()) {
        // Some completion events only carry agentId (or the agent main key).
        // Update the latest known child for that agent instead of leaving the
        // picker spinner running forever.
        if (hasLifecycleState) {
            const QString eventKey = extractPayloadSessionKey(payload).trimmed();
            const QString eventAgentId = agentIdFromSessionKey(eventKey);
            int targetIndex = -1;
            int sameAgentCount = 0;
            for (int i = m_collaborationChildSessionHints.size() - 1; i >= 0; --i) {
                const QVariantMap existing = m_collaborationChildSessionHints.at(i).toMap();
                const QString parentKey =
                    existing.value(QStringLiteral("parentSessionKey")).toString();
                const QString spawnedBy =
                    existing.value(QStringLiteral("spawnedBy")).toString();
                if (parentKey != taskKey && spawnedBy != taskKey)
                    continue;
                const QString existingKey =
                    existing.value(QStringLiteral("sessionKey")).toString();
                if (!eventKey.isEmpty() && eventKey == existingKey) {
                    targetIndex = i;
                    break;
                }
                if (!eventAgentId.isEmpty()
                    && eventAgentId == existing.value(QStringLiteral("agentId")).toString()) {
                    ++sameAgentCount;
                    targetIndex = i;
                }
            }
            // A bare agentId cannot tell us which sibling session ended. Leave
            // both untouched when that agent has multiple active sessions.
            if (targetIndex >= 0
                && (sameAgentCount == 1
                    || eventKey == m_collaborationChildSessionHints.at(targetIndex).toMap()
                        .value(QStringLiteral("sessionKey")).toString())) {
                QVariantMap existing = m_collaborationChildSessionHints.at(targetIndex).toMap();
                const bool nextRunning = marksRunning;
                const QString childKey =
                    existing.value(QStringLiteral("sessionKey")).toString().trimmed();
                if (!childKey.isEmpty()) {
                    if (nextRunning)
                        m_chatRunningSessionKeys.insert(childKey);
                    else
                        m_chatRunningSessionKeys.remove(childKey);
                }
                const bool hintChanged =
                    existing.value(QStringLiteral("isRunning"), true).toBool()
                    != nextRunning;
                if (hintChanged) {
                    existing[QStringLiteral("isRunning")] = nextRunning;
                    existing[QStringLiteral("updatedAt")] = QVariant(
                        static_cast<qlonglong>(QDateTime::currentMSecsSinceEpoch()));
                    m_collaborationChildSessionHints[targetIndex] = existing;
                }
                const QString parentKey =
                    existing.value(QStringLiteral("parentSessionKey")).toString();
                const QString spawnedBy =
                    existing.value(QStringLiteral("spawnedBy")).toString();
                const QString controllerKey = taskSessionInfoByKey(parentKey).isEmpty()
                    ? spawnedBy : parentKey;
                if (hintChanged || !childKey.isEmpty())
                    emit collaborationParticipantsChanged();
                if (!controllerKey.isEmpty())
                    syncCollaborationTaskStatus(controllerKey);
                if (controllerKey == m_currentTaskSessionKey.trimmed())
                    emit taskSessionListChanged();
                if (!nextRunning)
                    maybeShowControllerProducts();
            }
        }
        return;
    }

    const QString sessionKey = childSessionKeys.constFirst().trimmed();
    if (sessionKey.isEmpty() || sessionKey == taskKey)
        return;

    QString parentKey;
    for (const QString &candidate : explicitParentKeys) {
        if (candidate == taskKey) {
            parentKey = candidate;
            break;
        }
    }
    if (parentKey.isEmpty() && eventSessionKeys.contains(taskKey))
        parentKey = taskKey;
    if (parentKey.isEmpty() && !explicitParentKeys.isEmpty())
        parentKey = explicitParentKeys.constFirst();

    if (!parentKey.isEmpty() && parentKey != taskKey)
        return;
    if (parentKey.isEmpty()
        && !sessionKey.contains(QLatin1String(":subagent:"))
        && !sessionKey.contains(QLatin1String(":acp:")))
        return;

    const QString agentId = agentIdFromSessionKey(sessionKey);
    if (agentId.isEmpty())
        return;

    int existingIndex = -1;
    for (int i = 0; i < m_collaborationChildSessionHints.size(); ++i) {
        if (m_collaborationChildSessionHints.at(i).toMap()
                .value(QStringLiteral("sessionKey")).toString() == sessionKey) {
            existingIndex = i;
            break;
        }
    }

    // Old preselected teams may emit only a bare subagent key. Keep that
    // fallback, but require dynamic expert-selected agents to carry an
    // explicit relationship to the active controller session.
    if (parentKey.isEmpty() && existingIndex < 0) {
        QStringList selectedAgents =
            taskSessionAgentIds(taskSessionInfoByKey(taskKey));
        const QString controllerAgentId = agentIdFromSessionKey(taskKey);
        for (const QString &configuredId :
             m_agentSubagentsById.value(controllerAgentId)) {
            const QString aid = configuredId.trimmed();
            if (!aid.isEmpty() && !selectedAgents.contains(aid))
                selectedAgents.append(aid);
        }
        if (!selectedAgents.contains(agentId))
            return;
    }

    QVariantMap row;
    const QVariantMap previous = existingIndex >= 0
        ? m_collaborationChildSessionHints.at(existingIndex).toMap()
        : QVariantMap();
    const QString controllerKey = parentKey.isEmpty()
        ? previous.value(QStringLiteral("parentSessionKey"), taskKey).toString()
        : parentKey;
    row[QStringLiteral("sessionKey")] = sessionKey;
    row[QStringLiteral("agentId")] = agentId;
    row[QStringLiteral("parentSessionKey")] = parentKey.isEmpty()
        ? previous.value(QStringLiteral("parentSessionKey"), taskKey)
        : QVariant(parentKey);
    row[QStringLiteral("spawnedBy")] = parentKey.isEmpty()
        ? previous.value(QStringLiteral("spawnedBy"), taskKey)
        : QVariant(parentKey);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    row[QStringLiteral("startedAt")] = previous.isEmpty()
        ? QVariant(static_cast<qlonglong>(now))
        : previous.value(QStringLiteral("startedAt"));
    row[QStringLiteral("updatedAt")] = QVariant(static_cast<qlonglong>(now));
    row[QStringLiteral("isRunning")] = hasLifecycleState
        ? QVariant(marksRunning)
        : previous.value(QStringLiteral("isRunning"), true);
    if (hasLifecycleState) {
        if (marksRunning)
            m_chatRunningSessionKeys.insert(sessionKey);
        else
            m_chatRunningSessionKeys.remove(sessionKey);
    }

    if (existingIndex >= 0) {
        const bool wasRunning = previous.value(QStringLiteral("isRunning"), true).toBool();
        m_collaborationChildSessionHints[existingIndex] = row;
        emit collaborationParticipantsChanged();
        if (hasLifecycleState)
            syncCollaborationTaskStatus(controllerKey);
        if (wasRunning != row.value(QStringLiteral("isRunning")).toBool()
            && !hasLifecycleState) {
            syncCollaborationTaskStatus(controllerKey);
        }
        if (controllerKey == m_currentTaskSessionKey.trimmed()) {
            emit taskSessionListChanged();
        }
        ensureChildSessionOutputDir(sessionKey, parentKey.isEmpty() ? taskKey : parentKey);
        if (!row.value(QStringLiteral("isRunning")).toBool())
            maybeShowControllerProducts();
        return;
    }
    m_collaborationChildSessionHints.append(row);
    emit collaborationParticipantsChanged();
    if (hasLifecycleState)
        syncCollaborationTaskStatus(controllerKey);
    if (controllerKey == m_currentTaskSessionKey.trimmed())
        emit taskSessionListChanged();
    ensureChildSessionOutputDir(sessionKey, parentKey.isEmpty() ? taskKey : parentKey);
}

void GatewayClient::refreshCollaborationSessionsAfterSpawn(
    const QString &toolName, const QString &toolResult)
{
    QString normalizedName = toolName.trimmed().toLower();
    normalizedName.replace(QLatin1Char('.'), QLatin1Char('_'));
    normalizedName.replace(QLatin1Char('-'), QLatin1Char('_'));
    const bool isSpawn = normalizedName.contains(QLatin1String("sessions_spawn"))
        || toolResult.contains(QLatin1String("childSessionKey"),
                               Qt::CaseInsensitive);
    const QString taskKey = m_currentTaskSessionKey.trimmed();
    if (!isSpawn || taskKey.isEmpty())
        return;

    if (!toolResult.trimmed().isEmpty()) {
        QJsonObject hintPayload;
        hintPayload[QStringLiteral("sessionKey")] = taskKey;
        hintPayload[QStringLiteral("content")] = toolResult;
        rememberCollaborationChildSessionHint(hintPayload);
    }

    refreshSessions();
    for (const int delayMs : {300, 1200}) {
        QTimer::singleShot(delayMs, this, [this, taskKey]() {
            if (m_state == Connected && m_currentTaskSessionKey == taskKey)
                refreshSessions();
        });
    }
}

QVariantMap GatewayClient::collaborationChildHintForAgent(
    const QString &agentId, const QString &taskKey) const
{
    const QString aid = agentId.trimmed();
    const QString parent = taskKey.trimmed();
    if (aid.isEmpty() || parent.isEmpty())
        return QVariantMap();
    QVariantMap best;
    for (const QVariant &v : m_collaborationChildSessionHints) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("agentId")).toString() != aid)
            continue;
        const QString spawnedBy = row.value(QStringLiteral("spawnedBy")).toString();
        const QString parentSessionKey =
            row.value(QStringLiteral("parentSessionKey")).toString();
        if (spawnedBy != parent && parentSessionKey != parent)
            continue;
        if (best.isEmpty()) {
            best = row;
            continue;
        }
        const bool candidateRunning =
            row.value(QStringLiteral("isRunning")).toBool();
        const bool bestRunning =
            best.value(QStringLiteral("isRunning")).toBool();
        if (candidateRunning != bestRunning) {
            if (candidateRunning)
                best = row;
            continue;
        }
        if (row.value(QStringLiteral("updatedAt")).toLongLong()
            > best.value(QStringLiteral("updatedAt")).toLongLong()) {
            best = row;
        }
    }
    return best;
}

bool GatewayClient::eventAppliesToCurrentUiSession(
    const QJsonObject &payload, bool allowIfKeyMissing) const
{
    const QString cur = currentUiSessionKey();
    if (cur.isEmpty())
        return allowIfKeyMissing;

    const QString evt = extractPayloadSessionKey(payload);
    if (evt.isEmpty())
        return allowIfKeyMissing;

    if (evt == cur)
        return true;

    // 子 agent 的部分 session.tool 完成事件只携带 agentId，不携带
    // sessionKey。extractPayloadSessionKey 会将其合成为 agent:<id>:main；
    // 当前正在查看的却是 agent:<id>:subagent:<uuid>，不能因此丢弃结果。
    const QJsonObject data = payload.value(QStringLiteral("data")).toObject();
    const bool hasExplicitSessionKey =
        !payload.value(QStringLiteral("sessionKey")).toString().trimmed().isEmpty()
        || !data.value(QStringLiteral("sessionKey")).toString().trimmed().isEmpty();
    const QString eventAgentId = agentIdFromSessionKey(evt);
    const QString currentAgentId = agentIdFromSessionKey(cur);
    if (!hasExplicitSessionKey
        && !eventAgentId.isEmpty()
        && eventAgentId == currentAgentId) {
        // Do not let a synthesized agent:<id>:main event paint onto the
        // expert controller transcript while a child of the same agent is
        // running, or onto a different sibling session.
        const QString taskKey = m_currentTaskSessionKey.trimmed();
        if (!taskKey.isEmpty() && cur == taskKey)
            return false;
        return true;
    }

    return false;
}

// ═══════════════════════════════════════════════════════════════════════
//  设置：记忆 / 沙箱 / 记忆条目管理
// ═══════════════════════════════════════════════════════════════════════

void GatewayClient::parseSettingsFromConfig()
{
    if (m_lastConfigSnapshot.isEmpty())
        return;

    const QJsonObject agents =
        m_lastConfigSnapshot.value(QStringLiteral("agents")).toObject();
    const QJsonObject defaults =
        agents.value(QStringLiteral("defaults")).toObject();

    // memorySearch.enabled（默认 true）
    const QJsonObject memSearch =
        defaults.value(QStringLiteral("memorySearch")).toObject();
    const bool newMem = memSearch.contains(QStringLiteral("enabled"))
        ? memSearch.value(QStringLiteral("enabled")).toBool(true)
        : true;
    if (m_memoryEnabled != newMem) {
        m_memoryEnabled = newMem;
        emit memoryEnabledChanged();
    }

    // sandbox.mode → 0=auto(non-main) 1=local(off) 2=all
    const QJsonObject sandbox =
        defaults.value(QStringLiteral("sandbox")).toObject();
    const QString modeStr =
        sandbox.value(QStringLiteral("mode")).toString().trimmed();
    int newSb = 0;
    if (modeStr == QLatin1String("off"))
        newSb = 1;
    else if (modeStr == QLatin1String("all"))
        newSb = 2;
    if (m_sandboxMode != newSb) {
        m_sandboxMode = newSb;
        emit sandboxModeChanged();
    }

    // LLM judgment（本地）
    const bool newLlm = m_config.llmJudgmentEnabled();
    if (m_llmJudgmentEnabled != newLlm) {
        m_llmJudgmentEnabled = newLlm;
        emit llmJudgmentEnabledChanged();
    }
}

void GatewayClient::saveGeneralSettings(bool memEnabled, bool llmEnabled, int sbMode)
{
    if (m_state != Connected) {
        emit errorOccurred(QStringLiteral("尚未连接到服务器"));
        return;
    }

    // 构建 config.patch payload
    QJsonObject memSearch;
    memSearch[QStringLiteral("enabled")] = memEnabled;
    QJsonObject sandboxObj;
    switch (sbMode) {
    case 1:  sandboxObj[QStringLiteral("mode")] = QStringLiteral("off");      break;
    case 2:  sandboxObj[QStringLiteral("mode")] = QStringLiteral("all");      break;
    default: sandboxObj[QStringLiteral("mode")] = QStringLiteral("non-main"); break;
    }
    QJsonObject defaults;
    defaults[QStringLiteral("memorySearch")] = memSearch;
    defaults[QStringLiteral("sandbox")]      = sandboxObj;
    QJsonObject agents;
    agents[QStringLiteral("defaults")] = defaults;
    QJsonObject rawTop;
    rawTop[QStringLiteral("agents")] = agents;

    QJsonObject params;
    params[QStringLiteral("raw")] =
        QString::fromUtf8(QJsonDocument(rawTop).toJson(QJsonDocument::Compact));
    if (!m_configSnapshotHash.isEmpty())
        params[QStringLiteral("baseHash")] = m_configSnapshotHash;
    sendConfigMutation(QStringLiteral("config.patch"), params);

    // 更新本地状态
    if (m_memoryEnabled != memEnabled) {
        m_memoryEnabled = memEnabled;
        emit memoryEnabledChanged();
    }
    if (m_sandboxMode != sbMode) {
        m_sandboxMode = sbMode;
        emit sandboxModeChanged();
    }

    // LLM 判定：本地持久化
    if (m_llmJudgmentEnabled != llmEnabled) {
        m_llmJudgmentEnabled = llmEnabled;
        m_config.setLlmJudgmentEnabled(llmEnabled);
        emit llmJudgmentEnabledChanged();
    }

    emit settingsSaved();
    qDebug() << "[Settings] saved: memory=" << memEnabled
             << "llm=" << llmEnabled << "sandbox=" << sbMode;
}

// ── 记忆条目 CRUD（本地 JSON）──

static QString memoryEntriesFilePath()
{
    static const QString p =
        QStringLiteral("AppData/config/memory_entries.json");
    return p;
}

void GatewayClient::loadMemoryEntries()
{
    m_memoryEntries.clear();
    QFile f(memoryEntriesFilePath());
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
        f.close();
        if (doc.isArray()) {
            const QJsonArray arr = doc.array();
            for (const QJsonValue &v : arr) {
                if (v.isObject())
                    m_memoryEntries.append(v.toObject().toVariantMap());
            }
        }
    }
    emit memoryEntriesChanged();
}

void GatewayClient::saveMemoryEntriesToDisk()
{
    QDir().mkpath(QStringLiteral("AppData/config"));
    QJsonArray arr;
    for (const QVariant &v : m_memoryEntries)
        arr.append(QJsonObject::fromVariantMap(v.toMap()));
    QFile f(memoryEntriesFilePath());
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write(QJsonDocument(arr).toJson(QJsonDocument::Indented));
}

void GatewayClient::addMemoryEntry(const QString &title, const QString &content)
{
    QVariantMap e;
    e[QStringLiteral("id")] = QUuid::createUuid().toString(QUuid::WithoutBraces);
    e[QStringLiteral("title")] = title.trimmed();
    e[QStringLiteral("content")] = content.trimmed();
    e[QStringLiteral("date")] =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
    m_memoryEntries.append(e);
    saveMemoryEntriesToDisk();
    emit memoryEntriesChanged();
}

void GatewayClient::updateMemoryEntry(const QString &id, const QString &title,
                                       const QString &content)
{
    for (int i = 0; i < m_memoryEntries.size(); ++i) {
        QVariantMap e = m_memoryEntries[i].toMap();
        if (e.value(QStringLiteral("id")).toString() == id) {
            e[QStringLiteral("title")] = title.trimmed();
            e[QStringLiteral("content")] = content.trimmed();
            e[QStringLiteral("date")] =
                QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
            m_memoryEntries[i] = e;
            saveMemoryEntriesToDisk();
            emit memoryEntriesChanged();
            return;
        }
    }
}

void GatewayClient::deleteMemoryEntry(const QString &id)
{
    for (int i = 0; i < m_memoryEntries.size(); ++i) {
        if (m_memoryEntries[i].toMap().value(QStringLiteral("id")).toString() == id) {
            m_memoryEntries.removeAt(i);
            saveMemoryEntriesToDisk();
            emit memoryEntriesChanged();
            return;
        }
    }
}
