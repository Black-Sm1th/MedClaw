import QtQuick 2.15
import QtWebEngine
import MedClaw.Theme 1.0

Rectangle {
    id: root

    property color borderColor: Theme.surfaceSelected
    property color focusedBorderColor: Theme.accent
    property color backgroundColor: Theme.surface
    property color textColor: Theme.textSecondary
    property color placeholderColor: Theme.textFaint
    property int fontSize: 14
    property string placeholderText: qsTr("请输入...")
    property int borderWidth: 1
    property int inputRadius: 8
    property string text: ""
    property bool readOnly: false
    // 拖进来的文件（不含文件夹）：外面除了挂附件，也要放进「输入文件」列表
    signal filesDropped(var paths)
    // 是否有文件正被拖到输入框上（给外层"拖拽引导浮层"用）
    readonly property bool dragActive: composerDropArea.containsDrag
    property real textContentHeight: 52
    property bool webReady: false
    property bool syncingFromWeb: false
    property int draftRevision: 0
    property var pendingFiles: []
    // Files currently represented by chips in the editor. They remain local
    // references; sending uses the paths embedded in the message text.
    property var attachedFiles: []
    property double lastClipboardImportAt: 0
    property bool fileTipVisible: false
    property string fileTipText: ""
    property real fileTipX: 0
    property real fileTipY: 0
    property real fileTipWidth: 0
    property real fileTipHeight: 0

    signal submitRequested(string message, var files)
    signal linkActivated(string link)
    /// 拖进来的是文件夹：交回给主界面（进入并排视图），不当作普通附件
    signal folderDropped(var paths)

    color: backgroundColor
    border.color: activeFocus && !readOnly ? focusedBorderColor : borderColor
    border.width: borderWidth
    radius: inputRadius
    clip: true

    function js(value) {
        return JSON.stringify(value === undefined ? null : value)
    }

    function callEditor(method, args) {
        if (!webReady)
            return
        var parts = []
        for (var i = 0; i < args.length; i++)
            parts.push(js(args[i]))
        webView.runJavaScript("window.MedClawComposer." + method + "(" + parts.join(",") + ");")
    }

    function switchDraft(previousKey, nextKey, clearAll) {
        ++draftRevision
        fileTipVisible = false
        pendingFiles = []
        attachedFiles = []
        syncingFromWeb = true
        text = ""
        syncingFromWeb = false
        callEditor("switchDraft", [previousKey, nextKey, draftRevision, !!clearAll])
    }

    function insertFile(displayName, path, isFolder) {
        var entry = { name: String(displayName || path), path: String(path || ""), folder: !!isFolder }
        if (!webReady) {
            var queued = pendingFiles.slice(0)
            queued.push(entry)
            pendingFiles = queued
            return
        }
        callEditor("insertFile", [entry.name, entry.path, entry.folder])
    }

    function focusEditor() {
        webView.forceActiveFocus()
        callEditor("focus", [])
    }

    function submit() {
        callEditor("submit", [])
    }

    function pushTheme() {
        callEditor("setTheme", [Theme.dark ? "dark" : "light"])
    }

    Connections {
        target: Theme
        function onDarkChanged() { root.pushTheme() }
    }

    function importClipboardAttachments() {
        var now = Date.now()
        if (now - lastClipboardImportAt < 350)
            return
        lastClipboardImportAt = now
        var pasted = $MainViewController.importClipboardFiles()
        for (var p = 0; p < pasted.length; p++) {
            var pastedFile = pasted[p]
            root.insertFile(pastedFile.name || pastedFile.path,
                            pastedFile.path || pastedFile.fileUrl,
                            !!pastedFile.folder)
        }
    }

    function localPathFromUrl(value) {
        var path = String(value || "")
        if (path.indexOf("file://") === 0)
            path = decodeURIComponent(path.replace(/^file:\/\/{2,3}/, ""))
        if (Qt.platform.os === "windows") {
            if (path.length >= 3 && path.charAt(0) === "/" && path.charAt(2) === ":")
                path = path.substring(1)
            path = path.replace(/\//g, "\\")
        } else if (Qt.platform.os === "linux" || Qt.platform.os === "osx") {
            if (path.charAt(0) !== "/")
                path = "/" + path
        }
        return path
    }

    onActiveFocusChanged: {
        if (activeFocus && !readOnly)
            focusEditor()
    }

    onTextChanged: {
        if (!syncingFromWeb)
            callEditor("setPlainText", [text])
    }

    onReadOnlyChanged: callEditor("setReadOnly", [readOnly])
    onPlaceholderTextChanged: callEditor("setPlaceholder", [placeholderText])

    WebEngineView {
        id: webView
        anchors.fill: parent
        anchors.margins: root.borderWidth
        url: "qrc:/web/prompt_composer.html"
        // 深色下 WebEngine 透明合成不稳会透出白底；直接用主题表面色兜底，和所在输入框同色
        backgroundColor: Theme.surface
        settings.webGLEnabled: true
        settings.accelerated2dCanvasEnabled: true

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
            if (!succeeded)
                return
            root.webReady = true
            root.pushTheme()
            root.callEditor("configure", [root.text, root.placeholderText, root.readOnly, root.draftRevision])
            for (var i = 0; i < root.pendingFiles.length; i++) {
                var file = root.pendingFiles[i]
                root.callEditor("insertFile", [file.name, file.path, file.folder])
            }
            root.pendingFiles = []
        }

        onJavaScriptConsoleMessage: function(level, message, lineNumber, sourceId) {
            var prefix = "MEDCLAW_COMPOSER:"
            if (message.indexOf(prefix) !== 0)
                return
            var payload
            try {
                payload = JSON.parse(message.substring(prefix.length))
            } catch (error) {
                return
            }
            if (payload.draftRevision !== root.draftRevision)
                return
            if (payload.type === "state") {
                root.syncingFromWeb = true
                root.text = payload.text || ""
                root.syncingFromWeb = false
                root.textContentHeight = Math.max(52, Number(payload.height) || 52)
                root.attachedFiles = payload.files || []
            } else if (payload.type === "submit") {
                root.submitRequested(payload.text || "", payload.files || [])
            } else if (payload.type === "pasteFiles"
                       || payload.type === "pasteShortcut") {
                root.importClipboardAttachments()
            } else if (payload.type === "dropFiles") {
                var dropped = payload.files || []
                for (var d = 0; d < dropped.length; d++) {
                    var droppedFile = dropped[d]
                    root.insertFile(droppedFile.name || droppedFile.path,
                                    droppedFile.path,
                                    !!droppedFile.folder)
                }
            } else if (payload.type === "fileHover") {
                root.fileTipText = payload.path || ""
                root.fileTipX = Number(payload.x) || 0
                root.fileTipY = Number(payload.y) || 0
                root.fileTipWidth = Number(payload.width) || 0
                root.fileTipHeight = Number(payload.height) || 0
                root.fileTipVisible = root.fileTipText.length > 0
            } else if (payload.type === "fileHoverEnd") {
                root.fileTipVisible = false
            } else if (payload.type === "fileOpen") {
                root.fileTipVisible = false
                var path = String(payload.path || "")
                if (path.length > 0)
                    root.linkActivated("medclaw-local:" + encodeURIComponent(path))
            }
        }
    }

    // Native file drops expose local URLs through QML even when Chromium
    // intentionally hides File.path from the page JavaScript.
    DropArea {
        id: composerDropArea
        anchors.fill: parent
        z: 2
        keys: []
        onEntered: function(drag) {
            if (drag.hasUrls)
                drag.accepted = true
        }
        onDropped: function(drop) {
            if (!drop.hasUrls)
                return
            var urls = drop.urls || []
            var locals = []
            for (var i = 0; i < urls.length; i++) {
                var localPath = root.localPathFromUrl(urls[i])
                if (localPath && localPath.length > 0)
                    locals.push(localPath)
            }
            // 文件夹不是附件：交给主界面进入并排视图（对话缩左 + 输入文件树）
            var dirs = []
            var files = []
            if (typeof fileTreeProvider !== "undefined" && fileTreeProvider) {
                var described = fileTreeProvider.describeAll(locals)
                for (var d = 0; d < described.length; d++) {
                    var entry = described[d] || {}
                    if (entry.isDir)
                        dirs.push(String(entry.path || ""))
                    else
                        files.push(String(entry.path || ""))
                }
            } else {
                files = locals
            }
            if (dirs.length > 0) {
                console.log("[Composer] folderDropped " + JSON.stringify(dirs))
                root.folderDropped(dirs)
            }
            if (files.length > 0)
                root.filesDropped(files)
            // 拖进来的文件不挂成输入框里的附件条（那是「选择文件」才有的样子），
            // 只通知外面放进「输入文件」列表。
            drop.acceptProposedAction()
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
