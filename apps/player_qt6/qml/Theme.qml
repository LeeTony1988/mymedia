pragma ComponentBehavior: Bound
pragma Singleton

import QtQuick
import MyMedia.Player

QtObject {
    id: theme

    readonly property color canvas: "#111113"
    readonly property color surfaceTop: "#18181C"
    readonly property color surfaceMid: "#141417"
    readonly property color surface: "#1A1A1E"
    readonly property color menuOverlay: "#222227"
    readonly property color osdOverlay: "#DA161618"
    readonly property color control: "#222227"
    readonly property color hover: "#2A2A30"
    readonly property color pressed: "#161619"
    readonly property color ghostActive: "#10FFFFFF"
    readonly property color activeSurface: "#29292E"
    readonly property color line: "#27272A"
    readonly property color lineHover: "#3F3F46"
    readonly property color focusLine: "#DADADD"
    readonly property color selectionBg: "#5A5A5D"
    readonly property color track: line
    readonly property color primary: "#F4F4F5"
    readonly property color secondary: "#A1A1AA"
    readonly property color muted: "#71717A"
    readonly property color silver: "#E4E4E7"
    readonly property color silverPressed: "#D4D4D8"
    readonly property color inkOnLight: "#111113"
    readonly property color danger: "#805051"
    readonly property color dangerBorder: "#926060"
    readonly property color dangerText: "#F1C3C3"
    readonly property color scrim: "#76080809"
    readonly property color hudShadow: "#B0000000"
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
    readonly property int controlBarHeight: 68
    readonly property int controlBarLift: 12
    readonly property int progressHeight: 16
    readonly property int timelineInset: 6
    readonly property int drawerWidth: 336
    readonly property int controlHeight: 32
    readonly property int actionHeight: 30
    readonly property int iconSizeSm: 14
    readonly property int iconSizeMd: 16
    readonly property int iconSizeBar: 16
    readonly property int iconSizeLg: 36
    readonly property int emblemSize: 32
    readonly property int resizeEdgeWidth: 6
    readonly property int resizeCornerSize: 10
    readonly property int minimumWindowWidth: 640
    readonly property int minimumWindowHeight: 400
    readonly property int welcomeWidth: 440
    readonly property int welcomeHeight: 248
    readonly property int welcomeCompactHeight: 212
    readonly property int audioWidth: 360
    readonly property int audioHeight: 192
    readonly property int loadingWidth: 320
    readonly property int loadingBarWidth: 168
    readonly property int loadingBarShortWidth: 104
    readonly property int menuWidth: 248
    readonly property int dialogWidth: 420
    readonly property int consoleWidth: 340
    readonly property int toolsWidth: 310
    readonly property int compactPaneWidth: 180
    readonly property int statusCardWidth: 260
    readonly property int statusMaxLines: 3
    readonly property int compactActionSize: 28
    readonly property int pillRadius: 14
    readonly property int urlChipWidth: 144
    readonly property int urlChipHeight: 26
    readonly property int shortcutHeight: 27
    readonly property int liveHeight: 20
    readonly property list<int> layouts: [1, 4, 9, 16, 32, 64]
    readonly property list<string> layoutLabels: ["1", "4", "9", "16", "32", "64"]
    readonly property int wideLayout: 32
    readonly property int wideColumns: 8
    readonly property int percentage: 100
    readonly property string playingState: "Playing"
    readonly property string pausedState: "Paused"
    readonly property int mixAll: 1
    readonly property int focusOnly: 0
    readonly property int consoleDivider: 2
    readonly property real consoleMaxHeightRatio: 0.8
    readonly property int menuRowHeight: 32
    readonly property int playlistRowHeight: 40
    readonly property int playlistCache: 400
    readonly property int speedButtonWidth: 48
    readonly property int speedPopupWidth: 104
    readonly property int volumeWidth: 72
    readonly property int osdWidth: 380
    readonly property int osdHeight: 460
    readonly property real osdLineSpacing: 1.4
    readonly property int hudSize: 80
    readonly property int hudIconSize: 60
    readonly property int hudShadowBlur: 8
    readonly property real hudShadowStrength: 0.65
    readonly property int fontSettingsHeight: 368
    readonly property int sliderTrack: 4
    readonly property real sliderRestScale: 0.75
    readonly property int sliderHandle: 12

    readonly property int radiusSm: 4
    readonly property int radiusMd: 5
    readonly property int radiusLg: 6
    readonly property int radiusXl: 7
    readonly property int radiusCard: 8
    readonly property int fontSizeXs: 10
    readonly property int fontSizeSm: 11
    readonly property int fontSizeMd: 12
    readonly property int fontSizeBase: 13
    readonly property int fontSizeLg: 16
    readonly property int fontSizeXl: 22
    property string preferredFont: ""
    readonly property string fontUi: preferredFont || SystemFonts.uiFamily
    readonly property string fontMono: preferredFont || SystemFonts.fixedFamily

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
    readonly property real hudStartScale: 0.88
    readonly property real hudEndScale: 1.12
    readonly property real subduedOpacity: 0.75
    readonly property real dimOpacity: 0.4
    readonly property real gradientMidpoint: 0.5
    readonly property list<real> spectrumLevels: [0.25, 0.55, 0.4, 0.65, 0.3, 0.5, 0.2, 0.45, 0.35]
    readonly property int spectrumDelayMs: 35
    readonly property int seekStepSec: 5
    readonly property list<real> playbackRates: [0.5, 1.0, 1.5, 2.0]
    readonly property real defaultPlaybackRate: 1.0
    readonly property real playbackRateEpsilon: 0.0001
    readonly property int playbackRatePrecision: 2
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

    function playbackIcon(playing: bool): url {
        return theme.iconUrl(playing ? "pause" : "play")
    }

    function formatPlaybackRate(rate: real): string {
        const value = isFinite(rate) && rate > 0 ? rate : theme.defaultPlaybackRate
        return Number(value.toFixed(theme.playbackRatePrecision)).toString() + "x"
    }

    function formatTime(seconds: real): string {
        const total = isFinite(seconds) ? Math.max(0, Math.floor(seconds)) : 0
        const minutes = Math.floor(total / theme.clockBase)
        const hours = Math.floor(minutes / theme.clockBase)
        const mm = String(minutes % theme.clockBase).padStart(hours > 0 ? theme.digitPair : 1, "0")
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
