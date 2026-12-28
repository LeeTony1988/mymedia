#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/audio_router.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include "audio_decoder.h"
#include "engine_runtime_internal.h"
#include "ffmpeg_file_source.h"
#include "media_clock.h"
#include "video_decoder.h"

namespace mymedia::engine
{
namespace
{
using Clock = std::chrono::steady_clock;
using PacketQueue = base::BoundedPacketQueue<MediaPacket>;
constexpr double kPresentEarlyToleranceSec{0.001};
constexpr double kSeekPrerollToleranceSec{0.001};
constexpr double kAudioCatchupToleranceSec{0.020};
constexpr double kAudioSyncThresholdSec{0.025};
constexpr double kAudioSyncWindowSec{0.200};
constexpr double kMaxAudioSyncStepSec{0.020};
constexpr std::chrono::microseconds kDecodeQuantumBudgetUs{2000};
constexpr std::size_t kAudioPacketsPerQuantum{4};
constexpr std::size_t kFocusFrameDepth{6U};
constexpr double kMillisecondsPerSecond{1000.0};

bool active(PlayerState state)
{
    return state == PlayerState::Playing || state == PlayerState::Paused;
}

struct Track
{
    PacketQueue m_packets{};
    bool m_drainSent{false};
    bool m_drained{false};
    bool m_mayReceive{false};

    void reset()
    {
        m_drainSent = false;
        m_drained = false;
        m_mayReceive = false;
    }

    bool ready(bool eof) const
    {
        return !m_drained && (m_mayReceive || !m_packets.empty() || eof);
    }
};

} // namespace

struct PlaybackSession::Impl final : IMediaPacketSink, std::enable_shared_from_this<Impl>
{
    explicit Impl(std::shared_ptr<void> runtime)
        : m_services{std::static_pointer_cast<EngineRuntimeInternal>(std::move(runtime))}
    {
        if (m_services)
        {
            m_sessionId = m_services->m_nextSessionId.fetch_add(1U, std::memory_order_relaxed);
            m_hwPreference = m_services->m_config.hwDecodePreference;
            m_hwTelemetry.requestedMode = m_hwPreference;
        }
    }

