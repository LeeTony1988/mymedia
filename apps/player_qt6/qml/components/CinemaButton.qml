pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

Button {
    id: button

    property bool light: false
    property bool ghost: button.text.length === 0
    property bool dangerStyle: false
    property bool activeHighlight: false
    property string tooltipText: ""
    property real cornerRadius: button.light ? button.height / 2 : Theme.radiusLg
    readonly property bool selected: button.activeHighlight || button.checked
    readonly property color foreground: !button.enabled ? Theme.muted : button.light ? Theme.inkOnLight
                                        : button.hovered || button.selected ? Theme.primary : Theme.silver

    focusPolicy: Qt.TabFocus
    activeFocusOnTab: true
    hoverEnabled: true
    implicitHeight: Theme.controlHeight
    implicitWidth: Math.max(Theme.controlHeight, implicitContentWidth + leftPadding + rightPadding)
    padding: 0
    horizontalPadding: button.text.length ? Theme.space4 : 0
    spacing: Theme.space2
    icon.width: Theme.iconSizeMd
    icon.height: Theme.iconSizeMd
    icon.color: button.foreground
    font.family: Theme.fontUi
    font.pixelSize: Theme.fontSizeMd
    font.weight: button.light ? Font.DemiBold : Font.Normal
    font.features: ({ "tnum": 1 })
    display: button.text.length ? AbstractButton.TextBesideIcon : AbstractButton.IconOnly
    palette.buttonText: button.foreground
    palette.brightText: button.foreground
    Accessible.name: button.text || button.tooltipText
    ToolTip.visible: button.hovered && !button.down && button.tooltipText.length > 0
    ToolTip.text: button.tooltipText
    ToolTip.delay: Theme.animSlowMs
    scale: button.down ? Theme.buttonPressedScale
           : button.light && button.hovered ? Theme.buttonHoverScale : 1
    Behavior on scale {
        NumberAnimation { duration: Theme.animFastMs; easing.type: Easing.OutCubic }
    }

    background: Rectangle {
        radius: button.cornerRadius
        color: button.selected ? Theme.activeSurface : button.ghost ? Theme.transparent : Theme.control
        border.width: button.light ? (button.visualFocus ? Theme.focusBorderWidth : Theme.hairline)
                                   : (button.visualFocus || !button.ghost ? Theme.hairline : 0)
        border.color: button.visualFocus ? Theme.focusLine : Theme.line
        Rectangle {
            anchors.fill: parent
            visible: button.light && button.enabled
            radius: button.cornerRadius
            gradient: Gradient {
                GradientStop { position: 0; color: Theme.primary }
                GradientStop { position: 1; color: Theme.silver }
            }
            border.color: button.visualFocus ? Theme.inkOnLight : Theme.primary
        }
        Rectangle {
            anchors.fill: parent
            radius: button.cornerRadius
            color: button.down ? (button.light ? Theme.silverPressed : Theme.pressed) : button.dangerStyle ? Theme.danger
                   : button.light ? Theme.primary : Theme.hover
            opacity: button.enabled && (button.hovered || button.down) ? Theme.fullOpacity : Theme.hiddenOpacity
            Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
        }
    }
}
