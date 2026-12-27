pragma ComponentBehavior: Bound
import QtQuick
import MyMedia.Player

Item {
    id: badge
    required property string stateName

    implicitWidth: Theme.hudSize
    implicitHeight: width
    visible: disc.opacity > Theme.hiddenOpacity
    state: badge.stateName === "Paused" || badge.stateName === "Playing" ? badge.stateName : ""

    Rectangle {
        id: ripple
        anchors.fill: parent
        radius: width / 2
        color: Theme.transparent
        border.width: Theme.hairline
        border.color: Theme.silver
        opacity: Theme.hiddenOpacity
    }

    Rectangle {
        id: disc
        anchors.fill: parent
        radius: width / 2
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.hudTop }
            GradientStop { position: 1; color: Theme.hudBackground }
        }
        border.width: Theme.hairline
        border.color: Theme.hudBorder
        opacity: Theme.hiddenOpacity
        scale: Theme.hudStartScale

        Image {
            anchors.centerIn: parent
            source: Theme.iconUrl(badge.stateName === "Paused" ? "pause" : "play")
            sourceSize.width: Theme.iconSizeLg
            sourceSize.height: Theme.iconSizeLg
        }
    }

    component RippleAnimation: ParallelAnimation {
        id: pulse
        required property Item ring

        NumberAnimation {
            target: pulse.ring
            property: "scale"
            from: 1
            to: Theme.rippleScale
            duration: Theme.animSlowMs
            easing.type: Easing.OutCubic
        }
        NumberAnimation {
            target: pulse.ring
            property: "opacity"
            from: Theme.rippleOpacity
            to: Theme.hiddenOpacity
            duration: Theme.animSlowMs
            easing.type: Easing.OutCubic
        }
    }

    states: [
        State {
            name: "Paused"
            PropertyChanges {
                disc.opacity: Theme.fullOpacity
                disc.scale: 1
            }
        },
        State {
            name: "Playing"
            PropertyChanges {
                disc.scale: Theme.hudEndScale
            }
        }
    ]

    transitions: [
        Transition {
            to: "Paused"
            RippleAnimation { ring: ripple }
            NumberAnimation {
                target: disc
                property: "scale"
                from: Theme.hudStartScale
                duration: Theme.animNormalMs
                easing.type: Easing.OutCubic
            }
            NumberAnimation {
                target: disc
                property: "opacity"
                duration: Theme.animNormalMs
                easing.type: Easing.OutCubic
            }
        },
        Transition {
            from: "Paused"
            to: "Playing"
            RippleAnimation { ring: ripple }
            SequentialAnimation {
                PauseAnimation { duration: Theme.animFastMs }
                NumberAnimation {
                    target: disc
                    properties: "scale,opacity"
                    duration: Theme.animSlowMs
                    easing.type: Easing.OutCubic
                }
            }
        }
    ]
}
