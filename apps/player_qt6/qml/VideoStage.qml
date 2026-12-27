pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import MyMedia.Player

Item {
    id: stage
    required property PlayerController controller
    required property bool drawerOpen
    signal openRequested()
    signal fullscreenRequested()
    signal contextMenuRequested(real x, real y)
    signal pointerMoved()
    signal stageTapped()

    readonly property real drawerInset: stage.drawerOpen ? Theme.drawerWidth + Theme.space3 : 0
    readonly property bool presenting: stage.controller.hasMedia && !stage.controller.opening
                                       && !stage.controller.hasError
                                       && (stage.controller.stateName === "Playing"
                                           || stage.controller.stateName === "Paused"
                                           || stage.controller.stateName === "EndOfFile")

    Component.onCompleted: stage.controller.attachVideoItem(videoItem)
    Component.onDestruction: stage.controller.detachVideoItem(videoItem)
    VideoItem {
        id: videoItem
        objectName: "videoItem"
        anchors.fill: parent
        visible: stage.presenting && stage.controller.hasVideo
    }

    Rectangle {
        anchors.fill: parent
        visible: !stage.presenting || (!stage.controller.hasVideo && stage.controller.hasAudio)
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.surfaceTop }
            GradientStop { position: Theme.gradientMidpoint; color: Theme.surfaceMid }
            GradientStop { position: 1; color: Theme.canvas }
        }
    }

    // The video fills the stage. Only the cards reserve room for the controls.
    Item {
        id: cardArea
        readonly property real maxCardWidth: cardArea.width - Theme.space6
        readonly property bool besideStats: osd.visible && osd.summary.length > 0 && !stage.drawerOpen
                                            && !videoItem.visible
                                            && stage.width < Theme.welcomeWidth + (osd.width + Theme.space6) * 2
                                            && cardArea.height < Theme.welcomeHeight + (osd.height + Theme.space6) * 2
        anchors.fill: parent
        anchors.bottomMargin: Theme.controlBarHeight + Theme.controlBarGap
        anchors.rightMargin: cardArea.besideStats ? osd.width + Theme.space3 : stage.drawerInset
    }

    AudioCard {
        anchors.centerIn: cardArea
        width: Math.min(Theme.audioWidth, cardArea.maxCardWidth)
        visible: stage.presenting && !stage.controller.hasVideo && stage.controller.hasAudio
        title: stage.controller.title
        playing: stage.controller.playing
    }

    Item {
        anchors.fill: parent
        TapHandler {
            acceptedButtons: Qt.LeftButton
            exclusiveSignals: TapHandler.SingleTap | TapHandler.DoubleTap
            onSingleTapped: {
                stage.forceActiveFocus()
                if (stage.presenting && !stage.drawerOpen)
                    stage.controller.togglePlayPause()
                stage.stageTapped()
            }
            onDoubleTapped: {
                stage.forceActiveFocus()
                stage.stageTapped()
                stage.fullscreenRequested()
            }
        }
        TapHandler {
            id: contextTap
            acceptedButtons: Qt.RightButton
            onTapped: {
                stage.contextMenuRequested(contextTap.point.position.x, contextTap.point.position.y)
            }
        }
        WheelHandler {
            target: null
            onWheel: function(event: WheelEvent): void {
                const delta = event.angleDelta.y || event.pixelDelta.y
                if (delta !== 0)
                    stage.controller.adjustVolume(Math.sign(delta) * Theme.volumeStep)
            }
        }
    }
    HoverHandler { onPointChanged: stage.pointerMoved() }
    DropArea {
        id: dropZone
        anchors.fill: parent
        Rectangle {
            anchors.fill: parent
            anchors.margins: Theme.space3
            radius: Theme.radiusCard
            color: Theme.ghostActive
            border.color: Theme.silver
            opacity: dropZone.containsDrag ? Theme.fullOpacity : Theme.hiddenOpacity
            Behavior on opacity { NumberAnimation { duration: Theme.animFastMs } }
        }
        onDropped: function(drop: DragEvent): void {
            if (drop.hasUrls && drop.urls.length > 0) {
                stage.controller.openFiles(drop.urls)
                drop.acceptProposedAction()
            }
        }
    }

    WelcomeCard {
        anchors.centerIn: cardArea
        width: Math.min(Theme.welcomeWidth, cardArea.maxCardWidth)
        height: cardArea.height < Theme.welcomeHeight + Theme.space6 ? Theme.welcomeCompactHeight : Theme.welcomeHeight
        visible: !stage.presenting && !stage.controller.opening && !stage.controller.hasError
        onOpenRequested: stage.openRequested()
    }

    Rectangle {
        anchors.fill: parent
        visible: stage.controller.opening
        color: Theme.scrim
    }
    Rectangle {
        anchors.centerIn: cardArea
        width: Math.min(Theme.loadingWidth, cardArea.maxCardWidth)
        height: loadingContent.implicitHeight + Theme.space4 * 2
        radius: Theme.radiusCard
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.cardTop }
            GradientStop { position: 1; color: Theme.cardBottom }
        }
        visible: stage.controller.opening
        border.color: Theme.lineHover

        ColumnLayout {
            id: loadingContent
            anchors.centerIn: parent
            width: parent.width - Theme.space4 * 2
            spacing: Theme.space3
            Column {
                Layout.alignment: Qt.AlignHCenter
                spacing: Theme.space2
                Rectangle {
                    width: Theme.loadingBarWidth
                    height: Theme.space3
                    color: Theme.lineHover
                    radius: Theme.radiusMd
                }
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: Theme.loadingBarShortWidth
                    height: Theme.space2
                    color: Theme.hover
                    radius: Theme.radiusSm
                }
                SequentialAnimation on opacity {
                    running: stage.controller.opening
                    loops: Animation.Infinite
                    NumberAnimation {
                        to: Theme.dimOpacity
                        duration: Theme.breathingMs
                        easing.type: Easing.InOutSine
                    }
                    NumberAnimation {
                        to: Theme.fullOpacity
                        duration: Theme.breathingMs
                        easing.type: Easing.InOutSine
                    }
                }
            }
            Text {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: stage.controller.title
                font.features: ({ "tnum": 1 })
                textFormat: Text.PlainText
                elide: Text.ElideMiddle
                color: Theme.primary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeLg
                font.weight: Font.DemiBold
            }
            Text {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Opening media...")
                color: Theme.secondary
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeMd
            }
            CinemaButton {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Cancel")
                onClicked: stage.controller.stop()
            }
        }
    }

    Rectangle {
        id: errorCard
        anchors.centerIn: cardArea
        visible: stage.controller.hasError && !stage.controller.opening
        width: Math.min(Theme.welcomeWidth, cardArea.maxCardWidth)
        height: Math.min(cardArea.height - Theme.space6,
                         errorTitle.implicitHeight + errorText.implicitHeight + errorActions.implicitHeight
                         + Theme.space4 * 2 + Theme.space6 * 2)
        radius: Theme.radiusCard
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.cardTop }
            GradientStop { position: 1; color: Theme.cardBottom }
        }
        border.color: Theme.dangerBorder

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: Theme.space6
            anchors.leftMargin: Theme.space3
            anchors.rightMargin: Theme.space3
            spacing: Theme.space4

            Text {
                id: errorTitle
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Unable to play media")
                color: Theme.dangerText
                font.family: Theme.fontUi
                font.pixelSize: Theme.fontSizeLg
                font.weight: Font.DemiBold
            }
            Flickable {
                id: errorView
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: errorView.width
                contentHeight: errorText.implicitHeight
                boundsBehavior: Flickable.StopAtBounds
                clip: errorView.contentHeight > errorView.height
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                Text {
                    id: errorText
                    x: Theme.space2
                    width: errorView.width - Theme.space4
                    text: stage.controller.errorMessage
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.features: ({ "tnum": 1 })
                    horizontalAlignment: Text.AlignHCenter
                    color: Theme.secondary
                    font.family: Theme.fontUi
                    font.pixelSize: Theme.fontSizeBase
                }
            }
            RowLayout {
                id: errorActions
                Layout.alignment: Qt.AlignHCenter
                spacing: Theme.space2
                CinemaButton {
                    horizontalPadding: Theme.space6
                    text: qsTr("Retry")
                    light: true
                    onClicked: stage.controller.retryOpen()
                }
                CinemaButton {
                    cornerRadius: height / 2
                    text: qsTr("Open another file")
                    icon.source: Theme.iconUrl("folder")
                    onClicked: stage.openRequested()
                }
            }
        }
    }

    PauseHudBadge {
        anchors.horizontalCenter: cardArea.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        stateName: stage.presenting ? stage.controller.stateName : ""
    }

    OsdPanel {
        id: osd
        objectName: "osdPanel"
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Theme.space3
        anchors.rightMargin: stage.drawerInset + Theme.space3
        width: Math.min(implicitWidth, stage.width / 2, stage.width - stage.drawerInset - Theme.space6)
        height: Math.min(implicitHeight, cardArea.height - Theme.space6)
        visible: stage.controller.osdVisible
        summary: stage.controller.osdSummary
    }
}