    void wake(bool control = false)
    {
        const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)};
        if (!strand || m_closing)
            return;
        if (control)
            strand->notifyControlWorkAvailable(m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire));
        else
            strand->notifyWorkAvailable(m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire), m_priority.load());
    }

    void syncSessionTierLocked()
    {
        if (m_services)
            m_services->m_resourceGovernor.setSessionTier(m_sessionId, m_counters.decodeTier);
    }

    // Only state transitions and event ordering are protected by the session
    // mutex. Observers may immediately re-enter all query methods.
    void stateLocked(PlayerState state)
    {
        if (m_state == state)
            return;
        m_state = state;
        if (m_observer)
            m_events.push_back({PlayerEventType::StateChanged, state, m_epoch});
    }

    void completeSeekLocked(double pts)
    {
        if (m_seekPendingEpoch != m_epoch)
            return;
        m_seekPendingEpoch = kInvalidEpoch;
        const bool silent{m_silentSeekEpoch == m_epoch};
        m_silentSeekEpoch = kInvalidEpoch;
        if (m_observer && !silent)
            m_events.push_back({PlayerEventType::SeekCompleted, m_state, m_epoch, pts});
    }

    void deliverEvents()
    {
        std::unique_lock lock{m_mutex};
        if (m_delivering)
            return;
        m_delivering = true;
        while (!m_events.empty())
        {
            const PlayerEvent event{std::move(m_events.front())};
            m_events.pop_front();
            IPlayerObserver* observer{m_observer};
            if (!observer || (event.type == PlayerEventType::SeekCompleted && event.epoch != m_epoch))
                continue;
            lock.unlock();
            observer->onEvent(event);
            lock.lock();
        }
        m_delivering = false;
    }

    Status fail(Status status, StreamEpoch epoch)
    {
        IAudioOutput* output{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || m_epoch != epoch || m_state == PlayerState::Error)
                return status;
            m_lastStatus = status;
            m_clockEnabled = false;
            m_clocks.setPaused(true);
            if (m_observer)
                m_events.push_back({PlayerEventType::Error, PlayerState::Error, epoch, kInvalidPts, status});
            stateLocked(PlayerState::Error);
            output = m_audioOutput;
        }
        if (output)
            output->abort();
        deliverEvents();
        return status;
    }

    bool fileParkedLocked() const
    {
        return m_fileSource && !m_visible && !m_audible;
    }

    // Change demand under the same lock as visibility, audio and queue watermarks.
    // A delayed pool wake rechecks this flag and cannot undo a later pause.
    bool updateFileDemandLocked()
    {
        if (!m_fileSource)
            return false;
        const bool demand{!m_closing && active(m_state) && !m_eof && !fileParkedLocked()
            && m_backpressure == MediaType::Unknown};
        m_fileSource->setDemandActive(demand);
        return demand;
    }

    bool onPacket(MediaPacket packet) noexcept override
    {
        bool accepted{};
        {
            std::lock_guard lock{m_mutex};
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
            const bool video{packet.mediaType == MediaType::Video};
            if (video)
            {
                if (!m_info.hasVideo())
                    return true;
                if (!m_visible)
                    return true;
            }
            else if (!m_audible || !m_info.hasAudio() || packet.mediaType != MediaType::Audio)
                return true;
            if (m_live && !video)
                packet.isKeyFrame = true;
            if (m_live && !isValidPts(m_liveAnchor) && isValidPts(packet.ptsSec))
            {
                m_liveAnchor = packet.ptsSec;
                m_clocks.resetForEpoch(m_epoch, m_liveAnchor, m_state != PlayerState::Playing);
            }
            PacketQueue& queue{video ? m_video.m_packets : m_audio.m_packets};
            packet.byteCharge = std::max(packet.byteCharge, packet.size);
            accepted = queue.tryPush(std::move(packet));
            if (m_fileSource && (!accepted || queue.isAtHighWatermark()))
            {
                m_backpressure = video ? MediaType::Video : MediaType::Audio;
                m_fileSource->setDemandActive(false);
            }
        }
        if (accepted)
            wake();
        return accepted;
    }

    void onConfigTransition(const MediaInfo& info, uint64_t configEpoch) noexcept override
    {
        std::lock_guard<std::recursive_mutex> controlLock{m_controlMutex};
        IAudioOutput* output{};
        StreamEpoch epoch{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || (m_configReceived && configEpoch <= m_configEpoch))
                return;
            m_configReceived = true;
            m_configEpoch = configEpoch;
            m_liveAnchor = kInvalidPts;
            m_info = info;
            m_audible = info.hasAudio() && m_audioRequested;
            if (m_audible && m_audioRouter && m_audioTrackId == kInvalidAudioTrackId)
            {
                const AudioTrackId trackId{m_audioRouter->registerTrack({}, true)};
                m_audioTrackId = trackId;
                m_audible = trackId != kInvalidAudioTrackId;
            }
            if (!m_audible && m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
            {
                m_audioRouter->unregisterTrack(m_audioTrackId);
                m_audioTrackId = kInvalidAudioTrackId;
            }
            m_clockEnabled = m_audible && m_state == PlayerState::Playing;
            const double clock{m_clocks.masterTimeSec()};
            epoch = advanceLocked(isValidPts(clock) ? clock : info.startSec, SeekMode::KeyFrame, false);
            m_reconfigure = true;
            output = m_audioOutput;
        }
        if (output)
            output->flush(epoch);
        wake(true);
    }

    void onEndOfStream(StreamEpoch epoch) noexcept override
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || (epoch != m_sourceEpoch && epoch != m_epoch))
                return;
            m_eof = true;
        }
        wake();
    }

    void onSourceError(const Status& status, StreamEpoch epoch) noexcept override
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || (epoch != m_sourceEpoch && epoch != m_epoch))
                return;
            m_sourceError = status;
        }
        // Source notifications can run inside a demux operation.
        wake(true);
    }

    void resetTracksLocked()
    {
        m_video.reset();
        m_audio.reset();
        m_frames.clear();
        m_lastPreroll.reset();
        m_pendingAudioFrame.reset();
        m_audioBlockedAt.reset();
        m_lastAudioSyncSec = kInvalidPts;
        m_lastAudioClockSequence = 0;
        m_backpressure = MediaType::Unknown;
        m_eof = false;
        m_sourceError = {};
        m_landing = false;
        m_seekPendingEpoch = kInvalidEpoch;
        m_counters.audioState = m_audible ? AudioActivationState::WarmingUp : AudioActivationState::Dormant;
    }

    StreamEpoch advanceLocked(double target, SeekMode mode, bool seek)
    {
        ++m_epoch;
        if (m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
        {
            m_audioRouter->setTrackPaused(m_audioTrackId, true);
            m_audioRouter->advanceMinStreamEpoch(m_audioTrackId, m_epoch);
        }
        m_silentSeekEpoch = kInvalidEpoch;
        m_video.m_packets.clearBeforeEpoch(m_epoch);
        m_audio.m_packets.clearBeforeEpoch(m_epoch);
        resetTracksLocked();
        m_seekTargetSec = target;
        m_nextVideoPts = target;
        m_seekPrerollTargetSec = mode == SeekMode::Accurate ? target : kInvalidPts;
        m_seekPendingEpoch = seek ? m_epoch : kInvalidEpoch;
        m_waitingForKeyFrame = true;
        m_flushVideo = true;
        m_flushAudio = true;
        m_clocks.resetForEpoch(m_epoch, target, m_state != PlayerState::Playing);
        return m_epoch;
    }

    void releaseHwSlotLocked() noexcept
    {
        if (std::exchange(m_hwSlotHeld, false))
            m_services->m_hwDevice->releaseHwSlot();
    }

    void updateHardwareLocked(const HwDecodeTelemetry& telemetry)
    {
        m_hwTelemetry = telemetry;
        m_counters.hardwareDecode = telemetry.state == HwDecodeState::HwActive;
        if (!m_counters.hardwareDecode)
            releaseHwSlotLocked();
        m_domain.store(m_counters.hardwareDecode ? DecodeDomain::HardwareSubmit : DecodeDomain::SoftwareCompute,
            std::memory_order_release);
    }

    Status openVideo(CodecInput input, double fps, int threads)
    {
        void* host{};
        void* context{};
        {
            std::lock_guard lock{m_services->m_mutex};
            host = m_services->m_config.hostD3D11Device;
            context = m_services->m_hostD3D11Context;
        }
        HwDecodePreference preference{};
        HwDeviceContextPtr reserved{};
        GpuInteropMode interop{GpuInteropMode::AutoZeroCopy};
        {
            std::lock_guard lock{m_mutex};
            if (!m_visible || m_closing)
                return Status::Ok();
            preference = m_hwPreference;
            // Legacy push sinks without a graphics device need CPU planes.
            // Pull clients can consume a leased surface on the standalone device.
            if (!host && m_legacyVideoSink)
            {
                interop = GpuInteropMode::CpuOnly;
                if (preference == HwDecodePreference::Auto)
                    preference = HwDecodePreference::Disabled;
            }
            if (preference != HwDecodePreference::Disabled && !m_hwSlotHeld)
                m_hwSlotHeld = m_services->m_hwDevice->tryAcquireHwSlot();
            if (m_hwSlotHeld)
                reserved = m_services->m_hwDevice;
        }
        const Status status{m_videoDecoder.open(input, fps, threads, std::move(reserved), preference, interop, host, context)};
        std::lock_guard lock{m_mutex};
        updateHardwareLocked(m_videoDecoder.telemetry());
        return status;
    }

    Status openDecoders(const MediaInfo& info, bool audio)
    {
        const int threads{ResourceGovernor::codecThreadCount(m_services->m_activeSessions.load(), false)};
        if (m_fileSource)
        {
            if (info.hasVideo())
            {
                const Status status{openVideo(m_fileSource->videoStream(), info.video.fps, threads)};
                if (!status.ok())
                    return status;
            }
            return audio ? m_audioDecoder.open(m_fileSource->audioStream(), {}, threads) : Status::Ok();
        }

        if (info.hasVideo())
        {
            const Status status{openVideo(info.video, info.video.fps, threads)};
            if (!status.ok())
                return status;
        }
        return audio ? m_audioDecoder.open(info.audio, {}, threads) : Status::Ok();
    }

    bool videoReadyLocked() const
    {
        return m_info.hasVideo() && m_visible && m_frames.size() < m_frameCapacity
            && (m_state == PlayerState::Playing || m_seekPendingEpoch == m_epoch)
            && m_video.ready(m_eof);
    }

    bool audioReadyLocked() const
    {
        if (!m_audible || m_legacyBusy || m_legacyResult || m_audio.m_drained || (m_state == PlayerState::Paused && m_counters.audioState != AudioActivationState::WarmingUp))
            return false;
        if (m_pendingAudioFrame)
            return !m_audioBlockedAt || *m_audioBlockedAt != m_audioTicks.load();
        return m_audio.ready(m_eof);
    }

    bool currentLocked(StreamEpoch epoch) const
    {
        return !m_closing && m_epoch == epoch && active(m_state);
    }

    // receive first: the previous packet may have left reordered frames or
    // resampler output in the decoder. Never consume input from a later epoch.
    template <typename Decoder, typename Frame>
    Status decodeStep(StreamEpoch epoch, Track& track, Decoder& decoder, Frame& frame)
    {
        const bool video{&track == &m_video};
        Status status{decoder.receiveFrame(frame)};
        if (!status.ok() || frame.valid())
            return status;

        MediaPacket packet{};
        bool drain{false};
        bool discard{false};
        std::optional<MediaInfo> upgrade{};
        int streamIndex{};
        std::shared_ptr<FFmpegFileSource> refill{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || (video ? m_flushVideo || !m_visible : m_flushAudio || !m_audible))
                return Status::Ok();
            track.m_mayReceive = false;
            if (track.m_packets.tryPop(packet))
            {
                if (!m_eof && m_fileSource && track.m_packets.isBelowLowWatermark()
                    && (m_backpressure == MediaType::Unknown || m_backpressure == packet.mediaType))
                {
                    m_backpressure = MediaType::Unknown;
                    if (updateFileDemandLocked())
                        refill = m_fileSource;
                }
                streamIndex = video ? m_info.video.streamIndex : m_info.audio.streamIndex;
                if (video && m_waitingForKeyFrame)
                {
                    discard = !packet.isKeyFrame;
                    m_waitingForKeyFrame = discard;
                }
                if (video && packet.isKeyFrame && m_hwTelemetry.state == HwDecodeState::SwFallbackActive
                    && m_priority.load() == DecodePriority::High && m_hwPreference != HwDecodePreference::Disabled
                    && m_services->m_hwDevice->hasAvailableSlot())
                    upgrade = m_info;
                if (!video && m_counters.audioState == AudioActivationState::WarmingUp && isValidPts(packet.ptsSec))
                {
                    const double clock{m_clocks.masterTimeSec()};
                    const double earliest{m_audioRouter ? clock : clock - kAudioCatchupToleranceSec};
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
            m_services->m_fileDemuxPool.wake(refill);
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
        // Keep this exact key packet alive across the switch. openVideo also
        // reopens software if the slot was taken or device creation failed.
        if (upgrade)
        {
            status = openDecoders(*upgrade, false);
            if (!status.ok())
                return status;
            std::lock_guard lock{m_mutex};
            m_videoDecoder.setDecodeTier(m_counters.decodeTier);
        }
        status = decoder.sendPacket(native);
        if (!status.ok())
            return status;
        return decoder.receiveFrame(frame);
    }

    void decodeVideo(StreamEpoch epoch, DecodeTier tier)
    {
        std::unique_lock videoLock{m_videoGate};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || !m_visible || m_flushVideo)
                return;
        }
        m_videoDecoder.setDecodeTier(tier);
        VideoFrame frame{};
        const Status status{decodeStep(epoch, m_video, m_videoDecoder, frame)};
        const HwDecodeTelemetry telemetry{m_videoDecoder.telemetry()};
        if (!status.ok() && status.code != ErrorCode::EndOfFile)
        {
            videoLock.unlock();
            fail(status, epoch);
            return;
        }

        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || m_flushVideo || !m_visible)
            return;
        updateHardwareLocked(telemetry);
        if (status.code == ErrorCode::EndOfFile)
        {
            m_video.m_drained = true;
            if (!m_lastPreroll)
                return;
            frame = std::move(*m_lastPreroll);
            m_lastPreroll.reset();
        }
        else
        {
            if (!frame.valid())
                return;
            ++m_counters.decodedVideoFrames;
            if (!isValidPts(frame.ptsSec))
                frame.ptsSec = m_nextVideoPts;
            m_nextVideoPts = frame.ptsSec + frame.durationSec;
            if (isValidPts(m_seekPrerollTargetSec) && frame.ptsSec < m_seekPrerollTargetSec - kSeekPrerollToleranceSec)
            {
                if (m_lastPreroll)
                    ++m_counters.droppedVideoFrames;
                m_lastPreroll = std::move(frame);
                return;
            }
            if (m_lastPreroll)
            {
                ++m_counters.droppedVideoFrames;
                m_lastPreroll.reset();
            }
        }

        frame.epoch = epoch;
        frame.gpuFrame.epoch = epoch;
        const double pts{frame.ptsSec};
        const std::deque<VideoFrame>::iterator position{std::upper_bound(m_frames.begin(), m_frames.end(), pts, [](double time, const VideoFrame& value) {
            return time < value.ptsSec;
        })};
        m_frames.insert(position, std::move(frame));
        if (m_seekPendingEpoch == epoch)
        {
            m_landing = true;
            if (m_state == PlayerState::Paused || !isValidPts(m_seekPrerollTargetSec))
                m_clocks.resetForEpoch(epoch, pts, m_state == PlayerState::Paused);
            completeSeekLocked(pts);
        }
        m_seekPrerollTargetSec = kInvalidPts;
    }

    struct Submission
    {
        StreamEpoch epoch{};
        uint64_t generation{};
        double pts{kInvalidPts};
        bool eof{};
        bool accepted{};
    };

    void commitAudioLocked(const Submission& result)
    {
        if (result.eof)
        {
            m_audio.m_drained = true;
            return;
        }
        ++m_counters.decodedAudioFrames;
        if (m_audioRouter && m_counters.audioState == AudioActivationState::WarmingUp)
            m_audioRouter->setTrackPaused(m_audioTrackId, m_state == PlayerState::Paused);
        m_counters.audioState = AudioActivationState::Active;
        if ((!m_info.hasVideo() || !m_visible) && m_seekPendingEpoch == m_epoch)
        {
            if (m_state == PlayerState::Paused)
                m_clocks.resetForEpoch(m_epoch, result.pts, true);
            completeSeekLocked(result.pts);
        }
    }

    // A legacy backend's pushFrame(false) means a permanent rejection. In
    // contrast, tryPushFrame(false) is backpressure and retains the PCM frame.
    void deferAudio(Submission result, std::function<bool()> job)
    {
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(result.epoch) || result.generation != m_audioGeneration || !job)
                return;
            m_legacyBusy = true;
        }
        try
        {
            const bool posted{m_services->m_legacyAudio.post(this, [self = shared_from_this(), result, job = std::move(job)]() mutable {
                try
                {
                    result.accepted = !self->m_closing && job();
                }
                catch (...)
                {
                    result.accepted = false;
                }
                {
                    std::lock_guard lock{self->m_mutex};
                    self->m_legacyResult = result;
                    self->m_legacyBusy = false;
                }
                self->m_legacyIdle.notify_all();
                self->wake();
            })};
            if (!posted)
            {
                std::lock_guard lock{m_mutex};
                m_legacyBusy = false;
            }
        }
        catch (...)
        {
            std::lock_guard lock{m_mutex};
            m_legacyBusy = false;
            throw;
        }
    }

    bool decodeAudio(StreamEpoch epoch)
    {
        AudioFrame frame{};
        IAudioOutput* output{};
        AudioRouter* router{};
        AudioTrackId trackId{kInvalidAudioTrackId};
        Submission submission{};
        bool fadeIn{};
        submission.epoch = epoch;
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_flushAudio || !audioReadyLocked())
                return false;
            submission.generation = m_audioGeneration;
            output = m_audioOutput;
            router = m_audioRouter;
            trackId = m_audioTrackId;
            if (m_pendingAudioFrame)
            {
                frame = std::move(*m_pendingAudioFrame);
                m_pendingAudioFrame.reset();
                m_audioBlockedAt.reset();
            }
        }
        if (!frame.valid())
        {
            const Status status{decodeStep(epoch, m_audio, m_audioDecoder, frame)};
            if (status.code == ErrorCode::EndOfFile)
                submission.eof = true;
            else if (!status.ok())
            {
                fail(status, epoch);
                return false;
            }
            else if (!frame.valid())
                return true;
        }
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_flushAudio || submission.generation != m_audioGeneration)
                return false;
            frame.epoch = epoch;
            if (!isValidPts(frame.ptsSec))
                frame.ptsSec = m_seekTargetSec;
            fadeIn = m_counters.audioState == AudioActivationState::WarmingUp;
            if (router && fadeIn && !submission.eof && isValidPts(frame.ptsSec))
            {
                const double videoClock{m_clocks.masterTimeSec()};
                if (isValidPts(videoClock) && frame.ptsSec < videoClock - kAudioCatchupToleranceSec)
                {
                    ++m_counters.droppedStalePackets;
                    return true;
                }
            }
            submission.pts = frame.ptsSec;
        }

        if (!output && (!router || trackId == kInvalidAudioTrackId))
            return false;
        if (router && trackId != kInvalidAudioTrackId)
        {
            if (submission.eof)
            {
                router->markTrackEof(trackId, epoch);
            }
            else
            {
                AudioPcmChunk chunk{};
                chunk.frameCount = std::min<std::size_t>(static_cast<std::size_t>(frame.sampleCount), kMaxPcmChunkFrames);
                chunk.startMediaPtsSec = frame.ptsSec;
                chunk.endMediaPtsSec = frame.ptsSec + static_cast<double>(chunk.frameCount) / static_cast<double>(std::max(frame.spec.sampleRate, 1));
                chunk.streamEpoch = epoch;
                chunk.fadeIn = fadeIn;
                const std::size_t sampleBytes{chunk.frameCount * kDefaultAudioChannels * sizeof(int16_t)};
                if (frame.spec.format == SampleFormat::S16 && frame.spec.channels == kDefaultAudioChannels && frame.spec.sampleRate == kDefaultAudioSampleRate && frame.pcmData.size() >= sampleBytes)
                    std::memcpy(chunk.samples.data(), frame.pcmData.data(), sampleBytes);
                else
                    return false;
                const uint64_t tick{m_audioTicks.load()};
                if (!router->tryPushChunk(trackId, chunk))
                {
                    std::lock_guard lock{m_mutex};
                    if (currentLocked(epoch) && submission.generation == m_audioGeneration)
                    {
                        m_pendingAudioFrame = std::move(frame);
                        m_audioBlockedAt = tick;
                    }
                    return false;
                }
            }
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || submission.generation != m_audioGeneration)
                return false;
            commitAudioLocked(submission);
            return !submission.eof;
        }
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
        const uint64_t tick{m_audioTicks.load()};
        if (submission.eof)
            output->markEof(epoch);
        else if (!output->tryPushFrame(frame))
        {
            std::lock_guard lock{m_mutex};
            if (currentLocked(epoch) && submission.generation == m_audioGeneration)
            {
                m_pendingAudioFrame = std::move(frame);
                m_audioBlockedAt = tick;
            }
            return false;
        }
        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || submission.generation != m_audioGeneration)
            return false;
        commitAudioLocked(submission);
        return !submission.eof;
    }

    void finishIfDrained(StreamEpoch epoch)
    {
        IAudioOutput* output{};
        AudioRouter* router{};
        AudioTrackId trackId{kInvalidAudioTrackId};
        uint64_t generation{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || !m_eof || m_state != PlayerState::Playing || !m_frames.empty()
                || (m_info.hasVideo() && !m_video.m_drained) || (m_audible && !m_audio.m_drained))
                return;
            output = m_audible ? m_audioOutput : nullptr;
            router = m_audible ? m_audioRouter : nullptr;
            trackId = m_audioTrackId;
            generation = m_audioGeneration;
        }
        if (output && !output->isEofDrained(epoch))
            return;
        if (router && trackId != kInvalidAudioTrackId && !router->isTrackEofDrained(trackId, epoch))
            return;
        std::lock_guard lock{m_mutex};
        if (currentLocked(epoch) && m_state == PlayerState::Playing && generation == m_audioGeneration && m_eof && m_frames.empty())
        {
            m_clockEnabled = false;
            m_clocks.setPaused(true);
            stateLocked(PlayerState::EndOfFile);
        }
    }

    std::size_t frameCapacity(std::size_t routes) const
    {
        // A focused local stream can absorb transient VSync stalls using the
        // single-view ring budget. Keep the tile budget for other streams.
        if (m_fileSource && m_priority.load() == DecodePriority::High)
            return kFocusFrameDepth;
        return ResourceGovernor::frameRingDepth(routes);
    }

    void govern(StreamEpoch epoch)
    {
        const Clock::time_point now{Clock::now()};
        if (now < m_nextSample)
            return;
        m_nextSample = now + EngineRuntimeInternal::kGovernanceInterval;
        ResourceMetrics metrics{m_services->sampleResources(now)};
        const std::size_t routes{m_services->m_activeSessions.load()};
        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch))
            return;
        metrics.visible = m_visible;
        metrics.highPriority = m_priority.load() == DecodePriority::High;
        if (!m_frames.empty())
            metrics.clockLagMs = std::max(0.0, (m_clocks.masterTimeSec() - m_frames.front().ptsSec) * kMillisecondsPerSecond);
        if (m_visible)
        {
            const DecodeTier previous{m_counters.decodeTier};
            m_counters.decodeTier = m_services->m_resourceGovernor.update(m_hysteresis, m_counters.decodeTier, m_tierPolicy, metrics, now);
            if (m_counters.decodeTier != previous)
                syncSessionTierLocked();
        }
        m_frameCapacity = frameCapacity(routes);
        base::PacketQueueLimits limits{ResourceGovernor::packetQueueLimits(routes)};
        if (m_services->m_resourceGovernor.hardMemoryLimitExceeded(metrics))
            limits = ResourceGovernor::hardMemoryPacketQueueLimits(limits);
        if (m_fileSource)
        {
            // Local/on-demand sources must not lose queued packets on watermark
            // shrink; pause demand and let the decoder drain naturally instead.
            m_video.m_packets.setLimitsPreservingQueued(limits);
            m_audio.m_packets.setLimitsPreservingQueued(limits);
            if (!m_eof && (m_video.m_packets.isAtHighWatermark() || m_audio.m_packets.isAtHighWatermark()))
            {
                m_backpressure = m_video.m_packets.isAtHighWatermark() ? MediaType::Video : MediaType::Audio;
                m_fileSource->setDemandActive(false);
            }
        }
        else
        {
            // setLimits realigns to a keyframe. During normal live playback
            // the decoder already owns the reference frames, so only realign
            // when tightening a budget actually requires dropping packets.
            const auto updateLimits{[&limits](PacketQueue& queue) {
                const base::PacketQueueStats stats{queue.stats()};
                if (stats.items > limits.maxItems || stats.bytes > limits.maxBytes
                    || (limits.maxDurationUs > 0 && stats.durationUs > limits.maxDurationUs))
                    queue.setLimits(limits);
                else
                    queue.setLimitsPreservingQueued(limits);
            }};
            updateLimits(m_video.m_packets);
            updateLimits(m_audio.m_packets);
        }
    }

    Status syncRouterDecoder()
    {
        bool audible{};
        AudioStreamInfo audio{};
        {
            std::lock_guard lock{m_mutex};
            audible = m_audible && m_info.hasAudio();
            if (audible && !m_fileSource)
                audio = m_info.audio;
        }
        if (!audible)
        {
            m_audioDecoder.close();
            return Status::Ok();
        }
        const int threads{ResourceGovernor::codecThreadCount(m_services->m_activeSessions.load(), false)};
        return m_fileSource ? m_audioDecoder.open(m_fileSource->audioStream(), {}, threads)
                            : m_audioDecoder.open(audio, {}, threads);
    }

    void runQuantum()
    {
        const Clock::time_point deadline{Clock::now() + kDecodeQuantumBudgetUs};
        StreamEpoch epoch{};
        Status error{};
        bool flushVideo{};
        bool flushAudio{};
        bool reconfigure{};
        bool reconfigureVideo{};
        DecodeTier flushTier{};
        MediaInfo info{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing)
                return;
            epoch = m_epoch;
            error = m_sourceError;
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
            if (error.ok() && !active(m_state))
                return;
            flushVideo = std::exchange(m_flushVideo, false);
            flushAudio = std::exchange(m_flushAudio, false);
            reconfigure = std::exchange(m_reconfigure, false);
            reconfigureVideo = std::exchange(m_reconfigureVideo, false);
            flushTier = m_counters.decodeTier;
            if (reconfigure || reconfigureVideo)
                info = m_info;
        }
        if (!error.ok())
        {
            fail(error, epoch);
            return;
        }

        if (m_audioRouter && (reconfigure || flushAudio))
        {
            const Status status{syncRouterDecoder()};
            if (!status.ok())
            {
                fail(status, epoch);
                return;
            }
        }
        if (reconfigure || reconfigureVideo)
        {
            Status status{};
            {
                std::lock_guard videoLock{m_videoGate};
                m_videoDecoder.close();
                if (reconfigure && !m_audioRouter)
                    m_audioDecoder.close();
                else if (flushAudio && !m_audioRouter)
                    m_audioDecoder.flush();
                if (!info.hasVideo())
                {
                    std::lock_guard lock{m_mutex};
                    updateHardwareLocked({});
                }
                status = openDecoders(info, reconfigure && info.hasAudio() && m_audioOutput);
            }
            if (!status.ok())
            {
                fail(status, epoch);
                return;
            }
        }
        else if (flushVideo || flushAudio)
        {
            if (flushVideo)
            {
                m_videoDecoder.flush();
                m_videoDecoder.setDecodeTier(flushTier);
            }
            if (flushAudio && !m_audioRouter)
                m_audioDecoder.flush();
        }
        else
        {
            govern(epoch);
            bool video{};
            DecodeTier tier{};
            {
                std::lock_guard lock{m_mutex};
                if (!currentLocked(epoch))
                    return;
                video = videoReadyLocked();
                tier = m_counters.decodeTier;
            }
            if (video && !m_audioRouter)
                decodeVideo(epoch, tier);
            for (std::size_t count{}; count < kAudioPacketsPerQuantum && Clock::now() < deadline; ++count)
            {
                if (!decodeAudio(epoch))
                    break;
            }
            if (video && m_audioRouter)
                decodeVideo(epoch, tier);
            finishIfDrained(epoch);
        }
        deliverEvents();
        bool more{};
        {
            std::lock_guard lock{m_mutex};
            more = currentLocked(epoch) && (videoReadyLocked() || audioReadyLocked() || m_legacyResult.has_value());
        }
        if (more)
            wake();
    }

    Status seek(double target, SeekMode mode, bool replay, bool silent = false)
    {
        StreamEpoch epoch{};
        bool paused{};
        bool failed{false};
        Status failure{};
        std::shared_ptr<IMediaSource> source{};
        std::shared_ptr<FFmpegFileSource> file{};
        IAudioOutput* output{};
        {
            std::lock_guard controlLock{m_controlMutex};
            {
                std::lock_guard lock{m_mutex};
                if (!m_closing && m_source && m_live)
                    return Status::Error(ErrorCode::NotSupported, "Live source is not seekable");
                if (m_closing || !m_source || !std::isfinite(target) || (!active(m_state) && m_state != PlayerState::EndOfFile))
                    return Status::Error(ErrorCode::InvalidArgument, "Invalid seek request");
                if (!m_seekable)
                    return Status::Error(ErrorCode::NotSupported, "Source is not seekable");
                target = std::max(target, m_info.startSec);
                if (m_info.durationSec > 0)
                    target = std::min(target, m_info.startSec + m_info.durationSec);
                const bool fromEnd{m_state == PlayerState::EndOfFile};
                paused = m_state == PlayerState::Paused || (fromEnd && !replay);
                epoch = advanceLocked(target, mode, true);
                if (silent)
                    m_silentSeekEpoch = epoch;
                if (fromEnd)
                {
                    stateLocked(paused ? PlayerState::Paused : PlayerState::Playing);
                    m_clocks.setPaused(paused);
                }
                m_clockEnabled = !paused && m_audible;
                m_sourceEpoch = epoch;
                file = m_fileSource;
                updateFileDemandLocked();
                source = m_source;
                output = m_audioOutput;
            }
            if (output)
            {
                output->flush(epoch);
                output->setPaused(paused);
            }
            if (file)
            {
                if (!m_services->m_fileDemuxPool.enqueueSeek(file, target, mode, epoch))
                {
                    failed = true;
                    failure = Status::Error(ErrorCode::Aborted, "Demux pool stopped");
                }
            }
            else
            {
                const Status status{source->requestSeek(target, mode, epoch)};
                if (!status.ok())
                {
                    failed = true;
                    failure = status;
                }
            }
        }
        deliverEvents();
        if (failed)
            return fail(failure, epoch);
        wake(true);
        return Status::Ok();
    }

    void finishClose() noexcept;

    std::shared_ptr<EngineRuntimeInternal> m_services;
    std::shared_ptr<IMediaSource> m_source{};
    std::shared_ptr<FFmpegFileSource> m_fileSource{};
    std::shared_ptr<DecodeStrand> m_strand{};
    std::atomic<DecodeDomain> m_domain{DecodeDomain::SoftwareCompute};
    HwDecodePreference m_hwPreference{HwDecodePreference::Auto};
    HwDecodeTelemetry m_hwTelemetry{};
    bool m_hwSlotHeld{false};
    // Hide waits only for video work to retire its local frame, never for
    // strand teardown. Acquire this gate before the session mutex.
    std::mutex m_videoGate{};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    std::atomic<bool> m_closing{false};
    std::atomic<bool> m_clockEnabled{false};
    std::atomic<uint64_t> m_audioTicks{};
    double m_lastAudioSyncSec{kInvalidPts};
    uint64_t m_lastAudioClockSequence{};
    SyncClockSet m_clocks{};
    mutable std::mutex m_mutex{};
    mutable std::recursive_mutex m_controlMutex{};
    IAudioOutput* m_audioOutput{};
    AudioRouter* m_audioRouter{};
    AudioTrackId m_audioTrackId{kInvalidAudioTrackId};
    IPlayerObserver* m_observer{};
    std::deque<PlayerEvent> m_events{};
    bool m_delivering{false};
    MediaInfo m_info{};
    Status m_lastStatus{};
    Status m_sourceError{};
    PlaybackSessionStats m_counters{};
    PlayerState m_state{PlayerState::Idle};
    StreamEpoch m_epoch{kInvalidEpoch};
    StreamEpoch m_sourceEpoch{kInitialEpoch};
    double m_liveAnchor{kInvalidPts};
    StreamEpoch m_seekPendingEpoch{kInvalidEpoch};
    StreamEpoch m_silentSeekEpoch{kInvalidEpoch};
    uint64_t m_sessionId{};
    uint64_t m_configEpoch{};
    double m_seekTargetSec{};
    double m_seekPrerollTargetSec{kInvalidPts};
    double m_nextVideoPts{};
    bool m_live{false};
    bool m_seekable{false};
    bool m_visible{true};
    bool m_legacyVideoSink{false};
    bool m_audible{false};
    bool m_audioRequested{};
    bool m_configReceived{};
    bool m_counted{true};
    bool m_eof{false};
    bool m_landing{false};
    bool m_reconfigure{false};
    bool m_reconfigureVideo{false};
    bool m_flushVideo{false};
    bool m_flushAudio{false};
    bool m_waitingForKeyFrame{false};
    MediaType m_backpressure{MediaType::Unknown};
    DecodeTierPolicy m_tierPolicy{DecodeTierPolicy::Auto};
    HysteresisState m_hysteresis{};
    Clock::time_point m_nextSample{};
    Track m_video{};
    Track m_audio{};
    std::size_t m_frameCapacity{};
    std::deque<VideoFrame> m_frames{};
    std::optional<VideoFrame> m_lastPreroll{};
    std::optional<AudioFrame> m_pendingAudioFrame{};
    std::optional<uint64_t> m_audioBlockedAt{};
    uint64_t m_audioGeneration{};
    std::optional<Submission> m_legacyResult{};
    std::condition_variable m_legacyIdle{};
    bool m_legacyBusy{false};
    bool m_closeComplete{false};
    std::thread::id m_closeOwner{};
    std::condition_variable m_closeDone{};

    // Strand-owned, never touched by controls until the strand is closed.
    VideoDecoder m_videoDecoder{};
    AudioDecoder m_audioDecoder{};
};

