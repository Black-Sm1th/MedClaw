#include "ViewerRequestWatcher.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

namespace {
// 与 ViewerHost::controlEndpointPath() 保持同一套规则。
QString bridgeDirectory()
{
    QString base = qEnvironmentVariable("LOCALAPPDATA");
    if (base.isEmpty())
        base = QDir::tempPath();
    return QDir::fromNativeSeparators(base) + QStringLiteral("/MedClaw/viewer");
}
} // namespace

ViewerRequestWatcher::ViewerRequestWatcher(QObject *parent)
    : QObject(parent)
    , m_directory(bridgeDirectory())
{
    QDir().mkpath(m_directory);
    watch();
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this]() {
        checkRequest();
        watch();
    });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this]() {
        checkRequest();
        watch();
    });

    const QFileInfo pending(requestPath());
    if (pending.exists()) {
        // 上一次运行留下的请求不该在启动时把窗口弹出来。
        if (pending.lastModified().secsTo(QDateTime::currentDateTime()) > 30)
            QFile::remove(requestPath());
        else
            checkRequest();
    }
}

QString ViewerRequestWatcher::requestPath()
{
    return bridgeDirectory() + QStringLiteral("/viewer-request.json");
}

QString ViewerRequestWatcher::endpointPath()
{
    return bridgeDirectory() + QStringLiteral("/endpoint.json");
}

bool ViewerRequestWatcher::medicalViewerReady() const
{
    QFile file(endpointPath());
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject())
        return false;
    const QJsonObject object = document.object();
    // 崩溃残留的 endpoint 指向已经不存在的进程，不能当成"窗口开着"。
    if (object.value(QStringLiteral("pid")).toVariant().toLongLong()
        != QCoreApplication::applicationPid())
        return false;
    return !object.value(QStringLiteral("token")).toString().isEmpty();
}

void ViewerRequestWatcher::watch()
{
    if (!m_watcher.directories().contains(m_directory))
        m_watcher.addPath(m_directory);
    if (!m_watcher.files().contains(requestPath()) && QFileInfo::exists(requestPath()))
        m_watcher.addPath(requestPath());
}

void ViewerRequestWatcher::checkRequest()
{
    const QString path = requestPath();
    QFile file(path);
    if (!file.exists() || !file.open(QIODevice::ReadOnly))
        return;
    const QByteArray raw = file.readAll();
    file.close();
    // 先删再处理：同一个请求只应触发一次，也不会因为留着而反复开窗。
    QFile::remove(path);

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return;
    const QJsonObject object = document.object();
    const QString action = object.value(QStringLiteral("action")).toString().trimmed().toLower();
    const QString target = object.value(QStringLiteral("path")).toString().trimmed();
    emit reopenRequested(action, target);
}
