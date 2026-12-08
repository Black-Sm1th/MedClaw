#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QObject>
#include <QTcpServer>
#include <QUrl>
#include <QVariant>
#include <QStringList>

class QTcpSocket;

// Reusable local host for viewer-web. The public API intentionally contains
// no application-specific document model: callers provide a local path and
// receive an HTTP URL suitable for QWebEngineView, WebView2, or a browser.
class ViewerHost : public QObject
{
    Q_OBJECT
    Q_PROPERTY(quint16 port READ port NOTIFY serverChanged)
    Q_PROPERTY(bool running READ running NOTIFY serverChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)

public:
    explicit ViewerHost(QObject *parent = nullptr);

    quint16 port() const { return m_server.isListening() ? m_server.serverPort() : 0; }
    bool running() const { return m_server.isListening(); }
    QString lastError() const { return m_lastError; }
    QString viewerRootPath() const { return m_viewerRootOverride; }

    void setViewerRootPath(const QString &path);

    Q_INVOKABLE QString openDocument(const QString &localPath,
                                     bool readOnly = false,
                                     const QString &language = QStringLiteral("zh-CN"));
    // Starts the local Cornerstone3D viewer. The viewer receives files through
    // the session-scoped manifest/file endpoints instead of file:// URLs,
    // which are intentionally blocked by Qt WebEngine.
    Q_INVOKABLE QString openMedicalImage(const QString &localPath);
    // Append another genome file into the current JBrowse session and reload.
    Q_INVOKABLE QString addMedicalImage(const QString &localPath);
    Q_INVOKABLE void closeDocument();
    Q_INVOKABLE bool saveAsCurrent();

    // --- Agent control channel -------------------------------------------
    // The Qt/QML side owns the viewer widgets, so C++ only routes commands:
    // POST /api/viewer -> controlRequest() -> QML -> replyControl().
    // The endpoint is written to a fixed per-user path so an external tool can
    // discover the ephemeral port and session token.
    Q_INVOKABLE void replyControl(const QString &requestId, bool ok,
                                  const QJsonObject &payload);
    Q_INVOKABLE QString controlEndpointPath() const;
    Q_INVOKABLE QString newScreenshotPath() const;

signals:
    void serverChanged();
    void lastErrorChanged();
    void documentChanged();
    void documentSaved(const QString &path);
    void viewerEvent(const QString &type, const QVariant &content);
    void controlRequest(const QString &requestId, const QString &action,
                        const QJsonObject &args);

private:
    void acceptConnection();
    void readRequest(QTcpSocket *socket);
    void handleRequest(QTcpSocket *socket, const QByteArray &request);
    void handleControl(QTcpSocket *socket, const QByteArray &request,
                       const QByteArray &body);
    void handleEvent(QTcpSocket *socket, const QByteArray &body);
    void respond(QTcpSocket *socket, int statusCode, const QByteArray &contentType,
                 const QByteArray &body,
                 const QList<QPair<QByteArray, QByteArray>> &headers = {});
    void respondLocalFile(QTcpSocket *socket, const QByteArray &request,
                          const QString &localPath, const QByteArray &contentType,
                          const QList<QPair<QByteArray, QByteArray>> &extraHeaders = {},
                          bool headOnly = false);
    void respondJson(QTcpSocket *socket, int statusCode, const QJsonObject &object);
    void setLastError(const QString &message);
    QString routeForPath(const QString &path) const;
    QString contentTypeForPath(const QString &path) const;
    QString viewerRoot() const;
    QJsonObject openPayload() const;
    QJsonObject medicalManifest() const;
    QString medicalPageUrl(const QString &mode) const;
    bool writeBytes(const QString &path, const QByteArray &bytes);
    QByteArray headerValue(const QByteArray &request, const QByteArray &name) const;
    void writeControlEndpoint();
    void removeControlEndpoint();

    QTcpServer m_server;
    QString m_currentPath;
    QString m_sessionId;
    QString m_language = QStringLiteral("zh-CN");
    QString m_lastError;
    QString m_viewerRootOverride;
    QStringList m_medicalFiles;
    QStringList m_medicalMaskNames;
    // 掩膜标签号 → 中文名（来自 质控.json 的 display.mask.labels），按掩膜文件名
    // 分开放：一个目录里同时躺着几个工具的结果时，只有质控自己写明的那个掩膜能
    // 带名字，别的掩膜显示「标签 N」，绝不串用别的部位器官名。
    QHash<QString, QJsonObject> m_medicalMaskLabelsByFile;
    QString m_medicalViewerMode;
    bool m_readOnly = false;
    bool m_medicalMode = false;
    quint64 m_nonce = 0;
    QHash<QString, QTcpSocket *> m_pendingControls;
};
