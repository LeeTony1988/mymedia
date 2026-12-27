pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

TextField {
    id: field

    implicitHeight: Theme.controlHeight
    activeFocusOnTab: true
    hoverEnabled: true
    padding: Theme.space1
    leftPadding: Theme.space3
    rightPadding: Theme.space3
    color: Theme.primary
    placeholderTextColor: Theme.secondary
    selectionColor: Theme.selectionBg
    selectedTextColor: Theme.primary
    font.family: Theme.fontUi
    font.pixelSize: Theme.fontSizeMd
    font.features: ({ "tnum": 1 })
    Accessible.name: field.placeholderText

    background: Rectangle {
        radius: Theme.radiusLg
        color: Theme.surfaceMid
        border.width: Theme.hairline
        border.color: Theme.line
        Rectangle {
            anchors.fill: parent
            radius: Theme.radiusLg
            color: Theme.transparent
            border.width: Theme.hairline
            border.color: field.activeFocus ? Theme.focusLine : Theme.lineHover
            opacity: field.activeFocus || field.hovered ? Theme.fullOpacity : Theme.hiddenOpacity
            Behavior on opacity {
                NumberAnimation { duration: Theme.animFastMs; easing.type: Easing.OutCubic }
            }
        }
    }
}
