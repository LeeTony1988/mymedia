pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import MyMedia.Player

Image {
    id: badge
    objectName: "playbackHudIcon"
    required property string stateName

    source: Theme.playbackIcon(badge.stateName === Theme.playingState)
    sourceSize.width: Theme.hudIconSize
    sourceSize.height: Theme.hudIconSize
    opacity: Theme.hiddenOpacity
    visible: opacity > Theme.hiddenOpacity
    scale: Theme.hudStartScale
    state: badge.stateName === Theme.pausedState || badge.stateName === Theme.playingState ? badge.stateName : ""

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
            name: Theme.pausedState
            PropertyChanges {
                badge.opacity: Theme.fullOpacity
                badge.scale: 1
            }
        },
        State {
            name: Theme.playingState
            PropertyChanges { badge.scale: Theme.hudEndScale }
        }
    ]
    transitions: [
        Transition {
            to: Theme.pausedState
            NumberAnimation {
                target: badge
                properties: "scale,opacity"
                duration: Theme.animFastMs
                easing.type: Easing.OutCubic
            }
        },
        Transition {
            from: Theme.pausedState
            to: Theme.playingState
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
