#include "playback_session_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr double kPresentEarlyToleranceSec{0.008};
constexpr double kSeekPrerollToleranceSec{0.001};
constexpr std::size_t kResyncScanLimit{1024U};
constexpr double kCorrectionLagSec{0.150};
constexpr double kMaxClockCorrectionSec{0.050};
constexpr double kCycleCorrectionLimitSec{0.250};
constexpr std::chrono::seconds kCorrectionInterval{2};
constexpr double kMillisecondsPerSecond{1000.0};
constexpr std::size_t kFocusUrgentReserveFrames{1U};
} // namespace

void SessionVideo::resetLocked(GpuRetirement& retire)
{
    releaseQueuedGpuFramesLocked(false, retire);
    m_track.reset();
    m_skipVideoUntilKey = false;
    m_resyncScanned = 0;
    resetTierLocked();
    m_pendingConversion.reset();
    m_lastVideoEndPts = kInvalidPts;
    m_frames.clear();
    updateUrgencyLocked();
    m_lastPreroll.reset();
    m_landing = false;
}

void SessionVideo::updateUrgencyLocked() noexcept
{
    if (const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)})
    {
        // Keep one frame in reserve for the focus route. Readback and
        // B-frame reordering can each consume a full presentation tick.
        const std::size_t reserve{m_priority.load() == DecodePriority::High ? kFocusUrgentReserveFrames : 0U};
        strand->setUrgent(!m_session.m_closing && m_session.m_state == PlayerState::Playing && m_session.m_visible
            && m_session.m_info.hasVideo() && m_frames.size() <= reserve);
    }
}

void SessionVideo::wakeVideo(bool control)
{
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)};
    if (!strand || m_session.m_closing)
        return;
    if (control)
        strand->notifyControlWorkAvailable(m_session.m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire));
    else
        strand->notifyWorkAvailable(m_session.m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire), m_priority.load());
}

void SessionVideo::resetTierLocked() noexcept
{
    m_lagRescue = {};
    m_ringEmptySince = {};
    m_session.m_counters.clockLagMs = m_session.m_counters.ringEmptyMs = 0.0;
    if (!m_session.m_visible || m_tierPolicy == DecodeTierPolicy::LockSuspended)
        m_session.m_counters.decodeTier = DecodeTier::Suspended;
    else if (m_tierPolicy == DecodeTierPolicy::LockKeyFrameOnly)
        m_session.m_counters.decodeTier = DecodeTier::KeyFrameOnly;
    else if (m_tierPolicy == DecodeTierPolicy::LockNonRef)
        m_session.m_counters.decodeTier = DecodeTier::DropNonRef;
    else
        m_session.m_counters.decodeTier = DecodeTier::Full;
}

// Only state transitions and event ordering are protected by the session
// mutex. Observers may immediately re-enter all query methods.

bool SessionVideo::scanningForKeyLocked() const
{
    return m_skipVideoUntilKey && m_resyncScanned < kResyncScanLimit;
}

// Only an unconsumed seek landing (or its EOF preroll candidate)
// may pin a shared output while playback is paused.
void SessionVideo::releaseQueuedGpuFramesLocked(bool keepLanding, GpuRetirement& retire)
{
    std::deque<VideoFrame>::iterator first{m_frames.begin()};
    if (keepLanding && m_landing && first != m_frames.end())
        ++first;
    const auto leased{[](const VideoFrame& frame) { return frame.gpuFrame.frameLease != nullptr; }};
    for (std::deque<VideoFrame>::iterator frame{first}; frame != m_frames.end();)
    {
        if (leased(*frame))
        {
            retire.take(*frame);
            frame = m_frames.erase(frame);
        }
        else
            ++frame;
    }
    if (m_lastPreroll && leased(*m_lastPreroll)
        && !(keepLanding && !m_landing && m_session.m_seekPendingEpoch == m_session.m_epoch))
    {
        retire.take(m_lastPreroll);
        m_lastPreroll.reset();
    }
    if (m_pendingConversion && leased(*m_pendingConversion))
    {
        retire.take(m_pendingConversion);
        m_pendingConversion.reset();
    }
    updateUrgencyLocked();
}

void SessionVideo::releaseHwSlotLocked() noexcept
{
    if (std::exchange(m_hwSlotHeld, false))
    {
        m_session.m_services->m_hwDevice->releaseHwSlot();
        m_hwSlotReleased = true;
    }
}

void SessionVideo::updateHardwareLocked(const HwDecodeTelemetry& telemetry)
{
    m_hwTelemetry = telemetry;
    m_session.m_counters.hardwareDecode = telemetry.state == HwDecodeState::HwActive;
    if (!m_session.m_counters.hardwareDecode)
        releaseHwSlotLocked();
    // Hiding a hardware stream releases its slot, but the teardown
    // quantum still belongs on its current worker group.
    if (!m_session.m_visible && !m_session.m_closing)
        return;
    m_domain.store(m_session.m_counters.hardwareDecode ? DecodeDomain::HardwareSubmit : DecodeDomain::SoftwareCompute,
        std::memory_order_release);
}

