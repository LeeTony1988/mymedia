#include "multi_pane_controller.h"
#include "host_d3d11.h"
#include "video_item.h"
#include "vsync_scheduler.h"
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <cmath>
#include <QUrl>
#include <QQuickWindow>
#include <QDebug>

namespace
{
using mymedia::engine::AudioMixMode;
using mymedia::engine::AudioRouter;
using mymedia::engine::AudioTrackId;
using mymedia::engine::kInvalidAudioTrackId;
constexpr int kFocusOnly{static_cast<int>(AudioMixMode::FocusOnly)};
constexpr int kMixAll{static_cast<int>(AudioMixMode::MixAll)};
constexpr double kMaxTrackGain{4.0};
}

MultiPaneController::MultiPaneController(HostD3D11Device* host, QObject* parent)
    : QObject{parent}, m_runtime{std::make_unique<mymedia::engine::EngineRuntime>()},
      m_audioDevice{std::make_unique<mymedia::audio_sdl::SdlAudioDevice>()},
      m_scheduler{std::make_unique<VsyncScheduler>(nullptr, this)}
{
    if (host && host->isValid())
        m_runtime->configureHostD3D11Device(host->device(), host->context());
    mymedia::base::Status status{m_runtime->attachAudioDevice(m_audioDevice.get())};
    if (status.ok())
        status = m_runtime->audioRouter()->start();
    if (!status.ok())
        qWarning() << "Cannot start multi-pane audio:" << QString::fromStdString(status.message);
    applyVisibility();
}

MultiPaneController::~MultiPaneController()
{
    shutdown();
}

int MultiPaneController::layoutCount() const noexcept { return m_layoutCount; }
int MultiPaneController::focusPane() const noexcept { return m_focusPane; }
int MultiPaneController::zoomedPane() const noexcept { return m_zoomedPane; }
int MultiPaneController::audioMixMode() const noexcept { return m_audioMixMode; }

void MultiPaneController::setLayoutCount(int count)
{
    if (count != 1 && count != 4 && count != 9 && count != 16 && count != 32 && count != 64)
        return;
    if (m_layoutCount == count)
        return;
    m_layoutCount = count;
    m_zoomedPane = -1;
    applyVisibility();
    emit layoutCountChanged();
    emit zoomedPaneChanged();
}

void MultiPaneController::setFocusPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes || m_focusPane == index)
        return;
    const int previous{m_focusPane};
    m_focusPane = index;
    if (previous >= 0 && m_panes[previous].session)
        m_panes[previous].session->setPriority(mymedia::engine::DecodePriority::Normal);
    if (m_panes[index].session)
        m_panes[index].session->setPriority(mymedia::engine::DecodePriority::High);
    syncAudioTracks();
    emit focusPaneChanged();
}

void MultiPaneController::toggleZoomPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    m_zoomedPane = m_zoomedPane == index ? -1 : index;
    applyVisibility();
    emit zoomedPaneChanged();
}

bool MultiPaneController::openPane(int index, const QString& path)
{
    if (index < 0 || index >= kMaxMultiPanes || path.isEmpty() || m_shutdown)
        return false;
    closePane(index);
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.session = m_runtime->createSession();
    if (!pane.session)
        return false;
    const QString local{QUrl{path}.isLocalFile() ? QUrl{path}.toLocalFile() : path};
    const mymedia::base::Status opened{pane.session->open(local.toStdString())};
    if (!opened.ok())
    {
        pane.session.reset();
        return false;
    }
    pane.session->setVisible(pane.visible);
    if (m_focusPane < 0)
        setFocusPane(index);
    else
        syncAudioTracks();
    pane.session->setPriority(index == m_focusPane ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal);
    if (!pane.session->start().ok())
    {
        closePane(index);
        return false;
    }
    m_scheduler->registerPane(index, [this, index](double now) { tickPane(index, now); });
    m_scheduler->setPaneVisible(index, pane.visible && pane.item && !pane.paused);
    emit metricsChanged();
    return true;
}

void MultiPaneController::closePane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    m_scheduler->unregisterPane(index);
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (pane.session)
    {
        pane.session->close();
        pane.session.reset();
        pane.audioTrack = kInvalidAudioTrackId;
        syncAudioTracks();
    }
    pane.paused = false;
    if (pane.item)
    {
        pane.item->setPausedSnapshot(false);
        pane.item->clear();
    }
    emit metricsChanged();
}

void MultiPaneController::setPanePaused(int index, bool paused)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.paused = paused;
    if (pane.session)
    {
        if (paused)
            pane.session->pause();
        else
            pane.session->resume();
    }
    if (pane.item)
        pane.item->setPausedSnapshot(paused);
    m_scheduler->setPaneVisible(index, pane.visible && pane.item && !paused);
}

void MultiPaneController::attachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.item = item;
    if (item)
    {
        item->setPaneActive(pane.visible);
        item->setPausedSnapshot(pane.paused);
    }
    m_scheduler->setPaneVisible(index, pane.visible && pane.item && !pane.paused);
}

void MultiPaneController::detachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!item || pane.item == item)
    {
        pane.item = nullptr;
        m_scheduler->setPaneVisible(index, false);
    }
}

void MultiPaneController::setAudioMixMode(int mode)
{
    if ((mode != kFocusOnly && mode != kMixAll) || m_audioMixMode == mode)
        return;
    m_audioMixMode = mode;
    m_runtime->audioRouter()->setMixMode(static_cast<AudioMixMode>(mode));
    syncAudioTracks();
    emit audioMixModeChanged();
}

