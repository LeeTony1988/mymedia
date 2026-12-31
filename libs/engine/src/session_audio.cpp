#include "playback_session_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr double kAudioCatchupToleranceSec{0.020};
constexpr double kAudioJoinWindowSec{0.120};
constexpr std::size_t kAudioLowChunks{5U};
constexpr std::size_t kAudioHistoryPackets{256U};
constexpr std::size_t kAudioHistoryBytes{base::kBytesPerMiB};
constexpr double kAudioHistoryWindowSec{4.0};
constexpr double kAudioSyncWindowSec{0.200};
constexpr double kMaxAudioSyncStepSec{0.020};
constexpr double kAudioSyncDeadZoneSec{0.004};
constexpr std::chrono::microseconds kDecodeQuantumBudgetUs{2000};
constexpr std::size_t kAudioPacketsPerQuantum{4};
} // namespace

void SessionAudio::advanceLocked(StreamEpoch epoch)
{
    ++m_audioGeneration;
    if (m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
    {
        m_audioRouter->setTrackPaused(m_audioTrackId, true);
        m_audioRouter->advanceMinStreamEpoch(m_audioTrackId, epoch);
    }
    m_track.m_packets.clearBeforeEpoch(epoch);
}

void SessionAudio::resetLocked()
{
    m_track.reset();
    m_audioHistory.clear();
    m_audioHistoryBytes = 0;
    clearPendingAudioLocked();
    m_session.m_counters.audioState = m_audible ? AudioActivationState::WarmingUp : AudioActivationState::Dormant;
}

void SessionAudio::wakeAudio()
{
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_audioStrand)};
    if (strand && !m_session.m_closing)
        strand->notifyWorkAvailable(m_session.m_services->m_decodeScheduler, DecodeDomain::Audio, DecodePriority::High);
}

void SessionAudio::updateAudioWatchLocked() noexcept
try
{
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_audioStrand)};
    if (!strand)
    {
        m_audioWatchActive = false;
        return;
    }
    const bool watch{!m_session.m_closing && m_session.m_state == PlayerState::Playing && m_audible && m_audioRouter};
    if (watch == m_audioWatchActive)
        return;
    if (watch)
    {
        m_audioWatchActive = m_session.m_services->m_decodeScheduler.watchAudio(strand, [weak = m_session.weak_from_this()] {
            if (const std::shared_ptr<Impl> impl{weak.lock()})
                impl->m_audio.checkAudioConsumption();
        });
        return;
    }
    m_session.m_services->m_decodeScheduler.unwatchAudio(strand);
    m_audioWatchActive = false;
}
catch (...)
{
    // Converting the lambda to std::function can allocate before watchAudio runs.
    m_audioWatchActive = false;
}

void SessionAudio::checkAudioConsumption()
{
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_audioWatchActive
            || (!m_audioBlockedAt && !m_track.m_drained
                && !(m_session.m_backpressure == MediaType::Video && audioNeedsPacketsLocked())))
            return;
        const uint64_t sequence{m_audioRouter->consumptionSequence(m_audioTrackId)};
        if (m_audioBlockedAt ? sequence == *m_audioBlockedAt : sequence == m_lastDrainCheck)
            return;
        m_lastDrainCheck = sequence;
    }
    wakeAudio();
}

void SessionAudio::flushOutputCurrentEpoch(std::optional<bool> paused)
{
    std::lock_guard outputLock{m_outputMutex};
    IAudioOutput* output{};
    StreamEpoch epoch{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.m_closing)
            return;
        output = m_audioOutput;
        epoch = m_session.m_epoch;
    }
    if (output)
    {
        output->flush(epoch);
        if (paused)
            output->setPaused(*paused);
    }
}

// All nonblocking output calls take m_outputMutex before rechecking the
// borrowed pointer. Legacy jobs run unlocked so abort can interrupt them.

bool SessionAudio::outputAttached(IAudioOutput* output)
{
    std::lock_guard lock{m_session.m_mutex};
    return !m_session.m_closing && output && output == m_audioOutput;
}