PlaybackSession::PlaybackSession(std::shared_ptr<void> runtime)
    : m_impl{std::make_shared<Impl>(std::move(runtime))}
{
}

PlaybackSession::~PlaybackSession()
{
    close();
}

Status PlaybackSession::open(const std::string& url, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    return openFile(url, audioOutput, observer, false, false);
}

Status PlaybackSession::openForPlayer(const std::string& url, bool hasVideoSink, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    return openFile(url, audioOutput, observer, true, hasVideoSink);
}

bool PlaybackSession::prepareOpen()
{
    // Keep a freshly created session in the route budget during parallel open.
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (!m_impl->m_closing && m_impl->m_state == PlayerState::Idle && !m_impl->m_source)
            return true;
    }
    close();
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_closeComplete;
}

Status PlaybackSession::openFile(const std::string& url, IAudioOutput* audioOutput, IPlayerObserver* observer, bool requireOutputs, bool hasVideoSink)
{
    if (!prepareOpen())
        return Status::Error(ErrorCode::Aborted, "Session close pending");
    auto source{std::make_shared<FFmpegFileSource>()};
    Status status{source->open(url)};
    if (status.ok() && requireOutputs)
    {
        const MediaInfo info{source->mediaInfo()};
        if ((info.hasVideo() && !hasVideoSink) || (info.hasAudio() && !audioOutput))
            status = Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");
    }
    if (!status.ok())
    {
        {
            std::lock_guard lock{m_impl->m_mutex};
            m_impl->m_closing = false;
            m_impl->m_closeComplete = false;
            m_impl->m_closeOwner = {};
            m_impl->m_epoch = kInvalidEpoch;
            m_impl->m_info = {};
            m_impl->m_counters = {};
            m_impl->m_clocks.resetForEpoch(kInvalidEpoch);
            m_impl->m_observer = observer;
        }
        return m_impl->fail(status, kInvalidEpoch);
    }
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_legacyVideoSink = requireOutputs && hasVideoSink;
    }
    return openWithSource(std::move(source), audioOutput, observer);
}