bool SessionVideo::wantsHardwareLocked() const noexcept
{
    return !m_session.m_closing && m_failedDeviceGeneration != m_session.m_services->m_hwDevice->generation()
        && m_session.m_visible && m_session.m_state == PlayerState::Playing && m_priority.load() == DecodePriority::High
        && m_hwPreference != HwDecodePreference::Disabled && m_session.m_counters.decodeTier != DecodeTier::Suspended
        && m_hwTelemetry.state == HwDecodeState::SwFallbackActive && m_hwTelemetry.rejectedOverCapacity;
}

void SessionVideo::notifyWaitingFocus(const Impl* notified)
{
    try
    {
        for (const std::shared_ptr<PlaybackSession>& session : m_session.m_services->sessionSnapshot())
        {
            const std::shared_ptr<Impl>& focus{session->m_impl};
            if (focus.get() == &m_session || focus.get() == notified || focus->m_video.m_priority.load() != DecodePriority::High)
                continue;
            {
                std::lock_guard lock{focus->m_mutex};
                if (!focus->m_video.wantsHardwareLocked())
                    continue;
                focus->m_video.m_checkFocus = true;
            }
            focus->m_video.wakeVideo(true);
        }
    }
    catch (...) {}
}

SessionVideo::YieldRank SessionVideo::yieldRankLocked() const noexcept
{
    const DecodePriority priority{m_priority.load()};
    if (m_session.m_closing || !m_hwSlotHeld || !m_session.m_counters.hardwareDecode || priority == DecodePriority::High)
        return YieldRank::Ineligible;
    if (m_session.m_state != PlayerState::Playing)
        return m_session.m_state == PlayerState::Idle ? YieldRank::Ineligible : YieldRank::Idle;
    return priority == DecodePriority::Low ? YieldRank::Low : YieldRank::Normal;
}

// Registry and candidate locks never overlap with the requesting session.
void SessionVideo::requestHardwareSlot()
{
    const std::vector<std::shared_ptr<PlaybackSession>> sessions{m_session.m_services->sessionSnapshot()};
    for (const YieldRank rank : {YieldRank::Idle, YieldRank::Low, YieldRank::Normal})
    {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
        {
            const std::shared_ptr<Impl>& candidate{session->m_impl};
            if (candidate.get() == &m_session)
                continue;
            {
                std::lock_guard lock{candidate->m_mutex};
                if (candidate->m_video.yieldRankLocked() != rank)
                    continue;
                candidate->m_video.m_yieldTo = m_session.weak_from_this();
            }
            candidate->m_video.wakeVideo(true);
            return;
        }
    }
}

// This runs on the holder's strand even for Opened, EOF and Error.
// Only inspect the requesting session before taking the holder's locks.
void SessionVideo::yieldHardwareSlot(const std::shared_ptr<Impl>& focus)
{
    {
        std::lock_guard lock{focus->m_mutex};
        if (!focus->m_video.wantsHardwareLocked() || m_session.m_services->m_hwDevice->hasAvailableSlot())
            return;
    }
    {
        std::lock_guard videoLock{m_videoGate};
        std::unique_lock lock{m_session.m_mutex};
        if (yieldRankLocked() == YieldRank::Ineligible)
            return;
        m_waitingForKeyFrame = true;
        m_track.m_mayReceive = false;
        if (m_session.m_state == PlayerState::Playing && m_session.m_info.hasVideo() && m_session.m_sourceError.ok())
        {
            // Reopen on this strand before publishing the released slot.
            // Do not hold the session lock across driver or codec calls.
            const StreamEpoch epoch{m_session.m_epoch};
            const MediaInfo info{m_session.m_info};
            m_reconfigureVideo = false;
            m_flushVideo = false;
            lock.unlock();
            const Status status{m_session.openDecoders(info, false, true)};
            lock.lock();
            if (!status.ok() && m_session.m_epoch == epoch && !m_session.m_closing)
                m_session.m_sourceError = status;
        }
        else
        {
            m_videoDecoder.close();
            updateHardwareLocked({});
            m_reconfigureVideo = true;
            m_reopenAfterYield = true;
        }
        m_hwSlotReleased = false;
    }
    focus->m_video.m_checkFocus = true;
    focus->m_video.wakeVideo(true);
    notifyWaitingFocus(focus.get());
}

