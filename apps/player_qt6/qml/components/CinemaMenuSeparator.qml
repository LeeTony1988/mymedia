pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import MyMedia.Player

MenuSeparator {
    padding: Theme.space1
    horizontalPadding: Theme.space3
    focusPolicy: Qt.NoFocus
    contentItem: Rectangle {
        implicitHeight: Theme.hairline
        color: Theme.line
    }
}
