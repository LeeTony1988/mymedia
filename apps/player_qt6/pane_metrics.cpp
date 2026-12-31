#include "multi_pane_controller.h"
#include "vsync_scheduler.h"
#include <QQuickWindow>
#include <algorithm>
#include <chrono>
#include <cmath>

namespace
{
using mymedia::engine::AudioMixMode;
using mymedia::engine::kInvalidAudioTrackId;
constexpr int kMixAll{static_cast<int>(AudioMixMode::MixAll)};
constexpr double kBytesPerKiB{1024.0};
constexpr double kBytesPerMiB{kBytesPerKiB * kBytesPerKiB};
constexpr int kPercent{100};
constexpr int kCentiseconds{100};
constexpr int kSecondsPerMinute{60};
constexpr int kClockDigits{2};
constexpr int kRatePrecision{1};
constexpr int kPlaybackRatePrecision{2};
constexpr double kMillisecondsPerSecond{1000.0};
QString tierName(mymedia::engine::DecodeTier tier)
{
    using mymedia::engine::DecodeTier;
    switch (tier)
    {
    case DecodeTier::DropNonRef:
        return PlayerKeys::kDropNonRef;
    case DecodeTier::KeyFrameOnly:
        return PlayerKeys::kKeyFrameOnly;
    case DecodeTier::Suspended:
        return PlayerKeys::kSuspended;
    default:
        return PlayerKeys::kFull;
    }
}

} // namespace

std::shared_ptr<mymedia::engine::PlaybackSession> MultiPaneController::sessionSnapshot(int index) const
{
    if (index < 0 || index >= kMaxMultiPanes)
        return {};
    std::lock_guard lock{m_sessionMutex};
    return m_panes[index].m_session;
}

std::optional<mymedia::engine::PlaybackSessionStats> MultiPaneController::paneSessionStats(int index) const
{
    const std::shared_ptr<mymedia::engine::PlaybackSession> session{sessionSnapshot(index)};
    if (!session)
        return std::nullopt;
    return session->stats();
}

std::optional<mymedia::engine::HwDecodeTelemetry> MultiPaneController::paneHardwareTelemetry(int index) const
{
    const std::shared_ptr<mymedia::engine::PlaybackSession> session{sessionSnapshot(index)};
    if (!session)
        return std::nullopt;
    return session->hwDecodeTelemetry();
}

uint32_t MultiPaneController::outstandingLeases() const
{
    return m_runtime->outstandingLeases();
}

int MultiPaneController::runtimeActiveSessions() const
{
    return static_cast<int>(m_runtime->activeSessionCount());
}
int MultiPaneController::runtimeVisibleSessions() const
{
    return static_cast<int>(m_runtime->visibleSessionCount());
}
int MultiPaneController::runtimeHwSessions() const
{
    return static_cast<int>(m_runtimeStats.activeHwSessions);
}
int MultiPaneController::runtimeDegradedSessions() const
{
    return static_cast<int>(m_runtimeStats.degradedSessionCount);
}
double MultiPaneController::audioCallbackP99Us() const
{
    return m_audioStats.callbackDurationP99Us;
}
qulonglong MultiPaneController::audioUnderrunCount() const
{
    return m_audioStats.underrunCount;
}
double MultiPaneController::workingSetMiB() const
{
    return static_cast<double>(m_runtimeStats.processWorkingSetBytes) / kBytesPerMiB;
}

void MultiPaneController::sampleRuntimeStats()
{
    m_runtimeStats = m_runtime->stats();
    m_audioStats = m_runtime->audioRouter()->stats();
}