Status SessionVideo::openVideo(CodecInput input, double fps, int threads, bool yieldHardware)
{
    EngineRuntimeConfig config{};
    {
        std::lock_guard lock{m_session.m_services->m_mutex};
        config = m_session.m_services->m_config;
    }
    HwDecodePreference preference{};
    HwDeviceContextPtr reserved{};
    GpuInteropMode interop{config.enableZeroCopy && m_session.m_services->m_hwDevice->hasHostDevice()
            ? GpuInteropMode::ZeroCopyD3D11 : GpuInteropMode::CpuOnly};
    {
        std::unique_lock lock{m_session.m_mutex};
        if (!m_session.m_visible || m_session.m_closing)
        {
            lock.unlock();
            m_videoDecoder.close();
            lock.lock();
            updateHardwareLocked({});
            return Status::Ok();
        }
        preference = m_failedDeviceGeneration == m_session.m_services->m_hwDevice->generation()
            ? HwDecodePreference::Disabled : m_hwPreference;
        if (m_legacyVideoSink)
        {
            interop = GpuInteropMode::CpuOnly;
            if (preference == HwDecodePreference::Auto)
                preference = HwDecodePreference::Disabled;
        }
        if (!yieldHardware && preference != HwDecodePreference::Disabled)
        {
            if (!m_hwSlotHeld)
                m_hwSlotHeld = m_session.m_services->m_hwDevice->tryAcquireHwSlot();
            if (m_hwSlotHeld)
                reserved = m_session.m_services->m_hwDevice;
        }
    }
    const Status status{m_videoDecoder.open(input, fps, threads, std::move(reserved), preference, interop,
                                            config.adapterLuid, config.enableZeroCopyP010)};
    std::unique_lock lock{m_session.m_mutex};
    if (!m_session.m_visible || m_session.m_closing)
    {
        // Visibility can change while the driver allocates its surfaces.
        lock.unlock();
        m_videoDecoder.close();
        lock.lock();
        updateHardwareLocked({});
        return Status::Ok();
    }
    updateHardwareLocked(m_videoDecoder.telemetry());
    m_softwareThreads = m_session.m_counters.hardwareDecode ? 0 : m_videoDecoder.threadCount();
    m_requestedSoftwareThreads = threads;
    if (!yieldHardware && wantsHardwareLocked())
        m_checkFocus = true;
    return status;
}

bool SessionVideo::videoReadyLocked() const
{
    const std::size_t capacity{m_frameCapacity};
    return m_session.m_info.hasVideo() && m_session.m_visible && m_session.m_counters.decodeTier != DecodeTier::Suspended
        && m_frames.size() < capacity
        && (m_session.m_state == PlayerState::Playing || m_session.m_seekPendingEpoch == m_session.m_epoch)
        && (m_pendingConversion || m_track.ready(m_session.m_eof));
}

// Called under the video gate. Keep packet queues, audio and epoch intact.
Status SessionVideo::recoverSoftwareVideo(const HwDecodeTelemetry& telemetry)
{
    GpuRetirement retire{m_session.m_services};
    MediaInfo info{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.m_closing)
            return Status::Ok();
        m_failedDeviceGeneration = m_session.m_services->m_hwDevice->generation();
        updateHardwareLocked(telemetry);
        releaseQueuedGpuFramesLocked(false, retire);
        m_track.reset();
        m_waitingForKeyFrame = true;
        m_landing = false;
        m_lastVideoEndPts = kInvalidPts;
        info = m_session.m_info;
    }

    const int threads{m_session.codecThreads()};
    const CodecInput input{m_session.m_fileSource ? CodecInput{m_session.m_fileSource->videoStream()} : CodecInput{info.video}};
    const Status status{m_videoDecoder.reopenSoftware(input, threads)};
    if (status.ok())
    {
        std::lock_guard lock{m_session.m_mutex};
        m_softwareThreads = m_videoDecoder.threadCount();
        m_requestedSoftwareThreads = threads;
        m_videoDecoder.setDecodeTier(m_session.m_counters.decodeTier);
    }
    return status;
}

