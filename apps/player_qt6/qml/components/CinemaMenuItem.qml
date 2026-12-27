pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

MenuItem {
    id: entry

    required property Item nextEntry
    property string glyph: ""
    property string shortcutHint: ""
    property bool activeState: false

    activeFocusOnTab: true
    Accessible.name: entry.text
    Accessible.description: entry.shortcutHint
    Accessible.checked: entry.activeState
    // Qt supplies the reciprocal Backtab and Up links, including disabled-item skipping.
    KeyNavigation.priority: KeyNavigation.BeforeItem
    KeyNavigation.tab: entry.nextEntry
    KeyNavigation.down: entry.nextEntry
    hoverEnabled: true
    onHoveredChanged: {
        if (entry.hovered && entry.enabled)
            entry.forceActiveFocus(Qt.MouseFocusReason)
    }
    implicitWidth: Theme.menuWidth - Theme.space2
    implicitHeight: Theme.menuRowHeight
    padding: Theme.space1
    horizontalPadding: Theme.space3
    indicator: null
    arrow: null
    background: Rectangle {
        radius: Theme.radiusLg
        color: entry.down ? Theme.pressed : Theme.hover
        border.width: Theme.hairline
        border.color: entry.visualFocus ? Theme.lineHover : Theme.transparent
        opacity: entry.enabled && (entry.hovered || entry.down || entry.highlighted || entry.visualFocus)
                 ? Theme.fullOpacity : Theme.hiddenOpacity
        Behavior on opacity {
            NumberAnimation { duration: Theme.animFastMs; easing.type: Easing.OutCubic }
        }
    }
    contentItem: RowLayout {
        spacing: Theme.space2
        opacity: entry.enabled ? Theme.fullOpacity : Theme.dimOpacity
        Image {
            visible: entry.glyph.length === 0
            source: entry.icon.source
            sourceSize.width: Theme.iconSizeMd
            sourceSize.height: Theme.iconSizeMd
        }
        Text {
            visible: entry.glyph.length > 0
            Layout.preferredWidth: Theme.iconSizeMd
            horizontalAlignment: Text.AlignHCenter
            text: entry.glyph
            color: Theme.secondary
            font.pixelSize: Theme.iconSizeMd
        }
        Text {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: entry.text
            textFormat: Text.PlainText
            color: Theme.primary
            font.family: Theme.fontUi
            font.pixelSize: Theme.fontSizeBase
            font.weight: entry.activeState ? Font.DemiBold : Font.Normal
            font.features: ({ "tnum": 1 })
            elide: Text.ElideRight
        }
        Text {
            visible: entry.activeState
            text: "\u2713"
            color: Theme.silver
            font.pixelSize: Theme.fontSizeSm
            font.bold: true
        }
        Text {
            visible: entry.shortcutHint.length > 0
            text: entry.shortcutHint
            color: Theme.secondary
            font.family: Theme.fontMono
            font.pixelSize: Theme.fontSizeSm
            font.features: ({ "tnum": 1 })
        }
    }
}
