pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: popup
    implicitWidth: Theme.welcomeWidth
    implicitHeight: column.implicitHeight + popup.topPadding + popup.bottomPadding
    padding: Theme.space1
    focus: true
    modal: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onOpened: closeButton.forceActiveFocus(Qt.TabFocusReason)
    Overlay.modal: Rectangle { color: Theme.scrim }
    enter: Transition {
        NumberAnimation {
            property: "opacity"
            from: Theme.hiddenOpacity
            to: Theme.fullOpacity
            duration: Theme.animFastMs
            easing.type: Easing.OutCubic
        }
        NumberAnimation {
            property: "scale"
            from: Theme.popupStartScale
            to: 1
            duration: Theme.animNormalMs
            easing.type: Easing.OutCubic
        }
    }
    background: Rectangle {
        color: Theme.menuOverlay
        radius: Theme.radiusXl
        border.width: Theme.hairline
        border.color: Theme.lineHover
    }

    component ShortcutRow: RowLayout {
        id: row
        required property string description
        required property string keys

        Layout.fillWidth: true
        Layout.leftMargin: Theme.space3
        Layout.rightMargin: Theme.space3
        Layout.preferredHeight: Theme.shortcutHeight
        spacing: Theme.space3
        Text {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: row.description
            color: Theme.primary
            elide: Text.ElideRight
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeBase
            font.features: ({ "tnum": 1 })
        }
        Rectangle {
            implicitWidth: Math.max(Theme.space6, keyLabel.implicitWidth + Theme.space4)
            implicitHeight: Theme.space6
            radius: Theme.radiusLg
            color: Theme.control
            border.width: Theme.hairline
            border.color: Theme.lineHover
            Text {
                id: keyLabel
                anchors.centerIn: parent
                text: row.keys
                color: Theme.silver
                font.family: Theme.fontMono
                font.pixelSize: Theme.fontSizeMd
                font.features: ({ "tnum": 1 })
            }
        }
    }

    contentItem: FocusScope {
        focus: true
        activeFocusOnTab: true
        Keys.onEscapePressed: popup.close()
        ColumnLayout {
            id: column
            anchors.fill: parent
            spacing: 0
            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: Theme.space3
                Layout.topMargin: Theme.space1
                Layout.rightMargin: Theme.space1
                spacing: Theme.space2
                Image {
                    source: Theme.iconUrl("keyboard")
                    sourceSize.width: Theme.iconSizeMd
                    sourceSize.height: Theme.iconSizeMd
                }
                Text {
                    Layout.fillWidth: true
                    text: qsTr("Keyboard shortcuts")
                    elide: Text.ElideRight
                    color: Theme.primary
                    font.family: Theme.fontUi
                    font.pixelSize: Theme.fontSizeLg
                    font.weight: Font.DemiBold
                }
                CinemaButton {
                    id: closeButton
                    KeyNavigation.priority: KeyNavigation.BeforeItem
                    KeyNavigation.tab: closeButton
                    KeyNavigation.backtab: closeButton
                    icon.source: Theme.iconUrl("close")
                    tooltipText: qsTr("Close")
                    onClicked: popup.close()
                }
            }
            CinemaMenuSeparator { Layout.fillWidth: true }
            ShortcutRow { description: qsTr("Open local file"); keys: "Ctrl+O" }
            ShortcutRow { description: qsTr("Open stream"); keys: "Ctrl+U" }
            ShortcutRow { description: qsTr("Concurrency console"); keys: "Ctrl+Shift+M" }
            ShortcutRow { description: qsTr("Switch layout"); keys: "Alt+1..6" }
            ShortcutRow { description: qsTr("Play / Pause"); keys: qsTr("Space") }
            ShortcutRow {
                description: qsTr("Seek backward / forward %1 s").arg(Theme.seekStepSec)
                keys: "\u2190 / \u2192"
            }
            ShortcutRow { description: qsTr("Volume up / down"); keys: "\u2191 / \u2193" }
            ShortcutRow { description: qsTr("Mute / Unmute"); keys: "M" }
            ShortcutRow { description: qsTr("Toggle full screen"); keys: "F" }
            ShortcutRow { description: qsTr("Replay"); keys: "R" }
            ShortcutRow { description: qsTr("Playback statistics"); keys: "O" }
            ShortcutRow {
                Layout.bottomMargin: Theme.space2
                description: qsTr("Close panel / Restore pane / Exit full screen")
                keys: "Esc"
            }
        }
    }
}
