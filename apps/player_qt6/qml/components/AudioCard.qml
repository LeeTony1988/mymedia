pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import MyMedia.Player

Rectangle {
    id: card
    required property string title
    required property bool playing
    required property bool hudVisible

    implicitWidth: Theme.audioWidth
    implicitHeight: Theme.audioHeight
    radius: Theme.radiusCard
    color: Theme.surface
    border.width: Theme.hairline
    border.color: Theme.line

    ColumnLayout {
        anchors.centerIn: parent
        width: parent.width - Theme.space6 * 2
        spacing: Theme.space2
        Text {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.preferredHeight: Theme.iconSizeLg
            verticalAlignment: Text.AlignVCenter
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
        Item {
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: Theme.hudSize
            implicitHeight: Theme.hudSize
            Image {
                anchors.centerIn: parent
                visible: !card.hudVisible
                source: Theme.iconUrl("high")
                sourceSize.width: Theme.iconSizeLg
                sourceSize.height: Theme.iconSizeLg
            }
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
