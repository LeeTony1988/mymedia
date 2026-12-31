pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

Slider {
    id: slider

    readonly property real hoveredPosX: pointer.point.position.x
    readonly property real travel: Math.max(0, slider.availableWidth - Theme.sliderHandle)
    readonly property real hoverRatio: Math.min(1, Math.max(0,
        (slider.hoveredPosX - slider.leftPadding - Theme.sliderHandle / 2) / Math.max(1, slider.travel)))
    readonly property real thumbCenter: Theme.sliderHandle / 2 + slider.visualPosition * slider.travel
    readonly property bool engaged: slider.enabled && (slider.hovered || slider.pressed || slider.visualFocus)

    focusPolicy: Qt.TabFocus
    activeFocusOnTab: true
    hoverEnabled: true
    implicitHeight: Theme.space6
    padding: 0
    live: true

    HoverHandler {
        id: pointer
        enabled: slider.hoverEnabled
    }

    background: Rectangle {
        id: track
        x: slider.leftPadding
        y: (slider.height - height) / 2
        width: slider.availableWidth
        height: Theme.sliderTrack
        radius: height / 2
        color: Theme.track
        transform: Scale {
            origin.y: track.height / 2
            yScale: slider.engaged ? 1 : Theme.sliderRestScale
            Behavior on yScale {
                NumberAnimation { duration: Theme.animFastMs; easing.type: Easing.OutCubic }
            }
        }
        Rectangle {
            width: slider.visualPosition * parent.width
            height: parent.height
            radius: height / 2
            color: slider.enabled ? Theme.silver : Theme.muted
        }
    }

    handle: Rectangle {
        x: slider.leftPadding + slider.thumbCenter - width / 2
        y: (slider.height - height) / 2
        implicitWidth: Theme.sliderHandle
        implicitHeight: Theme.sliderHandle
        radius: width / 2
        color: Theme.primary
        border.color: Theme.pressed
        opacity: slider.engaged ? Theme.fullOpacity : Theme.hiddenOpacity
        scale: slider.engaged ? 1 : Theme.sliderRestScale
        Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
        Behavior on scale { NumberAnimation { duration: Theme.animFastMs; easing.type: Easing.OutCubic } }
    }
}
