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
constexpr int kRestoreResumeFallbackMs{120};
constexpr int kRestoreResumeRetryLimit{3};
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
        disconnect(m_window.data(), &QQuickWindow::beforeFrameBegin, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::afterFrameEnd, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::frameSwapped, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::visibilityChanged, this, nullptr);
        disconnect(m_window.data(), &QQuickWindow::visibleChanged, this, nullptr);
    }
    m_window = window;
    m_frameState.reset();
    m_wasExposed = false;
    cancelResumeAfterPresent();
    if (m_window)
    {
        m_window->installEventFilter(this);
        if (QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11)
        {
            // Render callbacks may outlive a particular window attachment.
            // Keep the handoff per window and never touch GUI state directly.
            m_frameState = std::make_shared<std::atomic<FrameState>>(FrameState::Idle);
            connect(window, &QQuickWindow::beforeFrameBegin, this, [state = m_frameState] {
                state->store(FrameState::Rendering);
            }, Qt::DirectConnection);
            connect(window, &QQuickWindow::afterFrameEnd, this, [state = m_frameState, window] {
                if (state->exchange(FrameState::Idle) == FrameState::UpdateRequested)
                    QMetaObject::invokeMethod(window, &QWindow::requestUpdate, Qt::QueuedConnection);
            }, Qt::DirectConnection);
        }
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
            if (m_resumeAfterPresent && window->isExposed() && window->isVisible()
                && window->visibility() != QWindow::Minimized)
            {
                cancelResumeAfterPresent();
                setWindowSuspended(false);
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
    // Qt's next polishAndSync would wait synchronously for the previous
    // D3D11 frame, including device contention during decoder teardown.
    // Coalesce repaint requests until that frame ends, keeping input live.
    if (watched == m_window.data() && event->type() == QEvent::UpdateRequest && m_frameState)
    {
        FrameState expected{FrameState::Rendering};
        if (m_frameState->compare_exchange_strong(expected, FrameState::UpdateRequested)
            || expected == FrameState::UpdateRequested)
            return true;
    }
    // Windows may report normal visibility before the surface is exposed again.
    if (watched == m_window.data() && (event->type() == QEvent::Expose || event->type() == QEvent::Show
        || event->type() == QEvent::Hide || event->type() == QEvent::WindowStateChange))
        updateSuspended();
    return QObject::eventFilter(watched, event);
}

void VsyncScheduler::updateSuspended()
{
    if (m_window && m_window->isExposed())
        m_wasExposed = true;
    const bool suspended{m_window && (m_window->visibility() == QWindow::Minimized
        || (m_wasExposed && (!m_window->isVisible() || !m_window->isExposed())))};
    if (m_windowSuspended && !suspended && m_frameState && m_wasExposed)
    {
        // Qt blocks the GUI until the first exposed frame has been presented.
        // Resume decoders on that swap, requesting it even for a static scene.
        if (!m_resumeAfterPresent)
        {
            m_resumeAfterPresent = true;
            m_restoreFallbackRetries = 0;
        }
        if (!m_restoreFallbackArmed)
        {
            m_restoreFallbackRetries = 0;
            m_window->update();
            armRestoreResumeFallback();
        }
        return;
    }
    cancelResumeAfterPresent();
    setWindowSuspended(suspended);
}

void VsyncScheduler::armRestoreResumeFallback()
{
    m_restoreFallbackArmed = true;
    const quint64 generation{++m_resumeGeneration};
    QTimer::singleShot(kRestoreResumeFallbackMs, Qt::PreciseTimer, this, [this, generation] {
        if (generation != m_resumeGeneration || !m_window)
            return;
        m_restoreFallbackArmed = false;
        if (!m_resumeAfterPresent)
            return;
        if (m_window->visibility() == QWindow::Minimized)
        {
            cancelResumeAfterPresent();
            return;
        }
        if (!m_window->isExposed())
        {
            if (m_restoreFallbackRetries >= kRestoreResumeRetryLimit)
            {
                cancelResumeAfterPresent();
                return;
            }
            ++m_restoreFallbackRetries;
            armRestoreResumeFallback();
            return;
        }
        cancelResumeAfterPresent();
        setWindowSuspended(false);
    });
}

void VsyncScheduler::cancelResumeAfterPresent()
{
    m_resumeAfterPresent = false;
    m_restoreFallbackArmed = false;
    m_restoreFallbackRetries = 0;
    ++m_resumeGeneration;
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
    if (suspended)
        cancelResumeAfterPresent();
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
