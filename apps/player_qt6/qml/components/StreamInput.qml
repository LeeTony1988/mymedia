pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

Column {
    id: editor
    required property MultiPaneController controller
    required property string hint
    property int selectedIndex: -1
    readonly property string address: field.text.trim()
    function openStream(fill: bool): bool {
        if (selectedIndex >= 0)
            return controller.openRecent(selectedIndex, fill)
        return fill ? controller.fillCurrentGrid(address) > 0 : controller.openFocused(address)
    }
    Connections {
        target: editor.controller
        function onRecentUrlsChanged(): void {
            if (editor.selectedIndex >= 0) {
                editor.selectedIndex = -1
                field.clear()
            }
        }
    }
    readonly property bool valid: editor.address.length > 0
    signal submitted()
    spacing: Theme.space2

    function focusInput(): void {
        field.forceActiveFocus(Qt.PopupFocusReason)
    }

    CinemaTextField {
        id: field
        objectName: "streamUrlField"
        width: editor.width
        placeholderText: editor.hint
        onTextEdited: editor.selectedIndex = -1
        onAccepted: {
            if (editor.valid)
                editor.submitted()
        }
    }
    ListView {
        id: history
        visible: history.count > 0
        clip: true
        width: editor.width
        height: Theme.urlChipHeight + Theme.space1
        orientation: ListView.Horizontal
        model: editor.controller.recentUrls
        spacing: Theme.space1
        ScrollBar.horizontal: ScrollBar { policy: ScrollBar.AsNeeded }
        delegate: CinemaButton {
            id: recent
            required property int index
            required property string modelData
            width: Theme.urlChipWidth
            height: Theme.urlChipHeight
            cornerRadius: Theme.pillRadius
            horizontalPadding: Theme.space2
            text: recent.modelData
            tooltipText: recent.text
            contentItem: Text {
                font: recent.font
                color: recent.foreground
                text: recent.text
                textFormat: Text.PlainText
                elide: Text.ElideMiddle
                verticalAlignment: Text.AlignVCenter
            }
            onClicked: {
                field.text = recent.text
                editor.selectedIndex = recent.index
                editor.focusInput()
                field.selectAll()
            }
        }
    }
}