void SessionAudio::retireOutput()
{
    std::lock_guard outputLock{m_outputMutex};
    IAudioOutput* output{};
    {
        std::lock_guard lock{m_session.m_mutex};
        output = std::exchange(m_audioOutput, nullptr);
    }
    if (!output)
        return;
    try { output->abort(); } catch (...) {}
    const bool cancelled{m_session.m_services->m_legacyAudio.cancelQueued(&m_session)};
    {
        std::unique_lock lock{m_session.m_mutex};
        if (cancelled)
            m_legacyBusy = false;
        if (m_legacyThread != std::this_thread::get_id())
            m_legacyIdle.wait(lock, [this] { return !m_legacyBusy; });
    }
    try { output->stop(); } catch (...) {}
    try { output->close(); } catch (...) {}
    try { output->setDrainCallback({}); } catch (...) {}
}

bool SessionAudio::audioNeedsPacketsLocked() const
{
    return m_audible && m_session.m_state == PlayerState::Playing && !m_pendingAudioFrame
        && !m_track.m_drained && m_track.m_packets.empty()
        && (!m_audioRouter || m_audioRouter->queuedChunks(m_audioTrackId) <= kAudioLowChunks);
}

// Retain compressed references only. Focus changes can start decoding
// from the current clock without disturbing already buffered video.
void SessionAudio::rememberAudioLocked(const MediaPacket& packet)
{
    if (!m_session.m_fileSource || (!m_session.m_visible && !m_audible) || !isValidPts(packet.ptsSec)
        || packet.byteCharge > kAudioHistoryBytes)
        return;
    if (!m_audioHistory.empty() && m_audioHistory.back().ptsSec == packet.ptsSec)
        return;
    while (!m_audioHistory.empty() && (m_audioHistory.size() >= kAudioHistoryPackets
        || m_audioHistoryBytes + packet.byteCharge > kAudioHistoryBytes
        || packet.ptsSec - m_audioHistory.front().ptsSec > kAudioHistoryWindowSec))
    {
        m_audioHistoryBytes -= m_audioHistory.front().byteCharge;
        m_audioHistory.pop_front();
    }
    m_audioHistory.push_back(packet);
    m_audioHistoryBytes += packet.byteCharge;
}

bool SessionAudio::joinAudioLocked(double clock)
{
    if (!m_session.m_fileSource || (!m_session.m_visible && !m_audible) || !isValidPts(clock))
        return false;
    if (m_audioHistory.empty())
        return !m_session.m_eof && m_session.m_visible && m_session.m_info.hasVideo() && std::abs(m_session.m_video.m_nextVideoPts - clock) <= kAudioJoinWindowSec;
    if (m_audioHistory.front().ptsSec > clock + kAudioJoinWindowSec
        || m_audioHistory.back().ptsSec < clock - kAudioJoinWindowSec)
        return false;

    // A compressed audio packet may span less than one video frame.
    // Restore the full suffix before returning to the normal watermarks.
    PacketQueue& queue{m_track.m_packets};
    const base::PacketQueueLimits limits{queue.limits()};
    queue.setLimitsPreservingQueued({kAudioHistoryPackets, kAudioHistoryBytes, 0});
    const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_session.m_playbackRate)};
    bool restored{true};
    for (const MediaPacket& packet : m_audioHistory)
    {
        if (packet.ptsSec >= clock - tolerance && !queue.tryPush(packet))
        {
            restored = false;
            break;
        }
    }
    queue.setLimitsPreservingQueued(limits);
    return restored;
}

void SessionAudio::clearPendingAudioLocked()
{
    m_pendingAudioFrame.reset();
    m_pendingAudioOffset = 0;
    m_audioBlockedAt.reset();
    m_lastAudioSyncSec = kInvalidPts;
    m_lastAudioClockSequence = 0;
}

