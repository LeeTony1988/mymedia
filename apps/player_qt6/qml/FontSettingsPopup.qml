pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: popup
    objectName: "fontSettingsPopup"
    required property MultiPaneController controller
    property string selectedFamily: popup.controller.fontFamily
    readonly property string query: search.text.trim().toLowerCase()
    readonly property list<string> installedFonts: SystemFonts.families
    readonly property list<string> results: popup.installedFonts.filter(
        family => family.toLowerCase().includes(popup.query))

    implicitWidth: Theme.welcomeWidth
    implicitHeight: Theme.fontSettingsHeight
    padding: Theme.space4
    focus: true
    modal: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    Overlay.modal: Rectangle { color: Theme.scrim }
    onOpened: {
        search.forceActiveFocus()
        list.positionViewAtIndex(list.currentIndex, ListView.Contain)
    }
    background: Rectangle {
        radius: Theme.radiusCard
        color: Theme.surface
        border.color: Theme.lineHover
    }
    contentItem: ColumnLayout {
        spacing: Theme.space2
        RowLayout {
            Layout.fillWidth: true
            Text {
                Layout.fillWidth: true
                text: qsTr("Font settings")
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeLg
                font.weight: Font.DemiBold
                color: Theme.primary
            }
            CinemaButton {
                text: qsTr("System default")
                ghost: true
                activeHighlight: !popup.selectedFamily
                onClicked: {
                    search.clear()
                    popup.selectedFamily = ""
                    list.positionViewAtBeginning()
                }
            }
        }
        CinemaTextField {
            id: search
            objectName: "fontSearch"
            Layout.fillWidth: true
            placeholderText: qsTr("Search installed fonts")
            onTextChanged: list.positionViewAtBeginning()
            onAccepted: {
                if (popup.results.length > 0)
                    popup.selectedFamily = popup.results[0]
            }
            KeyNavigation.down: list
        }
        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            model: popup.results
            clip: true
            activeFocusOnTab: true
            boundsBehavior: Flickable.StopAtBounds
            currentIndex: Math.max(0, popup.results.indexOf(popup.selectedFamily))
            ScrollBar.vertical: ScrollBar {
                policy: ScrollBar.AsNeeded
                padding: 0
                background: null
                contentItem: Rectangle {
                    implicitWidth: Theme.space1
                    radius: width / 2
                    color: Theme.secondary
                }
            }
            Keys.onReturnPressed: {
                if (list.currentItem)
                    popup.selectedFamily = popup.results[list.currentIndex]
            }
            delegate: ItemDelegate {
                id: row
                required property string modelData
                readonly property bool selected: row.modelData === popup.selectedFamily
                width: list.width - Theme.space3
                height: Theme.menuRowHeight
                focusPolicy: Qt.NoFocus
                hoverEnabled: true
                horizontalPadding: Theme.space3
                Accessible.name: row.modelData
                Accessible.selected: row.selected
                onClicked: popup.selectedFamily = row.modelData
                background: Rectangle {
                    radius: Theme.radiusMd
                    color: row.selected ? Theme.activeSurface : row.hovered ? Theme.control : Theme.transparent
                    border.color: list.activeFocus && row.ListView.isCurrentItem ? Theme.focusLine : Theme.transparent
                }
                contentItem: RowLayout {
                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: row.modelData
                        textFormat: Text.PlainText
                        font.family: Theme.fontUi
                        font.pixelSize: Theme.fontSizeBase
                        color: Theme.silver
                        elide: Text.ElideRight
                    }
                    Image {
                        visible: row.selected
                        source: Theme.iconUrl("check")
                        sourceSize.width: Theme.iconSizeMd
                        sourceSize.height: Theme.iconSizeMd
                    }
                }
            }
            Text {
                anchors.centerIn: parent
                visible: !list.count
                text: qsTr("No matching fonts")
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeBase
                color: Theme.secondary
            }
        }
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: Theme.space6 * 2
            radius: Theme.radiusLg
            color: Theme.canvas
            Text {
                anchors.fill: parent
                anchors.margins: Theme.space2
                verticalAlignment: Text.AlignVCenter
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("Now playing   MyMedia   01:23 / 45:06")
                font.family: popup.selectedFamily || SystemFonts.uiFamily
                font.pixelSize: Theme.fontSizeLg
                color: Theme.primary
                elide: Text.ElideRight
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.space2
            Text {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: popup.selectedFamily || qsTr("System default")
                textFormat: Text.PlainText
                color: Theme.secondary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeMd
                elide: Text.ElideRight
            }
            CinemaButton {
                text: qsTr("Cancel")
                onClicked: popup.close()
            }
            CinemaButton {
                objectName: "applyFont"
                light: true
                text: qsTr("Apply")
                onClicked: {
                    popup.controller.fontFamily = popup.selectedFamily
                    popup.close()
                }
            }
        }
    }
}
