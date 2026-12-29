pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

FocusScope {
    id: drawer
    required property MultiPaneController controller
    required property bool drawerOpen
    readonly property bool editing: pathField.activeFocus
    signal closeRequested()
    signal addFilesRequested()
    signal addPathRequested(string path)

    width: Theme.drawerWidth
    enabled: drawer.drawerOpen
    visible: drawer.opacity > Theme.hiddenOpacity
    opacity: drawer.drawerOpen ? Theme.fullOpacity : Theme.hiddenOpacity
    Behavior on opacity {
        NumberAnimation { duration: Theme.animNormalMs; easing.type: Easing.OutCubic }
    }
    transform: Translate {
        x: drawer.drawerOpen ? 0 : Theme.space6
        Behavior on x {
            NumberAnimation { duration: Theme.animNormalMs; easing.type: Easing.OutCubic }
        }
    }
    Keys.onEscapePressed: drawer.closeRequested()

    function addPath(): void {
        const path = pathField.text.trim()
        if (path.length > 0) {
            drawer.addPathRequested(path)
            pathField.clear()
        }
    }

    function focusDrawer(): void {
        if (pathField.visible && pathField.enabled)
            pathField.forceActiveFocus(Qt.TabFocusReason)
        else
            list.forceActiveFocus(Qt.TabFocusReason)
    }

    // Keep otherwise unused drawer space from forwarding gestures to the stage.
    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusCard
        color: Theme.surface
        border.width: Theme.hairline
        border.color: Theme.line
        TapHandler {
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            gesturePolicy: TapHandler.WithinBounds
        }
        WheelHandler { target: null }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.space3
        spacing: Theme.space2
        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: Theme.space1
            spacing: Theme.space2
            Text {
                id: heading
                text: qsTr("Playlist")
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeLg
                font.weight: Font.DemiBold
                color: Theme.primary
                elide: Text.ElideRight
            }
            Rectangle {
                implicitWidth: countLabel.implicitWidth + Theme.space4
                implicitHeight: Theme.space5
                radius: Theme.radiusMd
                color: Theme.activeSurface
                Text {
                    id: countLabel
                    anchors.centerIn: parent
                    text: String(drawer.controller.playlistModel.count)
                    color: Theme.silver
                    font.family: Theme.fontMono
                    font.pixelSize: Theme.fontSizeSm
                    font.features: ({ "tnum": 1 })
                }
            }
            Item { Layout.fillWidth: true }
            CinemaButton {
                objectName: "btnPlaylistAddFiles"
                icon.source: Theme.iconUrl("folder")
                tooltipText: qsTr("Add files to playlist")
                onClicked: drawer.addFilesRequested()
            }
            CinemaButton {
                icon.source: Theme.iconUrl("close")
                tooltipText: qsTr("Close playlist")
                onClicked: drawer.closeRequested()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.space2
            CinemaTextField {
                id: pathField
                objectName: "playlistPathField"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                placeholderText: qsTr("Local file path")
                onAccepted: drawer.addPath()
            }
            CinemaButton {
                icon.source: Theme.iconUrl("add")
                light: true
                text: qsTr("Add")
                enabled: pathField.text.trim().length > 0
                onClicked: drawer.addPath()
            }
            CinemaButton {
                icon.source: Theme.iconUrl("trash")
                tooltipText: qsTr("Clear playlist")
                dangerStyle: true
                enabled: drawer.controller.playlistModel.count > 0
                onClicked: drawer.controller.playlistModel.clear()
            }
        }
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: Theme.hairline
            color: Theme.line
        }
        Item {
            id: tracks
            Layout.fillWidth: true
            Layout.fillHeight: true

            TextMetrics {
                id: ordinalMetrics
                text: String(list.count).padStart(Theme.digitPair, "0")
                font.family: Theme.fontMono
                font.pixelSize: Theme.fontSizeSm
                font.features: ({ "tnum": 1 })
            }
            ListView {
                id: list
                anchors.fill: parent
                clip: true
                spacing: Theme.space1
                reuseItems: true
                cacheBuffer: Theme.playlistCache
                boundsBehavior: Flickable.StopAtBounds
                model: drawer.controller.playlistModel
                activeFocusOnTab: list.count > 0
                keyNavigationEnabled: true
                Accessible.name: heading.text
                Keys.onReturnPressed: drawer.controller.playPlaylistIndex(list.currentIndex)
                Keys.onEnterPressed: drawer.controller.playPlaylistIndex(list.currentIndex)
                Keys.onDeletePressed: drawer.controller.playlistModel.removeAt(list.currentIndex)
                onCountChanged: {
                    if (list.count === 0 && list.activeFocus)
                        pathField.forceActiveFocus(Qt.TabFocusReason)
                }

                // Keep keyboard selection independent until focus leaves the list.
                Binding {
                    target: list
                    property: "currentIndex"
                    when: !list.activeFocus && list.count > 0
                    value: Math.max(0, drawer.controller.playlistModel.currentIndex)
                    restoreMode: Binding.RestoreNone
                }
                ScrollBar.vertical: ScrollBar {
                    id: scrollbar
                    parent: tracks
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.right: parent.right
                    policy: ScrollBar.AsNeeded
                    visible: scrollbar.size < 1
                    padding: 0
                    hoverEnabled: true
                    background: null
                    contentItem: Rectangle {
                        implicitWidth: Theme.space1
                        radius: width / 2
                        color: Theme.silver
                        opacity: scrollbar.active || scrollbar.hovered ? Theme.subduedOpacity : Theme.dimOpacity
                        Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
                    }
                }
                delegate: Rectangle {
                    id: entry
                    required property int index
                    required property string title
                    required property string path
                    required property bool exists
                    readonly property bool current: entry.index === drawer.controller.playlistModel.currentIndex
                    readonly property bool selected: list.activeFocus && entry.ListView.isCurrentItem

                    width: list.width - (scrollbar.visible ? scrollbar.width + Theme.space1 : 0)
                    height: Theme.playlistRowHeight
                    radius: Theme.radiusMd
                    color: entry.current ? Theme.activeSurface : Theme.transparent
                    border.width: Theme.hairline
                    border.color: entry.selected ? Theme.focusLine : Theme.transparent
                    Accessible.role: Accessible.ListItem
                    Accessible.name: entry.title
                    Accessible.selected: entry.selected
                    Accessible.onPressAction: drawer.controller.playPlaylistIndex(entry.index)
                    ToolTip.visible: rowHover.hovered && !removeButton.hovered
                    ToolTip.delay: Theme.animSlowMs
                    ToolTip.text: entry.exists ? entry.path : qsTr("File not found: %1").arg(entry.path)
                    HoverHandler { id: rowHover }

                    Rectangle {
                        anchors.fill: parent
                        radius: entry.radius
                        color: Theme.hover
                        opacity: rowHover.hovered ? Theme.dimOpacity : Theme.hiddenOpacity
                        Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
                        TapHandler {
                            onTapped: {
                                list.forceActiveFocus(Qt.MouseFocusReason)
                                list.currentIndex = entry.index
                            }
                            onDoubleTapped: drawer.controller.playPlaylistIndex(entry.index)
                        }
                    }
                    Rectangle {
                        visible: entry.current
                        anchors.left: parent.left
                        anchors.leftMargin: Theme.space2
                        anchors.verticalCenter: parent.verticalCenter
                        width: Theme.hairline * 2
                        height: Theme.space4
                        radius: width / 2
                        color: Theme.silver
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.space4
                        anchors.rightMargin: Theme.space1
                        spacing: Theme.space2
                        Item {
                            Layout.preferredWidth: Math.max(Theme.space5, ordinalMetrics.advanceWidth)
                            Layout.preferredHeight: Theme.space5
                            Image {
                                visible: entry.current
                                anchors.centerIn: parent
                                source: Theme.iconUrl("play")
                                sourceSize.width: Theme.iconSizeMd
                                sourceSize.height: Theme.iconSizeMd
                            }
                            Text {
                                visible: !entry.current
                                anchors.centerIn: parent
                                text: String(entry.index + 1).padStart(Theme.digitPair, "0")
                                color: Theme.secondary
                                font: ordinalMetrics.font
                            }
                        }
                        Text {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: entry.title
                            textFormat: Text.PlainText
                            elide: Text.ElideMiddle
                            color: entry.exists ? Theme.primary : Theme.dangerText
                            font.family: Theme.fontUi
                            font.weight: entry.current ? Font.DemiBold : Font.Normal
                            font.pixelSize: Theme.fontSizeMd
                        }
                        CinemaButton {
                            id: removeButton
                            icon.source: Theme.iconUrl("trash")
                            icon.width: Theme.iconSizeSm
                            icon.height: Theme.iconSizeSm
                            tooltipText: qsTr("Remove from playlist")
                            dangerStyle: true
                            focusPolicy: Qt.NoFocus
                            activeFocusOnTab: false
                            opacity: rowHover.hovered || entry.selected ? Theme.fullOpacity : Theme.dimOpacity
                            Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
                            onClicked: drawer.controller.playlistModel.removeAt(entry.index)
                        }
                    }
                }
            }

            ColumnLayout {
                visible: list.count === 0
                anchors.centerIn: parent
                width: tracks.width - Theme.space6
                spacing: Theme.space2
                Image {
                    Layout.alignment: Qt.AlignHCenter
                    source: Theme.iconUrl("playlist")
                    sourceSize.width: Theme.iconSizeLg
                    sourceSize.height: Theme.iconSizeLg
                    opacity: Theme.subduedOpacity
                }
                Text {
                    Layout.fillWidth: true
                    text: qsTr("Open files or add a path above.")
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    color: Theme.secondary
                    font.family: Theme.fontUi
                    font.pixelSize: Theme.fontSizeMd
                }
            }
        }
    }
}
