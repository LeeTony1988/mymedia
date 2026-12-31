#ifndef MYMEDIA_PLAYER_QT6_MULTI_PANE_CONTROLLER_H
#define MYMEDIA_PLAYER_QT6_MULTI_PANE_CONTROLLER_H
#include <QtQml/qqmlregistration.h>
#include <mymedia/audio_sdl/sdl_audio_device.h>
#include <mymedia/engine/audio_router.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/source_manager.h>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include "app_config_store.h"
#include "pane_object.h"
#include "playlist_model.h"
#include "video_item.h"
class I18nManager;
#if MYMEDIA_HAS_PROTOCOL
#include <mymedia/protocol/protocol_source_factory.h>
#endif
class HostD3D11Device;
class VsyncScheduler;
class QQuickWindow;
class MultiPaneController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by application")
    Q_PROPERTY(int layoutCount READ layoutCount WRITE setLayoutCount NOTIFY layoutCountChanged)
    Q_PROPERTY(int focusPane READ focusPane WRITE setFocusPane NOTIFY focusPaneChanged)
    Q_PROPERTY(int zoomedPane READ zoomedPane NOTIFY zoomedPaneChanged)
    Q_PROPERTY(int audioMixMode READ audioMixMode WRITE setAudioMixMode NOTIFY audioMixModeChanged)
    Q_PROPERTY(PaneObject* focusedPaneObject READ focusedPaneObject NOTIFY focusPaneChanged)
    Q_PROPERTY(int hiddenActiveCount READ hiddenActiveCount NOTIFY metricsChanged)
    Q_PROPERTY(QString stateName READ stateName NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool opening READ opening NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool hasError READ hasError NOTIFY focusedPaneChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool hasMedia READ hasMedia NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool hasVideo READ hasVideo NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool hasAudio READ hasAudio NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool isLive READ isLive NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool seekable READ seekable NOTIFY focusedPaneChanged)
    Q_PROPERTY(QString title READ title NOTIFY focusedPaneChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY focusedPaneChanged)
    Q_PROPERTY(double positionSec READ positionSec NOTIFY focusedPaneChanged)
    Q_PROPERTY(double durationSec READ durationSec NOTIFY focusedPaneChanged)
    Q_PROPERTY(double playbackRate READ playbackRate WRITE setFocusedPlaybackRate NOTIFY focusedPaneChanged)
    Q_PROPERTY(double minimumPlaybackRate READ minimumPlaybackRate CONSTANT)
    Q_PROPERTY(double maximumPlaybackRate READ maximumPlaybackRate CONSTANT)
    Q_PROPERTY(bool muted READ muted WRITE setFocusedMuted NOTIFY focusedPaneChanged)
    Q_PROPERTY(double volume READ volume WRITE setFocusedVolume NOTIFY focusedPaneChanged)
    Q_PROPERTY(bool solo READ solo NOTIFY focusedPaneChanged)
    Q_PROPERTY(QString streamBackend READ streamBackend WRITE setStreamBackend NOTIFY streamBackendChanged)
    Q_PROPERTY(double minimumGain READ minimumGain CONSTANT)
    Q_PROPERTY(double maximumGain READ maximumGain CONSTANT)
    Q_PROPERTY(QString protocolKey READ protocolKey CONSTANT)
    Q_PROPERTY(QString ffmpegKey READ ffmpegKey CONSTANT)
    Q_PROPERTY(bool protocolBackendAvailable READ protocolBackendAvailable CONSTANT)
    Q_PROPERTY(int loopMode READ loopMode WRITE setLoopMode NOTIFY loopModeChanged)
    Q_PROPERTY(QStringList recentUrls READ recentUrls NOTIFY recentUrlsChanged)
    Q_PROPERTY(bool osdVisible READ osdVisible WRITE setOsdVisible NOTIFY osdVisibleChanged)
    Q_PROPERTY(QString osdSummary READ osdSummary NOTIFY osdSummaryChanged)
    Q_PROPERTY(QString rhiBackend READ rhiBackend CONSTANT)
    Q_PROPERTY(int windowWidth READ windowWidth NOTIFY windowSizeChanged)
    Q_PROPERTY(int windowHeight READ windowHeight NOTIFY windowSizeChanged)
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily NOTIFY fontFamilyChanged)
    Q_PROPERTY(PlaylistModel* playlistModel READ playlistModel CONSTANT)
    Q_PROPERTY(int runtimeActiveSessions READ runtimeActiveSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeVisibleSessions READ runtimeVisibleSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeHwSessions READ runtimeHwSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeDegradedSessions READ runtimeDegradedSessions NOTIFY metricsChanged)
    Q_PROPERTY(double audioCallbackP99Us READ audioCallbackP99Us NOTIFY metricsChanged)
    Q_PROPERTY(qulonglong audioUnderrunCount READ audioUnderrunCount NOTIFY metricsChanged)
    Q_PROPERTY(double workingSetMiB READ workingSetMiB NOTIFY metricsChanged)