Status PlaybackSession::openWithSource(std::shared_ptr<IMediaSource> source, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    if (!source)
        return Status::Error(ErrorCode::InvalidArgument, "Missing media source");
    if (!prepareOpen())
        return Status::Error(ErrorCode::Aborted, "Session close pending");
    std::unique_lock controlLock{m_impl->m_controlMutex};
    const MediaInfo info{source->mediaInfo()};
    const SourceCapabilities capabilities{source->capabilities()};
    if (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync)
        audioOutput = nullptr;
    const std::weak_ptr<Impl> weak{m_impl};
    auto strand{std::make_shared<DecodeStrand>([weak] {
        if (const std::shared_ptr<Impl> impl{weak.lock()})
        {
            try
            {
                impl->runQuantum();
            }
            catch (const std::exception& error)
            {
                StreamEpoch epoch{};
                {
                    std::lock_guard lock{impl->m_mutex};
                    epoch = impl->m_epoch;
                }
                impl->fail(Status::Error(ErrorCode::InternalError, error.what()), epoch);
            }
        }
    })};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if ((m_impl->m_closing && !m_impl->m_closeComplete) || m_impl->m_source)
            return Status::Error(ErrorCode::Aborted, "Concurrent session transition");
        if (!m_impl->m_counted)
        {
            ++m_impl->m_services->m_activeSessions;
            m_impl->m_counted = true;
        }
        m_impl->m_source = source;
        m_impl->m_fileSource = std::dynamic_pointer_cast<FFmpegFileSource>(source);
        m_impl->m_info = info;
        m_impl->m_observer = observer;
        m_impl->m_audioRouter = (audioOutput || (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync))
            ? nullptr
            : m_impl->m_services->m_audioRouter.get();
        m_impl->m_audioRequested = audioOutput != nullptr;
        m_impl->m_audible = info.hasAudio() && m_impl->m_audioRequested;
        m_impl->m_configReceived = false;
        m_impl->m_live = capabilities.isLive;
        m_impl->m_seekable = capabilities.seekable && !capabilities.isLive;
        m_impl->m_lastStatus = {};
        m_impl->m_epoch = kInitialEpoch;
        m_impl->m_sourceEpoch = kInitialEpoch;
        m_impl->m_liveAnchor = kInvalidPts;
        m_impl->m_configEpoch = 0;
        m_impl->m_counters = {};
        m_impl->m_hysteresis = {};
        ResourceMetrics initialMetrics{};
        initialMetrics.visible = m_impl->m_visible;
        m_impl->m_counters.decodeTier = m_impl->m_services->m_resourceGovernor.update(
            m_impl->m_hysteresis, DecodeTier::Full, m_impl->m_tierPolicy, initialMetrics);
        m_impl->m_nextSample = {};
        m_impl->m_silentSeekEpoch = kInvalidEpoch;
        m_impl->m_backpressure = MediaType::Unknown;
        m_impl->m_legacyBusy = false;
        m_impl->m_nextVideoPts = info.startSec;
        m_impl->m_seekTargetSec = info.startSec;
        m_impl->m_seekPrerollTargetSec = kInvalidPts;
        m_impl->m_clocks.resetForEpoch(kInitialEpoch, info.startSec, true);
        m_impl->m_waitingForKeyFrame = capabilities.isLive && info.hasVideo();
        m_impl->m_flushVideo = false;
        m_impl->m_flushAudio = false;
        m_impl->m_reconfigure = false;
        m_impl->m_reconfigureVideo = false;
        m_impl->m_legacyResult.reset();
        m_impl->resetTracksLocked();
        const std::size_t routes{m_impl->m_services->m_activeSessions.load()};
        const base::PacketQueueLimits limits{ResourceGovernor::packetQueueLimits(routes)};
        const base::PacketQueueOverflowPolicy policy{capabilities.isLive ? base::PacketQueueOverflowPolicy::DropToNextKeyFrame : base::PacketQueueOverflowPolicy::RejectWhenFull};
        m_impl->m_video.m_packets.reset(limits, policy);
        m_impl->m_audio.m_packets.reset(limits, policy);
        m_impl->m_frameCapacity = m_impl->frameCapacity(routes);
        strand->setPriority(m_impl->m_priority.load());
        std::atomic_store(&m_impl->m_strand, strand);
        m_impl->m_closing = false;
        m_impl->m_closeComplete = false;
        m_impl->m_closeOwner = {};
        m_impl->syncSessionTierLocked();
    }

    Status status{};
    {
        std::lock_guard videoLock{m_impl->m_videoGate};
        status = m_impl->openDecoders(info, info.hasAudio() && audioOutput);
    }
    if (!status.ok())
        return m_impl->fail(status, kInitialEpoch);
    if (audioOutput)
    {
        status = audioOutput->open(AudioSpec{}, [weak](double pts, StreamEpoch epoch) {
            const std::shared_ptr<Impl> impl{weak.lock()};
            if (!impl || impl->m_closing || !impl->m_clockEnabled)
                return;
            impl->m_clocks.m_audioClock.setPts(pts, epoch);
            ++impl->m_audioTicks;
            impl->wake();
        });
        if (!status.ok())
            return m_impl->fail(status, kInitialEpoch);
        audioOutput->setDrainCallback([weak](StreamEpoch epoch) {
            if (const std::shared_ptr<Impl> impl{weak.lock()}; impl && !impl->m_closing && impl->m_clocks.m_audioClock.epoch() == epoch)
                impl->wake();
        });
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_audioOutput = audioOutput;
    }
    if (!m_impl->m_closing)
        status = source->attachSink(m_impl.get(), kInitialEpoch);
    bool aborted{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        aborted = m_impl->m_closing || m_impl->m_source != source;
        if (!aborted && status.ok())
        {
            if (!m_impl->m_lastStatus.ok())
                return m_impl->m_lastStatus;
            m_impl->stateLocked(PlayerState::Opened);
        }
    }
    controlLock.unlock();
    if (aborted)
    {
        // finishClose owns cancellation and detachment. Wait for it outside
        // the control gate, since an in-flight source callback can need it.
        close();
        return Status::Error(ErrorCode::Aborted, "Session closing");
    }
    if (!status.ok())
        return m_impl->fail(status, kInitialEpoch);
    m_impl->deliverEvents();
    return Status::Ok();
}

