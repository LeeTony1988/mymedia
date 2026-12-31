#ifndef MYMEDIA_PLAYER_QT6_PANE_SESSION_H
#define MYMEDIA_PLAYER_QT6_PANE_SESSION_H

#include "pane_object.h"
#include "video_item.h"
#include <mymedia/engine/playback_session.h>
#include <QPointer>
#include <atomic>

class MultiPaneController;

// GUI-thread state. Workers capture request data and a weak delivery target.
struct PaneSession final
{
    struct PaneObserver;
    bool open(const QString& local);
    void acceptOpen(uint64_t requestId, const mymedia::base::Status& status,
                    std::shared_ptr<mymedia::engine::PlaybackSession> session,
                    const mymedia::engine::SourceCapabilities& capabilities);
    void close(bool stopped, bool batch);
    void setPaused(bool paused);
    void seek(double seconds, mymedia::engine::SeekMode mode);
    void tick(double steadyNowSec);
    void confirmLanding(quint64 epoch);
    void clearPendingCapture();
    void savePausedFrame();
    void restorePausedFrame();
    void setActive(bool active);
    bool refreshMedia();
    bool acceptStats(const mymedia::engine::PlaybackSessionStats& stats);
    void applyEvent(uint64_t generation, const mymedia::engine::PlayerEvent& event);

    static bool networkUrl(const QString& path);
    static mymedia::engine::HwDecodePreference engineHwPreference(int value);
    static mymedia::engine::DecodeTierPolicy engineTierPolicy(int value);
    static double effectiveGain(double gain, bool boosted) noexcept;

    MultiPaneController* m_owner{};
    uint64_t m_audioGeneration{};
    mymedia::engine::StreamEpoch m_streamEpoch{mymedia::engine::kInvalidEpoch};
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

#endif // MYMEDIA_PLAYER_QT6_PANE_SESSION_H
