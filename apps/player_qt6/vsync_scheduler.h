#ifndef MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H
#define MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

class QQuickWindow;

class VsyncScheduler final : public QObject
{
    Q_OBJECT
public:
    struct Telemetry
    {
        std::vector<std::int64_t> tickUs{};
        uint64_t tickCount{0};
        uint64_t swapCount{0};
        uint64_t fallbackTickCount{0};
    };

    using TickCallback = std::function<void(double steadyNowSec)>;
    explicit VsyncScheduler(QQuickWindow* window = nullptr, QObject* parent = nullptr);
    ~VsyncScheduler() override;
    void setWindow(QQuickWindow* window);
    void registerPane(int paneId, TickCallback callback);
    void unregisterPane(int paneId);
    void setPaneVisible(int paneId, bool visible);
    bool isWindowSuspended() const noexcept { return m_windowSuspended; }
    void setWindowSuspended(bool suspended);
    void setWindowSuspendedForTest(bool suspended) { setWindowSuspended(suspended); }
    Q_INVOKABLE void tick();
    static void resetTelemetry(bool enable = true);
    static Telemetry telemetry();
signals:
    void windowSuspendedChanged(bool suspended);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    enum class FrameState { Idle, Rendering, UpdateRequested };
    struct Pane
    {
        TickCallback m_callback{};
        bool m_visible{};
    };
    void updateSuspended();
    void updateFallback();
    void armRestoreResumeFallback();
    void cancelResumeAfterPresent();
    void dispatchTick(bool fallback);
    QPointer<QQuickWindow> m_window{};
    std::shared_ptr<std::atomic<FrameState>> m_frameState{};
    QTimer m_fallbackTimer{};
    std::unordered_map<int, Pane> m_panes{};
    std::size_t m_activePanes{};
    bool m_tickPending{false};
    bool m_windowSuspended{false};
    bool m_wasExposed{false};
    bool m_resumeAfterPresent{false};
    bool m_restoreFallbackArmed{false};
    int m_restoreFallbackRetries{};
    quint64 m_resumeGeneration{};
};

#endif // MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H
