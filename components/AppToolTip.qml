import QtQuick
import QtQuick.Controls
import QtQuick.Window
import MedClaw.Theme 1.0

ToolTip {
    id: root

    property real maximumWidth: 360

    delay: 500
    padding: 6
    width: Math.min(implicitWidth, maximumWidth,
                    parent && parent.Window.window
                    ? Math.max(1, parent.Window.window.width - 2 * margins) : maximumWidth)
    x: parent ? (parent.width - width) / 2 : 0
    y: -height - 3

    font.family: "Alibaba PuHuiTi 3.0"
    font.pixelSize: 14

    background: Rectangle {
        color: Theme.tooltipBg
        radius: 4
    }

    contentItem: Text {
        text: root.text
        font: root.font
        color: Theme.textInverse
        textFormat: Text.PlainText
        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
    }
}
