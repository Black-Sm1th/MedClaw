import QtQuick 2.15
import QtWebEngine
import MedClaw.Theme 1.0

Item {
    id: root

    property var model: null
    property bool conversationRunning: false
    property string conversationEndLabel: ""
    property bool webReady: false
    property bool forceFullSyncPending: false
    property bool fileTipVisible: false
    property string fileTipText: ""
    property real fileTipX: 0
    property real fileTipY: 0
    property real fileTipWidth: 0
    property real fileTipHeight: 0

    signal linkActivated(string link)
    signal artifactsRequested(int row, var paths)
    signal artifactRequested(string path)
    signal questionAnswered(string id, string answer)
    signal questionSkipped(string id)

    function js(value) {
        return JSON.stringify(value === undefined ? null : value)
    }

    function syncMessages() {
        syncTimer.stop()
        if (!webReady || !model || !model.messages)
            return
        var forceFullSync = forceFullSyncPending
        forceFullSyncPending = false
        webView.runJavaScript("window.MedClawChat.setMessages("
                              + JSON.stringify(model.messages()) + ","
                              + (forceFullSync ? "true" : "false") + ","
                              + (root.conversationRunning ? "true" : "false") + ","
                              + JSON.stringify(root.conversationEndLabel) + ");")
    }

    function scheduleSyncMessages(forceFullSync) {
        if (!webReady || !model || !model.messages)
            return
        if (forceFullSync === true)
            forceFullSyncPending = true
        syncTimer.restart()
    }

    function appendStreamDelta(row, delta) {
        if (!webReady || !delta || delta.length === 0)
            return
        webView.runJavaScript("window.MedClawChat.appendStreamDelta("
                              + Number(row) + ","
                              + js(delta) + ");")
    }

    function appendToolDelta(row, delta) {
        if (!webReady || !delta || delta.length === 0)
            return
        webView.runJavaScript("window.MedClawChat.appendToolDelta("
                              + Number(row) + "," + js(delta) + ");")
    }

    function refreshToolCall(row, message) {
        if (!webReady)
            return
        webView.runJavaScript("window.MedClawChat.refreshToolCall("
                              + Number(row) + "," + js(message) + ");")
    }

    function scrollToBottom() {
        if (!webReady)
            return
        webView.runJavaScript("window.MedClawChat.scrollToBottom();")
    }

    function pushTheme() {
        if (!webReady)
            return
        webView.runJavaScript("window.MedClawChat && window.MedClawChat.setTheme("
                              + JSON.stringify(Theme.dark ? "dark" : "light") + ");")
    }

    Component.onCompleted: scheduleSyncMessages(true)
    onModelChanged: scheduleSyncMessages(true)
    onConversationRunningChanged: scheduleSyncMessages()
    onConversationEndLabelChanged: scheduleSyncMessages()

    Connections {
        target: Theme
        function onDarkChanged() { root.pushTheme() }
    }

    Timer {
        id: syncTimer
        interval: 40
        repeat: false
        onTriggered: root.syncMessages()
    }

    Connections {
        target: root.model

        function onCountChanged() {
            root.scheduleSyncMessages()
        }

        function onDataChanged() {
            root.scheduleSyncMessages()
        }

        function onModelReset() {
            root.scheduleSyncMessages(true)
        }

        function onIsStreamingChanged() {
            root.scheduleSyncMessages()
        }

        function onMessagePayloadChanged() {
            root.scheduleSyncMessages()
        }

        function onStreamFlushed(row, delta) {
            root.appendStreamDelta(row, delta)
        }

        function onToolResultFlushed(row, delta) {
            root.appendToolDelta(row, delta)
        }

        function onToolCallChanged(row, message) {
            root.refreshToolCall(row, message)
        }

    }

    WebEngineView {
        id: webView
        anchors.fill: parent
        url: "qrc:/web/chat_view.html"
        backgroundColor: "transparent"
        settings.webGLEnabled: true
        settings.accelerated2dCanvasEnabled: true

        WebToolTip {}

        onLoadingChanged: function(info) {
            var status = info ? info.status : -1
            var succeeded = status === 2
            if (typeof WebEngineLoadingInfo !== "undefined")
                succeeded = status === WebEngineLoadingInfo.LoadSucceededStatus
            else if (typeof WebEngineLoadRequest !== "undefined")
                succeeded = status === WebEngineLoadRequest.LoadSucceededStatus
            else if (typeof WebEngineView !== "undefined"
                     && WebEngineView.LoadSucceededStatus !== undefined)
                succeeded = status === WebEngineView.LoadSucceededStatus
            if (succeeded) {
                root.webReady = true
                root.pushTheme()
                root.scheduleSyncMessages(true)
            }
        }

        onNavigationRequested: function(request) {
            if (request.url.toString() !== "qrc:/web/chat_view.html") {
                if (typeof WebEngineNavigationRequest !== "undefined")
                    request.action = WebEngineNavigationRequest.IgnoreRequest
                else
                    request.action = 1
                root.linkActivated(request.url.toString())
            }
        }

        onJavaScriptConsoleMessage: function(level, message, lineNumber, sourceId) {
            var prefix = "MEDCLAW_CHAT:"
            if (message.indexOf(prefix) !== 0)
                return
            var payload
            try {
                payload = JSON.parse(message.substring(prefix.length))
            } catch (error) {
                return
            }
            if (payload.type === "fileHover") {
                root.fileTipText = payload.path || ""
                root.fileTipX = Number(payload.x) || 0
                root.fileTipY = Number(payload.y) || 0
                root.fileTipWidth = Number(payload.width) || 0
                root.fileTipHeight = Number(payload.height) || 0
                root.fileTipVisible = root.fileTipText.length > 0
            } else if (payload.type === "fileHoverEnd") {
                root.fileTipVisible = false
            } else if (payload.type === "openArtifacts") {
                root.artifactsRequested(Number(payload.row), payload.paths || [])
            } else if (payload.type === "openArtifact") {
                root.artifactRequested(payload.path || "")
            } else if (payload.type === "questionAnswer") {
                root.questionAnswered(String(payload.id || ""), String(payload.answer || ""))
            } else if (payload.type === "questionSkip") {
                root.questionSkipped(String(payload.id || ""))
            }
        }
    }

    FilePathToolTip {
        visible: root.fileTipVisible
        text: root.fileTipText
        targetX: root.fileTipX
        targetY: root.fileTipY
        targetWidth: root.fileTipWidth
        targetHeight: root.fileTipHeight
    }
}
