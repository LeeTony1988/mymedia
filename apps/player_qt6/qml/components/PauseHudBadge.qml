pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import MyMedia.Player

Image {
    id: badge
    objectName: "playbackHudIcon"
    required property string stateName

    source: Theme.playbackIcon(badge.stateName === "Playing")
    sourceSize.width: Theme.hudIconSize
    sourceSize.height: Theme.hudIconSize
    opacity: Theme.hiddenOpacity
    visible: opacity > Theme.hiddenOpacity
    scale: Theme.hudStartScale
    state: badge.stateName === "Paused" || badge.stateName === "Playing" ? badge.stateName : ""

    layer.enabled: badge.visible && GraphicsInfo.api !== GraphicsInfo.Software
    layer.effect: MultiEffect {
        shadowEnabled: true
        shadowColor: Theme.hudShadow
        shadowVerticalOffset: Theme.hairline
        blurMax: Theme.hudShadowBlur
        shadowBlur: Theme.hudShadowStrength
    }

    states: [
        State {
            name: "Paused"
            PropertyChanges {
                badge.opacity: Theme.fullOpacity
                badge.scale: 1
            }
        },
        State {
            name: "Playing"
            PropertyChanges { badge.scale: Theme.hudEndScale }
        }
    ]
    transitions: [
        Transition {
            to: "Paused"
            NumberAnimation {
                target: badge
                properties: "scale,opacity"
                duration: Theme.animFastMs
                easing.type: Easing.OutCubic
            }
        },
        Transition {
            from: "Paused"
            to: "Playing"
            SequentialAnimation {
                PauseAnimation { duration: Theme.animFastMs }
                NumberAnimation {
                    target: badge
                    properties: "scale,opacity"
                    duration: Theme.animNormalMs
                    easing.type: Easing.OutCubic
                }
            }
        }
    ]
}
