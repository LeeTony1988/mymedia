#include "vsync_scheduler.h"
#include <QQuickWindow>
#include <QMetaObject>
#include <chrono>

namespace
{
inline constexpr int kFallbackTickIntervalMs{16};
}

VsyncScheduler::VsyncScheduler(QQuickWindow* window, QObject* parent)
    : QObject{parent}
{
    m_fallbackTimer.setInterval(kFallbackTickIntervalMs);
    m_fallbackTimer.setSingleShot(true);
    connect(&m_fallbackTimer, &QTimer::timeout, this, &VsyncScheduler::tick);
    setWindow(window);
}

VsyncScheduler::~VsyncScheduler() = default;

void VsyncScheduler::setWindow(QQuickWindow* window)
{
    if (m_window)
        disconnect(m_window, &QQuickWindow::frameSwapped, this, &VsyncScheduler::tick);
    m_window = window;
    if (m_window)
        connect(m_window, &QQuickWindow::frameSwapped, this, &VsyncScheduler::tick, Qt::QueuedConnection);
}

void VsyncScheduler::registerPane(int paneId, TickCallback callback)
{
    m_panes[paneId] = {std::move(callback), true};
    if (!m_fallbackTimer.isActive())
        m_fallbackTimer.start();
}

void VsyncScheduler::unregisterPane(int paneId)
{
    m_panes.erase(paneId);
    if (m_panes.empty())
        m_fallbackTimer.stop();
}

void VsyncScheduler::setPaneVisible(int paneId, bool visible)
{
    const auto iterator{m_panes.find(paneId)};
    if (iterator != m_panes.end())
    {
        iterator->second.visible = visible;
        if (visible && !m_fallbackTimer.isActive())
            m_fallbackTimer.start();
    }
}

void VsyncScheduler::tick()
{
    if (m_tickPending)
        return;
    m_tickPending = true;
    bool polling{};
    const auto now{std::chrono::steady_clock::now().time_since_epoch()};
    const double steadyNowSec{std::chrono::duration<double>(now).count()};
    for (auto& [paneId, pane] : m_panes)
    {
        (void)paneId;
        if (pane.visible && pane.callback)
        {
            pane.callback(steadyNowSec);
            polling = polling || pane.visible;
        }
    }
    // A no-change poll produces no scene graph update and hence no swap.
    // Each real swap defers the single window-wide fallback tick.
    if (polling)
        m_fallbackTimer.start();
    m_tickPending = false;
}
