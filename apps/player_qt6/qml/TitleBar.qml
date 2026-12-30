pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import QtQuick.Layouts
import MyMedia.Player

FocusScope {
    id: bar
    required property string mediaTitle
    required property bool toolsOpen
    property int focusPane: 0
    property int layoutCount: 1
    readonly property Window hostWindow: bar.Window.window as Window
    readonly property bool maximized: bar.hostWindow !== null && bar.hostWindow.visibility === Window.Maximized
    readonly property bool pinned: bar.hostWindow !== null && (bar.hostWindow.flags & Qt.WindowStaysOnTopHint) !== 0
    signal openRequested()
    signal toolsRequested(real rightEdge)
    signal pointerMoved()

    height: Theme.titleBarHeight
    Rectangle { anchors.fill: parent; color: Theme.surface }
    visible: bar.hostWindow === null || bar.hostWindow.visibility !== Window.FullScreen

    function toggleMaximized(): void {
        if (bar.hostWindow === null)
            return
        if (bar.maximized)
            bar.hostWindow.showNormal()
        else
            bar.hostWindow.showMaximized()
    }

    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: Theme.hairline
        color: Theme.line
    }
    HoverHandler { onPointChanged: bar.pointerMoved() }
    Item {
        anchors.fill: parent
        DragHandler {
            id: drag
            target: null
            onActiveChanged: {
                if (drag.active && bar.hostWindow !== null)
                    bar.hostWindow.startSystemMove()
            }
        }
        TapHandler {
            onDoubleTapped: bar.toggleMaximized()
        }
    }

    Image {
        anchors.left: parent.left
        anchors.leftMargin: Theme.space3
        anchors.verticalCenter: parent.verticalCenter
        source: Theme.iconUrl("emblem")
        sourceSize.width: Theme.iconSizeMd
        sourceSize.height: Theme.iconSizeMd
    }
    Text {
        objectName: "mediaTitle"
        anchors.centerIn: parent
        width: Math.max(0, bar.width - 2 * (actions.width + Theme.space6))
        horizontalAlignment: Text.AlignHCenter
        text: bar.layoutCount > 1 && bar.mediaTitle.length ? qsTr("[#%1]").arg(bar.focusPane + 1) + " " + bar.mediaTitle : bar.mediaTitle
        textFormat: Text.PlainText
        color: Theme.primary
        font.family: Theme.fontUi
        font.pixelSize: Theme.fontSizeMd
        font.features: ({ "tnum": 1 })
        elide: Text.ElideMiddle
    }

    component TitleButton: CinemaButton {
        implicitWidth: Theme.titleButtonSize
        implicitHeight: Theme.titleButtonSize
        cornerRadius: Theme.radiusMd
    }

    RowLayout {
        id: actions
        anchors.right: parent.right
        anchors.rightMargin: Theme.space2
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.space1

        TitleButton {
            objectName: "btnOpenFile"
            icon.source: Theme.iconUrl("folder")
            tooltipText: qsTr("Open local file")
            onClicked: bar.openRequested()
        }
        TitleButton {
            id: tools
            objectName: "btnTools"
            tooltipText: qsTr("Tools")
            activeHighlight: bar.toolsOpen
            onClicked: bar.toolsRequested(tools.mapToItem(bar, tools.width, 0).x)
            contentItem: Item {
                Row {
                    anchors.centerIn: parent
                    spacing: Theme.dotSize
                    Repeater {
                        model: Theme.ellipsisDots
                        delegate: Rectangle {
                            width: Theme.dotSize
                            height: width
                            radius: width / 2
                            color: Theme.silver
                        }
                    }
                }
            }
        }
        TitleButton {
            icon.source: Theme.iconUrl("pin")
            tooltipText: qsTr("Always on top")
            activeHighlight: bar.pinned
            onClicked: {
                if (bar.hostWindow !== null)
                    bar.hostWindow.flags ^= Qt.WindowStaysOnTopHint
            }
        }
        Rectangle {
            Layout.leftMargin: Theme.space1
            Layout.rightMargin: Theme.space1
            implicitWidth: Theme.hairline
            implicitHeight: Theme.iconSizeMd
            color: Theme.line
        }
        TitleButton {
            icon.source: Theme.iconUrl("minimize")
            tooltipText: qsTr("Minimize")
            onClicked: {
                if (bar.hostWindow !== null)
                    bar.hostWindow.showMinimized()
            }
        }
        TitleButton {
            icon.source: Theme.iconUrl(bar.maximized ? "restore" : "maximize")
            tooltipText: bar.maximized ? qsTr("Restore") : qsTr("Maximize")
            onClicked: bar.toggleMaximized()
        }
        TitleButton {
            icon.source: Theme.iconUrl("close")
            tooltipText: qsTr("Close")
            dangerStyle: true
            onClicked: {
                if (bar.hostWindow !== null)
                    bar.hostWindow.close()
            }
        }
    }
}
