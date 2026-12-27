pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import MyMedia.Player

Item {
    id: handles
    readonly property Window hostWindow: handles.Window.window as Window
    visible: handles.hostWindow !== null && handles.hostWindow.visibility === Window.Windowed

    component Handle: Item {
        id: handle
        required property int edges
        required property int cursor
        readonly property bool horizontalEdge: (handle.edges & (Qt.TopEdge | Qt.BottomEdge)) !== 0
        readonly property bool verticalEdge: (handle.edges & (Qt.LeftEdge | Qt.RightEdge)) !== 0
        readonly property bool corner: handle.horizontalEdge && handle.verticalEdge

        width: handle.corner ? Theme.resizeCornerSize : handle.verticalEdge
               ? Theme.resizeEdgeWidth : handles.width - Theme.resizeCornerSize * 2
        height: handle.corner ? Theme.resizeCornerSize : handle.horizontalEdge
                ? Theme.resizeEdgeWidth : handles.height - Theme.resizeCornerSize * 2
        x: !handle.verticalEdge ? Theme.resizeCornerSize
           : handle.edges & Qt.LeftEdge ? 0 : handles.width - width
        y: !handle.horizontalEdge ? Theme.resizeCornerSize
           : handle.edges & Qt.TopEdge ? 0 : handles.height - height

        HoverHandler { cursorShape: handle.cursor }
        DragHandler {
            id: drag
            target: null
            dragThreshold: 0
            cursorShape: handle.cursor
            onActiveChanged: {
                if (drag.active && handles.hostWindow !== null)
                    handles.hostWindow.startSystemResize(handle.edges)
            }
        }
    }

    Handle { edges: Qt.TopEdge; cursor: Qt.SizeVerCursor }
    Handle { edges: Qt.BottomEdge; cursor: Qt.SizeVerCursor }
    Handle { edges: Qt.LeftEdge; cursor: Qt.SizeHorCursor }
    Handle { edges: Qt.RightEdge; cursor: Qt.SizeHorCursor }
    Handle { edges: Qt.TopEdge | Qt.LeftEdge; cursor: Qt.SizeFDiagCursor }
    Handle { edges: Qt.BottomEdge | Qt.RightEdge; cursor: Qt.SizeFDiagCursor }
    Handle { edges: Qt.TopEdge | Qt.RightEdge; cursor: Qt.SizeBDiagCursor }
    Handle { edges: Qt.BottomEdge | Qt.LeftEdge; cursor: Qt.SizeBDiagCursor }
}
