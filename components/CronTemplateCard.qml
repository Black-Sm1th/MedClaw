import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import QtQuick.Shapes as ShapesModule
import Qt5Compat.GraphicalEffects
import MedClaw.Theme 1.0

// 定时任务「自动化任务灵感」卡片（设计稿 5581-37707）
// 195x100、r12、斜向渐变底 + 30px 图标 + 16px 标题
Item {
    id: card

    property var task: ({})
    /// 1 起始的图标序号，对应 qrc:/images/cron/4-<n>-icon-dark.png
    property int iconIndex: 0
    property bool darkCard: false
    property bool hovered: cardMouse.containsMouse

    signal clicked()

    width: 195
    height: 100

    DropShadow {
        anchors.fill: cardBg
        source: cardBg
        horizontalOffset: 0
        verticalOffset: 6
        radius: card.darkCard ? 20 : 14
        samples: card.darkCard ? 41 : 29
        color: card.darkCard ? "#331A1A1A" : "#26000000"
        visible: card.hovered
    }

    Shape {
        id: cardBg
        anchors.fill: parent
        // 设计稿的渐变是斜向的，Rectangle.gradient 只能横/竖，改用 Shape 的 LinearGradient
        ShapePath {
            strokeColor: card.darkCard ? "#262B30" : "#00FFFFFF"
            strokeWidth: 1
            fillGradient: ShapesModule.LinearGradient {
                // 按设计稿导出图实测拟合的斜向渐变：等值线斜率约 -0.22，
                // 左缘约 9% 高度起亮、59% 处淡尽；右缘近乎只有顶部一条
                x1: 0
                y1: (card.darkCard ? 0.087 : 0.04) * card.height
                x2: (card.darkCard ? 0.056 : 0.051) * card.width
                y2: (card.darkCard ? 0.587 : 0.44) * card.height
                GradientStop {
                    position: 0.0
                    color: card.darkCard ? "#162C4B" : "#E9F2FF"
                }
                GradientStop {
                    position: 1.0
                    color: card.darkCard ? "#002B2B2B" : "#00FFFFFF"
                }
            }
            PathRectangle {
                x: 0.5
                y: 0.5
                width: card.width - 1
                height: card.height - 1
                radius: 12
            }
        }
    }

    Image {
        x: 17
        y: 17
        width: 30
        height: 30
        visible: card.iconIndex > 0
        source: card.iconIndex > 0
                ? "qrc:/images/cron/4-" + card.iconIndex + "-icon-dark.png" : ""
        sourceSize: Qt.size(120, 120)
        fillMode: Image.PreserveAspectFit
        smooth: true
    }

    Label {
        x: 17
        y: 59
        width: parent.width - 34
        text: card.task && card.task.title ? card.task.title : ""
        font.pixelSize: 16
        color: card.darkCard ? "#FFFFFF" : Theme.textPrimary
        elide: Text.ElideRight
        maximumLineCount: 1
    }

    Rectangle {
        width: 52
        height: 28
        radius: 8
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: 16
        anchors.topMargin: 16
        color: card.darkCard
               ? "#262B30"
               : (cardMouse.pressed ? Theme.accentPressed : Theme.accent)
        visible: card.hovered
        z: 2

        Label {
            anchors.centerIn: parent
            text: qsTr("使用")
            font.pixelSize: 14
            color: card.darkCard ? "#FFFFFF" : Theme.textInverse
        }
    }

    MouseArea {
        id: cardMouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: card.clicked()
    }
}
