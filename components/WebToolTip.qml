import QtQuick
import QtWebEngine

AppToolTip {
    id: root

    property point cursorPosition

    x: Math.max(0, Math.min(parent.width - width, cursorPosition.x + 12))
    y: cursorPosition.y + height + 16 <= parent.height
       ? cursorPosition.y + 16 : Math.max(0, cursorPosition.y - height - 8)

    Connections {
        target: root.parent

        function onTooltipRequested(request) {
            request.accepted = true
            if (request.type === TooltipRequest.Hide || !request.text || !root.parent.visible) {
                root.hide()
                return
            }

            root.cursorPosition = Qt.point(request.x, request.y)
            root.show(request.text)
        }

        function onVisibleChanged() {
            if (!root.parent.visible)
                root.hide()
        }
    }
}