bool SessionAudio::audioReadyLocked() const
{
    if (!m_audible || m_legacyBusy || m_legacyResult || m_track.m_drained || (m_session.m_state == PlayerState::Paused && m_session.m_counters.audioState != AudioActivationState::WarmingUp))
        return false;
    if (m_pendingAudioFrame)
        return !m_audioBlockedAt || *m_audioBlockedAt != (m_audioRouter
            ? m_audioRouter->consumptionSequence(m_audioTrackId) : m_outputTicks.load());
    return m_track.ready(m_session.m_eof);
}

void SessionAudio::commitAudioLocked(const Submission& result)
{
    if (result.eof)
    {
        m_track.m_drained = true;
        if (m_audioRouter)
            m_lastDrainCheck = m_audioRouter->consumptionSequence(m_audioTrackId);
        return;
    }
    ++m_session.m_counters.decodedAudioFrames;
    if (m_audioRouter && m_session.m_counters.audioState == AudioActivationState::WarmingUp)
        m_audioRouter->setTrackPaused(m_audioTrackId, m_session.m_state == PlayerState::Paused);
    m_session.m_counters.audioState = AudioActivationState::Active;
    if ((!m_session.m_info.hasVideo() || !m_session.m_visible) && m_session.m_seekPendingEpoch == m_session.m_epoch)
    {
        if (m_session.m_state == PlayerState::Paused)
            m_session.m_clocks.resetForEpoch(m_session.m_epoch, result.pts, true);
        m_session.completeSeekLocked(result.pts);
    }
}

// A legacy backend's pushFrame(false) means a permanent rejection. In
// contrast, tryPushFrame(false) is backpressure and retains the PCM frame.

void SessionAudio::deferAudio(Submission result, std::function<bool()> job)
{
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(result.epoch) || result.generation != m_audioGeneration || !job)
            return;
        m_legacyBusy = true;
    }
    try
    {
        const bool posted{m_session.m_services->m_legacyAudio.post(&m_session, [self = m_session.shared_from_this(), result, job = std::move(job)]() mutable {
            try
            {
                bool valid{};
                {
                    std::lock_guard lock{self->m_mutex};
                    self->m_audio.m_legacyThread = std::this_thread::get_id();
                    valid = !self->m_closing && self->currentLocked(result.epoch)
                        && result.generation == self->m_audio.m_audioGeneration;
                }
                result.accepted = valid && job();
            }
            catch (...)
            {
                result.accepted = false;
            }
            {
                std::lock_guard lock{self->m_mutex};
                self->m_audio.m_legacyResult = result;
                self->m_audio.m_legacyThread = {};
                self->m_audio.m_legacyBusy = false;
            }
            self->m_audio.m_legacyIdle.notify_all();
            self->m_audio.wakeAudio();
        })};
        if (!posted)
        {
            std::lock_guard lock{m_session.m_mutex};
            m_legacyBusy = false;
        }
    }
    catch (...)
    {
        std::lock_guard lock{m_session.m_mutex};
        m_legacyBusy = false;
        throw;
    }
}

