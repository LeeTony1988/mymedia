pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import QtQuick.Templates as T
import MyMedia.Player

FocusScope {
    id: bar
    required property MultiPaneController controller
    required property bool fullscreen
    required property bool controlsVisible
    required property bool drawerOpen
    property bool pointerInside: false
    readonly property T.Control focusedControl: bar.Window.activeFocusItem as T.Control
    readonly property bool keyboardNavigating: bar.activeFocus && bar.focusedControl !== null
                                               && bar.focusedControl.visualFocus
    readonly property bool speedPopupOpen: speedPopup.visible || speedPopup.opened
    readonly property bool dragging: progress.pressed || progress.seeking || volume.pressed
    readonly property bool interacting: (bar.controlsVisible && bar.pointerInside)
                                        || barPress.active || bar.dragging
                                        || bar.keyboardNavigating || bar.speedPopupOpen
    signal openRequested()
    signal playlistRequested()
    signal fullscreenRequested()
    signal pointerInteraction()

    height: Theme.controlBarHeight
    property real fadeOpacity: bar.controlsVisible ? Theme.fullOpacity : Theme.hiddenOpacity
    Behavior on fadeOpacity {
        enabled: bar.fullscreen
        NumberAnimation { duration: Theme.animNormalMs; easing.type: Easing.OutCubic }
    }
    opacity: bar.fullscreen ? bar.fadeOpacity : Theme.fullOpacity
    visible: bar.controlsVisible || bar.opacity > Theme.hiddenOpacity
    enabled: bar.controlsVisible

    function focusBoundary(backwards: bool): void {
        if (backwards) {
            fullscreenButton.forceActiveFocus(Qt.BacktabFocusReason)
            return
        }
        if (progress.enabled)
            progress.forceActiveFocus(Qt.TabFocusReason)
        else
            playButton.forceActiveFocus(Qt.TabFocusReason)
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.surface
        border.color: Theme.line
        border.width: Theme.hairline

        TapHandler {
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            gesturePolicy: TapHandler.WithinBounds
            enabled: bar.controlsVisible
        }
        WheelHandler {
            target: null
            enabled: bar.controlsVisible
            onWheel: function(event: WheelEvent): void {
                const delta = event.angleDelta.y || event.pixelDelta.y
                if (delta !== 0)
                    bar.controller.adjustVolume(Math.sign(delta) * Theme.volumeStep)
            }
        }
    }

    component BarButton: CinemaButton {
        id: barButton
        icon.color: barButton.enabled ? barButton.foreground : Theme.secondary
        icon.width: Theme.iconSizeBar
        icon.height: Theme.iconSizeBar
        hoverEnabled: bar.controlsVisible
        ToolTip.visible: bar.controlsVisible && barButton.hovered && !barButton.down
                         && barButton.tooltipText.length > 0
    }

    component TimeLabel: Text {
        font.family: Theme.fontMono
        font.pixelSize: Theme.fontSizeMd
        font.features: ({ "tnum": 1 })
        color: Theme.primary
        horizontalAlignment: Text.AlignHCenter
    }

    CinemaSlider {
        id: progress
        objectName: "progressSlider"
        property bool seeking: false
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: Theme.timelineInset
        anchors.rightMargin: Theme.timelineInset
        height: Theme.progressHeight
        hoverEnabled: bar.controlsVisible
        from: 0
        to: Math.max(0, bar.controller.durationSec)
        enabled: bar.controller.seekable && !bar.controller.isLive && !bar.controller.opening && progress.to > 0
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

    Item {
        id: controlsRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: progress.bottom
        anchors.bottom: parent.bottom
        anchors.leftMargin: Theme.space3
        anchors.rightMargin: Theme.space3

        Row {
            id: playbackTime
            objectName: "playbackTime"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space2
            TimeLabel {
                text: Theme.formatTime(progress.seeking ? progress.value : bar.controller.positionSec)
            }
            Rectangle {
                visible: bar.controller.isLive
                anchors.verticalCenter: parent.verticalCenter
                color: Theme.danger
                radius: Theme.radiusSm
                width: liveLabel.implicitWidth + Theme.space3
                height: Theme.liveHeight
                TimeLabel {
                    id: liveLabel
                    anchors.centerIn: parent
                    text: qsTr("LIVE")
                    font.bold: true
                    font.pixelSize: Theme.fontSizeSm
                }
            }
            TimeLabel {
                visible: !bar.controller.isLive
                text: "/"
                color: Theme.muted
            }
            TimeLabel {
                visible: !bar.controller.isLive
                text: Theme.formatTime(bar.controller.durationSec)
                color: Theme.muted
            }
        }

        RowLayout {
            objectName: "transportControls"
            anchors.verticalCenter: parent.verticalCenter
            x: Math.max(playbackTime.x + playbackTime.width + Theme.space2,
                        Math.min((parent.width - width) / 2, playbackOptions.x - width - Theme.space2))
            spacing: Theme.space1
            BarButton {
                id: playButton
                objectName: "btnPlay"
                icon.source: Theme.playbackIcon(bar.controller.playing)
                tooltipText: bar.controller.playing ? qsTr("Pause") : qsTr("Play")
                onClicked: {
                    if (!bar.controller.currentPath.length && !bar.controller.playlistModel.count)
                        bar.openRequested()
                    else
                        bar.controller.togglePlayPause()
                }
            }
            BarButton {
                objectName: "btnStop"
                icon.source: Theme.iconUrl("stop")
                tooltipText: qsTr("Stop")
                enabled: bar.controller.hasMedia || bar.controller.opening
                onClicked: bar.controller.stop()
            }
            BarButton {
                icon.source: Theme.iconUrl("prev")
                tooltipText: qsTr("Previous")
                enabled: bar.controller.playlistModel.count > 0
                onClicked: bar.controller.playPrevious()
            }
            BarButton {
                icon.source: Theme.iconUrl("next")
                tooltipText: qsTr("Next")
                enabled: bar.controller.playlistModel.count > 0
                onClicked: bar.controller.playNext()
            }
        }

        RowLayout {
            id: playbackOptions
            objectName: "playbackOptions"
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.space1
            BarButton {
                objectName: "btnMute"
                icon.source: Theme.iconUrl(bar.controller.muted || bar.controller.volume === 0
                                          ? "mute" : bar.controller.volume < Theme.lowVolume ? "low" : "high")
                tooltipText: bar.controller.muted ? qsTr("Unmute") : qsTr("Mute")
                onClicked: bar.controller.toggleMute()
            }
            CinemaSlider {
                id: volume
                objectName: "volumeSlider"
                hoverEnabled: bar.controlsVisible
                // Reserve room for centered transport controls down to the minimum window width.
                Layout.preferredWidth: Math.min(Theme.volumeWidth, Theme.controlHeight
                                                + Math.max(0, bar.width - Theme.minimumWindowWidth) / 2)
                from: bar.controller.minimumGain
                to: bar.controller.maximumGain
                stepSize: Theme.volumeStep
                opacity: bar.controller.muted ? Theme.dimOpacity : Theme.fullOpacity
                Accessible.name: qsTr("Volume")
                Keys.onLeftPressed: bar.controller.adjustVolume(-Theme.volumeStep)
                Keys.onRightPressed: bar.controller.adjustVolume(Theme.volumeStep)
                Binding {
                    target: volume
                    property: "value"
                    value: bar.controller.volume
                    when: !volume.pressed
                    restoreMode: Binding.RestoreNone
                }
                onMoved: bar.controller.volume = volume.value
            }
            BarButton {
                id: speedButton
                objectName: "btnPlaybackRate"
                Layout.minimumWidth: Theme.speedButtonWidth
                Layout.preferredWidth: Math.max(Theme.speedButtonWidth, speedButton.implicitWidth)
                horizontalPadding: Theme.space2
                font.family: Theme.fontMono
                text: Theme.formatPlaybackRate(bar.controller.playbackRate)
                tooltipText: qsTr("Playback speed")
                enabled: !bar.controller.isLive
                activeHighlight: Math.abs(bar.controller.playbackRate - Theme.defaultPlaybackRate) > Theme.playbackRateEpsilon
                                 || speedPopup.opened
                onClicked: speedPopup.opened ? speedPopup.close() : speedPopup.open()
                onEnabledChanged: {
                    if (!enabled && speedPopup.opened)
                        speedPopup.close()
                }
            }
            BarButton {
                objectName: "btnLoop"
                icon.source: Theme.iconUrl("loop")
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
                id: fullscreenButton
                objectName: "btnFullscreen"
                icon.source: Theme.iconUrl(bar.fullscreen ? "exit" : "fullscreen")
                tooltipText: bar.fullscreen ? qsTr("Exit full screen") : qsTr("Full screen")
                onClicked: bar.fullscreenRequested()
            }
        }
    }

    Popup {
        id: speedPopup
        objectName: "playbackRatePopup"
        parent: bar
        readonly property point anchorPos: Qt.point(controlsRow.x + playbackOptions.x + speedButton.x,
                                                   controlsRow.y + playbackOptions.y + speedButton.y)
        x: Math.max(Theme.space2, Math.min(anchorPos.x + (speedButton.width - width) / 2,
                                         bar.width - width - Theme.space2))
        y: anchorPos.y - height - Theme.space2
        margins: Theme.space2
        width: Theme.speedPopupWidth
        implicitHeight: speedColumn.implicitHeight + topPadding + bottomPadding
        padding: Theme.space1
        modal: true
        dim: false
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        onOpened: {
            const selected = Theme.playbackRates.findIndex(
                r => Math.abs(bar.controller.playbackRate - r) <= Theme.playbackRateEpsilon)
            const entry = speedRepeater.itemAt(Math.max(0, selected))
            if (entry)
                entry.forceActiveFocus(Qt.PopupFocusReason)
        }
        background: Rectangle {
            color: Theme.menuOverlay
            radius: Theme.radiusXl
            border.width: Theme.hairline
            border.color: Theme.lineHover
        }
        contentItem: ColumnLayout {
            id: speedColumn
            spacing: 0
            Repeater {
                id: speedRepeater
                property int itemsReady: 0
                onItemAdded: ++speedRepeater.itemsReady
                onItemRemoved: --speedRepeater.itemsReady
                model: Theme.playbackRates
                delegate: CinemaMenuItem {
                    id: speedOptionItem
                    required property real modelData
                    required property int index
                    objectName: "speedOption_" + Theme.formatPlaybackRate(modelData)
                    Layout.fillWidth: true
                    text: Theme.formatPlaybackRate(modelData)
                    activeState: Math.abs(bar.controller.playbackRate - modelData) <= Theme.playbackRateEpsilon
                    nextEntry: speedRepeater.itemsReady >= speedRepeater.count && speedRepeater.count > 0
                               ? speedRepeater.itemAt((index + 1) % speedRepeater.count) : speedOptionItem
                    onTriggered: {
                        bar.controller.setPlaybackRate(modelData)
                        speedPopup.close()
                    }
                }
            }
        }
    }

    Rectangle {
        id: bubble
        objectName: "progressBubble"
        readonly property real pointerX: progress.x
                                         + (progress.pressed ? progress.thumbCenter : progress.hoveredPosX)
        opacity: bar.controlsVisible && progress.enabled && (progress.hovered || progress.pressed)
                 ? Theme.fullOpacity : Theme.hiddenOpacity
        visible: bar.controlsVisible && bubble.opacity > Theme.hiddenOpacity
        Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
        x: Math.max(Theme.space1, Math.min(bar.width - width - Theme.space1, bubble.pointerX - width / 2))
        y: progress.y - height - Theme.space1
        width: preview.implicitWidth + Theme.space6
        height: Theme.space6
        radius: Theme.radiusMd
        color: Theme.menuOverlay
        border.color: Theme.lineHover

        TimeLabel {
            id: preview
            anchors.centerIn: parent
            text: Theme.formatTime(progress.pressed ? progress.value : progress.hoverRatio * progress.to)
            font.pixelSize: Theme.fontSizeSm
        }
    }

    Item {
        anchors.fill: parent
        PointHandler {
            id: barPress
            target: null
            enabled: bar.controlsVisible
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onActiveChanged: {
                if (barPress.active)
                    bar.pointerInteraction()
            }
        }
    }
}
