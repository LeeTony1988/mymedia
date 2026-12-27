#ifndef MYMEDIA_PLAYER_QT6_MULTI_PANE_CONTROLLER_H
#define MYMEDIA_PLAYER_QT6_MULTI_PANE_CONTROLLER_H

#include <QtQml/qqmlregistration.h>
#include <QObject>
#include <QString>
#include <array>
#include <memory>
#include <mymedia/engine/audio_router.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/audio_sdl/sdl_audio_device.h>
#include "video_item.h"

class HostD3D11Device;
class VsyncScheduler;
class QQuickWindow;

class MultiPaneController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int layoutCount READ layoutCount WRITE setLayoutCount NOTIFY layoutCountChanged)
    Q_PROPERTY(int focusPane READ focusPane WRITE setFocusPane NOTIFY focusPaneChanged)
    Q_PROPERTY(int zoomedPane READ zoomedPane NOTIFY zoomedPaneChanged)
    Q_PROPERTY(int audioMixMode READ audioMixMode WRITE setAudioMixMode NOTIFY audioMixModeChanged)
    Q_PROPERTY(int runtimeActiveSessions READ runtimeActiveSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeVisibleSessions READ runtimeVisibleSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeHwSessions READ runtimeHwSessions NOTIFY metricsChanged)
    Q_PROPERTY(int runtimeDegradedSessions READ runtimeDegradedSessions NOTIFY metricsChanged)
    Q_PROPERTY(double audioCallbackP99Us READ audioCallbackP99Us NOTIFY metricsChanged)
    Q_PROPERTY(qulonglong audioUnderrunCount READ audioUnderrunCount NOTIFY metricsChanged)
    Q_PROPERTY(double workingSetMiB READ workingSetMiB NOTIFY metricsChanged)
public:
    static constexpr int kMaxMultiPanes{64};
    explicit MultiPaneController(HostD3D11Device* host = nullptr, QObject* parent = nullptr);
    ~MultiPaneController() override;

    int layoutCount() const noexcept;
    void setLayoutCount(int count);
    int focusPane() const noexcept;
    void setFocusPane(int index);
    int zoomedPane() const noexcept;
    int audioMixMode() const noexcept;
    void setAudioMixMode(int mode);
    int runtimeActiveSessions() const;
    int runtimeVisibleSessions() const;
    int runtimeHwSessions() const;
    int runtimeDegradedSessions() const;
    double audioCallbackP99Us() const;
    qulonglong audioUnderrunCount() const;
    double workingSetMiB() const;

    Q_INVOKABLE void toggleZoomPane(int index);
    Q_INVOKABLE bool openPane(int index, const QString& path);
    Q_INVOKABLE void closePane(int index);
    Q_INVOKABLE void setPanePaused(int index, bool paused);
    Q_INVOKABLE void attachPaneVideoItem(int index, VideoItem* item);
    Q_INVOKABLE void detachPaneVideoItem(int index, VideoItem* item);
    Q_INVOKABLE void setPaneMuted(int index, bool muted);
    Q_INVOKABLE void setPaneSolo(int index, bool solo);
    Q_INVOKABLE void setPaneGain(int index, double gain);
    Q_INVOKABLE QString osdMetricsSummary() const;
    Q_INVOKABLE void shutdown();
    void attachWindow(QQuickWindow* window);

signals:
    void layoutCountChanged();
    void focusPaneChanged();
    void zoomedPaneChanged();
    void audioMixModeChanged();
    void metricsChanged();

private:
    struct Pane
    {
        std::shared_ptr<mymedia::engine::PlaybackSession> session{};
        VideoItem* item{};
        bool visible{false};
        bool paused{false};
        bool m_muted{false};
        bool m_solo{false};
        float m_gain{1.0F};
        mymedia::engine::AudioTrackId audioTrack{mymedia::engine::kInvalidAudioTrackId};
    };
    void tickPane(int index, double steadyNowSec);
    void applyVisibility();
    void syncAudioTracks();
    std::unique_ptr<mymedia::engine::EngineRuntime> m_runtime{};
    std::unique_ptr<mymedia::audio_sdl::SdlAudioDevice> m_audioDevice{};
    std::unique_ptr<HostD3D11Device> m_ownedHost{};
    std::unique_ptr<VsyncScheduler> m_scheduler{};
    std::array<Pane, kMaxMultiPanes> m_panes{};
    int m_layoutCount{1};
    int m_focusPane{-1};
    int m_zoomedPane{-1};
    int m_audioMixMode{0};
    bool m_shutdown{false};
};

#endif // MYMEDIA_PLAYER_QT6_MULTI_PANE_CONTROLLER_H