void SessionVideo::decodeVideo(StreamEpoch epoch)
{
    GpuRetirement retire{m_session.m_services};
    std::unique_lock videoLock{m_videoGate};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || m_flushVideo || m_reconfigureVideo || !videoReadyLocked())
            return;
        m_videoDecoder.setDecodeTier(m_session.m_counters.decodeTier);
    }
    VideoFrame frame{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || m_flushVideo)
            return;
        if (m_pendingConversion)
        {
            if (DecodeScheduler::currentDomain() != DecodeDomain::SoftwareCompute)
            {
                m_domain = DecodeDomain::SoftwareCompute;
                return;
            }
            frame = std::move(*m_pendingConversion);
            m_pendingConversion.reset();
        }
    }
    Status status{};
    if (!frame.valid())
        status = m_session.decodeStep(epoch, m_track, m_videoDecoder, frame);
    if (status.ok() && frame.data[0] && !frame.gpuFrame.valid()
        && frame.format != PixelFormat::Yuv420p && frame.format != PixelFormat::Nv12)
    {
        // At most one pending conversion per session. Keep the same serial
        // strand across the pool hop so seek/close cannot overtake the work.
        if (DecodeScheduler::currentDomain() != DecodeDomain::SoftwareCompute)
        {
            std::lock_guard lock{m_session.m_mutex};
            if (m_session.currentLocked(epoch) && !m_flushVideo)
            {
                m_pendingConversion = std::move(frame);
                m_domain = DecodeDomain::SoftwareCompute;
            }
            return;
        }
        VideoFrame converted{};
        status = m_converter.convert(frame, PixelFormat::Yuv420p, converted);
        frame = std::move(converted);
    }
    const HwDecodeTelemetry telemetry{m_videoDecoder.telemetry()};
    if (status.code == ErrorCode::ResourceExhausted && telemetry.state == HwDecodeState::HwActive)
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.currentLocked(epoch) && m_session.m_visible && !m_flushVideo)
        {
            ++m_session.m_counters.droppedVideoFrames;
            m_track.m_mayReceive = true;
            m_domain = DecodeDomain::HardwareSubmit;
            updateHardwareLocked(telemetry);
        }
        return;
    }
    if (status.code == ErrorCode::HardwareDecodeUnavailable)
    {
        const Status recovery{recoverSoftwareVideo(telemetry)};
        if (!recovery.ok())
        {
            videoLock.unlock();
            m_session.fail(recovery, epoch);
        }
        return;
    }
    if (!status.ok() && status.code != ErrorCode::EndOfFile)
    {
        videoLock.unlock();
        m_session.fail(status, epoch);
        return;
    }

    std::lock_guard lock{m_session.m_mutex};
    if (!m_session.currentLocked(epoch) || m_flushVideo || !m_session.m_visible)
        return;
    // A pause can race with a decoder quantum. Do not publish a newly
    // decoded frame after the paused state has released queued leases.
    if (m_session.m_state == PlayerState::Paused && m_session.m_seekPendingEpoch == kInvalidEpoch
        && !(m_session.m_counters.presentedVideoFrames == 0U && m_landing))
        return;
    if (m_session.m_counters.hardwareDecode && telemetry.state != HwDecodeState::HwActive)
    {
        m_softwareThreads = m_videoDecoder.threadCount();
        m_requestedSoftwareThreads = m_softwareThreads;
    }
    updateHardwareLocked(telemetry);
    const auto periodSec{[this](const VideoFrame& picture) {
        return picture.durationSec > 0.0 ? picture.durationSec
            : (m_session.m_info.video.fps > 0.0 ? 1.0 / m_session.m_info.video.fps : 0.0);
    }};
    if (status.code == ErrorCode::EndOfFile)
    {
        m_track.m_drained = true;
        resetTierLocked();
        if (!m_lastPreroll)
        {
            if (m_session.m_seekPendingEpoch == epoch)
            {
                m_session.m_seekPrerollTargetSec = kInvalidPts;
                m_landing = false;
                m_session.completeSeekLocked(m_session.m_seekTargetSec);
            }
            return;
        }
        frame = std::move(*m_lastPreroll);
        m_lastPreroll.reset();
    }
    else
    {
        if (!frame.valid())
            return;
        ++m_session.m_counters.decodedVideoFrames;
        if (!isValidPts(frame.ptsSec))
            frame.ptsSec = m_nextVideoPts;
        m_nextVideoPts = frame.ptsSec + periodSec(frame);
        if (isValidPts(m_session.m_seekPrerollTargetSec) && frame.ptsSec < m_session.m_seekPrerollTargetSec - kSeekPrerollToleranceSec)
        {
            if (m_lastPreroll)
                ++m_session.m_counters.droppedVideoFrames;
            retire.take(m_lastPreroll);
            m_lastPreroll = std::move(frame);
            return;
        }
        if (m_lastPreroll)
        {
            ++m_session.m_counters.droppedVideoFrames;
            retire.take(m_lastPreroll);
            m_lastPreroll.reset();
        }
    }

    frame.epoch = epoch;
    frame.gpuFrame.epoch = epoch;
    const double pts{frame.ptsSec};
    // The picture remains on time through the end of its display period.
    m_lastVideoEndPts = pts + periodSec(frame);
    m_ringEmptySince = {};
    const std::deque<VideoFrame>::iterator position{std::upper_bound(m_frames.begin(), m_frames.end(), pts, [](double time, const VideoFrame& value) {
        return time < value.ptsSec;
    })};
    m_frames.insert(position, std::move(frame));
    updateUrgencyLocked();
    if (m_session.m_seekPendingEpoch == epoch)
    {
        m_landing = true;
        if (m_session.m_state == PlayerState::Paused || !isValidPts(m_session.m_seekPrerollTargetSec))
            m_session.m_clocks.resetForEpoch(epoch, pts, m_session.m_state == PlayerState::Paused);
        m_session.completeSeekLocked(pts);
    }
    m_session.m_seekPrerollTargetSec = kInvalidPts;
}

void SessionVideo::updateLagLocked(double clock)
{
    if (!m_session.m_visible || !m_session.m_info.hasVideo() || m_session.m_state != PlayerState::Playing)
        return;
    if (m_track.m_drained || (m_session.m_eof && m_frames.empty()))
    {
        resetTierLocked();
        return;
    }
    const Clock::time_point now{Clock::now()};
    const double pts{m_frames.empty() ? m_lastVideoEndPts : m_frames.front().ptsSec};
    const double rateScale{std::max(kDefaultPlaybackRate, m_session.m_playbackRate)};
    m_session.m_counters.clockLagMs = isValidPts(clock) && isValidPts(pts)
        ? std::max(0.0, (clock - pts) / rateScale * kMillisecondsPerSecond) : 0.0;
    if (m_frames.empty() && isValidPts(m_lastVideoEndPts))
    {
        if (m_ringEmptySince == Clock::time_point{})
            m_ringEmptySince = now;
        m_session.m_counters.ringEmptyMs = std::chrono::duration<double, std::milli>{now - m_ringEmptySince}.count();
    }
    else
        m_session.m_counters.ringEmptyMs = 0.0;
    if (m_tierPolicy == DecodeTierPolicy::Auto)
        m_session.m_counters.decodeTier = m_lagRescue.update(m_session.m_counters.clockLagMs, now);
}

