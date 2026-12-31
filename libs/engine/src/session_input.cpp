#include "playback_session_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr double kAudioCatchupToleranceSec{0.020};
} // namespace

bool PlaybackSession::Impl::hasConsumerLocked() const
{
    return (m_visible && m_info.hasVideo()) || m_audio.m_audible;
}

bool PlaybackSession::Impl::fileParkedLocked() const
{
    return m_fileSource && !hasConsumerLocked();
}

void PlaybackSession::Impl::completeParkedSeekLocked()
{
    if (!m_closing && active(m_state) && m_seekPendingEpoch == m_epoch && !hasConsumerLocked())
    {
        m_clocks.resetForEpoch(m_epoch, m_seekTargetSec, m_state == PlayerState::Paused);
        completeSeekLocked(m_seekTargetSec);
    }
}

// Change demand under the same lock as visibility, audio and queue watermarks.
// A delayed pool wake rechecks this flag and cannot undo a later pause.

bool PlaybackSession::Impl::updateFileDemandLocked()
{
    if (!m_fileSource)
        return false;
    const bool demand{!m_closing && !m_pendingVisibleRestore && active(m_state) && !m_eof && !fileParkedLocked()
        && (!m_info.hasVideo() || m_counters.decodeTier != DecodeTier::Suspended || (!m_visible && m_audio.m_audible))
        && m_backpressure == MediaType::Unknown};
    m_fileSource->setDemandActive(demand);
    return demand;
}

bool PlaybackSession::Impl::onPacket(MediaPacket packet) noexcept
try
{
    const bool video{packet.mediaType == MediaType::Video};
    bool accepted{};
    {
        std::unique_lock lock{m_mutex};
        if (m_closing)
            return false;
        const BudgetWake budget{updateBudgetsLocked()};
        if (budget.m_file || budget.m_videoReady)
        {
            lock.unlock();
            budget.dispatch(*this);
            lock.lock();
        }
        if (m_closing || m_state == PlayerState::Error)
            return false;
        if ((packet.streamEpoch != m_sourceEpoch && packet.streamEpoch != m_epoch)
            || (packet.configEpoch && packet.configEpoch < m_configEpoch))
        {
            ++m_counters.droppedStalePackets;
            return true;
        }
        // Configuration changes retire decoder work without requiring a
        // seek (the producer can keep its original attachment epoch).
        packet.streamEpoch = m_epoch;
        if (fileParkedLocked())
        {
            m_fileSource->setDemandActive(false);
            return false;
        }
        packet.byteCharge = std::max(packet.byteCharge, packet.size);
        if (packet.byteCharge > base::kHardPacketAdmissionBytes)
        {
            ++m_counters.droppedOverflowPackets;
            if (video)
                m_video.m_waitingForKeyFrame = true;
            return true;
        }
        const bool resumingVideo{video && m_video.m_skipVideoUntilKey && packet.isKeyFrame};
        if (video)
        {
            if (!m_info.hasVideo())
                return true;
            if (!m_visible)
                return true;
            if (m_video.m_skipVideoUntilKey && !packet.isKeyFrame)
            {
                ++m_counters.droppedOverflowPackets;
                ++m_video.m_resyncScanned;
                return true;
            }
            m_video.m_skipVideoUntilKey = false;
            m_video.m_resyncScanned = 0;
        }
        else
        {
            if (!m_info.hasAudio() || packet.mediaType != MediaType::Audio)
                return true;
            if (!m_audio.m_audible)
            {
                m_audio.rememberAudioLocked(packet);
                return true;
            }
        }
        if (m_live && !video)
            packet.isKeyFrame = true;
        if (m_live && !isValidPts(m_liveAnchor) && isValidPts(packet.ptsSec))
        {
            m_liveAnchor = packet.ptsSec;
            m_clocks.resetForEpoch(m_epoch, m_liveAnchor, m_state != PlayerState::Playing);
        }
        PacketQueue& queue{video ? m_video.m_track.m_packets : m_audio.m_track.m_packets};
        const bool rescue{m_fileSource && video && (resumingVideo || m_audio.audioNeedsPacketsLocked())};
        if (rescue && !resumingVideo && queue.tryPush(packet))
            accepted = true;
        else if (rescue)
        {
            // Reuse a complete queued GOP before skipping any incoming
            // packets. A fresh key can always retire a stale non-key tail.
            queue.setOverflowPolicy(base::PacketQueueOverflowPolicy::DropToNextKeyFrame);
            accepted = queue.tryPush(std::move(packet));
            queue.setOverflowPolicy(base::PacketQueueOverflowPolicy::RejectWhenFull);
            if (!accepted)
            {
                m_video.m_skipVideoUntilKey = true;
                return true;
            }
        }
        else if (!video && m_fileSource)
        {
            accepted = queue.tryPush(packet);
            if (accepted)
                m_audio.rememberAudioLocked(packet);
        }
        else
            accepted = queue.tryPush(std::move(packet));
        if (m_fileSource && (!accepted || queue.isAtHighWatermark()))
        {
            // Never let the full audio queue park a bounded scan for
            // the next IDR. Only discard overflow, not queued PCM.
            if (!video && m_video.scanningForKeyLocked())
            {
                ++m_video.m_resyncScanned;
                if (!accepted)
                    return true;
            }
            else if (!rescue || !m_audio.audioNeedsPacketsLocked())
            {
                m_backpressure = video ? MediaType::Video : MediaType::Audio;
                m_fileSource->setDemandActive(false);
            }
        }
    }
    if (accepted)
    {
        if (video)
            m_video.wakeVideo();
        else
            m_audio.wakeAudio();
    }
    return accepted;
}
catch (...)
{
    return false;
}