bool SessionAudio::decodeAudio(StreamEpoch epoch)
{
    AudioFrame frame{};
    IAudioOutput* output{};
    AudioRouter* router{};
    AudioTrackId trackId{kInvalidAudioTrackId};
    Submission submission{};
    bool fadeIn{};
    std::size_t offset{};
    submission.epoch = epoch;
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || m_flushAudio || !audioReadyLocked())
            return false;
        submission.generation = m_audioGeneration;
        m_audioDecoder.setFallbackPts(m_session.m_seekTargetSec);
        output = m_audioOutput;
        router = m_audioRouter;
        trackId = m_audioTrackId;
        if (m_pendingAudioFrame)
        {
            offset = std::exchange(m_pendingAudioOffset, 0U);
            frame = std::move(*m_pendingAudioFrame);
            m_pendingAudioFrame.reset();
            m_audioBlockedAt.reset();
        }
    }
    if (!frame.valid())
    {
        Status status{m_audioStretcher.receiveFrame(frame)};
        if (status.ok() && !frame.valid())
        {
            AudioFrame decodedFrame{};
            status = m_session.decodeStep(epoch, m_track, m_audioDecoder, decodedFrame);
            if (status.code == ErrorCode::EndOfFile)
                status = m_audioStretcher.pushFrame(nullptr);
            else if (status.ok() && decodedFrame.valid())
            {
                decodedFrame.epoch = epoch;
                // Avoid copying the PCM buffer through the bypass queue at normal speed.
                if (m_audioStretcher.isBypassed())
                    frame = std::move(decodedFrame);
                else
                    status = m_audioStretcher.pushFrame(&decodedFrame);
            }
            else if (status.ok())
                return true;
            if (status.ok() && !frame.valid())
                status = m_audioStretcher.receiveFrame(frame);
        }
        if (status.code == ErrorCode::EndOfFile)
            submission.eof = true;
        else if (!status.ok())
        {
            m_session.fail(status, epoch);
            return false;
        }
        else if (!frame.valid())
            return true;
    }
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || m_flushAudio || submission.generation != m_audioGeneration)
            return false;
        frame.epoch = epoch;
        fadeIn = m_session.m_counters.audioState == AudioActivationState::WarmingUp;
        if (router && fadeIn && !submission.eof && isValidPts(frame.ptsSec))
        {
            const double videoClock{m_session.m_clocks.masterTimeSec()};
            const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_session.m_playbackRate)};
            if (isValidPts(videoClock) && frame.ptsSec < videoClock - tolerance)
            {
                ++m_session.m_counters.droppedStalePackets;
                return true;
            }
        }
        submission.pts = frame.ptsSec;
    }

    if (!output && (!router || trackId == kInvalidAudioTrackId))
        return false;
    if (router && trackId != kInvalidAudioTrackId)
    {
        if (!submission.eof)
        {
            constexpr std::size_t kFrameBytes{kDefaultAudioChannels * sizeof(int16_t)};
            const std::size_t frames{static_cast<std::size_t>(frame.sampleCount)};
            if (frame.spec.format != SampleFormat::S16 || frame.spec.channels != kDefaultAudioChannels
                || frame.spec.sampleRate != kDefaultAudioSampleRate || frame.pcmData.size() / kFrameBytes < frames)
                return false;
            const double mediaSecPerFrame{frame.playbackRate / static_cast<double>(frame.spec.sampleRate)};
            while (offset < frames)
            {
                AudioPcmChunk chunk{};
                chunk.frameCount = std::min(frames - offset, kMaxPcmChunkFrames);
                chunk.startMediaPtsSec = frame.ptsSec + static_cast<double>(offset) * mediaSecPerFrame;
                chunk.endMediaPtsSec = frame.ptsSec + static_cast<double>(offset + chunk.frameCount) * mediaSecPerFrame;
                chunk.audioGeneration = submission.generation;
                chunk.streamEpoch = epoch;
                chunk.fadeIn = fadeIn && !offset;
                std::memcpy(chunk.samples.data(), frame.pcmData.data() + offset * kFrameBytes, chunk.frameCount * kFrameBytes);
                const uint64_t tick{router->consumptionSequence(trackId)};
                if (!router->tryPushChunk(trackId, chunk))
                {
                    std::lock_guard lock{m_session.m_mutex};
                    if (m_session.currentLocked(epoch) && submission.generation == m_audioGeneration)
                    {
                        m_pendingAudioOffset = offset;
                        m_pendingAudioFrame = std::move(frame);
                        m_audioBlockedAt = tick;
                    }
                    return false;
                }
                if (chunk.fadeIn && chunk.frameCount < frames)
                {
                    // The first frame itself can exceed the entire ring.
                    std::lock_guard lock{m_session.m_mutex};
                    if (!m_session.currentLocked(epoch) || submission.generation != m_audioGeneration)
                        return false;
                    router->setTrackPaused(trackId, m_session.m_state == PlayerState::Paused);
                    m_session.m_counters.audioState = AudioActivationState::Active;
                }
                offset += chunk.frameCount;
            }
        }
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || submission.generation != m_audioGeneration)
            return false;
        if (submission.eof)
            router->markTrackEof(trackId, epoch);
        commitAudioLocked(submission);
        return !submission.eof;
    }
    std::lock_guard outputLock{m_outputMutex};
    if (!outputAttached(output))
        return false;
    if (output->requiresLegacyAudioDispatch())
    {
        std::function<bool()> job{};
        if (submission.eof)
        {
            job = [output, epoch] {
                output->setEof(epoch);
                return true;
            };
        }
        else
        {
            job = [output, frame = std::move(frame)]() mutable { return output->pushFrame(std::move(frame)); };
        }
        deferAudio(submission, std::move(job));
        return false;
    }
    const uint64_t tick{m_outputTicks.load()};
    if (submission.eof)
        output->markEof(epoch);
    else if (!output->tryPushFrame(frame))
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.currentLocked(epoch) && submission.generation == m_audioGeneration)
        {
            m_pendingAudioFrame = std::move(frame);
            m_audioBlockedAt = tick;
        }
        return false;
    }
    std::lock_guard lock{m_session.m_mutex};
    if (!m_session.currentLocked(epoch) || submission.generation != m_audioGeneration)
        return false;
    commitAudioLocked(submission);
    return !submission.eof;
}

