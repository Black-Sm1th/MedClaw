#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>

// Watches the per-user viewer bridge directory for "please reopen the viewer"
// requests written by the agent-side tool.
//
// The viewer endpoint only exists while a medical image is open, so a viewer
// action (screenshot / status / mask …) that arrives after the window was
// closed has nothing to talk to. The tool drops a small JSON request next to
// endpoint.json and this watcher turns it into a signal.
//
// Deliberately file based instead of event based: a turn started outside the
// desktop client (CLI, another channel) never reaches the client's event
// stream, so tool-call events alone cannot be relied on.
class ViewerRequestWatcher : public QObject
{
    Q_OBJECT

public:
    explicit ViewerRequestWatcher(QObject *parent = nullptr);

    /// <base>/MedClaw/viewer/viewer-request.json
    static QString requestPath();
    /// <base>/MedClaw/viewer/endpoint.json
    static QString endpointPath();

    /// True when this process published endpoint.json, i.e. a medical image
    /// really is open (a leftover file from a crashed run does not count).
    Q_INVOKABLE bool medicalViewerReady() const;

signals:
    void reopenRequested(const QString &action, const QString &path);

private:
    void watch();
    void checkRequest();

    QFileSystemWatcher m_watcher;
    QString m_directory;
};
