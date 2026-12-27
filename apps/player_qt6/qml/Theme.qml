pragma ComponentBehavior: Bound
pragma Singleton

import QtQuick

QtObject {
    id: theme

    readonly property color canvas: "#101011"
    readonly property color surfaceTop: "#222224"
    readonly property color surfaceMid: "#171719"
    readonly property color surface: "#222224"
    readonly property color cardTop: "#303032"
    readonly property color cardBottom: "#212123"
    readonly property color titleOverlay: "#E61D1D1F"
    readonly property color overlay: "#F2232325"
    readonly property color menuOverlay: "#F52B2B2D"
    readonly property color osdOverlay: "#DA161618"
    readonly property color glassTop: "#DD353537"
    readonly property color glassBottom: "#E7212123"
    readonly property color shadow: "#59000000"
    readonly property color control: "#1AFFFFFF"
    readonly property color hover: "#20FFFFFF"
    readonly property color pressed: "#29000000"
    readonly property color ghostActive: "#16FFFFFF"
    readonly property color activeSurface: "#22FFFFFF"
    readonly property color line: "#19FFFFFF"
    readonly property color lineHover: "#32FFFFFF"
    readonly property color focusLine: "#DADADD"
    readonly property color selectionBg: "#5A5A5D"
    readonly property color track: "#40FFFFFF"
    readonly property color primary: "#F7F7F8"
    readonly property color secondary: "#BCBCBF"
    readonly property color muted: "#929295"
    readonly property color silver: "#E6E6E8"
    readonly property color silverPressed: "#CDCDD0"
    readonly property color inkOnLight: "#19191B"
    readonly property color danger: "#805051"
    readonly property color dangerBorder: "#926060"
    readonly property color dangerText: "#F1C3C3"
    readonly property color scrim: "#76080809"
    readonly property color hudTop: "#C43C3C3C"
    readonly property color hudBackground: "#C2171719"
    readonly property color hudBorder: "#58FFFFFF"
    readonly property color transparent: "transparent"

    readonly property int space1: 4
    readonly property int space2: 8
    readonly property int space3: 12
    readonly property int space4: 16
    readonly property int space5: 20
    readonly property int space6: 24
    readonly property int hairline: 1
    readonly property int focusBorderWidth: 2
    readonly property int dotSize: 3
    readonly property int ellipsisDots: 3
    readonly property int titleBarHeight: 38
    readonly property int titleButtonSize: 28
    readonly property int controlBarHeight: 96
    readonly property int controlBarWidth: 800
    readonly property int controlBarLift: 12
    readonly property int controlBarGap: 20
    readonly property int controlBarRadius: 28
    readonly property int glassDownsample: 4
    readonly property int glassBlurMax: 16
    readonly property int shadowBlur: 24
    readonly property int drawerWidth: 336
    readonly property int controlHeight: 32
    readonly property int playSize: 44
    readonly property int actionHeight: 40
    readonly property int iconSizeSm: 14
    readonly property int iconSizeMd: 16
    readonly property int iconSizeBar: 20
    readonly property int iconSizePlay: 24
    readonly property int iconSizeLg: 36
    readonly property int emblemSize: 64
    readonly property int resizeEdgeWidth: 6
    readonly property int resizeCornerSize: 10
    readonly property int minimumWindowWidth: 640
    readonly property int minimumWindowHeight: 400
    readonly property int welcomeWidth: 392
    readonly property int welcomeHeight: 272
    readonly property int welcomeCompactHeight: 212
    readonly property int audioWidth: 360
    readonly property int audioHeight: 192
    readonly property int audioIconSize: 52
    readonly property int loadingWidth: 320
    readonly property int loadingBarWidth: 168
    readonly property int loadingBarShortWidth: 104
    readonly property int menuWidth: 248
    readonly property int menuRowHeight: 32
    readonly property int playlistRowHeight: 40
    readonly property int playlistCache: 400
    readonly property int volumeWidth: 88
    readonly property int osdWidth: 336
    readonly property int osdHeight: 460
    readonly property real osdLineSpacing: 1.4
    readonly property int hudSize: 80
    readonly property int sliderTrack: 4
    readonly property real sliderRestScale: 0.75
    readonly property int sliderHandle: 12
    readonly property int timeWidth: 44

    readonly property int radiusSm: 4
    readonly property int radiusMd: 6
    readonly property int radiusLg: 8
    readonly property int radiusXl: 12
    readonly property int radiusCard: 20
    readonly property int fontSizeXs: 10
    readonly property int fontSizeSm: 11
    readonly property int fontSizeMd: 12
    readonly property int fontSizeBase: 13
    readonly property int fontSizeLg: 16
    readonly property int fontSizeXl: 24
    readonly property string fontUi: "Microsoft YaHei UI"
    readonly property string fontBrand: "Segoe UI"
    readonly property string fontMono: "Cascadia Mono"

    readonly property real hiddenOpacity: 0
    readonly property real fullOpacity: 1
    readonly property real popupStartScale: 0.97
    readonly property real buttonPressedScale: 0.95
    readonly property real buttonHoverScale: 1.04
    readonly property int animFastMs: 120
    readonly property int animNormalMs: 220
    readonly property int animSlowMs: 360
    readonly property int breathingMs: 780
    readonly property int hideControlsDelayMs: 2500
    readonly property real hudStartScale: 0.78
    readonly property real hudEndScale: 1.28
    readonly property real rippleScale: 1.62
    readonly property real rippleOpacity: 0.64
    readonly property real subduedOpacity: 0.75
    readonly property real dimOpacity: 0.4
    readonly property real gradientMidpoint: 0.52
    readonly property list<real> spectrumLevels: [0.25, 0.55, 0.4, 0.65, 0.3, 0.5, 0.2, 0.45, 0.35]
    readonly property int spectrumDelayMs: 35
    readonly property int seekStepSec: 5
    readonly property real volumeStep: 0.05
    readonly property real lowVolume: 0.5
    readonly property int stopAtEnd: 0
    readonly property int loopPlaylist: 1
    readonly property int loopSingle: 2
    readonly property int clockBase: 60
    readonly property int digitPair: 2

    function iconUrl(name: string): url {
        return Qt.resolvedUrl("../resources/imgs/" + name + ".svg")
    }

    function formatTime(seconds: real): string {
        const total = isFinite(seconds) ? Math.max(0, Math.floor(seconds)) : 0
        const minutes = Math.floor(total / theme.clockBase)
        const hours = Math.floor(minutes / theme.clockBase)
        const mm = String(minutes % theme.clockBase).padStart(theme.digitPair, "0")
        const ss = String(total % theme.clockBase).padStart(theme.digitPair, "0")
        return (hours > 0 ? hours + ":" : "") + mm + ":" + ss
    }

    function loopLabel(mode: int): string {
        if (mode === theme.loopSingle)
            return qsTr("Repeat one")
        if (mode === theme.loopPlaylist)
            return qsTr("Repeat playlist")
        return qsTr("Stop at end")
    }
}
