#include "multi_pane_controller.h"
#include "host_d3d11.h"
#include "vsync_scheduler.h"
#include <QQuickWindow>
#include <QTimer>

namespace
{
constexpr int kDeviceRecoveryCooldownMs{60000};
constexpr int kDeviceDrainIntervalMs{10};
constexpr int kDeviceDrainChecks{100};
} // namespace

void MultiPaneController::bindGraphicsSignals(int index)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    VideoItem* item{pane.m_item};
    if (!item)
        return;
    disconnect(pane.m_deviceLostConnection);
    disconnect(pane.m_importFailureConnection);
    const quint64 generation{m_hostDevice ? m_hostDevice->generation() : 0U};
    pane.m_deviceLostConnection = connect(item, &VideoItem::graphicsDeviceLost, this,
        [this, index, item, generation](qint32 reason) {
            if (m_panes[index].m_item == item && m_hostDevice && generation == m_hostDevice->generation())
                checkGraphicsDevice(reason);
        });
    const uint64_t sessionGeneration{pane.m_sessionGeneration};
    pane.m_importFailureConnection = connect(item, &VideoItem::sharedImportFailed, this,
        [this, index, item, sessionGeneration, generation](quint64 epoch) {
            Pane& failed{m_panes[static_cast<std::size_t>(index)]};
            if (m_shutdown || m_recovery.pending() || (m_hostDevice && generation != m_hostDevice->generation())
                || failed.m_item != item || failed.m_sessionGeneration != sessionGeneration
                || !failed.m_session || failed.m_session->stats().streamEpoch != epoch)
                return;
            failed.m_session->setHwDecodePreference(mymedia::engine::HwDecodePreference::Disabled);
            if (failed.m_object->seekable())
                failed.seek(failed.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        });
}

void MultiPaneController::attachWindow(QQuickWindow* window)
{
    disconnect(m_sceneGraphInvalidatedConnection);
    m_window = window;
    m_scheduler->setWindow(window);
    if (!window || !m_hostDevice || m_recovery.softwareOnly())
        return;
    // The callback runs on the GUI thread, even when swapchain creation fails
    // before any VideoItem can render. Recheck the currently bound device.
    m_sceneGraphInvalidatedConnection = connect(window, &QQuickWindow::sceneGraphInvalidated,
        this, [this] { checkGraphicsDevice(); }, Qt::QueuedConnection);
    if (!window->isSceneGraphInitialized() && !m_hostDevice->configureWindow(window))
        checkGraphicsDevice();
}

bool MultiPaneController::graphicsRecoveryActive() const noexcept
{
    return m_recovery.pending();
}

void MultiPaneController::checkGraphicsDevice(qint32 reason)
{
    if (m_shutdown || m_recovery.pending() || m_recovery.softwareOnly() || !m_hostDevice)
        return;
    if (reason == 0)
        reason = static_cast<qint32>(m_runtime ? m_runtime->decodeDeviceRemovedReason() : 0);
    if (reason == 0)
        reason = m_hostDevice->deviceRemovedReason();
    if (reason != 0)
        notifyGraphicsDeviceLost(m_hostDevice->generation(), reason);
}

void MultiPaneController::notifyGraphicsDeviceLost(quint64 generation, qint32 reason)
{
    m_recovery.lost(generation, reason);
}

void DeviceRecoveryController::lost(quint64 generation, qint32 reason)
{
    if (m_owner.m_hostDevice)
        m_owner.m_hostDevice->dumpDebugMessages("graphics-device-lost");
    if (!reason || m_owner.m_shutdown || m_deviceRecoveryPending || m_forceSoftware || !m_owner.m_hostDevice
        || generation != m_owner.m_hostDevice->generation() || generation == m_lostGeneration)
        return;
    if (m_lastRecoverySuccessTimer.isValid()
        && m_lastRecoverySuccessTimer.elapsed() >= kDeviceRecoveryCooldownMs)
        m_deviceRecoveryAttempts = 0;
    m_lostGeneration = generation;
    m_deviceRecoveryPending = true;
    qWarning() << "D3D11 device lost, generation" << generation << "HRESULT"
               << Qt::hex << Qt::showbase << static_cast<quint32>(reason);
    QMetaObject::invokeMethod(&m_owner, [this] { recover(); }, Qt::QueuedConnection);
}

