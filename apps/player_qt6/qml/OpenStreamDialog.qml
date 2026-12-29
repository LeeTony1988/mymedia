pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: dialog
    required property MultiPaneController controller
    width: Theme.dialogWidth
    implicitHeight: body.implicitHeight + dialog.verticalPadding * 2
    padding: Theme.space4
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    Overlay.modal: Rectangle { color: Theme.scrim }
    onOpened: input.focusInput()

    function submit(fill: bool): void {
        if (!input.valid)
            return
        const accepted = fill ? dialog.controller.fillCurrentGrid(input.address) > 0
                              : dialog.controller.openFocused(input.address)
        if (accepted)
            dialog.close()
    }

    background: Rectangle {
        color: Theme.surface
        border.color: Theme.lineHover
        border.width: Theme.hairline
        radius: Theme.radiusCard
    }
    contentItem: ColumnLayout {
        id: body
        spacing: Theme.space3
        RowLayout {
            Layout.fillWidth: true
            Text {
                Layout.fillWidth: true
                text: qsTr("Open stream")
                color: Theme.primary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeLg
            }
            Text {
                text: qsTr("Backend: %1").arg(dialog.controller.streamBackend === dialog.controller.protocolKey ? qsTr("Protocol") : qsTr("FFmpeg"))
                color: Theme.secondary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeMd
            }
            CinemaButton {
                icon.source: Theme.iconUrl("close")
                tooltipText: qsTr("Close")
                onClicked: dialog.close()
            }
        }
        StreamInput {
            id: input
            Layout.fillWidth: true
            controller: dialog.controller
            hint: qsTr("rtmp://, rtsp:// or http:// URL")
            onSubmitted: dialog.submit(false)
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.space2
            CinemaButton {
                Layout.fillWidth: true
                enabled: input.valid
                light: true
                text: qsTr("Open focused pane")
                onClicked: dialog.submit(false)
            }
            CinemaButton {
                Layout.fillWidth: true
                enabled: input.valid
                text: qsTr("Fill current grid")
                onClicked: dialog.submit(true)
            }
        }
    }
}