Status PlaybackSession::start()
{
    IAudioOutput* output{};
    std::shared_ptr<FFmpegFileSource> file{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || m_impl->m_state != PlayerState::Opened)
            return Status::Error(ErrorCode::InvalidArgument, "Player must be opened before start");
        output = m_impl->m_audioOutput;
        file = m_impl->m_fileSource;
        m_impl->m_clocks.resetForEpoch(m_impl->m_epoch,
            isValidPts(m_impl->m_liveAnchor) ? m_impl->m_liveAnchor : m_impl->m_info.startSec,
            false);
        m_impl->m_clockEnabled = m_impl->m_audible;
    }
    if (output)
        output->start();
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->stateLocked(PlayerState::Playing);
        m_impl->updateFileDemandLocked();
    }
    m_impl->deliverEvents();
    if (file)
        m_impl->m_services->m_fileDemuxPool.addSource(file, file->currentEpoch());
    m_impl->wake();
    return Status::Ok();
}

Status PlaybackSession::pause()
{
    IAudioOutput* output{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::InvalidArgument, "Session closing");
        if (m_impl->m_state == PlayerState::Paused)
            return Status::Ok();
        if (m_impl->m_state != PlayerState::Playing)
            return Status::Error(ErrorCode::InvalidArgument, "Session is not playing");
        m_impl->m_clockEnabled = false;
        m_impl->m_clocks.setPaused(true);
        if (m_impl->m_audioRouter && m_impl->m_audioTrackId != kInvalidAudioTrackId)
            m_impl->m_audioRouter->setTrackPaused(m_impl->m_audioTrackId, true);
        m_impl->stateLocked(PlayerState::Paused);
        output = m_impl->m_audioOutput;
    }
    if (output)
        output->setPaused(true);
    m_impl->deliverEvents();
    return Status::Ok();
}