void SessionVideo::clearVideoQueuesLocked(GpuRetirement& retire)
{
    releaseQueuedGpuFramesLocked(false, retire);
    if (!m_session.m_visible && !m_retiredVideo && (!m_frames.empty() || !m_session.m_audio.m_audioHistory.empty() || !m_track.m_packets.empty()))
    {
        // AVPacket buffers and software frames can be expensive to free.
        // Keep at most one detached batch until the next control quantum.
        try
        {
            auto retired{std::make_unique<RetiredVideo>()};
            retired->m_packets = m_track.m_packets.takeAll();
            if (!m_session.m_audio.m_audible)
                retired->m_history.swap(m_session.m_audio.m_audioHistory);
            retired->m_frames.swap(m_frames);
            m_retiredVideo = std::move(retired);
        }
        catch (...)
        {
            m_frames.clear();
            m_track.m_packets.clear();
            if (!m_session.m_audio.m_audible)
                m_session.m_audio.m_audioHistory.clear();
        }
    }
    else
    {
        m_frames.clear();
        m_track.m_packets.clear();
        if (!m_session.m_audio.m_audible)
            m_session.m_audio.m_audioHistory.clear();
    }
    if (!m_session.m_audio.m_audible)
        m_session.m_audio.m_audioHistoryBytes = 0;
    m_lastPreroll.reset();
    m_pendingConversion.reset();
    updateUrgencyLocked();
}

void SessionVideo::runQuantum()
{
    StreamEpoch epoch{};
    Status error{};
    bool flush{};
    bool reconfigure{};
    DecodeTier tier{};
    MediaInfo info{};
    bool requestSlot{};
    bool yieldHardware{};
    bool recoverDevice{};
    bool recoverSeek{};
    double recoverSeekTarget{kInvalidPts};
    {
        std::unique_lock lock{m_session.m_mutex};
        if (m_session.m_closing)
            return;
        if (m_retiredVideo || m_session.m_pendingVisibleRestore)
        {
            std::unique_ptr<RetiredVideo> retired{std::move(m_retiredVideo)};
            lock.unlock();
            retired.reset();
            m_session.dispatchVisibleRestore();
            lock.lock();
            if (m_session.m_closing)
                return;
        }
        if (const std::shared_ptr<Impl> focus{m_yieldTo.lock()})
        {
            m_yieldTo.reset();
            lock.unlock();
            yieldHardwareSlot(focus);
            lock.lock();
            if (m_session.m_closing)
                return;
        }
        epoch = m_session.m_epoch;
        error = m_session.m_sourceError;
        // A software route must not queue behind unrelated D3D11 submits.
        // Drop the session lock around the driver query and recheck intent.
        bool deviceRemoved{};
        if (m_hwSlotHeld || m_session.m_counters.hardwareDecode || (m_reconfigureVideo && m_failedDeviceGeneration))
        {
            lock.unlock();
            deviceRemoved = m_session.m_services->m_hwDevice->isDeviceRemoved();
            lock.lock();
            if (m_session.m_closing || m_session.m_epoch != epoch)
                return;
        }
        const bool publishedHardware{m_hwSlotHeld || m_session.m_counters.hardwareDecode};
        if ((!m_session.m_visible && (publishedHardware || m_reconfigureVideo))
            || ((deviceRemoved || (m_reconfigureVideo && !active(m_session.m_state))) && publishedHardware))
        {
            lock.unlock();
            std::unique_lock videoLock{m_videoGate};
            lock.lock();
            if (m_session.m_closing || m_session.m_epoch != epoch)
                return;
            if (!m_session.m_visible || !active(m_session.m_state))
            {
                GpuRetirement retire{m_session.m_services};
                // Preserve a reopen intent for start/replay after an idle
                // device loss. A later show also schedules reconfiguration.
                m_reconfigureVideo = m_session.m_visible;
                m_flushVideo = false;
                m_waitingForKeyFrame = true;
                if (deviceRemoved && publishedHardware)
                    m_failedDeviceGeneration = m_session.m_services->m_hwDevice->generation();
                lock.unlock();
                m_videoDecoder.close();
                lock.lock();
                if (deviceRemoved)
                    releaseQueuedGpuFramesLocked(false, retire);
                updateHardwareLocked({});
                videoLock.unlock();
                m_session.publishChanges(lock);
                if (!error.ok())
                {
                    lock.unlock();
                    m_session.fail(error, epoch);
                    m_session.deliverEvents();
                }
                return;
            }
            videoLock.unlock();
        }
        if (error.ok() && (!active(m_session.m_state) || !m_session.m_visible
            || (m_reopenAfterYield && m_session.m_state == PlayerState::Paused && m_session.m_seekPendingEpoch != m_session.m_epoch)))
            return;
        recoverDevice = deviceRemoved && (m_hwSlotHeld || m_session.m_counters.hardwareDecode
            || (m_reconfigureVideo && m_failedDeviceGeneration == m_session.m_services->m_hwDevice->generation()
                && m_hwPreference != HwDecodePreference::Disabled && m_session.m_info.hasVideo()));
        if (recoverDevice)
        {
            m_failedDeviceGeneration = m_session.m_services->m_hwDevice->generation();
            m_reconfigureVideo = true;
            m_waitingForKeyFrame = true;
            m_track.reset();
            recoverSeek = m_session.m_fileSource && m_session.m_seekable && m_waitingForKeyFrame;
            if (recoverSeek)
                recoverSeekTarget = m_session.m_audio.presentationClockLocked();
        }
        if (m_checkFocus.load(std::memory_order_relaxed) && m_checkFocus.exchange(false)
            && wantsHardwareLocked() && !m_session.m_services->m_hwDevice->hasAvailableSlot())
            requestSlot = true;
        flush = std::exchange(m_flushVideo, false);
        reconfigure = std::exchange(m_reconfigureVideo, false);
        tier = m_session.m_counters.decodeTier;
        if (reconfigure)
        {
            yieldHardware = std::exchange(m_reopenAfterYield, false) && m_priority.load() != DecodePriority::High;
            if (m_session.m_visible)
                info = m_session.m_info;
        }
    }
    if (requestSlot)
        requestHardwareSlot();
    if ((error.ok() && (reconfigure || flush)) || (reconfigure && !info.hasVideo()))
    {
        std::lock_guard videoLock{m_videoGate};
        if (reconfigure)
        {
            if (recoverDevice && info.hasVideo())
            {
                // Reopen before receive-first, keeping the queued IDR even
                // if device loss was observed between open() and start().
                GpuRetirement retire{m_session.m_services};
                const int threads{m_session.codecThreads()};
                const CodecInput input{m_session.m_fileSource ? CodecInput{m_session.m_fileSource->videoStream()} : CodecInput{info.video}};
                error = m_videoDecoder.recoverRemovedDevice(input, threads);
                std::lock_guard lock{m_session.m_mutex};
                releaseQueuedGpuFramesLocked(false, retire);
                updateHardwareLocked(m_videoDecoder.telemetry());
                m_softwareThreads = m_videoDecoder.threadCount();
                m_requestedSoftwareThreads = threads;
                if (recoverSeek && m_session.m_fileSource && isValidPts(recoverSeekTarget))
                    (void)m_session.m_services->m_demuxGroup.enqueueSeek(m_session.m_fileSource, recoverSeekTarget,
                        SeekMode::Accurate, epoch);
            }
            else if (!info.hasVideo())
            {
                m_videoDecoder.close();
                std::lock_guard lock{m_session.m_mutex};
                updateHardwareLocked({});
            }
            else
                error = m_session.openDecoders(info, false, yieldHardware);
        }
        else if (flush)
            m_videoDecoder.flush();
        m_videoDecoder.setDecodeTier(tier);
    }
    if (!error.ok())
    {
        m_session.fail(error, epoch);
        m_session.deliverEvents();
        return;
    }
    bool video{};
    Impl::BudgetWake budget{};
    {
        std::unique_lock lock{m_session.m_mutex};
        m_session.publishChanges(lock);
        if (!m_session.currentLocked(epoch))
            return;
        budget = m_session.updateBudgetsLocked();
        updateLagLocked(m_session.m_clocks.masterTimeSec());
        video = videoReadyLocked();
    }
    if (budget.m_file)
        m_session.m_services->m_demuxGroup.wake(budget.m_file);
    if (video)
        decodeVideo(epoch);
    m_session.finishIfDrained(epoch);
    m_session.deliverEvents();
    bool more{};
    {
        std::lock_guard lock{m_session.m_mutex};
        more = m_session.currentLocked(epoch) && (videoReadyLocked() || m_flushVideo);
    }
    if (more)
        wakeVideo();
}

