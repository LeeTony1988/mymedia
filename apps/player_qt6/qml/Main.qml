pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import QtQuick.Dialogs
import MyMedia.Player

Window {
    id: root
    required property MultiPaneController controller
    required property I18nManager i18n
    property bool streamOpen: false
    property bool consoleOpen: false
    property bool fillFromFile: false
    readonly property bool textEditing: drawer.editing || root.activeFocusItem instanceof TextInput
                                        || root.activeFocusItem instanceof TextEdit
    readonly property bool fullscreen: root.visibility === Window.FullScreen
    readonly property bool popupActive: root.contextOpen || root.toolsOpen || root.shortcutsOpen
                                        || root.fontSettingsOpen || root.streamOpen
    readonly property bool playbackKeys: !root.textEditing && !root.popupActive && !files.visible
    readonly property bool stageKeys: root.playbackKeys && !bar.activeFocus && !drawer.activeFocus
    property bool contextOpen: false
    property point contextPoint
    property bool restoreMaximized: false
    property bool drawerOpen: false
    property bool toolsOpen: false
    property bool shortcutsOpen: false
    property bool fontSettingsOpen: false
    property real toolsRight: 0
    property bool controlsVisible: true
    readonly property bool canHide: (root.controller.playing || root.fullscreen)
                                    && !root.consoleOpen && !bar.interacting && !root.drawerOpen && !root.popupActive && !files.visible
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
    onCanHideChanged: root.revealControls()
    onFullscreenChanged: root.revealControls()
    onDrawerOpenChanged: {
        root.revealControls()
        if (root.drawerOpen)
            drawer.focusDrawer()
        else
            stage.forceActiveFocus()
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
        root.controlsVisible = true
        if (root.canHide)
            hideControls.restart()
        else
            hideControls.stop()
    }

    Timer {
        id: hideControls
        interval: Theme.hideControlsDelayMs
        onTriggered: {
            if (root.canHide)
                root.controlsVisible = false
        }
    }
    onPopupActiveChanged: {
        if (!root.popupActive && !files.visible)
            stage.forceActiveFocus()
    }

    Binding {
        target: Theme
        property: "preferredFont"
        value: root.controller.fontFamily
    }

    TitleBar {
        id: titleBar
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        mediaTitle: root.controller.playing || root.controller.paused ? root.controller.title : ""
        focusPane: root.controller.focusPane
        layoutCount: root.controller.layoutCount
        toolsOpen: root.toolsOpen
        onPointerMoved: root.revealControls()
        onOpenRequested: files.open()
        onToolsRequested: function(rightEdge: real): void {
            root.toolsRight = rightEdge
            root.toolsOpen = !root.toolsOpen
        }
    }
    MultiPaneStage {
        id: stage
        anchors.top: root.fullscreen ? parent.top : titleBar.bottom
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        controller: root.controller
        drawerOpen: root.drawerOpen
        focus: true
        activeFocusOnTab: true
        Keys.onPressed: function(event: KeyEvent): void {
            if (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab)
                root.revealControls()
            event.accepted = false
        }
        onOpenRequested: files.open()
        onFullscreenRequested: root.toggleFullscreen()
        onPointerMoved: root.revealControls()
        onStageTapped: root.drawerOpen = false
        onContextMenuRequested: function(x: real, y: real): void {
            root.contextPoint = stage.mapToItem(root.contentItem, x, y)
            root.contextOpen = true
        }
    }
    ControlBar {
        id: bar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        controller: root.controller
        fullscreen: root.fullscreen
        controlsVisible: root.controlsVisible
        drawerOpen: root.drawerOpen
        onOpenRequested: files.open()
        onPlaylistRequested: root.drawerOpen = !root.drawerOpen
        onFullscreenRequested: root.toggleFullscreen()
    }
    PlaylistDrawer {
        id: drawer
        anchors.top: stage.top
        anchors.bottom: bar.top
        anchors.margins: Theme.space3
        anchors.right: parent.right
        controller: root.controller
        drawerOpen: root.drawerOpen
        onCloseRequested: root.drawerOpen = false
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
            onOpenRequested: files.open()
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
            parent: root.contentItem
            anchors.centerIn: parent
            controller: root.controller
            Component.onCompleted: streamDialog.open()
            onClosed: root.streamOpen = false
        }
    }
    Loader {
        parent: root.contentItem
        active: root.consoleOpen
        asynchronous: true
        sourceComponent: ConcurrencyConsole {
            id: consolePanel
            parent: root.contentItem
            controller: root.controller
            Component.onCompleted: consolePanel.open()
            onFilesRequested: function(fill: bool): void {
                root.fillFromFile = fill
                files.open()
            }
            onClosed: root.consoleOpen = false
        }
    }

    FileDialog {
        id: files
        title: qsTr("Open media files")
        onVisibleChanged: {
            if (!files.visible)
                stage.forceActiveFocus()
        }
        fileMode: root.fillFromFile ? FileDialog.OpenFile : FileDialog.OpenFiles
        onRejected: root.fillFromFile = false
        nameFilters: [
            qsTr("Media files (*.mp4 *.mkv *.mov *.avi *.flv *.ts *.webm *.m4v *.mpg *.mpeg *.m3u8 *.mp3 *.m4a *.flac *.wav *.ogg *.aac *.opus *.wma)"),
            qsTr("All files (*)")
        ]
        onAccepted: {
            if (root.fillFromFile)
                root.controller.fillCurrentGrid(files.selectedFile.toString())
            else
                root.controller.openFiles(files.selectedFiles)
            root.fillFromFile = false
        }
    }

    Shortcut {
        sequence: "Ctrl+U"
        enabled: !root.popupActive && !files.visible
        onActivated: root.streamOpen = true
    }
    Shortcut {
        sequence: "Ctrl+Shift+M"
        enabled: !root.popupActive && !files.visible
        autoRepeat: false
        onActivated: root.consoleOpen = !root.consoleOpen
    }
    Instantiator {
        model: Theme.layouts
        delegate: Shortcut {
            id: layoutKey
            required property int index
            required property int modelData
            sequence: "Alt+" + (layoutKey.index + 1)
            enabled: root.playbackKeys
            onActivated: root.controller.layoutCount = layoutKey.modelData
        }
    }
    Shortcut {
        sequence: "Ctrl+O"
        enabled: !root.popupActive && !files.visible
        onActivated: files.open()
    }
    Shortcut {
        sequence: "Esc"
        // Modal popups handle Escape via their own close policy.
        enabled: !root.popupActive && !files.visible
                 && (root.drawerOpen || root.consoleOpen || root.controller.zoomedPane >= 0 || root.fullscreen)
        autoRepeat: false
        onActivated: {
            if (root.drawerOpen)
                root.drawerOpen = false
            else if (root.consoleOpen)
                root.consoleOpen = false
            else if (root.controller.zoomedPane >= 0)
                root.controller.toggleZoomPane(root.controller.zoomedPane)
            else if (root.fullscreen)
                root.toggleFullscreen()
        }
    }
    Shortcut {
        sequence: "Space"
        enabled: root.stageKeys
        autoRepeat: false
        onActivated: root.controller.togglePlayPause()
    }
    Shortcut {
        sequence: "Left"
        enabled: root.stageKeys
        onActivated: root.controller.seekRelative(-Theme.seekStepSec)
    }
    Shortcut {
        sequence: "Right"
        enabled: root.stageKeys
        onActivated: root.controller.seekRelative(Theme.seekStepSec)
    }
    Shortcut {
        sequence: "Up"
        enabled: root.stageKeys
        onActivated: root.controller.adjustVolume(Theme.volumeStep)
    }
    Shortcut {
        sequence: "Down"
        enabled: root.stageKeys
        onActivated: root.controller.adjustVolume(-Theme.volumeStep)
    }
    Shortcut {
        sequence: "M"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: root.controller.toggleMute()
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
        onActivated: root.controller.replay()
    }
    Shortcut {
        sequence: "O"
        enabled: root.playbackKeys
        autoRepeat: false
        onActivated: root.controller.osdVisible = !root.controller.osdVisible
    }
}
