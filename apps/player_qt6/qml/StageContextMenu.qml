pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: contextMenu
    objectName: "stageContextMenu"
    required property MultiPaneController controller
    required property bool fullscreen
    required property bool drawerOpen
    signal openRequested()
    signal openStreamRequested()
    signal concurrencyRequested()
    signal fullscreenRequested()
    signal playlistRequested()
    signal shortcutsRequested()

    implicitWidth: Theme.menuWidth
    implicitHeight: column.implicitHeight + contextMenu.topPadding + contextMenu.bottomPadding
    padding: Theme.space1
    focus: true
    modal: true
    dim: false
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onAboutToShow: openFile.forceActiveFocus(Qt.PopupFocusReason)
    enter: Transition {
        NumberAnimation {
            property: "opacity"
            from: Theme.hiddenOpacity
            to: Theme.fullOpacity
            duration: Theme.animFastMs
            easing.type: Easing.OutCubic
        }
        NumberAnimation {
            property: "scale"
            from: Theme.popupStartScale
            to: 1
            duration: Theme.animNormalMs
            easing.type: Easing.OutCubic
        }
    }

    function openAt(px: real, py: real): void {
        contextMenu.x = Math.max(Theme.space1, Math.min(px, contextMenu.parent.width - contextMenu.width - Theme.space1))
        contextMenu.y = Math.max(Theme.space1, Math.min(py, contextMenu.parent.height - contextMenu.height - Theme.space1))
        contextMenu.open()
    }

    background: Rectangle {
        color: Theme.menuOverlay
        border.width: Theme.hairline
        border.color: Theme.lineHover
        radius: Theme.radiusXl
    }
    contentItem: FocusScope {
        focus: true
        activeFocusOnTab: true
        Keys.onEscapePressed: contextMenu.close()

        component Entry: CinemaMenuItem { implicitHeight: Theme.shortcutHeight }
        ColumnLayout {
            id: column
            anchors.fill: parent
            spacing: 0
            Entry {
                id: openFile
                objectName: "menuOpenFile"
                Layout.fillWidth: true
                nextEntry: openStream
                text: qsTr("Open local file")
                icon.source: Theme.iconUrl("folder")
                shortcutHint: "Ctrl+O"
                onTriggered: {
                    // Closing can synchronously deactivate the menu's Loader.
                    contextMenu.openRequested()
                    contextMenu.close()
                }
            }
            Entry {
                id: openStream
                Layout.fillWidth: true
                nextEntry: zoom.visible ? zoom : closePane
                text: qsTr("Open stream")
                shortcutHint: "Ctrl+U"
                onTriggered: { contextMenu.openStreamRequested(); contextMenu.close() }
            }
            Entry {
                id: zoom
                Layout.fillWidth: true
                visible: contextMenu.controller.layoutCount > 1
                nextEntry: closePane
                text: contextMenu.controller.zoomedPane >= 0 ? qsTr("Restore grid") : qsTr("Zoom pane")
                onTriggered: {
                    contextMenu.controller.toggleZoomPane(contextMenu.controller.focusPane)
                    contextMenu.close()
                }
            }
            Entry {
                id: closePane
                objectName: "menuClosePane"
                Layout.fillWidth: true
                nextEntry: consoleEntry
                text: qsTr("Close current pane")
                onTriggered: {
                    contextMenu.controller.closePane(contextMenu.controller.focusPane)
                    contextMenu.close()
                }
            }
            Entry {
                id: consoleEntry
                Layout.fillWidth: true
                nextEntry: playPause
                text: qsTr("Concurrency console")
                shortcutHint: "Ctrl+Shift+M"
                onTriggered: { contextMenu.concurrencyRequested(); contextMenu.close() }
            }
            CinemaMenuSeparator { Layout.fillWidth: true }
            Entry {
                id: playPause
                Layout.fillWidth: true
                nextEntry: stop
                text: contextMenu.controller.playing ? qsTr("Pause") : qsTr("Play")
                icon.source: Theme.playbackIcon(contextMenu.controller.playing)
                shortcutHint: qsTr("Space")
                enabled: contextMenu.controller.hasMedia && !contextMenu.controller.opening
                onTriggered: {
                    contextMenu.controller.togglePlayPause()
                    contextMenu.close()
                }
            }
            Entry {
                id: stop
                Layout.fillWidth: true
                nextEntry: repeatMode
                text: qsTr("Stop")
                icon.source: Theme.iconUrl("stop")
                enabled: contextMenu.controller.hasMedia || contextMenu.controller.opening
                onTriggered: {
                    contextMenu.controller.stop()
                    contextMenu.close()
                }
            }
            Entry {
                id: repeatMode
                Layout.fillWidth: true
                nextEntry: mute
                text: Theme.loopLabel(contextMenu.controller.loopMode)
                icon.source: Theme.iconUrl("loop")
                activeState: contextMenu.controller.loopMode !== Theme.stopAtEnd
                onTriggered: contextMenu.controller.cycleLoopMode()
            }
            Entry {
                id: mute
                Layout.fillWidth: true
                nextEntry: fullscreenEntry
                text: qsTr("Mute")
                icon.source: Theme.iconUrl("mute")
                activeState: contextMenu.controller.muted
                shortcutHint: "M"
                onTriggered: {
                    contextMenu.controller.toggleMute()
                    contextMenu.close()
                }
            }
            CinemaMenuSeparator { Layout.fillWidth: true }
            Entry {
                id: fullscreenEntry
                objectName: "menuFullscreen"
                Layout.fillWidth: true
                nextEntry: playlist
                text: contextMenu.fullscreen ? qsTr("Exit full screen") : qsTr("Full screen")
                icon.source: Theme.iconUrl(contextMenu.fullscreen ? "exit" : "fullscreen")
                activeState: contextMenu.fullscreen
                shortcutHint: "F"
                onTriggered: {
                    contextMenu.fullscreenRequested()
                    contextMenu.close()
                }
            }
            Entry {
                id: playlist
                objectName: "menuPlaylist"
                Layout.fillWidth: true
                nextEntry: statistics
                text: qsTr("Playlist")
                icon.source: Theme.iconUrl("playlist")
                activeState: contextMenu.drawerOpen
                onTriggered: {
                    contextMenu.playlistRequested()
                    contextMenu.close()
                }
            }
            Entry {
                id: statistics
                Layout.fillWidth: true
                nextEntry: shortcuts
                icon.source: Theme.iconUrl("stats")
                text: qsTr("Playback statistics")
                shortcutHint: "O"
                activeState: contextMenu.controller.osdVisible
                onTriggered: {
                    contextMenu.controller.osdVisible = !contextMenu.controller.osdVisible
                    contextMenu.close()
                }
            }
            Entry {
                id: shortcuts
                objectName: "menuShortcuts"
                Layout.fillWidth: true
                nextEntry: openFile
                text: qsTr("Keyboard shortcuts")
                icon.source: Theme.iconUrl("keyboard")
                onTriggered: {
                    contextMenu.shortcutsRequested()
                    contextMenu.close()
                }
            }
        }
    }
}