public:
    static constexpr int kMaxMultiPanes{64};
    static constexpr int kMetricsRefreshIntervalMs{250};
    static constexpr int kSeekPreviewThrottleMs{50};
    static constexpr int kRecentUrlsMaxCount{12};
    static constexpr double kMaxTrackGain{AppConfig::kMaxVolume};
    double minimumPlaybackRate() const noexcept { return mymedia::engine::kMinPlaybackRate; }
    double maximumPlaybackRate() const noexcept { return mymedia::engine::kMaxPlaybackRate; }
    double minimumGain() const noexcept { return AppConfig::kMinVolume; }
    double maximumGain() const noexcept { return kMaxTrackGain; }
    QString protocolKey() const { return PlayerKeys::kProtocol; }
    QString ffmpegKey() const { return PlayerKeys::kFfmpeg; }
    explicit MultiPaneController(AppConfigStore* store = nullptr, I18nManager* i18n = nullptr, HostD3D11Device* host = nullptr, bool autoExit = false, QObject* parent = nullptr);
    explicit MultiPaneController(HostD3D11Device* host, QObject* parent = nullptr);
    ~MultiPaneController() override;
    int layoutCount() const noexcept;
    Q_INVOKABLE void setLayoutCount(int count);
    int focusPane() const noexcept;
    Q_INVOKABLE void setFocusPane(int index);
    int zoomedPane() const noexcept;
    int audioMixMode() const noexcept;
    Q_INVOKABLE void setAudioMixMode(int mode);
    int runtimeActiveSessions() const;
    uint32_t outstandingLeases() const;
    std::optional<mymedia::engine::PlaybackSessionStats> paneSessionStats(int index) const;
    std::optional<mymedia::engine::HwDecodeTelemetry> paneHardwareTelemetry(int index) const;
    int runtimeVisibleSessions() const;
    int runtimeHwSessions() const;
    int runtimeDegradedSessions() const;
    double audioCallbackP99Us() const;
    qulonglong audioUnderrunCount() const;
    double workingSetMiB() const;
    PaneObject* focusedPaneObject() const noexcept;
    int hiddenActiveCount() const noexcept;
    QString stateName() const;
    bool opening() const;
    bool playing() const;
    bool paused() const;
    bool hasError() const;
    QString errorMessage() const;
    bool hasMedia() const;
    bool hasVideo() const;
    bool hasAudio() const;
    bool isLive() const;
    bool seekable() const;
    QString title() const;
    QString currentPath() const;
    double positionSec() const;
    double durationSec() const;
    double playbackRate() const;
    bool muted() const;
    double volume() const;
    bool solo() const;
    QString streamBackend() const;
    Q_INVOKABLE void setStreamBackend(const QString& value);
    int loopMode() const;
    void setLoopMode(int value);
    QStringList recentUrls() const;
    bool protocolBackendAvailable() const noexcept;
    bool osdVisible() const;
    void setOsdVisible(bool value);
    QString osdSummary() const;
    QString rhiBackend() const;
    int windowWidth() const noexcept;
    int windowHeight() const noexcept;
    QString fontFamily() const;
    void setFontFamily(const QString& value);
    PlaylistModel* playlistModel() const noexcept;
    void setFocusedPlaybackRate(double rate);
    Q_INVOKABLE bool setPlaybackRate(double rate);
    Q_INVOKABLE bool setPanePlaybackRate(int index, double rate);
    Q_INVOKABLE void setAllPanesPlaybackRate(double rate);
    void setFocusedMuted(bool value);
    void setFocusedVolume(double value);
    Q_INVOKABLE void toggleZoomPane(int index);
    Q_INVOKABLE bool openPane(int index, const QString& path);
    Q_INVOKABLE bool openFile(const QString& path);
    Q_INVOKABLE PaneObject* pane(int index) const;
    Q_INVOKABLE bool openFocused(const QString& path);
    Q_INVOKABLE bool openFilesFromPane(int startIndex, const QList<QUrl>& urls);
    Q_INVOKABLE bool openFiles(const QList<QUrl>& urls);
    Q_INVOKABLE int fillCurrentGrid(const QString& path);
    Q_INVOKABLE int fillCurrentGridWithUrls(const QList<QUrl>& urls);
    Q_INVOKABLE bool retryOpen(int index = -1);
    Q_INVOKABLE void cancelPaneOpen(int index);
    Q_INVOKABLE void closePane(int index);
    Q_INVOKABLE void clearHiddenPanes();
    Q_INVOKABLE void setPanePaused(int index, bool paused);
    Q_INVOKABLE void togglePlayPause();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void replay();
    Q_INVOKABLE void beginSeekDrag();
    Q_INVOKABLE void seekDragTo(double seconds);
    Q_INVOKABLE void endSeekDrag(double seconds);
    Q_INVOKABLE void seekAccurate(double seconds);
    Q_INVOKABLE void seekRelative(double seconds);
    Q_INVOKABLE bool playPlaylistIndex(int index);
    Q_INVOKABLE bool playNext();
    Q_INVOKABLE bool playPrevious();
    Q_INVOKABLE void cycleLoopMode();
    Q_INVOKABLE void attachPaneVideoItem(int index, VideoItem* item);
    Q_INVOKABLE void detachPaneVideoItem(int index, VideoItem* item, bool destroying = false);
    Q_INVOKABLE void setPaneMuted(int index, bool muted);
    Q_INVOKABLE void setPaneSolo(int index, bool solo);
    Q_INVOKABLE void setPaneGain(int index, double gain);
    Q_INVOKABLE void setPaneGainBoost(int index, bool enabled);
    Q_INVOKABLE void toggleMute();
    Q_INVOKABLE void adjustVolume(double delta);
    Q_INVOKABLE void playAllPanes();
    Q_INVOKABLE void pauseAllPanes();
    Q_INVOKABLE void stopAllPanes();
    Q_INVOKABLE void closeAllPanes();
    Q_INVOKABLE void setPaneHwDecodePreference(int index, int preference);
    Q_INVOKABLE void setAllPanesHwDecodePreference(int preference);
    Q_INVOKABLE void setPaneDecodeTierPolicy(int index, int policy);
    Q_INVOKABLE void setAllPanesDecodeTierPolicy(int policy);
    Q_INVOKABLE void saveWindowSize(int width, int height);
    Q_INVOKABLE QString osdMetricsSummary() const;
    Q_INVOKABLE void shutdown();
    void attachWindow(QQuickWindow* window);
    static constexpr int kMaxDeviceRecoveryAttempts{2};
    void notifyGraphicsDeviceLost(quint64 generation, qint32 reason);
    bool graphicsRecoveryActive() const noexcept;
    Q_INVOKABLE QString displayUrl(const QString& url) const;
