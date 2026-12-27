pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import MyMedia.Player

Rectangle {
    id: card
    required property string title
    required property bool playing

    implicitWidth: Theme.audioWidth
    implicitHeight: Theme.audioHeight
    radius: Theme.radiusCard
    gradient: Gradient {
        GradientStop { position: 0; color: Theme.cardTop }
        GradientStop { position: 1; color: Theme.cardBottom }
    }
    border.width: Theme.hairline
    border.color: Theme.lineHover

    ColumnLayout {
        anchors.centerIn: parent
        width: parent.width - Theme.space6 * 2
        spacing: Theme.space4
        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: Theme.audioIconSize
            implicitHeight: Theme.audioIconSize
            radius: width / 2
            color: Theme.ghostActive
            border.width: Theme.hairline
            border.color: Theme.lineHover

            Image {
                anchors.centerIn: parent
                source: Theme.iconUrl("high")
                sourceSize.width: Theme.space6
                sourceSize.height: Theme.space6
            }
        }
        Text {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: card.title
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideMiddle
            color: Theme.primary
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeLg
            font.weight: Font.Medium
            font.features: ({ "tnum": 1 })
        }
        Row {
            Layout.alignment: Qt.AlignHCenter
            spacing: Theme.space1

            Repeater {
                model: Theme.spectrumLevels
                delegate: Rectangle {
                    id: bar
                    required property int index
                    required property real modelData
                    readonly property int beatMs: Theme.animSlowMs + bar.index * Theme.spectrumDelayMs

                    width: Theme.space1
                    height: Theme.iconSizeLg
                    radius: width / 2
                    color: Theme.silver
                    transform: Scale {
                        origin.y: bar.height / 2
                        yScale: bar.modelData
                        SequentialAnimation on yScale {
                            running: card.visible && card.playing
                            loops: Animation.Infinite
                            NumberAnimation {
                                to: 1
                                duration: bar.beatMs
                                easing.type: Easing.InOutSine
                            }
                            NumberAnimation {
                                to: bar.modelData
                                duration: bar.beatMs
                                easing.type: Easing.InOutSine
                            }
                        }
                    }
                }
            }
        }
    }
}
