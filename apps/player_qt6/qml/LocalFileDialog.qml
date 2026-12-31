pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Dialogs
import MyMedia.Player

FileDialog {
    id: files
    objectName: "localFileDialog"
    required property MultiPaneController controller

    enum Destination { FromPane, FillGrid, Playlist }
    property int destination: LocalFileDialog.FromPane
    property int startPane: 0
    property bool openPending: false

    title: qsTr("Open media files")
    fileMode: files.destination === LocalFileDialog.FillGrid ? FileDialog.OpenFile : FileDialog.OpenFiles
    nameFilters: [
        qsTr("Media files (*.mp4 *.mkv *.mov *.avi *.flv *.ts *.webm *.m4v *.mpg *.mpeg *.m3u8 *.mp3 *.m4a *.flac *.wav *.ogg *.aac *.opus *.wma)"),
        qsTr("All files (*)")
    ]

    function choose(target: int): void {
        if (files.visible || files.openPending)
            return
        files.destination = target
        files.startPane = files.controller.focusPane
        files.openPending = true
        // Let the originating popup close and release its input grab first.
        Qt.callLater(files.openScheduled)
    }

    function openScheduled(): void {
        if (!files.openPending)
            return
        try {
            files.open()
        } finally {
            files.openPending = false
        }
    }

    function openFromPane(index: int, urls: list<url>): bool {
        return files.controller.openFilesFromPane(index, urls)
    }

    function addPaths(paths: list<string>): void {
        files.controller.playlistModel.addFiles(paths)
    }

    onAccepted: {
        if (files.destination === LocalFileDialog.FillGrid) {
            files.controller.fillCurrentGridWithUrls(files.selectedFiles)
        } else if (files.destination === LocalFileDialog.Playlist) {
            const paths = []
            for (const url of files.selectedFiles)
                paths.push(url.toString())
            files.addPaths(paths)
        } else {
            files.openFromPane(files.startPane, files.selectedFiles)
        }
    }
}
