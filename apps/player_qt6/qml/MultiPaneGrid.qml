pragma ComponentBehavior: Bound
import QtQuick
import MyMedia.Player

Item {
    id: root
    required property MultiPaneController controller
    readonly property int count: controller ? controller.layoutCount : 0
    readonly property int columns: count === 32 ? 8 : Math.max(1, Math.ceil(Math.sqrt(count)))
    readonly property int rows: Math.max(1, Math.ceil(count / columns))
    readonly property int zoom: controller ? controller.zoomedPane : -1
    readonly property int focusWidth: 2

    Repeater {
        model: root.count
        delegate: Rectangle {
            id: pane
            required property int index
            readonly property bool enlarged: root.zoom === pane.index
            visible: root.zoom < 0 || enlarged
            width: enlarged ? root.width : root.width / root.columns
            height: enlarged ? root.height : root.height / root.rows
            x: enlarged ? 0 : (pane.index % root.columns) * width
            y: enlarged ? 0 : Math.floor(pane.index / root.columns) * height
            color: "#000000"
            border.width: root.controller && root.controller.focusPane === pane.index ? root.focusWidth : 0
            border.color: "#33aaff"
            VideoItem {
                id: video
                anchors.fill: parent
                anchors.margins: root.focusWidth
                Component.onCompleted: root.controller.attachPaneVideoItem(pane.index, video)
                Component.onDestruction: {
                    if (root.controller)
                        root.controller.detachPaneVideoItem(pane.index, video)
                }
            }
            MouseArea {
                anchors.fill: parent
                onClicked: root.controller.focusPane = pane.index
                onDoubleClicked: {
                    root.controller.focusPane = pane.index
                    root.controller.toggleZoomPane(pane.index)
                }
            }
        }
    }
}
