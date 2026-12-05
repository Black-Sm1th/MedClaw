import QtQuick 2.15
import QtQuick.Controls 2.2
import Qt5Compat.GraphicalEffects
import MedClaw.Theme 1.0

Rectangle {
    id: customButton
    
    // 可配置属性
    property int buttonWidth: contentRow.width + 20
    property int buttonHeight: 40
    property color borderColor: Theme.borderLight
    property color textColor: Theme.textInverse
    property color backgroundColor: Theme.accent
    property int fontSize: 16
    property string text: qsTr("按钮")
    property string iconSource: ""  // 图标路径，为空则不显示图标
    property int iconSize: 0
    property int borderWidth: 0
    property int buttonRadius: 8
    property bool containsMouse: mouseArea.containsMouse
    property bool enabled: true
    // 渐变相关属性
    property bool useGradient: false  // 是否使用渐变背景
    property color gradientStartColor: Theme.accent
    property color gradientEndColor: "#572499"
    property bool animateGradient: false  // 是否动画渐变
    // hover和pressed状态的颜色
    property color hoverBackgroundColor: Qt.lighter(backgroundColor, 1.1)
    property color pressedBackgroundColor: Qt.darker(backgroundColor, 1.1)
    property color hoverBorderColor: Qt.darker(borderColor, 1.2)
    property color pressedBorderColor: Qt.darker(borderColor, 1.4)
    property color hoverTextColor: textColor
    property color pressedTextColor: textColor
    property color disabledBackgroundColor: Theme.surfaceSelectedAlt
    property color disabledTextColor: Theme.textTertiary
    
    // 点击信号
    signal clicked()
    signal pressed()
    signal released()
    
    // 设置尺寸
    width: buttonWidth
    height: buttonHeight
    
    // 背景样式
    color: {
        if (!enabled) return disabledBackgroundColor
        if (mouseArea.pressed) return pressedBackgroundColor
        if (mouseArea.containsMouse) return hoverBackgroundColor
        return backgroundColor
    }
    
    border.color: {
        if (!enabled) return "transparent"
        if (mouseArea.pressed) return pressedBorderColor
        if (mouseArea.containsMouse) return hoverBorderColor
        return borderColor
    }
    
    border.width: enabled ? borderWidth : 0
    radius: buttonRadius
    
    // 渐变背景层
    Item {
        id: gradientLayer
        anchors.fill: parent
        visible: useGradient
        
        Rectangle {
            id: gradientRect
            anchors.fill: parent
            radius: buttonRadius
            clip: true
            
            gradient: Gradient {
                orientation: Gradient.Horizontal  // 水平渐变（左到右）
                GradientStop { 
                    position: 0.0
                    color: gradientStartColor 
                }
                GradientStop { 
                    position: 1.0
                    color: gradientEndColor 
                }
            }
            
            // 动画光效层（水平移动）
            // 不播放动画时必须隐藏：shineLayer 停在 x=-parent.width，渐变里 20% 白高光
            // 正好落在左端 40% 处，而 clip 只按矩形裁、不按 radius 裁，
            // 会在圆角胶囊外的方角里露出一块灰白块（更新弹窗「立即更新」左侧的方块）
            Rectangle {
                id: shineLayer
                visible: animateGradient
                width: parent.width * 2
                height: parent.height
                x: animateGradient ? shineAnimation.xPosition : -parent.width
                gradient: Gradient {
                    orientation: Gradient.Horizontal  // 水平渐变
                    GradientStop { position: 0.0; color: "transparent" }
                    GradientStop { position: 0.4; color: "transparent" }
                    GradientStop { position: 0.5; color: Qt.rgba(1, 1, 1, 0.2) }
                    GradientStop { position: 0.6; color: "transparent" }
                    GradientStop { position: 1.0; color: "transparent" }
                }
                
                SequentialAnimation {
                    id: shineAnimation
                    running: animateGradient
                    loops: Animation.Infinite
                    property real xPosition: -gradientRect.width
                    
                    PauseAnimation { duration: 300 }
                    NumberAnimation {
                        target: shineAnimation
                        property: "xPosition"
                        from: -gradientRect.width
                        to: gradientRect.width
                        duration: 1500
                        easing.type: Easing.InOutQuad
                    }
                    PauseAnimation { duration: 300 }
                }
            }
        }
    }
    
    // 按钮内容（图标+文字）
    Row {
        id: contentRow
        anchors.centerIn: parent
        spacing: iconSource !== "" ? 8 : 0
        z: 10  // 确保内容在渐变层上方
        
        Image {
            id: buttonIcon
            source: iconSource
            visible: iconSource !== ""
            width: customButton.iconSize > 0 ? customButton.iconSize : implicitWidth
            height: customButton.iconSize > 0 ? customButton.iconSize : implicitHeight
            fillMode: Image.PreserveAspectFit
            anchors.verticalCenter: parent.verticalCenter
        }
        
        Text {
            id: buttonText
            text: customButton.text
            font.pixelSize: fontSize
            color: {
                if (!customButton.enabled) return disabledTextColor
                if (mouseArea.pressed) return pressedTextColor
                if (mouseArea.containsMouse) return hoverTextColor
                return textColor
            }
            anchors.verticalCenter: parent.verticalCenter
            font.family: "Alibaba PuHuiTi 3.0"
        }
    }
    
    // 鼠标交互区域
    MouseArea {
        id: mouseArea
        anchors.fill: parent
        hoverEnabled: customButton.enabled
        cursorShape: customButton.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
        
        onClicked: {
            if (customButton.enabled) customButton.clicked()
        }
        
        onPressed: {
            if (customButton.enabled) customButton.pressed()
        }
        
        onReleased: {
            if (customButton.enabled) customButton.released()
        }
    }
    
    // 动画效果
    Behavior on color {
        ColorAnimation {
            duration: 150
            easing.type: Easing.OutQuad
        }
    }
    
    Behavior on border.color {
        ColorAnimation {
            duration: 150
            easing.type: Easing.OutQuad
        }
    }
    
    Behavior on scale {
        NumberAnimation {
            duration: 100
            easing.type: Easing.OutQuad
        }
    }
    
    // 按下时的缩放效果
    states: [
        State {
            name: "pressed"
            when: mouseArea.pressed && customButton.enabled
            PropertyChanges {
                target: customButton
                scale: 0.98
            }
        }
    ]
    
    transitions: [
        Transition {
            to: "pressed"
            NumberAnimation {
                property: "scale"
                duration: 50
                easing.type: Easing.OutQuad
            }
        },
        Transition {
            from: "pressed"
            NumberAnimation {
                property: "scale"
                duration: 100
                easing.type: Easing.OutBack
            }
        }
    ]
} 
