pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: panel
    objectName: "concurrencyConsole"
    required property MultiPaneController controller
    readonly property bool containsFocus: panel.contentItem.activeFocus
    readonly property PaneObject current: panel.controller.focusedPaneObject
    readonly property real hostWidth: panel.parent ? panel.parent.width : Theme.minimumWindowWidth
    readonly property real hostHeight: panel.parent ? panel.parent.height : Theme.minimumWindowHeight
    property bool allPanes: false
    property real dockX: Theme.space4
    property real dockY: Theme.titleBarHeight + Theme.space3
    signal filesRequested(bool fill)

    width: Math.min(Theme.consoleWidth, panel.hostWidth)
    height: Math.min(panel.hostHeight * Theme.consoleMaxHeightRatio,
                     header.height + body.implicitHeight + panel.padding * 2 + Theme.space2)
    x: Math.max(0, Math.min(panel.dockX, panel.hostWidth - panel.width))
    y: Math.max(0, Math.min(panel.dockY, panel.hostHeight - panel.height))
    padding: Theme.space3
    modal: false
    dim: false
    focus: false
    closePolicy: Popup.NoAutoClose
    background: Rectangle {
        color: Theme.surface
        radius: Theme.radiusCard
        border.color: Theme.lineHover
        border.width: Theme.hairline
    }

    component Caption: Text {
        color: Theme.primary
        font.family: Theme.fontUi
        font.pixelSize: Theme.fontSizeMd
        font.features: ({ "tnum": 1 })
        font.weight: Font.DemiBold
    }
    component Action: CinemaButton {
        Layout.fillWidth: true
        implicitHeight: Theme.compactActionSize
        horizontalPadding: Theme.space2
    }

    contentItem: FocusScope {
        RowLayout {
            id: header
            width: parent.width
            spacing: Theme.space1
            Caption {
                Layout.fillWidth: true
                Layout.fillHeight: true
                text: qsTr("Concurrency console")
                font.pixelSize: Theme.fontSizeLg
                verticalAlignment: Text.AlignVCenter
                MouseArea {
                    id: moveArea
                    anchors.fill: parent
                    cursorShape: moveArea.pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                    property point origin
                    onPressed: function(mouse: MouseEvent): void {
                        moveArea.origin = Qt.point(mouse.x, mouse.y)
                    }
                    onPositionChanged: function(mouse: MouseEvent): void {
                        if (moveArea.pressed) {
                            panel.dockX = Math.max(0, Math.min(panel.hostWidth - panel.width, panel.x + mouse.x - moveArea.origin.x))
                            panel.dockY = Math.max(0, Math.min(panel.hostHeight - panel.height, panel.y + mouse.y - moveArea.origin.y))
                        }
                    }
                }
            }
            CinemaButton {
                icon.source: Theme.iconUrl("close")
                tooltipText: qsTr("Close")
                onClicked: panel.close()
            }
        }
        Flickable {
            id: scroll
            anchors.top: header.bottom
            anchors.topMargin: Theme.space2
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            contentWidth: scroll.width
            contentHeight: body.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            ColumnLayout {
                id: body
                width: scroll.width - Theme.space2
                spacing: Theme.space2
                RowLayout {
                    Layout.fillWidth: true
                    Caption { Layout.fillWidth: true; text: qsTr("Layout and fill") }
                    Caption {
                        text: qsTr("Hidden: %1").arg(panel.controller.hiddenActiveCount)
                        color: Theme.secondary
                    }
                }
                SegmentBar {
                    objectName: "consoleLayoutBar"
                    Layout.fillWidth: true
                    labels: Theme.layoutLabels
                    selectedIndex: Theme.layouts.indexOf(panel.controller.layoutCount)
                    onChosen: function(index: int): void { panel.controller.layoutCount = Theme.layouts[index] }
                }
                StreamInput {
                    id: stream
                    Layout.fillWidth: true
                    controller: panel.controller
                    hint: qsTr("Stream URL")
                    onSubmitted: panel.controller.openFocused(stream.address)
                }
                RowLayout {
                    Layout.fillWidth: true
                    Action {
                        objectName: "btnOpenFocusedStream"
                        text: qsTr("Open focused pane")
                        enabled: stream.valid
                        onClicked: panel.controller.openFocused(stream.address)
                    }
                    Action {
                        objectName: "btnFillGridStream"
                        text: qsTr("Fill current grid")
                        enabled: stream.valid
                        onClicked: panel.controller.fillCurrentGrid(stream.address)
                    }
                }
                RowLayout {
                    Layout.fillWidth: true
                    Action {
                        objectName: "btnOpenInOrder"
                        text: qsTr("Open files in order")
                        onClicked: panel.filesRequested(false)
                    }
                    Action {
                        objectName: "btnFillWithFile"
                        text: qsTr("Fill with one file")
                        onClicked: panel.filesRequested(true)
                    }
                }
                CinemaMenuSeparator { Layout.fillWidth: true }
                Caption { text: qsTr("Batch controls") }
                RowLayout {
                    Layout.fillWidth: true
                    Action { objectName: "btnPlayAll"; text: qsTr("Play all"); onClicked: panel.controller.playAllPanes() }
                    Action { objectName: "btnPauseAll"; text: qsTr("Pause all"); onClicked: panel.controller.pauseAllPanes() }
                    Action { objectName: "btnStopAll"; text: qsTr("Stop all"); onClicked: panel.controller.stopAllPanes() }
                }
                RowLayout {
                    Layout.fillWidth: true
                    Action {
                        text: qsTr("Clear hidden (%1)").arg(panel.controller.hiddenActiveCount)
                        onClicked: panel.controller.clearHiddenPanes()
                    }
                    Action { objectName: "btnCloseAll"; text: qsTr("Close all"); dangerStyle: true; onClicked: panel.controller.closeAllPanes() }
                }
                CinemaMenuSeparator { Layout.fillWidth: true }
                Caption { text: qsTr("Audio and stream backend") }
                SegmentBar {
                    objectName: "consoleMixModeBar"
                    Layout.fillWidth: true
                    labels: [qsTr("Focus only"), qsTr("Mix all")]
                    selectedIndex: panel.controller.audioMixMode
                    onChosen: function(index: int): void { panel.controller.audioMixMode = index }
                }
                RowLayout {
                    Layout.fillWidth: true
                    Caption { text: qsTr("Pane #%1").arg(panel.controller.focusPane + 1) }
                    Action {
                        text: qsTr("Mute")
                        activeHighlight: panel.current.muted
                        onClicked: panel.controller.toggleMute()
                    }
                    Action {
                        text: qsTr("Solo")
                        activeHighlight: panel.current.solo
                        onClicked: panel.controller.setPaneSolo(panel.controller.focusPane, !panel.current.solo)
                    }
                }
                RowLayout {
                    Layout.fillWidth: true
                    Caption { text: qsTr("Gain %1%").arg(Math.round(panel.current.gain * Theme.percentage)) }
                    CinemaSlider {
                        id: gain
                        objectName: "consoleGain"
                        Layout.fillWidth: true
                        Accessible.name: qsTr("Gain")
                        from: panel.controller.minimumGain
                        to: panel.controller.maximumGain
                        value: panel.current.gain
                        onMoved: panel.controller.setPaneGain(panel.controller.focusPane, gain.value)
                    }
                    Action {
                        objectName: "btnGainBoost"
                        text: qsTr("Boost (+6 dB)")
                        activeHighlight: panel.current.gainBoost
                        onClicked: panel.controller.setPaneGainBoost(panel.controller.focusPane, !panel.current.gainBoost)
                    }
                }
                SegmentBar {
                    objectName: "consoleBackendBar"
                    Layout.fillWidth: true
                    labels: [qsTr("Protocol"), qsTr("FFmpeg")]
                    selectedIndex: panel.controller.streamBackend === panel.controller.protocolKey ? 0 : 1
                    disabledIndex: panel.controller.protocolBackendAvailable ? -1 : 0
                    onChosen: function(index: int): void { panel.controller.streamBackend = index === 0 ? panel.controller.protocolKey : panel.controller.ffmpegKey }
                }
                CinemaMenuSeparator { Layout.fillWidth: true }
                Caption { text: qsTr("Decode and degradation policy") }
                SegmentBar {
                    Layout.fillWidth: true
                    labels: [qsTr("Focus"), qsTr("All panes")]
                    selectedIndex: panel.allPanes ? 1 : 0
                    onChosen: function(index: int): void { panel.allPanes = index === 1 }
                }
                Caption { text: qsTr("Hardware decoding"); color: Theme.secondary }
                SegmentBar {
                    Layout.fillWidth: true
                    labels: [qsTr("Auto"), qsTr("Force HW"), qsTr("Force SW")]
                    selectedIndex: panel.current.hwDecodePreference
                    onChosen: function(index: int): void {
                        if (panel.allPanes)
                            panel.controller.setAllPanesHwDecodePreference(index)
                        else
                            panel.controller.setPaneHwDecodePreference(panel.controller.focusPane, index)
                    }
                }
                Caption { text: qsTr("Decode tier"); color: Theme.secondary }
                SegmentBar {
                    Layout.fillWidth: true
                    labels: [qsTr("Auto"), qsTr("Full"), qsTr("Keyframes"), qsTr("Paused")]
                    selectedIndex: panel.current.decodeTierPolicy
                    onChosen: function(index: int): void {
                        if (panel.allPanes)
                            panel.controller.setAllPanesDecodeTierPolicy(index)
                        else
                            panel.controller.setPaneDecodeTierPolicy(panel.controller.focusPane, index)
                    }
                }
            }
        }
    }
}
