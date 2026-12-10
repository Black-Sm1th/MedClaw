#pragma once

#include <QAbstractSocket>
#include <QHostAddress>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>
#include <functional>
#include <memory>
#include <utility>

// Probe only a loopback TCP listener. A successful probe is not proof of a
// Gateway handshake or authentication; the normal WebSocket connection must
// still perform those checks.
inline void probeLocalGatewayPort(QObject *context, const QHostAddress &address,
                                  quint16 port, std::function<void(bool)> callback,
                                  int timeoutMs = 800)
{
    auto *socket = new QTcpSocket(context);
    auto *timer = new QTimer(socket);
    timer->setSingleShot(true);
    const auto completed = std::make_shared<bool>(false);
    const auto finish = [socket, timer, completed, callback = std::move(callback)](bool listening) {
        if (*completed)
            return;
        *completed = true;
        timer->stop();
        QObject::disconnect(socket, nullptr, socket, nullptr);
        socket->abort();
        socket->deleteLater();
        callback(listening);
    };
    QObject::connect(socket, &QAbstractSocket::connected, socket,
                     [finish]() { finish(true); });
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QObject::connect(socket, &QAbstractSocket::errorOccurred, socket,
                     [finish](QAbstractSocket::SocketError) { finish(false); });
#else
    QObject::connect(socket,
                     QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error),
                     socket, [finish](QAbstractSocket::SocketError) { finish(false); });
#endif
    QObject::connect(timer, &QTimer::timeout, socket,
                     [finish]() { finish(false); });
    timer->start(timeoutMs);
    socket->connectToHost(address, port);
}