void PlaybackSession::Impl::onConfigTransition(const MediaInfo& info, uint64_t configEpoch) noexcept
try
{
    Call call{shared_from_this()};
    GpuRetirement retire{m_services};
    if (!call)
        return;
    AudioRouter* router{};
    AudioTrackId candidate{kInvalidAudioTrackId};
    AudioTrackId retired{kInvalidAudioTrackId};
    IAudioOutput* output{};
    StreamEpoch epoch{kInvalidEpoch};
    {
        std::unique_lock lock{m_mutex};
        if (m_closing || (m_configReceived && configEpoch <= m_configEpoch))
            return;
        router = m_audio.m_audioRouter;
        if (router && info.hasAudio() && m_audio.m_audioRequested && m_audio.m_audioTrackId == kInvalidAudioTrackId)
        {
            lock.unlock();
            candidate = router->registerTrack({}, true);
            lock.lock();
        }
        if (!m_closing && (!m_configReceived || configEpoch > m_configEpoch))
        {
            m_configReceived = true;
            m_configEpoch = configEpoch;
            ++m_audio.m_audioGeneration;
            m_liveAnchor = kInvalidPts;
            m_info = info;
            m_audio.m_audible = info.hasAudio() && m_audio.m_audioRequested;
            if (router && m_audio.m_audible && m_audio.m_audioTrackId == kInvalidAudioTrackId)
            {
                m_audio.m_audioTrackId = std::exchange(candidate, kInvalidAudioTrackId);
                m_audio.m_audible = m_audio.m_audioTrackId != kInvalidAudioTrackId;
            }
            if (!m_audio.m_audible)
                retired = std::exchange(m_audio.m_audioTrackId, kInvalidAudioTrackId);
            m_audio.updateAudioWatchLocked();
            m_audio.m_clockEnabled = m_audio.m_audible && m_state == PlayerState::Playing;
            const double clock{m_clocks.masterTimeSec()};
            epoch = advanceLocked(isValidPts(clock) ? clock : info.startSec, SeekMode::KeyFrame, false, retire);
            m_audio.m_reconfigureAudio = true;
            m_video.m_reconfigureVideo = true;
            output = m_audio.m_audioOutput;
        }
    }
    if (candidate != kInvalidAudioTrackId)
        router->unregisterTrack(candidate);
    if (retired != kInvalidAudioTrackId)
        router->unregisterTrack(retired);
    if (epoch == kInvalidEpoch)
        return;
    if (output)
        m_audio.flushOutputCurrentEpoch();
    wake(true);
}
catch (...) {}