Status PlaybackSession::resume()
{
    IAudioOutput* output{};
    double startSec{kInvalidPts};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::InvalidArgument, "Session closing");
        if (m_impl->m_state == PlayerState::Playing)
            return Status::Ok();
        if (m_impl->m_state == PlayerState::EndOfFile)
            startSec = m_impl->m_info.startSec;
        else
        {
            if (m_impl->m_state != PlayerState::Paused)
                return Status::Error(ErrorCode::InvalidArgument, "Session is not paused");
            m_impl->m_clocks.setPaused(false);
            m_impl->m_lastAudioSyncSec = kInvalidPts;
            if (m_impl->m_audioRouter && m_impl->m_audioTrackId != kInvalidAudioTrackId)
                m_impl->m_audioRouter->setTrackPaused(m_impl->m_audioTrackId, false);
            m_impl->m_audioBlockedAt.reset();
            m_impl->m_clockEnabled = m_impl->m_audible;
            m_impl->stateLocked(PlayerState::Playing);
            output = m_impl->m_audioOutput;
        }
    }
    if (isValidPts(startSec))
        return m_impl->seek(startSec, SeekMode::Accurate, true);
    if (output)
        output->setPaused(false);
    m_impl->deliverEvents();
    m_impl->wake();
    return Status::Ok();
}

Status PlaybackSession::seek(double targetSec, SeekMode mode)
{
    return m_impl->seek(targetSec, mode, false);
}

void PlaybackSession::close() noexcept
{
    const bool worker{DecodeScheduler::isWorkerThread() || RuntimeDispatcher::isWorkerThread()};
    {
        std::unique_lock lock{m_impl->m_mutex};
        if (m_impl->m_closing.exchange(true))
        {
            const std::thread::id self{std::this_thread::get_id()};
            if (m_impl->m_closeOwner == self || worker)
                return;
            m_impl->m_closeDone.wait(lock, [this] { return m_impl->m_closeComplete; });
            return;
        }
        m_impl->m_closeComplete = false;
        m_impl->m_closeOwner = std::this_thread::get_id();
    }
    const std::shared_ptr<Impl> impl{m_impl};
    // A callback can close itself or a different in-flight session. Waiting
    // on either here can deadlock the whole pool. Pin the implementation
    // until the independent runtime dispatcher has retired the strand.
    if (worker && impl->m_services->m_closeDispatcher.post(impl.get(), [impl] { impl->finishClose(); }))
        return;
    impl->finishClose();
}

void PlaybackSession::Impl::finishClose() noexcept
{
    {
        std::unique_lock controlLock{m_controlMutex};
        std::shared_ptr<IMediaSource> source{};
        std::shared_ptr<FFmpegFileSource> file{};
        IAudioOutput* output{};
        AudioRouter* router{};
        AudioTrackId trackId{kInvalidAudioTrackId};
        {
            std::lock_guard lock{m_mutex};
            m_closeOwner = std::this_thread::get_id();
            if (m_counted)
            {
                --m_services->m_activeSessions;
                m_counted = false;
            }
            m_clockEnabled = false;
            m_clocks.setPaused(true);
            source = m_source;
            file = m_fileSource;
            output = m_audioOutput;
            router = m_audioRouter;
            trackId = m_audioTrackId;
        }
        if (output)
            output->abort();
        // A source callback can be waiting for the control lock. Release
        // it before detaching the sink or waiting for strand retirement.
        controlLock.unlock();
        if (source)
        {
            source->cancel();
            if (file)
                m_services->m_fileDemuxPool.removeSource(file);
            source->detachSink();
        }
        const std::shared_ptr<DecodeStrand> strand{std::atomic_exchange(&m_strand, std::shared_ptr<DecodeStrand>{})};
        if (strand)
            strand->close();
        if (output)
        {
            // A different old-style device may be stalled on the shared dispatcher.
            // Only wait for a call that has already started on this device.
            const bool cancelled{m_services->m_legacyAudio.cancelQueued(this)};
            {
                std::unique_lock lock{m_mutex};
                if (cancelled)
                    m_legacyBusy = false;
                m_legacyIdle.wait(lock, [this] { return !m_legacyBusy; });
            }
            output->stop();
            output->close();
            output->setDrainCallback({});
        }
        if (router && trackId != kInvalidAudioTrackId)
            router->unregisterTrack(trackId);
        m_videoDecoder.close();
        m_audioDecoder.close();
        {
            std::lock_guard lock{m_mutex};
            updateHardwareLocked({});
            m_legacyVideoSink = false;
            m_audioOutput = nullptr;
            m_audioRouter = nullptr;
            m_audioTrackId = kInvalidAudioTrackId;
            m_fileSource.reset();
            m_source.reset();
            m_frames.clear();
            m_lastPreroll.reset();
            m_pendingAudioFrame.reset();
            m_video.m_packets.clear();
            m_audio.m_packets.clear();
            m_backpressure = MediaType::Unknown;
            m_counters.audioState = AudioActivationState::Dormant;
            m_services->m_resourceGovernor.removeSession(m_sessionId);
            if (m_state != PlayerState::Idle)
                stateLocked(PlayerState::Stopped);
        }
    }
    deliverEvents();
    {
        std::lock_guard lock{m_mutex};
        m_observer = nullptr;
        m_closeOwner = {};
        m_closeComplete = true;
    }
    m_closeDone.notify_all();
}