Status SessionAudio::syncAudioDecoder()
{
    bool audible{};
    AudioStreamInfo audio{};
    {
        std::lock_guard lock{m_session.m_mutex};
        audible = m_audible && m_session.m_info.hasAudio();
        if (audible && !m_session.m_fileSource)
            audio = m_session.m_info.audio;
    }
    if (!audible)
    {
        m_audioDecoder.close();
        return Status::Ok();
    }
    const int threads{m_session.codecThreads()};
    return m_session.m_fileSource ? m_audioDecoder.open(m_session.m_fileSource->audioStream(), {}, threads)
                        : m_audioDecoder.open(audio, {}, threads);
}

void SessionAudio::runQuantum()
{
    const Clock::time_point deadline{Clock::now() + kDecodeQuantumBudgetUs};
    StreamEpoch epoch{};
    Status error{};
    bool flush{};
    bool reconfigure{};
    bool reconfigureTempo{};
    double rate{};
    Impl::BudgetWake budget{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(m_session.m_epoch) || m_session.m_pendingRateSeek || !m_session.m_sourceError.ok())
            return;
        budget = m_session.updateBudgetsLocked();
        epoch = m_session.m_epoch;
        if (m_legacyResult)
        {
            const Submission result{*m_legacyResult};
            m_legacyResult.reset();
            if (result.epoch == epoch && result.generation == m_audioGeneration)
            {
                if (result.accepted)
                    commitAudioLocked(result);
                else
                    error = Status::Error(ErrorCode::Aborted, "Audio output rejected frame");
            }
        }
        flush = std::exchange(m_flushAudio, false);
        reconfigure = std::exchange(m_reconfigureAudio, false);
        reconfigureTempo = std::exchange(m_reconfigureAudioTempo, false);
        rate = m_session.m_playbackRate;
    }
    budget.dispatch(m_session);
    if (error.ok() && reconfigure)
        error = syncAudioDecoder();
    else if (flush)
        m_audioDecoder.flush();
    if (flush || reconfigure)
        m_audioStretcher.flush();
    if (error.ok() && reconfigureTempo)
        error = m_audioStretcher.configure(AudioSpec{}, rate);
    if (!error.ok())
    {
        m_session.fail(error, epoch);
        return;
    }
    for (std::size_t count{}; count < kAudioPacketsPerQuantum && Clock::now() < deadline; ++count)
    {
        if (!decodeAudio(epoch))
            break;
    }
    m_session.finishIfDrained(epoch);
    m_session.deliverEvents();
    bool more{};
    std::shared_ptr<FFmpegFileSource> refill{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (!m_session.currentLocked(epoch) || m_session.m_pendingRateSeek)
            return;
        more = audioReadyLocked() || m_legacyResult || m_flushAudio;
        // A previously blocked PCM frame may have consumed the last
        // packet before the interleaved video queue reached its limit.
        if (m_session.m_fileSource && m_session.m_backpressure == MediaType::Video && audioNeedsPacketsLocked())
        {
            m_session.m_backpressure = MediaType::Unknown;
            if (m_session.updateFileDemandLocked())
                refill = m_session.m_fileSource;
        }
    }
    if (refill)
        m_session.m_services->m_demuxGroup.wake(refill);
    if (more)
        wakeAudio();
}

