pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

Rectangle {
    id: panel
    required property string summary

    implicitWidth: Theme.osdWidth
    implicitHeight: Math.min(Theme.osdHeight, view.contentHeight + Theme.space3 * 2)
    color: Theme.osdOverlay
    border.width: Theme.hairline
    border.color: Theme.lineHover
    radius: Theme.radiusXl
    opacity: panel.summary.length ? Theme.fullOpacity : Theme.hiddenOpacity

    Flickable {
        id: view
        anchors.fill: parent
        anchors.margins: Theme.space3
        anchors.leftMargin: Theme.space4
        anchors.rightMargin: Theme.space2
        contentWidth: view.width
        contentHeight: Math.ceil(metrics.implicitHeight)
        boundsBehavior: Flickable.StopAtBounds
        clip: view.contentHeight > view.height

        ScrollBar.vertical: ScrollBar {
            id: scroll
            policy: ScrollBar.AsNeeded
            padding: 0
            visible: scroll.size < 1
            contentItem: Rectangle {
                implicitWidth: Theme.space1
                radius: width / 2
                color: scroll.active ? Theme.silver : Theme.muted
            }
        }

        Text {
            id: metrics
            objectName: "osdText"
            width: view.width - Theme.space2
            text: panel.summary
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            lineHeight: Theme.osdLineSpacing
            color: Theme.silver
            font.family: Theme.fontMono
            font.pixelSize: Theme.fontSizeMd
            font.features: ({ "tnum": 1 })
        }
    }
}