PolledVideoFrame SessionVideo::pollDue(double steadyNowSec)
{
    GpuRetirement retire{m_session.m_services};
    PolledVideoFrame result{};
    bool wakeDecoder{false};
    Impl::BudgetWake budget{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.m_services)
            budget = m_session.updateBudgetsLocked();
    }
    budget.dispatch(m_session);
    m_session.m_audio.syncClock(steadyNowSec);
    {
        std::lock_guard lock{m_session.m_mutex};
        const bool validTime{std::isfinite(steadyNowSec)};
        result.masterClockSec = validTime ? m_session.m_clocks.masterTimeSec(steadyNowSec) : m_session.m_clocks.masterTimeSec();
        if (m_session.m_state == PlayerState::EndOfFile)
        {
            result.result = FramePollResult::EndOfStream;
            return result;
        }
        if (!validTime || m_session.m_closing || !active(m_session.m_state))
            return result;
        while (!m_frames.empty() && !m_frames.front().valid())
        {
            retire.take(m_frames.front());
            m_frames.pop_front();
            updateUrgencyLocked();
            m_landing = false;
            ++m_session.m_counters.droppedVideoFrames;
            wakeVideo();
        }
        updateLagLocked(result.masterClockSec);
        if (m_frames.empty() || m_session.m_counters.decodeTier == DecodeTier::Suspended)
            return result;
        const double rateScale{std::max(kDefaultPlaybackRate, m_session.m_playbackRate)};
        const double earlyToleranceSec{kPresentEarlyToleranceSec * m_session.m_playbackRate};
        const double dropLateThresholdSec{kVideoDropLateThresholdSec * rateScale};
        if (!m_landing)
        {
            if (m_session.m_state == PlayerState::Paused || m_frames.front().ptsSec > result.masterClockSec + earlyToleranceSec)
                return result;
            // Muted VOD has no audio deadline. Preserve individual PTSs
            // across a short poll stall, then catch up on successive pulls.
            // Live, audio-master and seriously late playback skip as usual.
            const bool bufferedPlayback{m_session.m_fileSource && !m_session.m_live && !m_session.m_audio.m_audible
                && result.masterClockSec - m_frames.front().ptsSec <= dropLateThresholdSec};
            while (!bufferedPlayback && m_frames.size() > 1)
            {
                const bool nextDue{m_frames[1].ptsSec <= result.masterClockSec};
                const bool frontLate{result.masterClockSec - m_frames.front().ptsSec > dropLateThresholdSec};
                if (!nextDue && !frontLate)
                    break;
                retire.take(m_frames.front());
                m_frames.pop_front();
                ++result.droppedInPoll;
            }
            const double late{result.masterClockSec - m_frames.front().ptsSec};
            if (result.droppedInPoll && m_session.m_fileSource && !m_session.m_audio.m_audible && !m_session.m_live
                && late > kCorrectionLagSec && Clock::now() >= m_nextCorrection
                && m_cycleCorrectionSec < kCycleCorrectionLimitSec)
            {
                const double step{std::min(kMaxClockCorrectionSec, kCycleCorrectionLimitSec - m_cycleCorrectionSec)};
                result.masterClockSec -= step;
                m_session.m_clocks.m_externalClock.setPts(result.masterClockSec, m_session.m_epoch);
                m_nextCorrection = Clock::now() + kCorrectionInterval;
                m_cycleCorrectionSec += step;
                m_session.m_counters.clockCorrectionSec += step;
                ++m_session.m_counters.clockCorrections;
            }
        }
        m_session.m_counters.droppedVideoFrames += result.droppedInPoll;
        wakeDecoder = result.droppedInPoll > 0U;
        if (m_landing || m_frames.front().ptsSec <= result.masterClockSec + earlyToleranceSec)
        {
            result.frame = std::move(m_frames.front());
            m_frames.pop_front();
            updateUrgencyLocked();
            m_landing = false;
            if (m_session.m_state == PlayerState::Paused)
                releaseQueuedGpuFramesLocked(false, retire);
            result.result = FramePollResult::FrameReady;
            ++m_session.m_counters.presentedVideoFrames;
            wakeDecoder = true;
        }
    }
    if (wakeDecoder)
        wakeVideo();
    if (result.result == FramePollResult::FrameReady)
        result.gpuFrame = result.frame.gpuFrame;
    return result;
}