void PlaybackSession::Impl::onEndOfStream(StreamEpoch epoch) noexcept
{
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || (epoch != m_sourceEpoch && epoch != m_epoch))
            return;
        m_eof = true;
        if (m_video.m_frames.empty())
            m_video.resetTierLocked();
    }
    wake();
}

void PlaybackSession::Impl::onSourceError(const Status& status, StreamEpoch epoch) noexcept
try
{
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || (epoch != m_sourceEpoch && epoch != m_epoch))
            return;
        // A best-effort visibility restore can fail after enqueueSeek
        // accepted it. Continue consuming the still-current file epoch.
        if (m_fileSource && m_silentSeekEpoch == epoch && m_fileSource->currentEpoch() != epoch)
        {
            resumeAfterFailedRestoreLocked(m_fileSource->currentEpoch());
            updateFileDemandLocked();
        }
        else
        {
            m_sourceError = status;
            if (m_fileSource)
                m_fileSource->setDemandActive(false);
        }
    }
    // Source notifications can run inside a demux operation.
    wake(true);
}
catch (...) {}

base::PacketQueueLimits PlaybackSession::Impl::queueLimitsLocked() const noexcept
{
    const base::PacketQueueLimits limits{ResourceMonitor::packetQueueLimits(m_budgetRoutes)};
    return m_budgetPressure == MemoryPressureLevel::Critical
        ? ResourceMonitor::criticalPacketQueueLimits(limits) : limits;
}

void PlaybackSession::Impl::refreshBudget()
{
    BudgetWake wake{};
    {
        std::lock_guard lock{m_mutex};
        wake = updateBudgetsLocked();
    }
    wake.dispatch(*this);
}

PlaybackSession::Impl::BudgetWake PlaybackSession::Impl::updateBudgetsLocked()
{
    const std::size_t routes{visibleRoutes()};
    const MemoryPressureLevel pressure{m_services->m_resourceMonitor.cachedMemoryPressure()};
    if ((routes == m_budgetRoutes && pressure == m_budgetPressure) || m_closing || !m_source)
        return {};
    BudgetWake wake{};
    const base::PacketQueueLimits previous{queueLimitsLocked()};
    m_budgetRoutes = routes;
    m_budgetPressure = pressure;
    m_video.m_frameCapacity = ResourceMonitor::frameRingDepth(routes);
    const base::PacketQueueLimits limits{queueLimitsLocked()};
    if (m_fileSource)
    {
        // Local/on-demand sources must not lose queued packets on watermark
        // shrink; pause demand and let the decoder drain naturally instead.
        m_video.m_track.m_packets.setLimitsPreservingQueued(limits);
        m_audio.m_track.m_packets.setLimitsPreservingQueued(limits);
        if (!m_eof && !m_video.scanningForKeyLocked() && !m_audio.audioNeedsPacketsLocked()
            && (m_video.m_track.m_packets.isAtHighWatermark() || m_audio.m_track.m_packets.isAtHighWatermark()))
        {
            m_backpressure = m_video.m_track.m_packets.isAtHighWatermark() ? MediaType::Video : MediaType::Audio;
            m_fileSource->setDemandActive(false);
        }
        else if (m_backpressure != MediaType::Unknown && (limits.maxItems > previous.maxItems
            || limits.maxBytes > previous.maxBytes || limits.maxDurationUs > previous.maxDurationUs)
            && !m_video.m_track.m_packets.isAtHighWatermark() && !m_audio.m_track.m_packets.isAtHighWatermark())
        {
            // On a larger budget the former full queue may have no decoder
            // pop left to signal a low watermark (paused or parked source).
            m_backpressure = MediaType::Unknown;
            if (updateFileDemandLocked())
                wake.m_file = m_fileSource;
        }
    }
    else
    {
        m_video.m_track.m_packets.setLimits(limits);
        m_audio.m_track.m_packets.setLimits(limits);
    }
    wake.m_videoReady = m_video.videoReadyLocked();
    return wake;
}

