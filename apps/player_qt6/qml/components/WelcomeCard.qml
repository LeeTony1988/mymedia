pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Effects
import QtQuick.Layouts
import MyMedia.Player

Rectangle {
    id: card
    signal openRequested()
    readonly property bool compact: card.height < Theme.welcomeHeight

    implicitWidth: Theme.welcomeWidth
    implicitHeight: Theme.welcomeHeight
    radius: Theme.radiusCard
    gradient: Gradient {
        GradientStop { position: 0; color: Theme.cardTop }
        GradientStop { position: 1; color: Theme.cardBottom }
    }
    border.color: Theme.lineHover
    border.width: Theme.hairline

    RectangularShadow {
        anchors.fill: parent
        z: -1
        radius: card.radius
        offset: Qt.vector2d(0, Theme.space2)
        blur: Theme.shadowBlur
        color: Theme.shadow
    }

    ColumnLayout {
        anchors.centerIn: parent
        width: parent.width - Theme.space6 * 2
        spacing: card.compact ? Theme.space1 : Theme.space2

        Image {
            Layout.alignment: Qt.AlignHCenter
            source: Theme.iconUrl("emblem")
            sourceSize.width: card.compact ? Theme.playSize : Theme.emblemSize
            sourceSize.height: card.compact ? Theme.playSize : Theme.emblemSize
        }
        Text {
            Layout.alignment: Qt.AlignHCenter
            text: qsTr("MyMedia")
            color: Theme.primary
            font.family: Theme.fontBrand
            font.pixelSize: Theme.fontSizeXl
            font.weight: Font.DemiBold
        }
        Text {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("A quiet space for video and music")
            wrapMode: Text.WordWrap
            color: Theme.secondary
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeBase
        }
        CinemaButton {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: card.compact ? Theme.space2 : Theme.space3
            Layout.preferredHeight: Theme.actionHeight
            horizontalPadding: Theme.space6
            icon.source: Theme.iconUrl("folder")
            icon.width: Theme.iconSizeBar
            icon.height: Theme.iconSizeBar
            font.pixelSize: Theme.fontSizeBase
            text: qsTr("Open local file")
            light: true
            onClicked: card.openRequested()
        }
        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Theme.space1
            spacing: Theme.space2
            Text {
                text: qsTr("Drop files here or press")
                color: Theme.secondary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeSm
            }
            Rectangle {
                implicitWidth: shortcut.implicitWidth + Theme.space3
                implicitHeight: Theme.space5
                radius: Theme.radiusSm
                color: Theme.ghostActive
                border.color: Theme.line
                Text {
                    id: shortcut
                    anchors.centerIn: parent
                    text: qsTr("Ctrl+O")
                    color: Theme.silver
                    font.family: Theme.fontMono
                    font.pixelSize: Theme.fontSizeSm
                }
            }
        }
    }
}
