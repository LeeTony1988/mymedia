#include "vsync_scheduler.h"
#include <QElapsedTimer>
#include <QEvent>
#include <QQuickWindow>
#include <atomic>
#include <chrono>
#include <mutex>

namespace
{
constexpr int kFallbackTickIntervalMs{33};
constexpr int kNextEventLoopTurnMs{0};
constexpr std::size_t kMaxTimingSamples{100000U};
constexpr std::int64_t kNanosecondsPerMicrosecond{1000};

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
    connect(&m_fallbackTimer, &QTimer::timeout, this, [this] { dispatchTick(true); });
    setWindow(window);
}

VsyncScheduler::~VsyncScheduler()
{
    if (m_window)
        m_window->removeEventFilter(this);
}

void VsyncScheduler::setWindow(QQuickWindow* window)
{
    if (m_window)
    {
        m_window->removeEventFilter(this);
        disconnect(m_window.data(), &QQuickWindow::frameSwapped, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::visibilityChanged, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::visibleChanged, this, nullptr);
    }
    m_window = window;
    m_wasExposed = false;
    if (m_window)
    {
        m_window->installEventFilter(this);
        connect(m_window.data(), &QQuickWindow::frameSwapped, this, [this, window] {
            if (m_window.data() != window)
                return;
            if (TelemetryStore::m_enabled.load(std::memory_order_acquire))
            {
                TelemetryStore& store{telemetryStore()};
                std::lock_guard lock{store.m_mutex};
                if (TelemetryStore::m_enabled.load(std::memory_order_relaxed))
                    ++store.m_telemetry.swapCount;
            }
            tick();
        }, Qt::QueuedConnection);
        connect(m_window.data(), &QQuickWindow::visibilityChanged, this, &VsyncScheduler::updateSuspended);
        connect(m_window.data(), &QQuickWindow::visibleChanged, this, &VsyncScheduler::updateSuspended);
    }
    updateSuspended();
}

bool VsyncScheduler::eventFilter(QObject* watched, QEvent* event)
{
    // Windows may report normal visibility before the surface is exposed again.
    if (watched == m_window.data() && (event->type() == QEvent::Expose || event->type() == QEvent::Show
        || event->type() == QEvent::Hide || event->type() == QEvent::WindowStateChange))
    {
        updateSuspended();
        if (event->type() == QEvent::Expose || event->type() == QEvent::WindowStateChange)
            QTimer::singleShot(kNextEventLoopTurnMs, this, [this] { updateSuspended(); });
    }
    return QObject::eventFilter(watched, event);
}

void VsyncScheduler::updateSuspended()
{
    if (m_window && m_window->isExposed())
        m_wasExposed = true;
    setWindowSuspended(m_window && (m_window->visibility() == QWindow::Minimized
        || (m_wasExposed && (!m_window->isVisible() || !m_window->isExposed()))));
}

void VsyncScheduler::registerPane(int paneId, TickCallback callback)
{
    Pane& pane{m_panes[paneId]};
    if (pane.m_visible && pane.m_callback)
        --m_activePanes;
    pane = {std::move(callback), true};
    if (pane.m_callback)
        ++m_activePanes;
    updateFallback();
}

void VsyncScheduler::unregisterPane(int paneId)
{
    const std::unordered_map<int, Pane>::iterator iterator{m_panes.find(paneId)};
    if (iterator == m_panes.end())
        return;
    if (iterator->second.m_visible && iterator->second.m_callback)
        --m_activePanes;
    m_panes.erase(iterator);
    updateFallback();
}

void VsyncScheduler::setPaneVisible(int paneId, bool visible)
{
    const std::unordered_map<int, Pane>::iterator iterator{m_panes.find(paneId)};
    if (iterator != m_panes.end() && iterator->second.m_visible != visible)
    {
        iterator->second.m_visible = visible;
        if (iterator->second.m_callback)
        {
            if (visible)
                ++m_activePanes;
            else
                --m_activePanes;
        }
        updateFallback();
    }
}

void VsyncScheduler::updateFallback()
{
    if (!m_activePanes || m_windowSuspended)
        m_fallbackTimer.stop();
    else if (!m_tickPending && !m_fallbackTimer.isActive())
    {
        m_fallbackTimer.start();
        // Keep swap-driven polling alive even when no new video frame was due.
        if (m_window && m_window->isExposed())
            m_window->update();
    }
}

void VsyncScheduler::tick()
{
    dispatchTick(false);
}

void VsyncScheduler::dispatchTick(bool fallback)
{
    if (m_windowSuspended || m_tickPending || !m_activePanes)
        return;
    QElapsedTimer timer{};
    if (TelemetryStore::m_enabled.load(std::memory_order_acquire))
        timer.start();
    std::vector<TickCallback> callbacks{};
    callbacks.reserve(m_activePanes);
    for (const auto& [id, pane] : m_panes)
    {
        if (pane.m_visible && pane.m_callback)
            callbacks.push_back(pane.m_callback);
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
    const std::int64_t elapsedUs{timer.nsecsElapsed() / kNanosecondsPerMicrosecond};
    TelemetryStore& store{telemetryStore()};
    std::lock_guard lock{store.m_mutex};
    if (!TelemetryStore::m_enabled.load(std::memory_order_relaxed))
        return;
    ++store.m_telemetry.tickCount;
    if (fallback)
        ++store.m_telemetry.fallbackTickCount;
    if (store.m_telemetry.tickUs.size() < kMaxTimingSamples)
        store.m_telemetry.tickUs.push_back(elapsedUs);
}

void VsyncScheduler::setWindowSuspended(bool suspended)
{
    if (m_windowSuspended == suspended)
        return;
    m_windowSuspended = suspended;
    updateFallback();
    emit windowSuspendedChanged(m_windowSuspended);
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
