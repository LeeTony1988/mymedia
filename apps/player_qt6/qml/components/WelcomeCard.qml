pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import MyMedia.Player

Rectangle {
    id: card
    signal openRequested()
    readonly property bool compact: card.height < Theme.welcomeHeight

    implicitWidth: Theme.welcomeWidth
    implicitHeight: Theme.welcomeHeight
    radius: Theme.radiusCard
    color: Theme.surface
    border.color: Theme.line
    border.width: Theme.hairline

    ColumnLayout {
        anchors.centerIn: parent
        width: parent.width - Theme.space6 * 2
        spacing: card.compact ? Theme.space2 : Theme.space3

        Image {
            Layout.alignment: Qt.AlignHCenter
            source: Theme.iconUrl("emblem")
            sourceSize.width: Theme.emblemSize
            sourceSize.height: Theme.emblemSize
        }
        Text {
            Layout.alignment: Qt.AlignHCenter
            text: qsTr("MyMedia")
            color: Theme.primary
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeXl
            font.weight: Font.Bold
        }
        Text {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("Drop media here or press Ctrl+O")
            wrapMode: Text.WordWrap
            color: Theme.secondary
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeMd
            font.weight: Font.Normal
        }
        CinemaButton {
            objectName: "btnWelcomeOpenFile"
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredHeight: Theme.actionHeight
            horizontalPadding: Theme.space2
            icon.source: Theme.iconUrl("folder")
            icon.width: Theme.iconSizeBar
            icon.height: Theme.iconSizeBar
            font.weight: Font.Normal
            text: qsTr("Open local file")
            light: true
            onClicked: card.openRequested()
        }
    }
}