void PlaybackSession::setVisible(bool visible) noexcept
{
    std::lock_guard controlLock{m_impl->m_controlMutex};
    std::shared_ptr<FFmpegFileSource> refill{};
    std::optional<double> restoreTarget{};
    {
        std::lock_guard videoLock{m_impl->m_videoGate};
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || m_impl->m_visible == visible)
            return;
        m_impl->m_visible = visible;
        m_impl->m_frames.clear();
        m_impl->m_lastPreroll.reset();
        m_impl->m_video.m_packets.clear();
        m_impl->m_video.reset();
        m_impl->m_flushVideo = true;
        m_impl->m_waitingForKeyFrame = true;
        m_impl->m_landing = false;
        if (!visible)
            m_impl->updateHardwareLocked({});
        m_impl->m_reconfigureVideo = true;
        m_impl->m_hysteresis = {};
        ResourceMetrics metrics{};
        metrics.visible = visible;
        metrics.highPriority = m_impl->m_priority.load() == DecodePriority::High;
        m_impl->m_counters.decodeTier = m_impl->m_services->m_resourceGovernor.update(
            m_impl->m_hysteresis, DecodeTier::Suspended, m_impl->m_tierPolicy, metrics);
        m_impl->syncSessionTierLocked();
        if (m_impl->m_backpressure == MediaType::Video)
            m_impl->m_backpressure = MediaType::Unknown;
        if (visible && m_impl->m_fileSource && active(m_impl->m_state))
        {
            // Audio may have advanced the file past the next visible frame.
            // Reposition from the master clock even if demand was never parked.
            restoreTarget = m_impl->m_clocks.masterTimeSec();
            m_impl->m_fileSource->setDemandActive(false);
        }
        else if (m_impl->updateFileDemandLocked())
            refill = m_impl->m_fileSource;
    }
    if (restoreTarget)
        m_impl->seek(*restoreTarget, SeekMode::Accurate, false, true);
    if (refill)
        m_impl->m_services->m_fileDemuxPool.wake(refill);
    m_impl->wake(true);
}

void PlaybackSession::setPriority(DecodePriority priority) noexcept
{
    m_impl->m_priority.store(priority, std::memory_order_release);
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_impl->m_strand)};
    if (strand)
        strand->setPriority(priority);
}

void PlaybackSession::setDecodeTierPolicy(DecodeTierPolicy policy) noexcept
{
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return;
        m_impl->m_tierPolicy = policy;
        m_impl->m_hysteresis = {};
        ResourceMetrics metrics{};
        metrics.visible = m_impl->m_visible;
        metrics.highPriority = m_impl->m_priority.load() == DecodePriority::High;
        const DecodeTier previous{m_impl->m_counters.decodeTier};
        m_impl->m_counters.decodeTier = m_impl->m_services->m_resourceGovernor.update(m_impl->m_hysteresis, m_impl->m_counters.decodeTier, policy, metrics);
        if (m_impl->m_counters.decodeTier != previous)
            m_impl->syncSessionTierLocked();
    }
    m_impl->wake();
}

void PlaybackSession::setHwDecodePreference(HwDecodePreference preference) noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    if (m_impl->m_closing)
        return;
    m_impl->m_hwPreference = preference;
    m_impl->m_hwTelemetry.requestedMode = preference;
}

void PlaybackSession::setAudioAudible(bool audible) noexcept
{
    std::lock_guard controlLock{m_impl->m_controlMutex};
    IAudioOutput* output{};
    AudioRouter* router{};
    AudioTrackId trackId{kInvalidAudioTrackId};
    StreamEpoch epoch{};
    std::shared_ptr<FFmpegFileSource> refill{};
    std::optional<double> restoreTarget{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_audioRequested = audible;
        if ((!m_impl->m_audioOutput && !m_impl->m_audioRouter) || m_impl->m_closing)
            return;
        if (!m_impl->m_info.hasAudio())
        {
            m_impl->m_audible = false;
            return;
        }
        if (m_impl->m_audible == audible)
            return;
        output = m_impl->m_audioOutput;
        router = m_impl->m_audioRouter;
        trackId = m_impl->m_audioTrackId;
        epoch = m_impl->m_epoch;
        if (audible && router)
        {
            // Publish the slot and audible state together. The consumer only
            // starts after the first aligned PCM chunk is in the ring.
            trackId = router->registerTrack({}, true);
            if (trackId == kInvalidAudioTrackId)
                return;
            router->advanceMinStreamEpoch(trackId, epoch);
            m_impl->m_audioTrackId = trackId;
        }
        else if (!audible && router)
        {
            router->setTrackPaused(trackId, true);
            m_impl->m_audioTrackId = kInvalidAudioTrackId;
        }
        // Dormant file routes discarded audio during video read-ahead.
        // Refill from the current clock instead of playing a future packet.
        if (audible && active(m_impl->m_state) && m_impl->m_seekable && (router || m_impl->fileParkedLocked()))
            restoreTarget = m_impl->m_clocks.masterTimeSec();
        ++m_impl->m_audioGeneration;
        m_impl->m_lastAudioSyncSec = kInvalidPts;
        m_impl->m_lastAudioClockSequence = 0;
        m_impl->m_audible = audible;
        m_impl->m_clockEnabled = audible && m_impl->m_state == PlayerState::Playing;
        m_impl->m_audio.reset();
        m_impl->m_audio.m_packets.clear();
        m_impl->m_flushAudio = true;
        m_impl->m_pendingAudioFrame.reset();
        m_impl->m_audioBlockedAt.reset();
        m_impl->m_counters.audioState = audible ? AudioActivationState::WarmingUp : AudioActivationState::Draining;
        if (!audible)
            m_impl->m_clocks.resetForEpoch(epoch, m_impl->m_clocks.masterTimeSec(), m_impl->m_state != PlayerState::Playing);
        if (m_impl->m_backpressure == MediaType::Audio)
            m_impl->m_backpressure = MediaType::Unknown;
        if (!restoreTarget && m_impl->updateFileDemandLocked())
            refill = m_impl->m_fileSource;
    }
    if (!audible)
    {
        if (output)
            output->flush(epoch);
        if (router && trackId != kInvalidAudioTrackId)
            router->unregisterTrack(trackId);
        std::lock_guard lock{m_impl->m_mutex};
        if (!m_impl->m_audible)
            m_impl->m_counters.audioState = AudioActivationState::Dormant;
    }
    if (restoreTarget)
        m_impl->seek(*restoreTarget, SeekMode::Accurate, false, true);
    if (refill)
        m_impl->m_services->m_fileDemuxPool.wake(refill);
    m_impl->wake(true);
}

AudioTrackId PlaybackSession::audioTrackId() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_audioTrackId;
}

Status PlaybackSession::switchStreamProfile(StreamProfile profile)
{
    std::lock_guard controlLock{m_impl->m_controlMutex};
    std::shared_ptr<IMediaSource> source{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        source = m_impl->m_source;
    }
    if (!source || m_impl->m_closing)
        return Status::Error(ErrorCode::InvalidArgument, "Session is not open");
    if (!source->capabilities().supportsSubStream)
        return Status::Error(ErrorCode::NotSupported, "Source has no alternate profile");
    StreamEpoch epoch{};
    IAudioOutput* output{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        epoch = m_impl->advanceLocked(m_impl->m_clocks.masterTimeSec(), SeekMode::KeyFrame, false);
        m_impl->m_sourceEpoch = epoch;
        output = m_impl->m_audioOutput;
    }
    if (output)
        output->flush(epoch);
    m_impl->wake(true);
    return source->switchProfile(profile, epoch);
}