void PlaybackSession::notifyDeviceLost() noexcept
{
    if (!m_impl || !m_impl->m_services)
        return;
    try
    {
        m_impl->m_video.wakeVideo(true);
    }
    catch (...)
    {
    }
}

void PlaybackSession::setVisible(bool visible) noexcept
{
    try
    {
        GpuRetirement retire{m_impl->m_services};
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (m_impl->m_closing || m_impl->m_visible == visible)
                return;
        }
        Impl::Call call{m_impl};
        if (!call)
            return;
        std::shared_ptr<FFmpegFileSource> refill{};
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (m_impl->m_closing || m_impl->m_visible == visible)
                return;
            const bool restore{visible && m_impl->m_fileSource && !m_impl->m_live && m_impl->m_seekable
                && m_impl->m_info.hasVideo() && active(m_impl->m_state)};
            const double target{restore ? m_impl->m_audio.presentationClockLocked() : kInvalidPts};
            m_impl->m_visible = visible;
            if (m_impl->m_opening.load(std::memory_order_relaxed)
                && m_impl->m_openingVisibleAccounted != visible)
            {
                if (visible)
                    m_impl->m_services->m_openingVisibleSessions.fetch_add(1U, std::memory_order_relaxed);
                else
                    m_impl->m_services->m_openingVisibleSessions.fetch_sub(1U, std::memory_order_relaxed);
                m_impl->m_openingVisibleAccounted = visible;
            }
            m_impl->m_pendingSparseRestore = false;
            if (!visible)
            {
                // A rapid second hide can cancel a restore before it reaches the
                // demux queue. Keep accepting audio from the actual file epoch.
                if (std::exchange(m_impl->m_pendingVisibleRestore, false) && m_impl->m_fileSource)
                    m_impl->resumeAfterFailedRestoreLocked(m_impl->m_fileSource->currentEpoch());
                m_impl->m_restoreOnResume = false;
            }
            if (m_impl->countVisibilityLocked())
                m_impl->m_budgetBroadcastPending = true;
            m_impl->m_video.clearVideoQueuesLocked(retire);
            m_impl->m_video.m_lastVideoEndPts = kInvalidPts;
            m_impl->m_video.m_track.reset();
            m_impl->m_video.m_skipVideoUntilKey = false;
            m_impl->m_video.m_flushVideo = true;
            m_impl->m_video.m_waitingForKeyFrame = true;
            m_impl->m_video.m_landing = false;
            m_impl->m_video.m_reconfigureVideo = true;
            m_impl->m_video.resetTierLocked();
            if (m_impl->m_backpressure == MediaType::Video)
                m_impl->m_backpressure = MediaType::Unknown;
            m_impl->completeParkedSeekLocked();
            if (restore && m_impl->m_state == PlayerState::Paused)
                m_impl->m_restoreOnResume = true;
            if (restore && m_impl->m_state == PlayerState::Playing && isValidPts(target))
                m_impl->prepareVisibleRestoreLocked(target, retire);
            else if (m_impl->updateFileDemandLocked())
                refill = m_impl->m_fileSource;
        }
        m_impl->m_video.wakeVideo(true);
        if (refill)
            m_impl->m_services->m_demuxGroup.wake(refill);
        m_impl->deliverEvents();
    }
    catch (...)
    {
    }
}