void DeviceRecoveryController::recover()
{
    if (m_owner.m_shutdown || !m_deviceRecoveryPending)
        return;
    m_owner.m_scheduler->setWindow(nullptr);
    for (PaneSession& pane : m_owner.m_panes)
    {
        m_owner.m_scheduler->setPaneVisible(pane.m_object->paneIndex(), false);
        pane.m_waitForLanding = false;
        pane.m_pausedFrame = {};
        pane.clearPendingCapture();
        if (pane.m_item)
            pane.m_item->clear();
        if (pane.m_session && pane.m_info.hasVideo())
            pane.m_session->setVisible(false);
    }
    m_owner.m_runtime->invalidateHostD3D11Device();
    pollDrain(kDeviceDrainChecks);
}

void DeviceRecoveryController::pollDrain(int remainingChecks)
{
    if (m_owner.m_shutdown || !m_deviceRecoveryPending)
        return;
    if (remainingChecks == kDeviceDrainChecks)
        (void)m_owner.m_runtime->drainRetiredVideoBuffers(std::chrono::milliseconds{0});
    const bool drained{m_owner.m_runtime->hostD3D11DeviceDrained()};
    if (!drained && remainingChecks > 0)
    {
        QTimer::singleShot(kDeviceDrainIntervalMs, &m_owner, [this, remainingChecks] {
            pollDrain(remainingChecks - 1);
        });
        return;
    }
    bool restored{};
    if (drained && m_deviceRecoveryAttempts < MultiPaneController::kMaxDeviceRecoveryAttempts)
    {
        ++m_deviceRecoveryAttempts;
        restored = m_owner.m_hostDevice->rebuild();
    }
    if (restored)
    {
        m_lastRecoverySuccessTimer.start();
        m_owner.m_runtime->configureHostD3D11Device(m_owner.m_hostDevice->nativeDevice(), m_owner.m_hostDevice->nativeContext(),
            m_owner.m_hostDevice->adapterLuid());
        qInfo() << "Restored D3D11 device, generation" << m_owner.m_hostDevice->generation();
    }
    else
    {
        m_forceSoftware = true;
        m_owner.m_hostDevice->shutdown();
        QObject::disconnect(m_owner.m_sceneGraphInvalidatedConnection);
        qWarning() << "Switching to software decode and Qt-owned graphics, drained" << drained;
    }
    m_owner.m_scheduler->setWindow(m_owner.m_window);
    const bool currentlyVisible{m_owner.m_window && m_owner.m_window->isVisible() && m_owner.m_window->isExposed()
        && m_owner.m_window->visibility() != QWindow::Hidden && m_owner.m_window->visibility() != QWindow::Minimized};
    if (!currentlyVisible && m_owner.m_window)
        m_owner.m_scheduler->setWindowSuspended(true);
    else if (currentlyVisible)
        m_owner.m_scheduler->setWindowSuspended(false);
    m_owner.m_windowSuspended = m_owner.m_scheduler->isWindowSuspended();
    m_deviceRecoveryPending = false;
    for (PaneSession& pane : m_owner.m_panes)
    {
        m_owner.bindGraphicsSignals(pane.m_object->paneIndex());
        if (!pane.m_session)
            continue;
        if (m_forceSoftware)
            pane.m_session->setHwDecodePreference(mymedia::engine::HwDecodePreference::Disabled);
        else if (restored)
            pane.m_session->setHwDecodePreference(PaneSession::engineHwPreference(pane.m_hwPreference));
        pane.setActive(pane.m_visible && !m_owner.m_windowSuspended);
    }
}
