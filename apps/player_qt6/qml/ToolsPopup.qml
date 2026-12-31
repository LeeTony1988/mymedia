pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Popup {
    id: popup
    objectName: "toolsPopup"
    required property MultiPaneController controller
    required property I18nManager i18n
    signal shortcutsRequested()
    signal fontSettingsRequested()
    signal openStreamRequested()
    signal concurrencyRequested()

    implicitWidth: Theme.toolsWidth
    implicitHeight: column.implicitHeight + popup.topPadding + popup.bottomPadding
    padding: Theme.space1
    focus: true
    modal: true
    dim: false
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onAboutToShow: osd.forceActiveFocus(Qt.PopupFocusReason)
    transformOrigin: Popup.TopRight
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

    contentItem: FocusScope {
        focus: true
        activeFocusOnTab: true
        Keys.onEscapePressed: popup.close()

        ColumnLayout {
            id: column
            anchors.fill: parent
            spacing: 0
            CinemaMenuItem {
                id: osd
                Layout.fillWidth: true
                nextEntry: openStream
                icon.source: Theme.iconUrl("stats")
                text: qsTr("Playback statistics")
                shortcutHint: "O"
                activeState: popup.controller.osdVisible
                onTriggered: popup.controller.osdVisible = !popup.controller.osdVisible
            }
            SegmentBar {
                Layout.fillWidth: true
                Layout.margins: Theme.space1
                labels: popup.controller.layoutLabels
                selectedIndex: popup.controller.layouts.indexOf(popup.controller.layoutCount)
                onChosen: function(index: int): void { popup.controller.layoutCount = popup.controller.layouts[index] }
            }
            CinemaMenuItem {
                id: openStream
                Layout.fillWidth: true
                nextEntry: concurrency
                text: qsTr("Open stream")
                shortcutHint: "Ctrl+U"
                onTriggered: { popup.openStreamRequested(); popup.close() }
            }
            CinemaMenuItem {
                id: concurrency
                objectName: "concurrencyEntry"
                Layout.fillWidth: true
                nextEntry: language
                text: qsTr("Concurrency console")
                shortcutHint: "Ctrl+Shift+M"
                onTriggered: { popup.concurrencyRequested(); popup.close() }
            }
            SegmentBar {
                Layout.fillWidth: true
                Layout.margins: Theme.space1
                labels: [qsTr("Focus only"), qsTr("Mix all")]
                selectedIndex: popup.controller.audioMixMode
                onChosen: function(index: int): void { popup.controller.audioMixMode = index }
            }
            SegmentBar {
                Layout.fillWidth: true
                Layout.margins: Theme.space1
                labels: [qsTr("Protocol"), qsTr("FFmpeg")]
                selectedIndex: popup.controller.streamBackend === popup.controller.protocolKey ? 0 : 1
                disabledIndex: popup.controller.protocolBackendAvailable ? -1 : 0
                onChosen: function(index: int): void {
                    popup.controller.streamBackend = index === 0 ? popup.controller.protocolKey : popup.controller.ffmpegKey
                }
            }
            CinemaMenuItem {
                id: language
                Layout.fillWidth: true
                nextEntry: fonts
                icon.source: Theme.iconUrl("language")
                text: popup.i18n.isChinese ? qsTr("Switch to English") : qsTr("Switch to Chinese")
                onTriggered: popup.i18n.toggleLanguage()
            }
            CinemaMenuItem {
                id: fonts
                objectName: "fontSettingsEntry"
                Layout.fillWidth: true
                nextEntry: shortcuts
                icon.source: Theme.iconUrl("font")
                text: qsTr("Font settings")
                onTriggered: {
                    popup.fontSettingsRequested()
                    popup.close()
                }
            }
            CinemaMenuSeparator { Layout.fillWidth: true }
            CinemaMenuItem {
                id: shortcuts
                Layout.fillWidth: true
                nextEntry: osd
                icon.source: Theme.iconUrl("keyboard")
                text: qsTr("Keyboard shortcuts")
                onTriggered: {
                    popup.shortcutsRequested()
                    popup.close()
                }
            }
        }
    }
}