PolledVideoFrame PlaybackSession::pollDueFrame(double steadyNowSec)
{
    PolledVideoFrame result{};
    bool wakeDecoder{false};
    AudioRouter* audioRouter{};
    AudioTrackId audioTrack{kInvalidAudioTrackId};
    {
        std::lock_guard lock{m_impl->m_mutex};
        audioRouter = m_impl->m_audioRouter;
        audioTrack = m_impl->m_audioTrackId;
    }
    if (audioRouter && audioTrack != kInvalidAudioTrackId && std::isfinite(steadyNowSec))
    {
        const AudioClockSnapshot snapshot{audioRouter->readTrackClockSnapshot(audioTrack)};
        bool refill{};
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (!m_impl->m_closing && m_impl->m_state == PlayerState::Playing && audioTrack == m_impl->m_audioTrackId
                && snapshot.valid && isValidPts(snapshot.ptsSec) && snapshot.streamEpoch == m_impl->m_epoch
                && snapshot.sequence != m_impl->m_lastAudioClockSequence)
            {
                const double audioCurrent{m_impl->m_clocks.m_audioClock.getTimeSec(steadyNowSec)};
                const double measuredCurrent{isValidPts(audioCurrent) ? audioCurrent : m_impl->m_clocks.m_externalClock.getTimeSec(steadyNowSec)};
                const double current{isValidPts(measuredCurrent) ? measuredCurrent : snapshot.ptsSec};
                const double difference{snapshot.ptsSec - current};
                double target{snapshot.ptsSec};
                if (std::abs(difference) >= kAudioSyncThresholdSec)
                {
                    const double elapsed{isValidPts(m_impl->m_lastAudioSyncSec)
                            ? std::max(0.0, steadyNowSec - m_impl->m_lastAudioSyncSec)
                            : 0.0};
                    const double step{difference * std::min(1.0, elapsed / kAudioSyncWindowSec)};
                    target = current + std::clamp(step, -kMaxAudioSyncStepSec, kMaxAudioSyncStepSec);
                }
                m_impl->m_clocks.m_audioClock.setPts(target, snapshot.streamEpoch);
                m_impl->m_lastAudioSyncSec = steadyNowSec;
                m_impl->m_lastAudioClockSequence = snapshot.sequence;
                ++m_impl->m_audioTicks;
                refill = m_impl->m_pendingAudioFrame.has_value() || m_impl->m_audio.m_drained;
            }
            else if (audioTrack == m_impl->m_audioTrackId && m_impl->m_pendingAudioFrame
                && m_impl->m_counters.audioState == AudioActivationState::WarmingUp)
            {
                // A seek can fill the ring with stale chunks. Discarding them
                // frees space without publishing a new audio clock snapshot.
                m_impl->m_audioBlockedAt.reset();
                refill = true;
            }
        }
        if (refill)
            m_impl->wake();
    }
    {
        std::lock_guard lock{m_impl->m_mutex};
        const bool validTime{std::isfinite(steadyNowSec)};
        result.masterClockSec = validTime ? m_impl->m_clocks.masterTimeSec(steadyNowSec) : m_impl->m_clocks.masterTimeSec();
        if (m_impl->m_state == PlayerState::EndOfFile)
        {
            result.result = FramePollResult::EndOfStream;
            return result;
        }
        if (!validTime || m_impl->m_closing || !active(m_impl->m_state) || m_impl->m_frames.empty())
            return result;
        if (!m_impl->m_landing)
        {
            if (m_impl->m_state == PlayerState::Paused || m_impl->m_frames.front().ptsSec > result.masterClockSec + kPresentEarlyToleranceSec)
                return result;
            // Muted VOD has no audio deadline. Preserve individual PTSs
            // across a short poll stall, then catch up on successive pulls.
            // Live, audio-master and seriously late playback skip as usual.
            const bool bufferedPlayback{m_impl->m_fileSource && !m_impl->m_live && !m_impl->m_audible
                && result.masterClockSec - m_impl->m_frames.front().ptsSec <= kVideoDropLateThresholdSec};
            while (!bufferedPlayback && m_impl->m_frames.size() > 1)
            {
                const bool nextDue{m_impl->m_frames[1].ptsSec <= result.masterClockSec};
                const bool frontLate{result.masterClockSec - m_impl->m_frames.front().ptsSec > kVideoDropLateThresholdSec};
                if (!nextDue && !frontLate)
                    break;
                m_impl->m_frames.pop_front();
                ++result.droppedInPoll;
            }
            if (m_impl->m_frames.front().ptsSec > result.masterClockSec + kPresentEarlyToleranceSec)
            {
                m_impl->m_counters.droppedVideoFrames += result.droppedInPoll;
                wakeDecoder = result.droppedInPoll > 0U;
                result.result = FramePollResult::NoChange;
                if (!wakeDecoder)
                    return result;
            }
            else
            {
                result.frame = std::move(m_impl->m_frames.front());
                m_impl->m_frames.pop_front();
                m_impl->m_landing = false;
                result.result = FramePollResult::FrameReady;
                ++m_impl->m_counters.presentedVideoFrames;
                m_impl->m_counters.droppedVideoFrames += result.droppedInPoll;
                wakeDecoder = true;
            }
        }
        else
        {
            result.frame = std::move(m_impl->m_frames.front());
            m_impl->m_frames.pop_front();
            m_impl->m_landing = false;
            result.result = FramePollResult::FrameReady;
            ++m_impl->m_counters.presentedVideoFrames;
            m_impl->m_counters.droppedVideoFrames += result.droppedInPoll;
            wakeDecoder = true;
        }
    }
    if (wakeDecoder)
        m_impl->wake();
    if (result.result == FramePollResult::FrameReady)
        result.gpuFrame = result.frame.gpuFrame;
    return result;
}

PlayerState PlaybackSession::state() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_state;
}

bool PlaybackSession::isFinished() const noexcept
{
    const PlayerState current{state()};
    return current == PlayerState::EndOfFile || current == PlayerState::Stopped || current == PlayerState::Error;
}

MediaInfo PlaybackSession::mediaInfo() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_info;
}

void PlaybackSession::addRuntimeStats(EngineRuntimeStats& result) const
{
    std::lock_guard lock{m_impl->m_mutex};
    if (!m_impl->m_counted)
        return;
    ++result.activeSessions;
    if (m_impl->m_visible)
        ++result.visibleSessions;
    if (m_impl->m_hwTelemetry.state == HwDecodeState::HwActive)
        ++result.activeHwSessions;
    result.totalQueuedPacketBytes += m_impl->m_video.m_packets.stats().bytes + m_impl->m_audio.m_packets.stats().bytes;
}

PlaybackSessionStats PlaybackSession::stats() const
{
    std::lock_guard lock{m_impl->m_mutex};
    PlaybackSessionStats result{m_impl->m_counters};
    result.streamEpoch = m_impl->m_epoch;
    result.visible = m_impl->m_visible;
    result.masterClockSec = m_impl->m_clocks.masterTimeSec();
    const base::PacketQueueStats video{m_impl->m_video.m_packets.stats()};
    const base::PacketQueueStats audio{m_impl->m_audio.m_packets.stats()};
    result.queuedPacketItems = video.items + audio.items;
    result.queuedPacketBytes = video.bytes + audio.bytes;
    result.queuedDurationUs = video.durationUs + audio.durationUs;
    result.droppedStalePackets += video.droppedStaleEpoch + audio.droppedStaleEpoch;
    result.droppedOverflowPackets = video.droppedOverflow + audio.droppedOverflow;
    return result;
}

HwDecodeTelemetry PlaybackSession::hwDecodeTelemetry() const
{
    std::lock_guard lock{m_impl->m_mutex};
    HwDecodeTelemetry result{m_impl->m_hwTelemetry};
    result.requestedMode = m_impl->m_hwPreference;
    // Client and queue releases occur after the last decoded frame, even at EOF.
    if (m_impl->m_services)
    {
        const HwDeviceContext& device{*m_impl->m_services->m_hwDevice};
        result.outstandingLeases = device.outstandingLeases();
        result.peakActiveHwSessions = device.peakActiveHwSessions();
        result.rejectedOverCapacity = device.rejectedOverCapacity();
    }
    return result;
}

Status PlaybackSession::status() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_lastStatus;
}
} // namespace mymedia::engine
