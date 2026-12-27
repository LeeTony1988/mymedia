pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Layouts
import MyMedia.Player

FocusScope {
    id: bar
    required property PlayerController controller
    required property Item backdrop
    required property bool fullscreen
    required property bool controlsVisible
    required property bool drawerOpen
    readonly property bool interacting: hover.hovered || progress.pressed || volume.pressed || bar.activeFocus
    signal openRequested()
    signal playlistRequested()
    signal fullscreenRequested()

    height: Theme.controlBarHeight
    opacity: bar.controlsVisible ? Theme.fullOpacity : Theme.hiddenOpacity
    visible: opacity > Theme.hiddenOpacity
    Behavior on opacity {
        NumberAnimation { duration: Theme.animNormalMs; easing.type: Easing.OutCubic }
    }
    transform: Translate {
        id: lift
        y: bar.controlsVisible ? 0 : Theme.controlBarLift
        Behavior on y {
            NumberAnimation { duration: Theme.animNormalMs; easing.type: Easing.OutCubic }
        }
    }
    HoverHandler { id: hover }

    RectangularShadow {
        anchors.fill: parent
        radius: Theme.controlBarRadius
        offset: Qt.vector2d(0, Theme.space2)
        blur: Theme.shadowBlur
        color: Theme.shadow
    }
    // Sample only the region under the OSC, at a fraction of the video resolution.
    Loader {
        anchors.fill: parent
        active: bar.visible && bar.controller.hasVideo && !bar.controller.opening
        sourceComponent: Item {
            ShaderEffectSource {
                id: sample
                anchors.fill: parent
                visible: false
                sourceItem: bar.backdrop
                sourceRect: Qt.rect(bar.x - bar.backdrop.x, bar.y + lift.y - bar.backdrop.y, bar.width, bar.height)
                textureSize: Qt.size(Math.ceil(bar.width / Theme.glassDownsample),
                                     Math.ceil(bar.height / Theme.glassDownsample))
            }
            Rectangle {
                id: mask
                anchors.fill: parent
                visible: false
                radius: Theme.controlBarRadius
                color: Theme.primary
                layer.enabled: true
            }
            MultiEffect {
                anchors.fill: parent
                source: sample
                autoPaddingEnabled: false
                maskEnabled: true
                maskSource: mask
                blurEnabled: true
                blurMax: Theme.glassBlurMax
                blur: 1
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: Theme.controlBarRadius
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.glassTop }
            GradientStop { position: 1; color: Theme.glassBottom }
        }
        border.color: Theme.lineHover
        border.width: Theme.hairline

        Rectangle {
            anchors.fill: parent
            anchors.margins: -Theme.hairline
            color: Theme.transparent
            radius: Theme.controlBarRadius + Theme.hairline
            border.color: Theme.shadow
        }
        TapHandler {
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            gesturePolicy: TapHandler.WithinBounds
        }
        WheelHandler {
            target: null
            onWheel: function(event: WheelEvent): void {
                const delta = event.angleDelta.y || event.pixelDelta.y
                if (delta !== 0)
                    bar.controller.adjustVolume(Math.sign(delta) * Theme.volumeStep)
            }
        }
    }

    component BarButton: CinemaButton {
        icon.width: Theme.iconSizeBar
        icon.height: Theme.iconSizeBar
    }

    Item {
        id: controls
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.topMargin: Theme.space3
        anchors.leftMargin: Theme.space5
        anchors.rightMargin: Theme.space5
        height: Theme.playSize

        RowLayout {
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space2
            BarButton {
                icon.source: Theme.iconUrl(bar.controller.muted || bar.controller.volume === 0
                                          ? "mute" : bar.controller.volume < Theme.lowVolume ? "low" : "high")
                tooltipText: bar.controller.muted ? qsTr("Unmute") : qsTr("Mute")
                onClicked: bar.controller.toggleMute()
            }
            CinemaSlider {
                id: volume
                objectName: "volumeSlider"
                Layout.preferredWidth: Theme.volumeWidth
                from: 0
                to: 1
                stepSize: Theme.volumeStep
                opacity: bar.controller.muted ? Theme.dimOpacity : Theme.fullOpacity
                Accessible.name: qsTr("Volume")
                Binding {
                    target: volume
                    property: "value"
                    value: bar.controller.volume
                    when: !volume.pressed
                    restoreMode: Binding.RestoreNone
                }
                onMoved: bar.controller.volume = volume.value
            }
        }

        BarButton {
            anchors.right: play.left
            anchors.rightMargin: Theme.space3
            anchors.verticalCenter: parent.verticalCenter
            icon.source: Theme.iconUrl("prev")
            tooltipText: qsTr("Previous")
            enabled: bar.controller.playlistModel.count > 0
            onClicked: bar.controller.playPrevious()
        }
        CinemaButton {
            id: play
            objectName: "btnPlay"
            anchors.centerIn: parent
            width: Theme.playSize
            height: Theme.playSize
            light: true
            icon.width: Theme.iconSizePlay
            icon.height: Theme.iconSizePlay
            icon.source: Theme.iconUrl(bar.controller.playing ? "pause" : "play")
            tooltipText: bar.controller.playing ? qsTr("Pause") : qsTr("Play")
            onClicked: {
                if (!bar.controller.currentPath.length && !bar.controller.playlistModel.count)
                    bar.openRequested()
                else
                    bar.controller.togglePlayPause()
            }
        }
        BarButton {
            id: next
            anchors.left: play.right
            anchors.leftMargin: Theme.space3
            anchors.verticalCenter: parent.verticalCenter
            icon.source: Theme.iconUrl("next")
            tooltipText: qsTr("Next")
            enabled: bar.controller.playlistModel.count > 0
            onClicked: bar.controller.playNext()
        }
        BarButton {
            anchors.left: next.right
            anchors.leftMargin: Theme.space2
            anchors.verticalCenter: parent.verticalCenter
            icon.source: Theme.iconUrl("stop")
            tooltipText: qsTr("Stop")
            enabled: bar.controller.hasMedia || bar.controller.opening
            onClicked: bar.controller.stop()
        }

        RowLayout {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space2
            BarButton {
                id: loop
                icon.source: Theme.iconUrl("loop")
                icon.color: loop.activeHighlight || loop.hovered ? Theme.primary : Theme.secondary
                activeHighlight: bar.controller.loopMode !== Theme.stopAtEnd
                tooltipText: Theme.loopLabel(bar.controller.loopMode)
                onClicked: bar.controller.cycleLoopMode()

                Rectangle {
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    visible: bar.controller.loopMode === Theme.loopSingle
                    width: Theme.iconSizeSm
                    height: width
                    radius: width / 2
                    color: Theme.silver
                    border.color: Theme.surface
                    Text {
                        anchors.centerIn: parent
                        text: "1"
                        font.family: Theme.fontMono
                        font.pixelSize: Theme.fontSizeXs
                        font.features: ({ "tnum": 1 })
                        font.weight: Font.Bold
                        color: Theme.inkOnLight
                    }
                }
            }
            BarButton {
                objectName: "btnPlaylist"
                icon.source: Theme.iconUrl("playlist")
                tooltipText: qsTr("Playlist")
                activeHighlight: bar.drawerOpen
                onClicked: bar.playlistRequested()
            }
            BarButton {
                icon.source: Theme.iconUrl(bar.fullscreen ? "exit" : "fullscreen")
                tooltipText: bar.fullscreen ? qsTr("Exit full screen") : qsTr("Full screen")
                onClicked: bar.fullscreenRequested()
            }
        }
    }

    component TimeLabel: Text {
        font.family: Theme.fontMono
        font.pixelSize: Theme.fontSizeMd
        font.features: ({ "tnum": 1 })
        color: Theme.primary
        horizontalAlignment: Text.AlignHCenter
    }

    RowLayout {
        id: timeline
        readonly property real labelWidth: Math.max(Theme.timeWidth, elapsed.implicitWidth, total.implicitWidth)
        anchors.left: controls.left
        anchors.right: controls.right
        anchors.top: controls.bottom
        anchors.topMargin: Theme.space1
        spacing: Theme.space3

        TimeLabel {
            id: elapsed
            Layout.preferredWidth: timeline.labelWidth
            text: Theme.formatTime(progress.seeking ? progress.value : bar.controller.positionSec)
        }
        CinemaSlider {
            id: progress
            objectName: "progressSlider"
            property bool seeking: false
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            from: 0
            to: Math.max(0, bar.controller.durationSec)
            enabled: bar.controller.hasMedia && !bar.controller.opening && progress.to > 0
            Accessible.name: qsTr("Playback position")
            Keys.onLeftPressed: bar.controller.seekRelative(-Theme.seekStepSec)
            Keys.onRightPressed: bar.controller.seekRelative(Theme.seekStepSec)

            Binding {
                target: progress
                property: "value"
                value: bar.controller.positionSec
                when: !progress.seeking
                restoreMode: Binding.RestoreNone
            }
            onPressedChanged: {
                if (progress.pressed) {
                    progress.seeking = true
                    bar.controller.beginSeekDrag()
                } else if (progress.seeking) {
                    bar.controller.endSeekDrag(progress.value)
                    progress.seeking = false
                }
            }
            onMoved: {
                if (progress.seeking)
                    bar.controller.seekDragTo(progress.value)
                else
                    bar.controller.seekAccurate(progress.value)
            }
        }
        TimeLabel {
            id: total
            Layout.preferredWidth: timeline.labelWidth
            text: Theme.formatTime(bar.controller.durationSec)
            color: Theme.secondary
        }
    }
    Rectangle {
        id: bubble
        readonly property real pointerX: timeline.x + progress.x
                                         + (progress.pressed ? progress.thumbCenter : progress.hoveredPosX)
        opacity: progress.enabled && (progress.hovered || progress.pressed) ? Theme.fullOpacity : Theme.hiddenOpacity
        visible: opacity > Theme.hiddenOpacity
        Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
        x: Math.max(Theme.space1, Math.min(bar.width - width - Theme.space1, bubble.pointerX - width / 2))
        y: timeline.y - height - Theme.space1
        width: preview.implicitWidth + Theme.space6
        height: Theme.space6
        radius: height / 2
        color: Theme.menuOverlay
        border.color: Theme.lineHover

        TimeLabel {
            id: preview
            anchors.centerIn: parent
            text: Theme.formatTime(progress.pressed ? progress.value : progress.hoverRatio * progress.to)
            font.pixelSize: Theme.fontSizeSm
        }
    }
}