void PlaybackSession::setPriority(DecodePriority priority) noexcept
try
{
    const DecodePriority previous{m_impl->m_video.m_priority.exchange(priority, std::memory_order_acq_rel)};
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_impl->m_video.m_strand)};
    if (strand)
    {
        strand->setPriority(priority);
        if (priority == DecodePriority::High)
        {
            m_impl->m_video.m_checkFocus = true;
            m_impl->m_video.wakeVideo(true);
        }
    }
    if (previous == DecodePriority::High && priority != DecodePriority::High && m_impl->m_services)
        m_impl->m_video.notifyWaitingFocus();
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_video.updateUrgencyLocked();
    }
}
catch (...) {}

void PlaybackSession::setDecodeTierPolicy(DecodeTierPolicy policy) noexcept
try
{
    std::optional<double> restoreTarget{};
    StreamEpoch restoreEpoch{kInvalidEpoch};
    Impl::Call call{m_impl};
    if (!call)
        return;
    std::shared_ptr<FFmpegFileSource> refill{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || m_impl->m_video.m_tierPolicy == policy)
            return;
        const DecodeTier previous{m_impl->m_counters.decodeTier};
        m_impl->m_video.m_tierPolicy = policy;
        m_impl->m_video.resetTierLocked();
        const DecodeTier tier{m_impl->m_counters.decodeTier};
        if (tier == DecodeTier::Suspended || tier == DecodeTier::KeyFrameOnly)
            m_impl->m_pendingSparseRestore = false;
        if (tier != previous)
        {
            if (previous == DecodeTier::Suspended)
            {
                m_impl->m_video.m_checkFocus = true;
                m_impl->m_video.m_waitingForKeyFrame = true;
                m_impl->m_video.m_flushVideo = true;
            }
            // A manual key-only policy can read several GOPs ahead on muted VOD.
            // Refill skipped pictures once, at the running clock.
            if (previous == DecodeTier::KeyFrameOnly && tier != DecodeTier::Suspended
                && m_impl->m_fileSource && m_impl->m_seekable && !m_impl->m_audio.m_audible && !m_impl->m_audio.m_audioOutput
                && (active(m_impl->m_state) || m_impl->m_state == PlayerState::Opened)
                && m_impl->m_seekPendingEpoch == kInvalidEpoch && !m_impl->m_video.m_frames.empty() && m_impl->m_video.m_frames.back().ptsSec > m_impl->m_clocks.masterTimeSec() + kVideoDropLateThresholdSec)
            {
                if (m_impl->m_state == PlayerState::Playing)
                {
                    restoreTarget = m_impl->m_clocks.masterTimeSec();
                    restoreEpoch = m_impl->m_epoch;
                }
                else
                    m_impl->m_pendingSparseRestore = true;
            }
            if (m_impl->updateFileDemandLocked())
                refill = m_impl->m_fileSource;
        }
    }
    if (restoreTarget)
        m_impl->seek(*restoreTarget, SeekMode::Accurate, false, true, restoreEpoch);
    if (refill)
        m_impl->m_services->m_demuxGroup.wake(refill);
    m_impl->wake();
}
catch (...) {}

void PlaybackSession::setHwDecodePreference(HwDecodePreference preference) noexcept
{
    Impl::Call call{m_impl};
    if (!call)
        return;
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || m_impl->m_video.m_hwPreference == preference)
            return;
        m_impl->m_video.m_hwPreference = preference;
        m_impl->m_video.m_hwTelemetry.requestedMode = preference;
        m_impl->m_video.m_reconfigureVideo = true;
        m_impl->m_video.m_flushVideo = true;
        m_impl->m_video.m_waitingForKeyFrame = true;
    }
    m_impl->m_video.wakeVideo(true);
}

HwDecodeTelemetry PlaybackSession::hwDecodeTelemetry() const
{
    std::lock_guard lock{m_impl->m_mutex};
    HwDecodeTelemetry result{m_impl->m_visible && !m_impl->m_closing ? m_impl->m_video.m_hwTelemetry : HwDecodeTelemetry{}};
    result.requestedMode = m_impl->m_video.m_hwPreference;
    // Client and queue releases occur after the last decoded frame, even at EOF.
    if (m_impl->m_services)
    {
        const HwDeviceContext& device{*m_impl->m_services->m_hwDevice};
        result.outstandingLeases = device.outstandingLeases();
        result.debugLayerIssues = device.debugLayerIssues();
        result.peakActiveHwSessions = device.peakActiveHwSessions();
    }
    return result;
}
} // namespace mymedia::engine
