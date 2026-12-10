#include "../gateway_recovery_probe.h"

#include <QCoreApplication>
#include <QTcpServer>
#include <QTest>

class GatewayRecoveryProbeTest : public QObject
{
    Q_OBJECT

private slots:
    void activeListener()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        int calls = 0;
        bool result = false;
        probeLocalGatewayPort(this, QHostAddress::LocalHost, server.serverPort(),
                              [&](bool listening) { ++calls; result = listening; });
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 3000);
        QVERIFY(result);
        QTest::qWait(30);
        QCOMPARE(calls, 1);
    }

    void closedPort()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const quint16 port = server.serverPort();
        server.close();
        int calls = 0;
        bool result = true;
        probeLocalGatewayPort(this, QHostAddress::LocalHost, port,
                              [&](bool listening) { ++calls; result = listening; });
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 3000);
        QVERIFY(!result);
        QTest::qWait(30);
        QCOMPARE(calls, 1);
    }

    void destroyedContextCancelsCallback()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        int calls = 0;
        auto *context = new QObject;
        probeLocalGatewayPort(context, QHostAddress::LocalHost, server.serverPort(),
                              [&](bool) { ++calls; });
        delete context;
        QTest::qWait(50);
        QCOMPARE(calls, 0);
    }

    void ipv6Listener()
    {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHostIPv6, 0))
            QSKIP("IPv6 loopback is unavailable on this machine");
        int calls = 0;
        bool result = false;
        probeLocalGatewayPort(this, QHostAddress::LocalHostIPv6, server.serverPort(),
                              [&](bool listening) { ++calls; result = listening; });
        QTRY_COMPARE_WITH_TIMEOUT(calls, 1, 3000);
        QVERIFY(result);
    }
};

QTEST_GUILESS_MAIN(GatewayRecoveryProbeTest)
#include "gateway-recovery-probe-test.moc"