void MultiPaneController::syncAudioTracks()
{
    if (m_shutdown)
        return;
    AudioRouter& router{*m_runtime->audioRouter()};
    std::array<bool, kMaxMultiPanes> wanted{};
    std::size_t remaining{mymedia::engine::kMaxAudioRouterTracks};
    const auto select = [&](int index) {
        const Pane& pane{m_panes[index]};
        if (remaining && !wanted[index] && pane.visible && !pane.m_muted && pane.session
            && pane.session->mediaInfo().hasAudio())
        {
            wanted[index] = true;
            --remaining;
        }
    };
    if (m_focusPane >= 0)
        select(m_focusPane);
    if (m_audioMixMode == kMixAll)
    {
        for (int index{}; index < kMaxMultiPanes && remaining; ++index)
            select(index);
    }

    // Retire old owners before requesting any of the bounded router slots.
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[index]};
        if (pane.session && !wanted[index] && pane.audioTrack != kInvalidAudioTrackId)
        {
            pane.session->setAudioAudible(false);
            pane.audioTrack = pane.session->audioTrackId();
        }
    }
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        if (!wanted[index])
            continue;
        Pane& pane{m_panes[index]};
        if (pane.audioTrack == kInvalidAudioTrackId)
        {
            pane.session->setAudioAudible(true);
            pane.audioTrack = pane.session->audioTrackId();
        }
        if (pane.audioTrack != kInvalidAudioTrackId)
        {
            router.setTrackGain(pane.audioTrack, pane.m_gain);
            router.setTrackSolo(pane.audioTrack, pane.m_solo);
        }
    }
    const AudioTrackId focus{m_focusPane >= 0 ? m_panes[m_focusPane].audioTrack : kInvalidAudioTrackId};
    router.setFocusTrack(focus);
}

void MultiPaneController::setPaneMuted(int index, bool muted)
{
    if (index >= 0 && index < kMaxMultiPanes)
    {
        m_panes[index].m_muted = muted;
        syncAudioTracks();
    }
}

void MultiPaneController::setPaneSolo(int index, bool solo)
{
    if (index >= 0 && index < kMaxMultiPanes)
    {
        m_panes[index].m_solo = solo;
        syncAudioTracks();
    }
}

void MultiPaneController::setPaneGain(int index, double gain)
{
    if (index >= 0 && index < kMaxMultiPanes && std::isfinite(gain))
    {
        Pane& pane{m_panes[index]};
        pane.m_gain = static_cast<float>(std::clamp(gain, 0.0, kMaxTrackGain));
        if (pane.audioTrack != kInvalidAudioTrackId)
            m_runtime->audioRouter()->setTrackGain(pane.audioTrack, pane.m_gain);
    }
}

void MultiPaneController::tickPane(int index, double steadyNowSec)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!pane.visible || !pane.item || !pane.session || pane.paused)
        return;
    const mymedia::engine::PolledVideoFrame frame{pane.session->pollDueFrame(steadyNowSec)};
    if (frame.result == mymedia::engine::FramePollResult::EndOfStream)
        m_scheduler->setPaneVisible(index, false);
    if (frame.result != mymedia::engine::FramePollResult::FrameReady)
        return;
    if (frame.hasGpuFrame())
        pane.item->submitGpuFrame(frame.gpuFrame);
    else
        pane.item->onVideoFrame(frame.frame);
}

void MultiPaneController::applyVisibility()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[static_cast<std::size_t>(index)]};
        pane.visible = m_zoomedPane >= 0 ? index == m_zoomedPane : index < m_layoutCount;
        if (pane.session)
            pane.session->setVisible(pane.visible);
        if (pane.item)
            pane.item->setPaneActive(pane.visible);
        m_scheduler->setPaneVisible(index, pane.visible && pane.item && !pane.paused);
    }
    syncAudioTracks();
}

int MultiPaneController::runtimeActiveSessions() const { return static_cast<int>(m_runtime->stats().activeSessions); }
int MultiPaneController::runtimeVisibleSessions() const { return static_cast<int>(m_runtime->stats().visibleSessions); }
int MultiPaneController::runtimeHwSessions() const { return static_cast<int>(m_runtime->stats().activeHwSessions); }
int MultiPaneController::runtimeDegradedSessions() const { return static_cast<int>(m_runtime->stats().degradedSessionCount); }
double MultiPaneController::audioCallbackP99Us() const { return m_runtime->audioRouter()->stats().callbackDurationP99Us; }
qulonglong MultiPaneController::audioUnderrunCount() const { return m_runtime->audioRouter()->stats().underrunCount; }
double MultiPaneController::workingSetMiB() const { return static_cast<double>(m_runtime->stats().processWorkingSetBytes) / (1024.0 * 1024.0); }

QString MultiPaneController::osdMetricsSummary() const
{
    return QStringLiteral("Sessions %1 / visible %2 / HW %3 / degraded %4 / audio p99 %5 us / %6 MiB")
        .arg(runtimeActiveSessions()).arg(runtimeVisibleSessions()).arg(runtimeHwSessions())
        .arg(runtimeDegradedSessions()).arg(audioCallbackP99Us(), 0, 'f', 1).arg(workingSetMiB(), 0, 'f', 1);
}

void MultiPaneController::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;
    m_runtime->audioRouter()->stop();
    for (int index{}; index < kMaxMultiPanes; ++index)
        closePane(index);
    m_runtime->shutdown();
    m_runtime->detachAudioDevice();
}

void MultiPaneController::attachWindow(QQuickWindow* window)
{
    m_scheduler->setWindow(window);
}
