pragma ComponentBehavior: Bound
import QtQuick
import MyMedia.Player

Item {
    id: root
    required property MultiPaneController controller
    property bool drawerOpen: false
    property real controlsInset: Theme.controlBarHeight
    readonly property real drawerInset: root.drawerOpen ? Theme.drawerWidth + Theme.space3 : 0
    readonly property int count: root.controller.layoutCount
    readonly property int columns: root.count === Theme.wideLayout ? Theme.wideColumns : Math.ceil(Math.sqrt(root.count))
    readonly property int rows: Math.ceil(root.count / root.columns)
    readonly property int zoom: root.controller.zoomedPane
    signal openRequested()
    signal filesDropped(int index, DragEvent drop)
    signal fullscreenRequested()
    signal stageTapped()
    signal pointerMoved()
    signal contextMenuRequested(real x, real y)

    WheelHandler {
        target: null
        onWheel: function(event: WheelEvent): void {
            const delta = event.angleDelta.y || event.pixelDelta.y
            if (delta === 0)
                return
            root.controller.adjustVolume(Math.sign(delta) * Theme.volumeStep)
            root.pointerMoved()
        }
    }
    Repeater {
        model: root.controller.layoutCount
        delegate: Rectangle {
            id: pane
            objectName: "pane_" + pane.index
            required property int index
            readonly property PaneObject dataSource: root.controller.pane(pane.index)
            readonly property bool enlarged: root.zoom === pane.index
            readonly property bool focused: root.controller.focusPane === pane.index
            readonly property bool single: root.count === 1
            readonly property bool statusVisible: pane.dataSource.opening || pane.dataSource.hasError
            visible: root.zoom < 0 || pane.enlarged
            clip: true
            width: pane.enlarged ? root.width : root.width / root.columns
            height: pane.enlarged ? root.height : root.height / root.rows
            x: pane.enlarged ? 0 : (pane.index % root.columns) * pane.width
            y: pane.enlarged ? 0 : Math.floor(pane.index / root.columns) * pane.height
            color: Theme.canvas
            border.width: pane.single ? 0 : pane.focused ? Theme.focusBorderWidth : Theme.hairline
            border.color: pane.focused ? Theme.focusLine : Theme.line

            function selectPane(): void {
                root.forceActiveFocus()
                root.controller.focusPane = pane.index
                root.stageTapped()
            }

            VideoItem {
                objectName: "videoItem"
                anchors.fill: parent
                anchors.margins: pane.border.width
                visible: pane.dataSource.hasVideo && !pane.statusVisible
                Component.onCompleted: root.controller.attachPaneVideoItem(pane.index, this)
                Component.onDestruction: root.controller.detachPaneVideoItem(pane.index, this, true)
            }
            // Keep background gestures behind interactive card controls.
            Item {
                anchors.fill: parent
                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    exclusiveSignals: TapHandler.SingleTap | TapHandler.DoubleTap
                    onSingleTapped: {
                        pane.selectPane()
                        if ((pane.single || pane.enlarged) && pane.dataSource.hasMedia && !pane.statusVisible)
                            root.controller.togglePlayPause()
                    }
                    onDoubleTapped: {
                        pane.selectPane()
                        if (pane.single)
                            root.fullscreenRequested()
                        else
                            root.controller.toggleZoomPane(pane.index)
                    }
                }
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: function(point: eventPoint): void {
                        pane.selectPane()
                        const pt = pane.mapToItem(root, point.position.x, point.position.y)
                        root.contextMenuRequested(pt.x, pt.y)
                    }
                }
            }
            Item {
                id: centerArea
                objectName: "paneCenter_" + pane.index
                anchors.fill: parent
                anchors.bottomMargin: pane.single || pane.enlarged ? root.controlsInset : Theme.noControlInset
                anchors.rightMargin: pane.single ? root.drawerInset : 0
                Loader {
                    active: pane.single && !pane.statusVisible && !pane.dataSource.hasMedia
                    anchors.centerIn: parent
                    sourceComponent: WelcomeCard {
                        scale: Math.max(0, Math.min(1, (centerArea.width - Theme.space4) / Math.max(1, width),
                                                       centerArea.height / Math.max(1, height)))
                        onOpenRequested: root.openRequested()
                    }
                }
                Loader {
                    active: pane.single && !pane.statusVisible && pane.dataSource.hasAudio && !pane.dataSource.hasVideo
                    anchors.centerIn: parent
                    sourceComponent: AudioCard {
                        scale: Math.max(0, Math.min(1, (centerArea.width - Theme.space4) / Math.max(1, width),
                                                       centerArea.height / Math.max(1, height)))
                        title: pane.dataSource.title
                        playing: pane.dataSource.playing
                        hudVisible: hud.visible
                    }
                }
            }
            PauseHudBadge {
                id: hud
                anchors.centerIn: centerArea
                width: Math.min(Theme.hudSize, pane.width * Theme.subduedOpacity, pane.height * Theme.subduedOpacity)
                height: width
                stateName: pane.statusVisible ? "" : pane.dataSource.stateName
            }
            Loader {
                anchors.fill: parent
                anchors.margins: pane.border.width
                active: pane.statusVisible
                sourceComponent: Rectangle {
                    id: overlay
                    color: Theme.scrim
                    readonly property bool compact: overlay.width < Theme.compactPaneWidth || overlay.height < Theme.controlHeight * 2
                    Column {
                        id: feedback
                        anchors.centerIn: parent
                        spacing: Theme.space2
                        scale: Math.max(0, Math.min(1, overlay.width / Math.max(1, feedback.width), overlay.height / Math.max(1, feedback.height)))
                        Text {
                            visible: !overlay.compact
                            width: Math.min(Theme.statusCardWidth, overlay.width - Theme.space4)
                            text: pane.dataSource.opening ? qsTr("Opening…") : pane.dataSource.errorMessage
                            textFormat: Text.PlainText
                            font.family: Theme.fontUi
                            font.pixelSize: Theme.fontSizeBase
                            horizontalAlignment: Text.AlignHCenter
                            wrapMode: Text.Wrap
                            maximumLineCount: Theme.statusMaxLines
                            elide: Text.ElideRight
                            color: pane.dataSource.hasError ? Theme.dangerText : Theme.primary
                        }
                        CinemaButton {
                            anchors.horizontalCenter: parent.horizontalCenter
                            text: pane.dataSource.opening ? qsTr("Cancel") : qsTr("Retry")
                            tooltipText: pane.dataSource.hasError ? pane.dataSource.errorMessage : qsTr("Opening…")
                            horizontalPadding: Theme.space2
                            dangerStyle: pane.dataSource.hasError
                            onClicked: {
                                if (pane.dataSource.opening)
                                    root.controller.cancelPaneOpen(pane.index)
                                else
                                    root.controller.retryOpen(pane.index)
                            }
                        }
                    }
                }
            }
            DropArea {
                id: dropZone
                anchors.fill: parent
                Rectangle {
                    anchors.fill: parent
                    visible: dropZone.containsDrag
                    border.color: Theme.focusLine
                    border.width: Theme.focusBorderWidth
                    color: Theme.ghostActive
                }
                onDropped: function(drop: DragEvent): void {
                    if (drop.hasUrls && drop.urls.length) {
                        pane.selectPane()
                        root.filesDropped(pane.index, drop)
                    }
                }
            }
        }
    }
    OsdPanel {
        id: osd
        objectName: "osdPanel"
        visible: root.controller.osdVisible
        summary: root.controller.osdSummary
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: Theme.space3
        anchors.rightMargin: root.drawerInset + Theme.space3
        width: Math.min(Theme.osdWidth, Math.max(0, root.width - root.drawerInset - Theme.space6))
        height: Math.min(osd.implicitHeight, Math.max(Theme.noControlInset, root.height - root.controlsInset - Theme.space6))
    }
}