void PlaybackSession::Impl::onDiscontinuity() noexcept
try
{
    Call call{shared_from_this()};
    GpuRetirement retire{m_services};
    if (!call)
        return;
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || !m_live)
            return;
        m_liveAnchor = kInvalidPts;
        advanceLocked(m_info.startSec, SeekMode::KeyFrame, false, retire);
    }
    m_audio.flushOutputCurrentEpoch();
    wake(true);
}
catch (...) {}

void EngineRuntimeInternal::broadcastBudgetUpdate()
{
    for (const std::shared_ptr<PlaybackSession>& session : sessionSnapshot())
        session->m_impl->refreshBudget();
}

void PlaybackSession::reclaimMemory(MemoryPressureLevel pressure)
{
    GpuRetirement retire{m_impl->m_services};
    Impl::BudgetWake wake{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || !m_impl->m_source)
            return;
        if (pressure != MemoryPressureLevel::None && (!m_impl->m_visible || m_impl->m_state != PlayerState::Playing))
        {
            m_impl->m_audio.m_audioHistory.clear();
            m_impl->m_audio.m_audioHistoryBytes = 0;
            const bool idle{!m_impl->m_visible || m_impl->m_state == PlayerState::Opened
                || m_impl->m_state == PlayerState::EndOfFile || m_impl->m_state == PlayerState::Error};
            if (idle)
            {
                retire.take(m_impl->m_video.m_pendingConversion);
                retire.take(m_impl->m_video.m_lastPreroll);
                m_impl->m_video.m_pendingConversion.reset();
                m_impl->m_video.m_lastPreroll.reset();
                // Keep audible data and paused playback intact. Open push
                // streams can reacquire video references at the next key.
                if (!m_impl->m_video.m_track.m_packets.empty())
                {
                    m_impl->m_video.m_track.m_packets.clear();
                    m_impl->m_video.m_waitingForKeyFrame = true;
                }
                if (!m_impl->m_audio.m_audible)
                    m_impl->m_audio.m_track.m_packets.clear();
                if (m_impl->m_backpressure == MediaType::Video || !m_impl->m_audio.m_audible)
                    m_impl->m_backpressure = MediaType::Unknown;
            }
        }
        if (pressure == MemoryPressureLevel::Critical || m_impl->m_budgetPressure == MemoryPressureLevel::Critical)
            wake = m_impl->updateBudgetsLocked();
    }
    wake.dispatch(*m_impl);
}

