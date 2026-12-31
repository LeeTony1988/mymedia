pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import MyMedia.Player

Window {
    id: root
    objectName: "mainWindow"
    required property MultiPaneController controller
    required property I18nManager i18n
    property bool streamOpen: false
    property bool consoleOpen: false
    readonly property bool textEditing: drawer.editing || root.activeFocusItem instanceof TextInput
                                        || root.activeFocusItem instanceof TextEdit
    readonly property bool fullscreen: root.visibility === Window.FullScreen
    readonly property bool popupActive: root.contextOpen || root.toolsOpen || root.shortcutsOpen
                                        || root.fontSettingsOpen || root.streamOpen || bar.speedPopupOpen
    property ConcurrencyConsole consoleInstance: null
    readonly property bool consoleFocused: root.consoleOpen && root.consoleInstance !== null
                                           && root.consoleInstance.containsFocus
    readonly property bool fileDialogActive: files.openPending || files.visible
    readonly property bool controlsInhibited: root.consoleOpen || root.drawerOpen
                                             || root.popupActive || root.fileDialogActive
                                             || bar.interacting
    readonly property bool canHide: root.fullscreen && root.visible && root.active
                                    && !root.controlsInhibited
    readonly property bool hideTimerRunning: hideControls.running
    readonly property bool cursorHidden: root.canHide && !root.controlsVisible
                                         && !bar.visible && motion.hovered
                                         && Qt.platform.pluginName !== Theme.offscreenPlatform
    readonly property bool pointerOverControls: motion.hovered
                                                 && motion.point.scenePosition.y >= bar.y
    readonly property bool playbackKeys: !root.consoleFocused && !root.textEditing && !root.popupActive
                                         && !root.fileDialogActive
    readonly property bool stageKeys: root.playbackKeys && !titleBar.activeFocus && !bar.activeFocus && !drawer.activeFocus
    property bool contextOpen: false
    property point contextPoint
    property bool restoreMaximized: false
    property bool drawerOpen: false
    property bool toolsOpen: false
    property bool shortcutsOpen: false
    property bool fontSettingsOpen: false
    property real toolsRight: 0
    property bool controlsVisible: true
    property bool controlsReady: false
    property int normalWidth: Math.max(root.minimumWidth, root.controller.windowWidth)
    property int normalHeight: Math.max(root.minimumHeight, root.controller.windowHeight)

    visible: true
    title: qsTr("MyMedia")
    minimumWidth: Theme.minimumWindowWidth
    minimumHeight: Theme.minimumWindowHeight
    width: root.normalWidth
    height: root.normalHeight
    color: Theme.canvas
    flags: Qt.Window | Qt.FramelessWindowHint | Qt.WindowMinimizeButtonHint
           | Qt.WindowMaximizeButtonHint | Qt.WindowCloseButtonHint
    onClosing: {
        root.controlsReady = false
        hideControls.stop()
        root.controller.saveWindowSize(root.normalWidth, root.normalHeight)
        root.controller.shutdown()
    }
    onWidthChanged: {
        if (root.visibility === Window.Windowed)
            root.normalWidth = root.width
    }
    onHeightChanged: {
        if (root.visibility === Window.Windowed)
            root.normalHeight = root.height
    }
    onVisibilityChanged: {
        if (root.visibility === Window.Windowed)
            root.restoreMaximized = false
        else if (root.visibility === Window.Maximized)
            root.restoreMaximized = true
    }
    Component.onCompleted: {
        root.controlsReady = true
        root.revealControls()
    }
    onCanHideChanged: root.revealControls()
    onFullscreenChanged: {
        root.revealControls()
        if (!root.textEditing || root.drawerOpen)
            root.restorePlayerFocus()
    }
    onDrawerOpenChanged: {
        root.restorePlayerFocus()
    }
    onPopupActiveChanged: {
        if (!root.popupActive)
            root.restorePlayerFocus()
    }
    onFileDialogActiveChanged: {
        if (!root.fileDialogActive)
            root.restorePlayerFocus()
    }
    onConsoleOpenChanged: {
        if (root.consoleOpen)
            return
        const focus = root.activeFocusItem
        const consoleOwnsFocus = root.consoleInstance !== null && root.consoleInstance.containsFocus
        if (focus === null || focus === root.contentItem || consoleOwnsFocus)
            root.restorePlayerFocus()
    }

    function toggleFullscreen(): void {
        if (root.fullscreen) {
            if (root.restoreMaximized)
                root.showMaximized()
            else
                root.showNormal()
        } else {
            root.restoreMaximized = root.visibility === Window.Maximized
            root.showFullScreen()
        }
    }

    function revealControls(): void {
        if (!root.controlsReady)
            return
        root.controlsVisible = true
        if (root.canHide)
            hideControls.restart()
        else
            hideControls.stop()
    }

    function expireControls(): void {
        if (!root.controlsVisible)
            return
        if (!root.canHide) {
            root.revealControls()
            return
        }
        if (bar.activeFocus && !bar.keyboardNavigating)
            stage.forceActiveFocus(Qt.OtherFocusReason)
        if (root.canHide)
            root.controlsVisible = false
        else
            root.revealControls()
    }

    function restorePlayerFocus(): void {
        if (!root.controlsReady)
            return
        if (root.popupActive || root.fileDialogActive || root.consoleFocused)
            return
        if (root.drawerOpen) {
            drawer.focusDrawer()
            return
        }
        stage.forceActiveFocus(Qt.OtherFocusReason)
    }

    function restoreFocusAfterConsoleUnload(): void {
        if (root.consoleOpen || consoleLoader.item !== null)
            return
        const focus = root.activeFocusItem
        if (focus === null || focus === root.contentItem)
            root.restorePlayerFocus()
    }

    Timer {
        id: hideControls
        objectName: "hideControlsTimer"
        repeat: false
        interval: Theme.hideControlsDelayMs
        onTriggered: root.expireControls()
    }

    Binding {
        target: Theme
        property: "preferredFont"
        value: root.controller.fontFamily
    }

    Item {
        id: activitySurface
        objectName: "controlsActivitySurface"
        anchors.fill: parent
        property point lastScenePosition
        property bool positionKnown: false

        function observeMotion(): void {
            if (!motion.hovered) {
                activitySurface.positionKnown = false
                return
            }
            const scenePosition = motion.point.scenePosition
            const moved = !activitySurface.positionKnown
                          || scenePosition.x !== activitySurface.lastScenePosition.x
                          || scenePosition.y !== activitySurface.lastScenePosition.y
            if (!moved)
                return
            activitySurface.lastScenePosition = scenePosition
            activitySurface.positionKnown = true
            if (root.fullscreen && root.active && !windowPress.active
                    && motion.point.pressedButtons === Qt.NoButton)
                root.revealControls()
        }

        HoverHandler {
            id: motion
            blocking: false
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onPointChanged: activitySurface.observeMotion()
            onHoveredChanged: activitySurface.observeMotion()
        }

        TitleBar {
            id: titleBar
            objectName: "titleBar"
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            mediaTitle: root.controller.playing || root.controller.paused ? root.controller.title : ""
            focusPane: root.controller.focusPane
            layoutCount: root.controller.layoutCount
            toolsOpen: root.toolsOpen
            onOpenRequested: files.choose(LocalFileDialog.FromPane)
            onToolsRequested: function(rightEdge: real): void {
                root.toolsRight = rightEdge
                root.toolsOpen = !root.toolsOpen
            }
        }
        MouseArea {
            id: stageCursor
            objectName: "stageCursor"
            anchors.fill: stage
            acceptedButtons: Qt.NoButton
            hoverEnabled: false
            cursorShape: root.cursorHidden ? Qt.BlankCursor : Qt.ArrowCursor
            onWheel: function(wheel: WheelEvent): void {
                wheel.accepted = false
            }
        }
        MultiPaneStage {
            id: stage
            objectName: "multiPaneStage"
            anchors.top: root.fullscreen ? parent.top : titleBar.bottom
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            controller: root.controller
            drawerOpen: root.drawerOpen
            controlsInset: !root.fullscreen || bar.visible ? bar.height : Theme.noControlInset
            focus: true
            activeFocusOnTab: true
            Keys.onPressed: function(event: KeyEvent): void {
                event.accepted = false
                if (event.key !== Qt.Key_Tab && event.key !== Qt.Key_Backtab)
                    return
                if (root.popupActive || root.fileDialogActive || root.drawerOpen
                        || root.consoleFocused || root.textEditing)
                    return
                const wasHidden = !root.controlsVisible
                root.revealControls()
                if (wasHidden) {
                    const backwards = event.key === Qt.Key_Backtab
                                      || (event.modifiers & Qt.ShiftModifier) !== 0
                    bar.focusBoundary(backwards)
                    event.accepted = true
                }
            }
            onOpenRequested: files.choose(LocalFileDialog.FromPane)
            onFilesDropped: function(index: int, drop: DragEvent): void {
                if (files.openFromPane(index, drop.urls))
                    drop.acceptProposedAction()
            }
            onFullscreenRequested: root.toggleFullscreen()
            onPointerMoved: root.revealControls()
            onStageTapped: {
                root.drawerOpen = false
                root.revealControls()
            }
            onContextMenuRequested: function(x: real, y: real): void {
                root.contextPoint = stage.mapToItem(root.contentItem, x, y)
                root.contextOpen = true
            }
        }
        ControlBar {
            id: bar
            objectName: "controlBar"
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            controller: root.controller
            fullscreen: root.fullscreen
            controlsVisible: root.controlsVisible
            drawerOpen: root.drawerOpen
            pointerInside: root.pointerOverControls
            onOpenRequested: files.choose(LocalFileDialog.FromPane)
            onPlaylistRequested: root.drawerOpen = !root.drawerOpen
            onFullscreenRequested: root.toggleFullscreen()
            onPointerInteraction: {
                if (!root.popupActive && !root.fileDialogActive
                        && (bar.activeFocus || titleBar.activeFocus))
                    stage.forceActiveFocus(Qt.MouseFocusReason)
            }
        }
        PlaylistDrawer {
            id: drawer
            objectName: "playlistDrawer"
            anchors.top: stage.top
            anchors.bottom: bar.top
            anchors.margins: Theme.space3
            anchors.right: parent.right
            controller: root.controller
            drawerOpen: root.drawerOpen
            onCloseRequested: root.drawerOpen = false
            onAddFilesRequested: files.choose(LocalFileDialog.Playlist)
            onAddPathRequested: function(path: string): void { files.addPaths([path]) }
        }
        Item {
            anchors.fill: parent
            PointHandler {
                id: windowPress
                target: null
                acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
            }
        }
    }
    ResizeHandles { anchors.fill: parent }

    Loader {
        parent: root.contentItem
        active: root.contextOpen
        asynchronous: true
        sourceComponent: StageContextMenu {
            id: contextPopup
            parent: root.contentItem
            controller: root.controller
            fullscreen: root.fullscreen
            drawerOpen: root.drawerOpen
            Component.onCompleted: contextPopup.openAt(root.contextPoint.x, root.contextPoint.y)
            onClosed: root.contextOpen = false
            onOpenRequested: files.choose(LocalFileDialog.FromPane)
            onFullscreenRequested: root.toggleFullscreen()
            onPlaylistRequested: root.drawerOpen = !root.drawerOpen
            onShortcutsRequested: root.shortcutsOpen = true
            onOpenStreamRequested: root.streamOpen = true
            onConcurrencyRequested: root.consoleOpen = true
        }
    }
    Loader {
        parent: root.contentItem
        active: root.toolsOpen
        asynchronous: true
        sourceComponent: ToolsPopup {
            id: toolsPopup
            parent: root.contentItem
            x: Math.max(Theme.space2, Math.min(root.toolsRight, root.width - Theme.space2) - toolsPopup.width)
            y: Theme.titleBarHeight + Theme.space1
            controller: root.controller
            i18n: root.i18n
            Component.onCompleted: toolsPopup.open()
            onFontSettingsRequested: root.fontSettingsOpen = true
            onShortcutsRequested: root.shortcutsOpen = true
            onOpenStreamRequested: root.streamOpen = true
            onConcurrencyRequested: root.consoleOpen = true
            onClosed: root.toolsOpen = false
        }
    }
    Loader {
        parent: root.contentItem
        active: root.shortcutsOpen
        asynchronous: true
        sourceComponent: ShortcutsPopup {
            id: shortcutsPopup
            objectName: "shortcutsPopup"
            parent: root.contentItem
            anchors.centerIn: parent
            Component.onCompleted: shortcutsPopup.open()
            onClosed: root.shortcutsOpen = false
        }
    }

    Loader {
        parent: root.contentItem
        active: root.fontSettingsOpen
        asynchronous: true
        sourceComponent: FontSettingsPopup {
            id: fontSettings
            parent: root.contentItem
            anchors.centerIn: parent
            controller: root.controller
            Component.onCompleted: fontSettings.open()
            onClosed: root.fontSettingsOpen = false
        }
    }

    Loader {
        parent: root.contentItem
        active: root.streamOpen
        asynchronous: true
        sourceComponent: OpenStreamDialog {
            id: streamDialog
            objectName: "openStreamDialog"
            parent: root.contentItem
            anchors.centerIn: parent
            controller: root.controller
            Component.onCompleted: streamDialog.open()
            onClosed: root.streamOpen = false
        }
    }
    Loader {
        id: consoleLoader
        parent: root.contentItem
        active: root.consoleOpen
        asynchronous: true
        onItemChanged: {
            if (consoleLoader.item !== null || root.consoleOpen)
                return
            const focus = root.activeFocusItem
            if (focus === null || focus === root.contentItem)
                root.restorePlayerFocus()
            Qt.callLater(root.restoreFocusAfterConsoleUnload)
        }
        sourceComponent: ConcurrencyConsole {
            id: consolePanel
            parent: root.contentItem
            controller: root.controller
            Component.onCompleted: {
                root.consoleInstance = consolePanel
                consolePanel.open()
            }
            Component.onDestruction: {
                if (root.consoleInstance === consolePanel)
                    root.consoleInstance = null
            }
            onFilesRequested: function(fill: bool): void {
                files.choose(fill ? LocalFileDialog.FillGrid : LocalFileDialog.FromPane)
            }
            onClosed: root.consoleOpen = false
        }
    }

    LocalFileDialog {
        id: files
        controller: root.controller
    }

    Shortcut {
        sequence: "Ctrl+U"
        enabled: !root.popupActive && !root.fileDialogActive
        onActivated: root.streamOpen = true
    }
    Shortcut {
        sequence: "Ctrl+Shift+M"
        enabled: !root.popupActive && !root.fileDialogActive
        autoRepeat: false
        onActivated: root.consoleOpen = !root.consoleOpen
    }
    Instantiator {
        model: root.controller.layouts
        delegate: Shortcut {
            id: layoutKey
            required property int index
            required property int modelData
            sequence: "Alt+" + (layoutKey.index + 1)
            enabled: root.playbackKeys
            onActivated: {
                root.controller.layoutCount = layoutKey.modelData
                root.revealControls()
            }
        }
    }
    Shortcut {
        sequence: "Ctrl+O"
        enabled: !root.popupActive && !root.fileDialogActive
        onActivated: files.choose(LocalFileDialog.FromPane)
    }
    Shortcut {
        sequence: "Esc"
        // Modal popups handle Escape via their own close policy.
        enabled: !root.popupActive && !root.fileDialogActive
                 && (root.drawerOpen || root.consoleOpen || root.controller.zoomedPane >= 0 || root.fullscreen)
        autoRepeat: false
        onActivated: {
            if (root.consoleFocused)
                root.consoleOpen = false
            else if (root.drawerOpen)
                root.drawerOpen = false
            else if (root.consoleOpen)
                root.consoleOpen = false
            else if (root.controller.zoomedPane >= 0) {
                root.controller.toggleZoomPane(root.controller.zoomedPane)
                root.revealControls()
            }
            else if (root.fullscreen)
                root.toggleFullscreen()
        }
    }
    Shortcut {
        sequence: "Space"
        enabled: root.stageKeys
        autoRepeat: false
        onActivated: {
            root.controller.togglePlayPause()
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "Left"
        enabled: root.stageKeys
        onActivated: {
            root.controller.seekRelative(-Theme.seekStepSec)
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "Right"
        enabled: root.stageKeys
        onActivated: {
            root.controller.seekRelative(Theme.seekStepSec)
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "Up"
        enabled: root.stageKeys
        onActivated: {
            root.controller.adjustVolume(Theme.volumeStep)
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "Down"
        enabled: root.stageKeys
        onActivated: {
            root.controller.adjustVolume(-Theme.volumeStep)
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "M"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: {
            root.controller.toggleMute()
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "F"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: root.toggleFullscreen()
    }
    Shortcut {
        sequence: "R"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: {
            root.controller.replay()
            root.revealControls()
        }
    }
    Shortcut {
        sequence: "O"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: {
            root.controller.osdVisible = !root.controller.osdVisible
            root.revealControls()
        }
    }
}