void MultiPaneController::refreshMetrics()
{
    checkGraphicsDevice();
    if (m_recovery.pending())
        return;
    bool routingChanged{};
    const AudioTargets wanted{m_audioAvailable ? audioTargets() : AudioTargets{}};
    for (Pane& pane : m_panes)
    {
        if (!pane.m_session)
            continue;
        const std::shared_ptr<mymedia::engine::PlaybackSession> session{pane.m_session};
        const uint64_t generation{pane.m_sessionGeneration};
        const bool changed{pane.refreshMedia()};
        if (pane.m_session != session || pane.m_sessionGeneration != generation)
            continue;
        if (changed || session->audioTrackId() != pane.m_audioTrack)
            routingChanged = true;
        if (wanted[pane.m_object->paneIndex()] && pane.m_info.hasAudio() && pane.m_audioTrack == kInvalidAudioTrackId
            && (pane.m_object->playing() || pane.m_paused))
            routingChanged = true;
        if (pane.m_paused && pane.m_visible && !m_windowSuspended && pane.m_item)
        {
            if (!pane.m_item->hasFrame())
                pane.restorePausedFrame();
            if (pane.m_waitForLanding)
            {
                const double now{std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count()};
                pane.tick(now);
            }
            if (!pane.m_waitForLanding && pane.m_item && pane.m_item->hasFrame())
            {
                const VideoItem::PausedFrame snapshot{pane.m_item->pausedFrame()};
                if (snapshot.slot || snapshot.frame.valid())
                    pane.m_pausedFrame = snapshot;
            }
        }
        if (pane.m_session != session || pane.m_sessionGeneration != generation)
            continue;
        const mymedia::engine::PlaybackSessionStats stats{session->stats()};
        if (!pane.acceptStats(stats))
            continue;
        PaneObject::Snapshot snapshot{pane.m_object->snapshot()};
        if (pane.m_object->paneIndex() != m_dragPane && mymedia::engine::isValidPts(stats.masterClockSec))
            snapshot.positionSec = std::max(0.0, stats.masterClockSec - pane.m_info.startSec);
        snapshot.hwActive = stats.hardwareDecode;
        snapshot.decodeTierName = tierName(stats.decodeTier);
        pane.m_object->applySnapshot(snapshot);
        if (pane.m_session != session || pane.m_sessionGeneration != generation)
            continue;
        updateScheduling(pane.m_object->paneIndex());
        const double elapsed{pane.m_sampleClock.restart() / kMillisecondsPerSecond};
        const quint64 rendered{pane.m_item ? pane.m_item->renderedFrames() : 0};
        if (elapsed > 0)
        {
            pane.m_decodeFps = stats.decodedVideoFrames >= pane.m_decoded ? (stats.decodedVideoFrames - pane.m_decoded) / elapsed : 0.0;
            pane.m_renderFps = rendered >= pane.m_rendered ? (rendered - pane.m_rendered) / elapsed : 0.0;
        }
        pane.m_decoded = stats.decodedVideoFrames;
        pane.m_rendered = rendered;
    }
    if (routingChanged)
        syncAudioTracks();
    sampleRuntimeStats();
    refreshOsd();
    emit metricsChanged();
}

void MultiPaneController::refreshOsd()
{
    const QString summary{m_osdVisible ? osdMetricsSummary() : QString{}};
    if (m_osdSummary != summary)
    {
        m_osdSummary = summary;
        emit osdSummaryChanged();
    }
}

