#include "../gateway_client.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTest>
#include <QWebSocketServer>

class GatewayClientRecoveryTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_temp;
    const QString m_originalDirectory = QDir::currentPath();
    QString m_scriptPath;

    static QString urlFor(quint16 port)
    {
        return QStringLiteral("ws://127.0.0.1:%1").arg(port);
    }

    static QByteArray recoveryLog()
    {
        QFile log(QDir(QString::fromUtf8(qgetenv("OPENCLAW_STATE_DIR")))
                      .filePath(QStringLiteral("logs/manual-start.log")));
        if (!log.open(QIODevice::ReadOnly))
            return {};
        return log.readAll();
    }

    static void respondToConnect(QWebSocketServer &server, bool reject)
    {
        QObject::connect(&server, &QWebSocketServer::newConnection, &server,
                         [&server, reject]() {
            QWebSocket *peer = server.nextPendingConnection();
            QObject::connect(peer, &QWebSocket::textMessageReceived, peer,
                             [peer, reject](const QString &message) {
                const QJsonObject request = QJsonDocument::fromJson(message.toUtf8()).object();
                if (request.value(QStringLiteral("method")).toString() != QStringLiteral("connect"))
                    return;
                QJsonObject response{{QStringLiteral("type"), QStringLiteral("res")},
                                     {QStringLiteral("id"), request.value(QStringLiteral("id"))},
                                     {QStringLiteral("ok"), !reject}};
                if (reject) {
                    response[QStringLiteral("error")] = QJsonObject{
                        {QStringLiteral("message"), QStringLiteral("unauthorized")},
                        {QStringLiteral("details"), QJsonObject{
                            {QStringLiteral("code"), QStringLiteral("AUTH_TOKEN_MISMATCH")}}}};
                } else {
                    response[QStringLiteral("payload")] = QJsonObject{};
                }
                peer->sendTextMessage(QString::fromUtf8(
                    QJsonDocument(response).toJson(QJsonDocument::Compact)));
            });
            const QJsonObject challenge{
                {QStringLiteral("type"), QStringLiteral("event")},
                {QStringLiteral("event"), QStringLiteral("connect.challenge")},
                {QStringLiteral("payload"), QJsonObject{
                    {QStringLiteral("nonce"), QStringLiteral("test-nonce")}}}};
            peer->sendTextMessage(QString::fromUtf8(
                QJsonDocument(challenge).toJson(QJsonDocument::Compact)));
        });
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(QDir::setCurrent(m_temp.path()));
        qputenv("OPENCLAW_STATE_DIR", QDir(m_temp.path()).filePath("state").toUtf8());
        qputenv("MEDCLAW_GATEWAY_TOKEN", "gateway-test-token");
        QCOMPARE(QDir(QCoreApplication::applicationDirPath()).dirName(), QStringLiteral("client"));
        QDir installRoot(QCoreApplication::applicationDirPath());
        QVERIFY(installRoot.cdUp());
        m_scriptPath = installRoot.filePath(QStringLiteral("tools/start-backend.ps1"));
        QVERIFY2(!QFile::exists(m_scriptPath), "The test must not overwrite an existing script");
    }

    void sessionInputFilesSurviveReopenAndRemoval()
    {
        const QString folder = m_temp.filePath(QStringLiteral("inputs 目录"));
        QVERIFY(QDir().mkpath(folder));
        const QString path = m_temp.filePath(QStringLiteral("image 1.nii"));
        QFile input(path);
        QVERIFY(input.open(QIODevice::WriteOnly));
        input.close();
        const QVariantMap file{{"fileUrl", QUrl::fromLocalFile(path).toString()}};
        const QVariantMap dir{{"path", folder}, {"isDir", true}};
        const QVariantList history{QVariantMap{{"role", "user"},
                                               {"content", QStringLiteral("\"%1\"").arg(path)}}};
        {
            GatewayClient client;
            client.setTaskSessionUserId("alice");
            QVERIFY(!client.replaceCurrentSessionInputFiles({dir}));
            client.setCurrentSessionKey("task:A");
            QVERIFY(client.replaceCurrentSessionInputFiles({dir, file, QVariantMap{{"path", path}}}));
            client.setCurrentSessionKey("task:B");
            QVERIFY(client.currentSessionInputFiles().isEmpty());
            client.rememberInputFilesFromHistory(history);
            QCOMPARE(client.currentSessionInputFiles().size(), 1);
            QVERIFY(client.replaceCurrentSessionInputFiles({}));
        }
        QSqlDatabase::removeDatabase(QStringLiteral("medclaw_task_sessions"));
        GatewayClient reopened;
        reopened.setTaskSessionUserId("alice");
        reopened.setCurrentSessionKey("task:A");
        const QVariantList saved = reopened.currentSessionInputFiles();
        QCOMPARE(saved.size(), 2);
        QCOMPARE(saved[0].toMap().value("path").toString(), folder);
        QVERIFY(saved[0].toMap().value("folder").toBool());
        QCOMPARE(saved[1].toMap().value("path").toString(), path);
        QVERIFY(reopened.replaceCurrentSessionInputFiles({dir}));
        reopened.rememberInputFilesFromHistory(history);
        QCOMPARE(reopened.currentSessionInputFiles().size(), 1);
        reopened.setCurrentSessionKey("task:B");
        reopened.rememberInputFilesFromHistory(history);
        QVERIFY(reopened.currentSessionInputFiles().isEmpty());
        reopened.setTaskSessionUserId("bob");
        reopened.setCurrentSessionKey("task:A");
        QVERIFY(reopened.currentSessionInputFiles().isEmpty());
        QVERIFY(QFileInfo::exists(path));
    }

    void runningGatewayConnectsWithoutRecoveryScript()
    {
        QWebSocketServer server(QStringLiteral("test"), QWebSocketServer::NonSecureMode);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        respondToConnect(server, false);
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        const QString url = urlFor(server.serverPort())
            + QStringLiteral("?token=query-token-must-not-be-logged");
        client.ensureLocalGatewayService(url);
        client.connectToServer(url); // login may complete while the startup probe is running
        QTRY_COMPARE_WITH_TIMEOUT(client.connectionState(), int(GatewayClient::Connected), 5000);
        QCOMPARE(failures.count(), 0);
        const QByteArray log = recoveryLog();
        QVERIFY(log.contains("recovery.request"));
        QVERIFY(log.contains("recovery.probe-start"));
        QVERIFY(log.contains("recovery.probe-result"));
        QVERIFY(log.contains("connection.attempt"));
        QVERIFY(log.contains("connection.transport-connected"));
        QVERIFY(log.contains("connection.challenge-received"));
        QVERIFY(log.contains("connection.handshake-succeeded"));
        QVERIFY(!log.contains("query-token-must-not-be-logged"));
        QVERIFY(!log.contains("gateway-test-token"));
        client.disconnectFromServer();
    }

    void authenticationFailureDoesNotTriggerRecovery()
    {
        QWebSocketServer server(QStringLiteral("test"), QWebSocketServer::NonSecureMode);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        respondToConnect(server, true);
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        QSignalSpy errors(&client, &GatewayClient::errorOccurred);
        const QString url = urlFor(server.serverPort());
        client.ensureLocalGatewayService(url);
        client.connectToServer(url);
        QTRY_VERIFY_WITH_TIMEOUT(errors.count() > 0, 5000);
        QTest::qWait(300);
        QCOMPARE(failures.count(), 0);
        const QByteArray log = recoveryLog();
        QVERIFY(log.contains("connection.handshake-rejected"));
        QVERIFY(log.contains("AUTH_TOKEN_MISMATCH"));
        QVERIFY(!log.contains("gateway-test-token"));
        QVERIFY(client.connectionState() != int(GatewayClient::Connected));
        client.disconnectFromServer();
    }

    void logoutCancelsPendingConnection()
    {
        QWebSocketServer server(QStringLiteral("test"), QWebSocketServer::NonSecureMode);
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        const QString url = urlFor(server.serverPort());
        client.ensureLocalGatewayService(url);
        client.connectToServer(url);
        client.disconnectFromServer();
        QTest::qWait(300);
        QVERIFY(!server.hasPendingConnections());
        QCOMPARE(failures.count(), 0);
        QCOMPARE(client.connectionState(), int(GatewayClient::Disconnected));
    }

    void missingRecoveryScriptReportsFailure()
    {
        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
        const quint16 port = reservation.serverPort();
        reservation.close();
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        client.ensureLocalGatewayService(urlFor(port));
        QTRY_COMPARE_WITH_TIMEOUT(failures.count(), 1, 12000);
        QVERIFY(failures.at(0).at(0).toString().contains(QStringLiteral("恢复脚本不存在")));
        const QByteArray log = recoveryLog();
        QVERIFY(log.contains("recovery.preflight"));
        QVERIFY(log.contains("scriptExists=0"));
    }

    void refusedDirectConnectionEventuallyAttemptsRecovery()
    {
        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
        const quint16 port = reservation.serverPort();
        reservation.close();
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        client.connectToServer(urlFor(port));
        // Six direct attempts use exponential backoff before recovery starts.
        QTRY_COMPARE_WITH_TIMEOUT(failures.count(), 1, 60000);
        QVERIFY(failures.at(0).at(0).toString().contains(QStringLiteral("恢复脚本不存在")));
        const QByteArray log = recoveryLog();
        QVERIFY(log.contains("connection.socket-error"));
        QVERIFY(log.contains("connection.retry-scheduled"));
        QVERIFY(log.contains("connection.recovery-requested"));
    }

    void failedScriptDoesNotBlockGatewayThatStartsMeanwhile()
    {
        QVERIFY(QDir().mkpath(QFileInfo(m_scriptPath).absolutePath()));
        QFile script(m_scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        script.write("param($InstallRoot, $StateDir, $Port)\n"
                     "Start-Sleep -Milliseconds 1500\n"
                     "exit 41\n");
        script.close();

        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
        const quint16 port = reservation.serverPort();
        reservation.close();

        const QString logPath = QDir(QString::fromUtf8(qgetenv("OPENCLAW_STATE_DIR")))
                                    .filePath(QStringLiteral("logs/manual-start.log"));
        // Ignore log lines from previous cases without changing the log itself.
        const qint64 previousLogSize = QFileInfo(logPath).size();
        auto scriptLaunched = [&]() {
            QFile file(logPath);
            if (!file.open(QIODevice::ReadOnly) || !file.seek(previousLogSize))
                return false;
            return file.readAll().contains("[AetherStudy] recovery.script");
        };

        QWebSocketServer server(QStringLiteral("test"), QWebSocketServer::NonSecureMode);
        respondToConnect(server, false);
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        const QString url = urlFor(port);
        client.ensureLocalGatewayService(url);
        client.connectToServer(url);
        QTRY_VERIFY_WITH_TIMEOUT(scriptLaunched(), 10000);
        QVERIFY(server.listen(QHostAddress::LocalHost, port));
        QTRY_COMPARE_WITH_TIMEOUT(client.connectionState(), int(GatewayClient::Connected), 10000);
        QCOMPARE(failures.count(), 0);
        QVERIFY(recoveryLog().contains("recovery.failed-but-port-listening"));
        client.disconnectFromServer();
        QVERIFY(QFile::remove(m_scriptPath));
    }

    void recoveryUsesAbsolutePowerShellPathAndRunsOnlyOnce()
    {
        struct RestorePath {
            QByteArray value = qgetenv("PATH");
            ~RestorePath() { qputenv("PATH", value); }
        } restorePath;
        // Reproduce a machine where powershell.exe is absent from PATH.
        QVERIFY(qputenv("PATH", QByteArray()));
        QVERIFY(QDir().mkpath(QFileInfo(m_scriptPath).absolutePath()));
        QFile script(m_scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        script.write("param($InstallRoot, $StateDir, $Port)\n"
                     "Start-Sleep -Milliseconds 1500\n"
                     "exit 0\n");
        script.close();

        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
        const quint16 port = reservation.serverPort();
        reservation.close();
        const QString logPath = QDir(QString::fromUtf8(qgetenv("OPENCLAW_STATE_DIR")))
                                    .filePath(QStringLiteral("logs/manual-start.log"));
        const qint64 previousLogSize = QFileInfo(logPath).size();
        auto readNewLog = [&]() {
            QFile file(logPath);
            if (!file.open(QIODevice::ReadOnly) || !file.seek(previousLogSize))
                return QByteArray();
            return file.readAll();
        };

        QWebSocketServer server(QStringLiteral("test"), QWebSocketServer::NonSecureMode);
        respondToConnect(server, false);
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        const QString url = urlFor(port);
        client.ensureLocalGatewayService(url);
        client.connectToServer(url);
        QTRY_VERIFY_WITH_TIMEOUT(readNewLog().contains("[AetherStudy] recovery.script"), 10000);
        QVERIFY(server.listen(QHostAddress::LocalHost, port));
        QTRY_COMPARE_WITH_TIMEOUT(client.connectionState(), int(GatewayClient::Connected), 10000);
        QCOMPARE(failures.count(), 0);
        const QByteArray log = readNewLog();
        QVERIFY(log.contains("WindowsPowerShell/v1.0/powershell.exe"));
        QVERIFY(log.contains("recovery.script.process-started"));
        int starts = 0;
        for (const QByteArray &line : log.split('\n')) {
            if (line.trimmed().endsWith("[AetherStudy] recovery.script"))
                ++starts;
        }
        QCOMPARE(starts, 1);
        client.disconnectFromServer();
        QVERIFY(QFile::remove(m_scriptPath));
    }

    void scriptSuccessWithoutListenerReportsFailure()
    {
        QVERIFY(QDir().mkpath(QFileInfo(m_scriptPath).absolutePath()));
        QFile script(m_scriptPath);
        QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        script.write("param($InstallRoot, $StateDir, $Port)\n"
                     "Write-Output 'token=mock-secret-to-redact sk-mock-secret-123456789'\n"
                     "exit 0\n");
        script.close();

        QTcpServer reservation;
        QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
        const quint16 port = reservation.serverPort();
        reservation.close();
        GatewayClient client;
        QSignalSpy failures(&client, &GatewayClient::gatewayRecoveryFailed);
        client.ensureLocalGatewayService(urlFor(port));
        QTRY_COMPARE_WITH_TIMEOUT(failures.count(), 1, 12000);
        QVERIFY(failures.at(0).at(0).toString().contains(QStringLiteral("未监听")));
        const QByteArray log = recoveryLog();
        QVERIFY(log.contains("[REDACTED]"));
        QVERIFY(!log.contains("mock-secret-to-redact"));
        QVERIFY(!log.contains("sk-mock-secret-123456789"));
        QVERIFY(QFile::remove(m_scriptPath));
    }

    void cleanupTestCase()
    {
        QSqlDatabase::removeDatabase(QStringLiteral("medclaw_task_sessions"));
        QVERIFY(QDir::setCurrent(m_originalDirectory));
        if (QFile::exists(m_scriptPath))
            QVERIFY(QFile::remove(m_scriptPath));
        QDir toolsDir(QFileInfo(m_scriptPath).absolutePath());
        if (toolsDir.exists())
            QVERIFY(QDir().rmdir(toolsDir.absolutePath()));
    }
};

QTEST_GUILESS_MAIN(GatewayClientRecoveryTest)
#include "gateway-client-recovery-test.moc"