// receive first: the previous packet may have left reordered frames or
// resampler output in the decoder. Never consume input from a later epoch.
template <typename Decoder, typename Frame>
Status PlaybackSession::Impl::decodeStep(StreamEpoch epoch, Track& track, Decoder& decoder, Frame& frame)
{
    const bool video{&track == &m_video.m_track};
    Status status{decoder.receiveFrame(frame)};
    if (!status.ok() || frame.valid())
        return status;

    MediaPacket packet{};
    bool drain{false};
    bool discard{false};
    std::optional<MediaInfo> reopen{};
    bool keepSoftware{};
    int streamIndex{};
    std::shared_ptr<FFmpegFileSource> refill{};
    {
        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || (video ? m_video.m_flushVideo || !m_visible || m_counters.decodeTier == DecodeTier::Suspended : m_audio.m_flushAudio || !m_audio.m_audible))
            return Status::Ok();
        track.m_mayReceive = false;
        if (track.m_packets.tryPop(packet))
        {
            if (!m_eof && m_fileSource && track.m_packets.isBelowLowWatermark()
                && (m_backpressure == MediaType::Unknown || m_backpressure == packet.mediaType
                    || (!video && m_backpressure == MediaType::Video && m_audio.audioNeedsPacketsLocked())))
            {
                m_backpressure = MediaType::Unknown;
                if (updateFileDemandLocked())
                    refill = m_fileSource;
            }
            streamIndex = video ? m_info.video.streamIndex : m_info.audio.streamIndex;
            if (video && m_video.m_waitingForKeyFrame)
            {
                discard = !packet.isKeyFrame;
                m_video.m_waitingForKeyFrame = discard;
            }
            // FFmpeg fixes thread_count at open. A layout change must not
            // let a background decoder take a slot released for the focus.
            if (video && packet.isKeyFrame && !m_counters.hardwareDecode)
            {
                const bool wantsHardware{m_video.wantsHardwareLocked()};
                const bool upgrade{wantsHardware && m_services->m_hwDevice->hasAvailableSlot()};
                if (wantsHardware && !upgrade)
                    m_video.m_checkFocus = true;
                const int threads{codecThreads()};
                if (upgrade || (m_video.m_softwareThreads != threads && m_video.m_requestedSoftwareThreads != threads))
                {
                    reopen = m_info;
                    keepSoftware = !upgrade;
                }
            }
            if (!video && m_counters.audioState == AudioActivationState::WarmingUp && isValidPts(packet.ptsSec))
            {
                const double clock{m_clocks.masterTimeSec()};
                const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_playbackRate)};
                const double earliest{m_audio.m_audioRouter ? clock : clock - tolerance};
                discard = packet.ptsSec < earliest && !(m_eof && track.m_packets.empty());
            }
        }
        else
        {
            if (!m_eof || track.m_drainSent)
                return Status::Ok();
            track.m_drainSent = true;
            drain = true;
        }
        track.m_mayReceive = !discard;
    }
    if (refill)
        m_services->m_demuxGroup.wake(refill);
    if (discard)
        return Status::Ok();

    AVPacketPtr copy{};
    const AVPacket* native{};
    if (!drain)
    {
        if (m_fileSource)
            native = static_cast<const AVPacket*>(packet.owner.get());
        else
        {
            status = copyPacket(packet, streamIndex, copy);
            if (!status.ok())
                return status;
            native = copy.get();
        }
    }
    // Keep this exact key packet alive across the switch. m_video.openVideo also
    // reopens software if the slot was taken or device creation failed.
    if (reopen)
    {
        const int threads{codecThreads()};
        if (keepSoftware)
        {
            const CodecInput input{m_fileSource ? CodecInput{m_fileSource->videoStream()} : CodecInput{reopen->video}};
            status = m_video.m_videoDecoder.reopenSoftware(input, threads);
        }
        else
            status = openDecoders(*reopen, false);
        if (!status.ok())
            return status;
        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || !m_visible || m_video.m_flushVideo)
            return Status::Ok();
        if (keepSoftware)
        {
            m_video.m_softwareThreads = m_video.m_videoDecoder.threadCount();
            m_video.m_requestedSoftwareThreads = threads;
        }
        m_video.m_videoDecoder.setDecodeTier(m_counters.decodeTier);
    }
    if constexpr (std::is_same_v<Decoder, VideoDecoder>)
    {
        status = decoder.decodePacket(native, frame);
        if (status.code != ErrorCode::HardwareDecodeUnavailable || !packet.isKeyFrame)
            return status;
        // The final GOP may have no later IDR. Replay this packet once while
        // its native owner is still alive, then receive on the software strand.
        status = m_video.recoverSoftwareVideo(decoder.telemetry());
        if (!status.ok())
            return status;
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_video.m_flushVideo || !m_visible)
                return Status::Ok();
            m_video.m_waitingForKeyFrame = false;
            track.m_mayReceive = true;
        }
        return decoder.sendPacket(native);
    }
    status = decoder.sendPacket(native);
    if (status.code == ErrorCode::ResourceExhausted)
    {
        Frame drained{};
        const Status receiveStatus{decoder.receiveFrame(drained)};
        if (!receiveStatus.ok())
            return receiveStatus;
        status = decoder.sendPacket(native);
        if (!status.ok())
            return status;
        if (drained.valid())
        {
            frame = std::move(drained);
            return Status::Ok();
        }
    }
    if (!status.ok())
        return status;
    return decoder.receiveFrame(frame);
}


template Status PlaybackSession::Impl::decodeStep(StreamEpoch, Track&, VideoDecoder&, VideoFrame&);
template Status PlaybackSession::Impl::decodeStep(StreamEpoch, Track&, AudioDecoder&, AudioFrame&);
} // namespace mymedia::engine