double SessionAudio::presentationClockLocked() const
{
    if (!m_session.m_visible && m_audible && m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
    {
        const AudioClockSnapshot snapshot{m_audioRouter->readTrackClockSnapshot(m_audioTrackId)};
        if (snapshot.valid && snapshot.streamEpoch == m_session.m_epoch && isValidPts(snapshot.ptsSec))
            return snapshot.ptsSec;
    }
    return m_session.m_clocks.masterTimeSec();
}

void SessionAudio::setDemand(bool audible) noexcept
try
{
    Impl::Call call{m_session.shared_from_this()};
    if (!call)
        return;
    std::unique_lock controlLock{m_session.m_controlMutex};
    IAudioOutput* output{};
    AudioRouter* router{};
    AudioTrackId trackId{kInvalidAudioTrackId};
    StreamEpoch epoch{};
    std::shared_ptr<FFmpegFileSource> refill{};
    std::optional<double> restoreTarget{};
    double joinClock{kInvalidPts};
    bool replay{};
    {
        std::lock_guard lock{m_session.m_mutex};
        m_audioRequested = audible;
        if ((!m_audioOutput && !m_audioRouter) || m_session.m_closing)
            return;
        if (!m_session.m_info.hasAudio())
        {
            m_audible = false;
            updateAudioWatchLocked();
            return;
        }
        if (m_audible == audible)
            return;
        output = m_audioOutput;
        router = m_audioRouter;
        trackId = m_audioTrackId;
        epoch = m_session.m_epoch;
        if (audible && router)
        {
            // Publish the slot and audible state together. The consumer only
            // starts after the first aligned PCM chunk is in the ring.
            trackId = router->registerTrack({}, true);
            if (trackId == kInvalidAudioTrackId)
                return;
            router->advanceMinStreamEpoch(trackId, epoch);
            m_audioTrackId = trackId;
        }
        else if (!audible && router)
        {
            router->setTrackPaused(trackId, true);
            m_audioTrackId = kInvalidAudioTrackId;
        }
        m_track.reset();
        m_track.m_packets.clear();
        const bool parked{m_session.fileParkedLocked()};
        replay = audible && m_session.m_seekable && m_session.m_state == PlayerState::EndOfFile;
        if (replay)
            restoreTarget = m_session.m_info.startSec;
        else if (audible && active(m_session.m_state) && m_session.m_seekable)
        {
            const double clock{m_session.m_clocks.masterTimeSec()};
            joinClock = clock;
            const bool joiningReplay{m_session.m_replayEpoch == epoch && (m_session.m_seekPendingEpoch == epoch
                || (m_session.m_counters.presentedVideoFrames == m_session.m_cycleStart.presentedVideoFrames
                    && m_session.m_counters.decodedAudioFrames == m_session.m_cycleStart.decodedAudioFrames))};
            if (!joinAudioLocked(clock) && !joiningReplay && (parked || router))
                restoreTarget = clock;
        }
        ++m_audioGeneration;
        m_lastAudioSyncSec = kInvalidPts;
        m_lastAudioClockSequence = 0;
        m_audible = audible;
        updateAudioWatchLocked();
        m_clockEnabled = audible && m_session.m_state == PlayerState::Playing;
        if (audible && !restoreTarget && isValidPts(joinClock))
            m_session.m_clocks.m_audioClock.setPts(joinClock, epoch);
        m_flushAudio = true;
        m_reconfigureAudio = true;
        m_pendingAudioFrame.reset();
        m_pendingAudioOffset = 0;
        m_audioBlockedAt.reset();
        m_session.m_counters.audioState = audible ? AudioActivationState::WarmingUp : AudioActivationState::Draining;
        if (!audible)
            m_session.m_clocks.resetForEpoch(epoch, m_session.m_clocks.masterTimeSec(), m_session.m_state != PlayerState::Playing);
        if (m_session.m_backpressure == MediaType::Audio)
            m_session.m_backpressure = MediaType::Unknown;
        m_session.completeParkedSeekLocked();
        if (!restoreTarget && m_session.updateFileDemandLocked())
            refill = m_session.m_fileSource;
    }
    if (!audible)
    {
        if (output)
            flushOutputCurrentEpoch();
        if (router && trackId != kInvalidAudioTrackId)
            router->unregisterTrack(trackId);
        std::lock_guard lock{m_session.m_mutex};
        if (!m_audible)
            m_session.m_counters.audioState = AudioActivationState::Dormant;
    }
    if (restoreTarget && !m_session.seek(*restoreTarget, SeekMode::Accurate, replay, true).ok())
    {
        std::lock_guard lock{m_session.m_mutex};
        if (m_session.updateFileDemandLocked())
            refill = m_session.m_fileSource;
    }
    controlLock.unlock();
    m_session.deliverEvents();
    if (refill)
        m_session.m_services->m_demuxGroup.wake(refill);
    m_session.wake(true);
}
catch (...) {}

bool SessionAudio::drained(StreamEpoch epoch, uint64_t generation)
{
    IAudioOutput* output{};
    AudioRouter* router{};
    AudioTrackId trackId{};
    {
        std::lock_guard lock{m_session.m_mutex};
        if (generation != m_audioGeneration || epoch != m_session.m_epoch)
            return false;
        if (!m_audible)
            return true;
        if (!m_track.m_drained)
            return false;
        output = m_audioOutput;
        router = m_audioRouter;
        trackId = m_audioTrackId;
    }
    if (output)
    {
        std::lock_guard outputLock{m_outputMutex};
        if (!outputAttached(output) || !output->isEofDrained(epoch))
            return false;
    }
    return !router || trackId == kInvalidAudioTrackId || router->isTrackEofDrained(trackId, epoch);
}

void SessionAudio::syncClock(double steadyNowSec)
{
    AudioRouter* audioRouter{};
    AudioTrackId audioTrack{kInvalidAudioTrackId};
    uint64_t audioGeneration{};
    {
        std::lock_guard lock{m_session.m_mutex};
        audioRouter = m_audioRouter;
        audioTrack = m_audioTrackId;
        audioGeneration = m_audioGeneration;
    }
    if (audioRouter && audioTrack != kInvalidAudioTrackId && std::isfinite(steadyNowSec))
    {
        const AudioClockSnapshot snapshot{audioRouter->readTrackClockSnapshot(audioTrack)};
        {
            std::lock_guard lock{m_session.m_mutex};
            if (!m_session.m_closing && m_session.m_state == PlayerState::Playing && audioTrack == m_audioTrackId
                && audioGeneration == m_audioGeneration
                && snapshot.valid && isValidPts(snapshot.ptsSec) && snapshot.streamEpoch == m_session.m_epoch
                && snapshot.sequence != m_lastAudioClockSequence)
            {
                const double audioCurrent{m_session.m_clocks.m_audioClock.getTimeSec(steadyNowSec)};
                const double measuredCurrent{isValidPts(audioCurrent) ? audioCurrent : m_session.m_clocks.m_externalClock.getTimeSec(steadyNowSec)};
                const double current{isValidPts(measuredCurrent) ? measuredCurrent : snapshot.ptsSec};
                const double difference{snapshot.ptsSec - current};
                const double rateScale{std::max(kDefaultPlaybackRate, m_session.m_playbackRate)};
                const double deadZone{kAudioSyncDeadZoneSec * rateScale};
                const double maxStep{kMaxAudioSyncStepSec * rateScale};
                double target{current};
                if (std::abs(difference) > deadZone)
                {
                    const double elapsed{isValidPts(m_lastAudioSyncSec)
                            ? std::max(0.0, steadyNowSec - m_lastAudioSyncSec)
                            : 0.0};
                    const double step{difference * std::min(1.0, elapsed / kAudioSyncWindowSec)};
                    target = current + std::clamp(step, -maxStep, maxStep);
                }
                m_session.m_clocks.m_audioClock.setPts(target, snapshot.streamEpoch);
                m_lastAudioSyncSec = steadyNowSec;
                m_lastAudioClockSequence = snapshot.sequence;
            }
        }
    }
}
Status PlaybackSession::setPlaybackRate(double rate)
{
    if (!isValidPlaybackRate(rate))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid playback rate");
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session unavailable");
    std::lock_guard controlLock{m_impl->m_controlMutex};
    std::shared_ptr<FFmpegFileSource> refill{};
    std::optional<double> restoreTarget{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || m_impl->m_state == PlayerState::Error)
            return Status::Error(ErrorCode::InvalidArgument, "Session unavailable");
        if (m_impl->m_source && m_impl->m_live)
            return isNormalPlaybackRate(rate) ? Status::Ok()
                : Status::Error(ErrorCode::NotSupported, "Playback rate is not supported for live streams");
        if (std::abs(m_impl->m_playbackRate - rate) <= kPlaybackRateEpsilon)
            return Status::Ok();

        m_impl->m_playbackRate = rate;
        m_impl->m_clocks.setRate(rate);
        m_impl->m_audio.m_reconfigureAudioTempo = true;
        if (!active(m_impl->m_state) || !m_impl->m_audio.m_audible || !m_impl->m_info.hasAudio())
            return Status::Ok();

        const double clock{m_impl->m_clocks.masterTimeSec()};
        m_impl->m_audio.m_flushAudio = true;
        if (m_impl->m_audio.m_audioRouter && m_impl->m_audio.m_audioTrackId != kInvalidAudioTrackId)
        {
            // Fence only the audio producer. Video keeps its epoch and queued frames.
            ++m_impl->m_audio.m_audioGeneration;
            m_impl->m_audio.m_audioRouter->setTrackPaused(m_impl->m_audio.m_audioTrackId, true);
            m_impl->m_audio.m_audioRouter->advanceMinAudioGeneration(m_impl->m_audio.m_audioTrackId, m_impl->m_audio.m_audioGeneration);
            m_impl->m_audio.clearPendingAudioLocked();
            m_impl->m_counters.audioState = AudioActivationState::WarmingUp;
            m_impl->m_audio.m_track.reset();
            m_impl->m_audio.m_track.m_packets.clear();
            if (m_impl->m_audio.joinAudioLocked(clock))
                m_impl->m_clocks.m_audioClock.setPts(clock, m_impl->m_epoch);
            else if (m_impl->m_seekable && isValidPts(clock))
                restoreTarget = clock;
            if (m_impl->m_backpressure == MediaType::Audio)
                m_impl->m_backpressure = MediaType::Unknown;
            if (!restoreTarget && m_impl->updateFileDemandLocked())
                refill = m_impl->m_fileSource;
        }
        else if (m_impl->m_seekable && isValidPts(clock))
            restoreTarget = clock;
        else
        {
            // No epoch change is possible. Retain compressed input but reject
            // backpressured PCM and legacy jobs from the previous rate.
            ++m_impl->m_audio.m_audioGeneration;
            m_impl->m_audio.clearPendingAudioLocked();
            m_impl->m_counters.audioState = AudioActivationState::WarmingUp;
            if (!m_impl->m_audio.m_track.m_drained)
                m_impl->m_audio.m_track.reset();
        }
        m_impl->m_pendingRateSeek = restoreTarget.has_value();
    }
    if (restoreTarget)
        return m_impl->seek(*restoreTarget, SeekMode::Accurate, false, true);
    if (refill)
        m_impl->m_services->m_demuxGroup.wake(refill);
    m_impl->m_audio.wakeAudio();
    return Status::Ok();
}

double PlaybackSession::playbackRate() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_playbackRate;
}

AudioTrackId PlaybackSession::audioTrackId() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_audio.m_audioTrackId;
}
} // namespace mymedia::engine
