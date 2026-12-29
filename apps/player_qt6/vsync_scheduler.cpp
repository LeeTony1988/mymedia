#include "vsync_scheduler.h"
#include <QQuickWindow>
#include <QElapsedTimer>
#include <QMetaObject>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace
{
inline constexpr int kFallbackTickIntervalMs{8};
inline constexpr std::size_t kMaxTimingSamples{100000U};
inline constexpr std::int64_t kNanosecondsPerMicrosecond{1000};

struct TelemetryStore
{
    inline static std::atomic<bool> m_enabled{false};
    std::mutex m_mutex{};
    VsyncScheduler::Telemetry m_telemetry{};
};

TelemetryStore& telemetryStore()
{
    static TelemetryStore store{};
    return store;
}
}

VsyncScheduler::VsyncScheduler(QQuickWindow* window, QObject* parent)
    : QObject{parent}
{
    m_fallbackTimer.setInterval(kFallbackTickIntervalMs);
    m_fallbackTimer.setSingleShot(true);
    m_fallbackTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_fallbackTimer, &QTimer::timeout, this, &VsyncScheduler::tick);
    setWindow(window);
}

VsyncScheduler::~VsyncScheduler() = default;

void VsyncScheduler::setWindow(QQuickWindow* window)
{
    if (m_window)
        disconnect(m_window.data(), &QQuickWindow::frameSwapped, this, &VsyncScheduler::tick);
    m_window = window;
    if (m_window)
        connect(m_window.data(), &QQuickWindow::frameSwapped, this, &VsyncScheduler::tick, Qt::QueuedConnection);
}

void VsyncScheduler::registerPane(int paneId, TickCallback callback)
{
    m_panes[paneId] = {std::move(callback), true};
    updateFallback();
}

void VsyncScheduler::unregisterPane(int paneId)
{
    m_panes.erase(paneId);
    updateFallback();
}

void VsyncScheduler::setPaneVisible(int paneId, bool visible)
{
    const auto iterator{m_panes.find(paneId)};
    if (iterator != m_panes.end() && iterator->second.visible != visible)
    {
        iterator->second.visible = visible;
        updateFallback();
    }
}

void VsyncScheduler::updateFallback()
{
    const bool active{std::any_of(m_panes.begin(), m_panes.end(), [](const auto& entry) {
        return entry.second.visible && entry.second.callback;
    })};
    if (!active)
        m_fallbackTimer.stop();
    else if (!m_tickPending && !m_fallbackTimer.isActive())
        m_fallbackTimer.start();
}

void VsyncScheduler::tick()
{
    if (m_tickPending)
        return;
    QElapsedTimer timer{};
    if (TelemetryStore::m_enabled.load(std::memory_order_acquire))
        timer.start();
    std::vector<TickCallback> callbacks{};
    callbacks.reserve(m_panes.size());
    for (const auto& [id, pane] : m_panes)
    {
        if (pane.visible && pane.callback)
            callbacks.push_back(pane.callback);
    }
    if (callbacks.empty())
        return;
    m_tickPending = true;
    // A real swap supersedes the pending fallback.
    m_fallbackTimer.stop();
    const std::chrono::steady_clock::time_point now{std::chrono::steady_clock::now()};
    const double steadyNowSec{std::chrono::duration<double>{now.time_since_epoch()}.count()};
    for (const TickCallback& callback : callbacks)
        callback(steadyNowSec);
    m_tickPending = false;
    // Re-evaluate demand after reentrant visibility or registration changes.
    updateFallback();
    if (!timer.isValid())
        return;
    TelemetryStore& store{telemetryStore()};
    std::lock_guard lock{store.m_mutex};
    if (TelemetryStore::m_enabled.load(std::memory_order_relaxed) && store.m_telemetry.tickUs.size() < kMaxTimingSamples)
        store.m_telemetry.tickUs.push_back(timer.nsecsElapsed() / kNanosecondsPerMicrosecond);
}

void VsyncScheduler::resetTelemetry(bool enable)
{
    TelemetryStore& store{telemetryStore()};
    std::lock_guard lock{store.m_mutex};
    store.m_telemetry = {};
    TelemetryStore::m_enabled.store(enable, std::memory_order_release);
}

VsyncScheduler::Telemetry VsyncScheduler::telemetry()
{
    TelemetryStore& store{telemetryStore()};
    std::lock_guard lock{store.m_mutex};
    return store.m_telemetry;
}
