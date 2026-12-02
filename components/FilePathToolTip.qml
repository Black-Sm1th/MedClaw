import QtQuick 2.15

AppToolTip {
    id: root

    property real targetX: 0
    property real targetY: 0
    property real targetWidth: 0
    property real targetHeight: 0

    timeout: -1

    x: Math.max(8, Math.min(parent.width - width - 8,
                            targetX + targetWidth / 2 - width / 2))
    y: targetY >= height + 8
       ? targetY - height - 8
       : targetY + targetHeight + 8
}