QString MultiPaneController::osdMetricsSummary() const
{
    if (!m_osdVisible)
        return {};
    using namespace mymedia::engine;
    const SourceManagerStats direct{m_ffmpegSourceManager ? m_ffmpegSourceManager->stats() : SourceManagerStats{}};
    SourceManagerStats protocol{};
#if MYMEDIA_HAS_PROTOCOL
    if (m_protocolSourceManager)
        protocol = m_protocolSourceManager->stats();
#endif
    const EngineRuntimeStats& runtime{m_runtimeStats};
    const AudioRouterStats& audio{m_audioStats};
    const Pane& pane{m_panes[m_focusPane]};
    const PlaybackSessionStats stats{pane.m_session ? pane.m_session->stats() : PlaybackSessionStats{}};
    const auto rate{[](double value) { return QString::number(value, 'f', kRatePrecision); }};
    const auto codec{[](const std::string& name) { return name.empty() ? QStringLiteral("-") : QString::fromStdString(name); }};
    const qint64 ticks{qRound64(positionSec() * kCentiseconds)};
    QString formattedSpeed{QString::number(pane.m_playbackRate, 'f', kPlaybackRatePrecision)};
    while (formattedSpeed.endsWith(QLatin1Char('0')))
        formattedSpeed.chop(1);
    if (formattedSpeed.endsWith(QLatin1Char('.')))
        formattedSpeed.chop(1);
    formattedSpeed += QLatin1Char('x');
    const QString clock{QStringLiteral("%1:%2.%3")
            .arg(ticks / kCentiseconds / kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks / kCentiseconds % kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks % kCentiseconds, kClockDigits, 10, QLatin1Char('0'))};
    const QString backend{m_streamBackend == PlayerKeys::kProtocol ? tr("Protocol") : tr("FFmpeg")};
    const QString mode{m_audioMixMode == kMixAll ? tr("MixAll") : tr("FocusOnly")};
    const QString source{pane.m_object->displaySource().isEmpty() ? QStringLiteral("-") : pane.m_object->displaySource()};
    QString audioState{};
    switch (stats.audioState)
    {
    case AudioActivationState::Active:
        audioState = tr("Active");
        break;
    case AudioActivationState::WarmingUp:
        audioState = tr("Warming up");
        break;
    case AudioActivationState::Draining:
        audioState = tr("Draining");
        break;
    default:
        audioState = tr("Dormant");
        break;
    }
    QStringList lines{};
    lines << tr("[Global Runtime]")
          << tr("Layout: %1 (Active %2 / Visible %3 / Hidden %4)").arg(m_layoutCount).arg(runtime.activeSessions).arg(runtime.visibleSessions).arg(hiddenActiveCount())
          << tr("Decode: HW %1 / SW %2 / Degraded %3 | RHI: %4").arg(runtime.activeHwSessions).arg(runtime.activeSessions - std::min<std::size_t>(runtime.activeSessions, runtime.activeHwSessions)).arg(runtime.degradedSessionCount).arg(rhiBackend())
          << tr("Audio: %1 | P99 %2 us | Underrun %3").arg(mode, rate(audio.callbackDurationP99Us)).arg(audio.underrunCount)
          << tr("Memory: Working Set %1 MiB | Queued %2 MiB").arg(rate(runtime.processWorkingSetBytes / kBytesPerMiB), rate(runtime.totalQueuedPacketBytes / kBytesPerMiB))
          << tr("Source: %1 | Upstream %2 | Merged %3 | Hubs %4 (Reuse %5 / Subs %6)").arg(backend).arg(direct.totalUpstreamOpens + protocol.totalUpstreamOpens).arg(direct.mergedWaiters + protocol.mergedWaiters).arg(direct.activeLiveHubs + protocol.activeLiveHubs).arg(direct.totalLiveReuses + protocol.totalLiveReuses).arg(direct.activeLiveSubscribers + protocol.activeLiveSubscribers)
          << QString{}
          << tr("[Focus Pane #%1]").arg(m_focusPane + 1)
          << tr("Source: %1").arg(source + (isLive() ? tr(" (LIVE)") : QString{}))
          << tr("Codec: Video %1 / Audio %2").arg(codec(pane.m_info.video.codec), codec(pane.m_info.audio.codec))
          << tr("State: %1 | %2 | Tier: %3").arg(pane.m_object->displayState(), stats.hardwareDecode ? tr("HW (D3D11VA)") : tr("SW"), pane.m_object->displayTier())
          << tr("Rate: Decode %1 fps | Render %2 fps | Drop %3").arg(rate(pane.m_decodeFps), rate(pane.m_renderFps)).arg(stats.droppedVideoFrames)
          << tr("Buffer: Packets %1 (%2 KiB) | Audio: %3 (Gain %4%, Boost %5)")
                 .arg(stats.queuedPacketItems).arg(rate(stats.queuedPacketBytes / kBytesPerKiB)).arg(audioState)
                 .arg(qRound(PaneSession::effectiveGain(pane.m_gain, pane.m_gainBoost) * kPercent))
                 .arg(pane.m_gainBoost ? tr("On") : tr("Off"))
          << tr("Clock: %1 | Speed: %2 | Epoch %3").arg(clock, formattedSpeed).arg(stats.streamEpoch);
    return lines.join('\n');
}
