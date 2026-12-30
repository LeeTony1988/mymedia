pragma ComponentBehavior: Bound
import QtQuick
import MyMedia.Player

Row {
    id: row
    required property list<string> labels
    required property int selectedIndex
    property int disabledIndex: -1
    signal chosen(int index)
    spacing: Theme.space1
    Repeater {
        model: row.labels
        delegate: CinemaButton {
            id: option
            objectName: "segment_" + option.index
            required property int index
            required property string modelData
            width: (row.width - row.spacing * (row.labels.length - 1)) / row.labels.length
            height: Theme.compactActionSize
            horizontalPadding: Theme.space1
            cornerRadius: Theme.pillRadius
            text: option.modelData
            light: option.index === row.selectedIndex
            enabled: option.index !== row.disabledIndex
            onClicked: row.chosen(option.index)
        }
    }
}