signals:
    void layoutCountChanged();
    void focusPaneChanged();
    void zoomedPaneChanged();
    void audioMixModeChanged();
    void metricsChanged();
    void focusedPaneChanged();
    void streamBackendChanged();
    void loopModeChanged();
    void recentUrlsChanged();
    void osdVisibleChanged();
    void osdSummaryChanged();
    void windowSizeChanged();
    void fontFamilyChanged();
    void autoExitRequested();

private:
    struct PaneObserver;
    std::shared_ptr<mymedia::engine::PlaybackSession> sessionSnapshot(int index) const;
    mutable std::mutex m_sessionMutex{};
    struct Pane
    {
        std::shared_ptr<mymedia::engine::PlaybackSession> m_session{};
        QPointer<VideoItem> m_item{};
        VideoItem::PausedFrame m_pausedFrame{};
        VideoItem::PendingCapture m_pendingCapture{};
        bool m_waitForLanding{};
        QMetaObject::Connection m_detachConnection{};
        QMetaObject::Connection m_framePresentedConnection{};
        QMetaObject::Connection m_deviceLostConnection{};
        QMetaObject::Connection m_importFailureConnection{};
        mymedia::engine::SourceCapabilities m_capabilities{};
        mymedia::engine::MediaInfo m_info{};
        QElapsedTimer m_sampleClock{};
        uint64_t m_decoded{};
        quint64 m_rendered{};
        double m_decodeFps{};
        double m_renderFps{};
        bool m_visible{false};
        bool m_paused{false};
        bool m_desiredPaused{false};
        bool m_muted{false};
        bool m_solo{false};
        double m_playbackRate{mymedia::engine::kDefaultPlaybackRate};
        double m_gain{AppConfig::kDefaultVolume};
        bool m_gainBoost{false};
        mymedia::engine::AudioTrackId m_audioTrack{mymedia::engine::kInvalidAudioTrackId};
        PaneObject* m_object{};
        QString m_path{};
        uint64_t m_openRequestId{};
        std::shared_ptr<std::atomic<bool>> m_cancelFlag{};
        std::shared_ptr<PaneObserver> m_observer{};
        uint64_t m_sessionGeneration{};
        mymedia::engine::StreamEpoch m_expectedEpoch{mymedia::engine::kInvalidEpoch};
        int m_hwPreference{};
        int m_decodeTierPolicy{};
    };
    void refreshMetrics();
    void changeFocus(int index);
    void setPaneActive(Pane& pane, bool active);
    void seekPane(Pane& pane, double seconds, mymedia::engine::SeekMode mode);
    void sampleRuntimeStats();
    void updateScheduling(int index);
    void savePausedFrame(Pane& pane);
    void confirmPausedLanding(int index, quint64 epoch);
    void restorePausedFrame(Pane& pane);
    void clearPendingCapture(Pane& pane);
    void bindGraphicsSignals(int index);
    void checkGraphicsDevice(qint32 reason = 0);
    void recoverGraphicsDevice();
    void finishGraphicsRecovery(bool wasVisible, int remainingChecks);
    void refreshOsd();
    bool refreshMedia(Pane& pane);
    void releasePane(int index, bool stopped, bool batch = false);
    void tickPane(int index, double steadyNowSec);
    void applyVisibility();
    using AudioTargets = std::array<bool, kMaxMultiPanes>;
    AudioTargets audioTargets() const;
    void syncAudioTracks();
    std::unique_ptr<mymedia::audio_sdl::SdlAudioDevice> m_audioDevice{};
    std::shared_ptr<mymedia::engine::EngineRuntime> m_runtime{};
    mymedia::engine::EngineRuntimeStats m_runtimeStats{};
    mymedia::engine::AudioRouterStats m_audioStats{};
    VsyncScheduler* m_scheduler{};
    HostD3D11Device* m_hostDevice{};
    QPointer<QQuickWindow> m_window{};
    QMetaObject::Connection m_sceneGraphInvalidatedConnection{};
    quint64 m_lostGeneration{};
    int m_deviceRecoveryAttempts{};
    QElapsedTimer m_lastRecoverySuccessTimer{};
    bool m_deviceRecoveryPending{};
    bool m_forceSoftware{};
    void queuePaneEvent(int index, uint64_t generation, const mymedia::engine::PlayerEvent& event) noexcept;
    void finishAsyncOpen(int index, uint64_t requestId, const mymedia::base::Status& status,
                         std::shared_ptr<mymedia::engine::PlaybackSession> session,
                         const mymedia::engine::SourceCapabilities& capabilities = {});
    std::array<Pane, kMaxMultiPanes> m_panes{};
    int m_layoutCount{1};
    int m_focusPane{0};
    int m_zoomedPane{-1};
    int m_audioMixMode{0};
    bool m_shutdown{false};
    bool m_windowSuspended{false};
    std::shared_ptr<mymedia::engine::SourceManager> m_ffmpegSourceManager{};
#if MYMEDIA_HAS_PROTOCOL
    std::shared_ptr<mymedia::engine::SourceManager> m_protocolSourceManager{};
#endif
    // Worker posts hold a short lease on this GUI-thread queue, never on the controller.
    std::shared_ptr<QObject> m_openTarget{std::make_unique<QObject>().release(),
        [](QObject* target) { target->deleteLater(); }};
    QTimer m_metricsTimer{};
    AppConfigStore* m_store{};
    I18nManager* m_i18n{};
    bool m_autoExit{false};
    bool m_protocolAvailable{false};
#if MYMEDIA_HAS_PROTOCOL
    QString m_streamBackend{PlayerKeys::kProtocol};
#else
    QString m_streamBackend{PlayerKeys::kFfmpeg};
#endif
    int m_loopMode{};
    QStringList m_recentUrls{};
    bool m_osdVisible{false};
    QString m_osdSummary{};
    int m_windowWidth{AppConfig::kDefaultWindowSize.width()};
    int m_windowHeight{AppConfig::kDefaultWindowSize.height()};
    QString m_fontFamily{};
    PlaylistModel* m_playlistModel{};
    QElapsedTimer m_seekPreviewClock{};
    int m_dragPane{-1};
};
#endif
