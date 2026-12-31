#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/audio_router.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/video_converter.h>
#include <algorithm>
#include <array>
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
#include <type_traits>
#include <utility>
#include "audio_decoder.h"
#include "audio_time_stretcher.h"
#include "engine_runtime_internal.h"
#include "ffmpeg_file_source.h"
#include "media_clock.h"
#include "video_decoder.h"

namespace mymedia::engine
{
namespace
{
thread_local std::size_t t_sessionCalls{};
using Clock = std::chrono::steady_clock;
using PacketQueue = base::BoundedPacketQueue<MediaPacket>;
constexpr double kPresentEarlyToleranceSec{0.008};
constexpr double kSeekPrerollToleranceSec{0.001};
constexpr double kAudioCatchupToleranceSec{0.020};
constexpr double kAudioJoinWindowSec{0.120};
constexpr std::size_t kAudioLowChunks{5U};
constexpr std::size_t kAudioHistoryPackets{256U};
constexpr std::size_t kAudioHistoryBytes{base::kBytesPerMiB};
constexpr double kAudioHistoryWindowSec{4.0};
constexpr std::size_t kResyncScanLimit{1024U};
constexpr double kAudioSyncWindowSec{0.200};
constexpr double kMaxAudioSyncStepSec{0.020};
constexpr double kAudioSyncDeadZoneSec{0.004};
constexpr std::chrono::microseconds kDecodeQuantumBudgetUs{2000};
constexpr std::size_t kAudioPacketsPerQuantum{4};
constexpr double kCorrectionLagSec{0.150};
constexpr double kMaxClockCorrectionSec{0.050};
constexpr double kCycleCorrectionLimitSec{0.250};
constexpr std::chrono::seconds kCorrectionInterval{2};
constexpr double kMillisecondsPerSecond{1000.0};
constexpr std::size_t kFocusUrgentReserveFrames{1U};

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

bool EngineRuntimeInternal::inCallback() noexcept
{
    return t_sessionCalls || ThreadManager::isEngineWorkerThread();
}

struct PlaybackSession::Impl final : IMediaPacketSink, std::enable_shared_from_this<Impl>
{
    explicit Impl(std::shared_ptr<void> runtime)
        : m_services{std::static_pointer_cast<EngineRuntimeInternal>(std::move(runtime))}
    {
        if (m_services)
        {
            m_hwPreference = m_services->m_config.hwDecodePreference;
            m_hwTelemetry.requestedMode = m_hwPreference;
            ++m_services->m_activeSessions;
        }
    }

    // Declare before the session lock so even early returns enqueue only after unlock.
    struct GpuRetirement
    {
        // One ring, one preroll candidate and one pending conversion are
        // the only places that can own a queued picture in this session.
        static constexpr std::size_t kExtraPictures{2U};
        using Batch = std::array<std::shared_ptr<const void>, ResourceMonitor::kMaxFrameRingDepth + kExtraPictures>;
        std::shared_ptr<EngineRuntimeInternal> m_runtime{};
        Batch m_inline{};
        std::size_t m_inlineCount{};

        void take(VideoFrame& frame) noexcept
        {
            if (!frame.gpuFrame.frameLease)
                return;
            if (m_inlineCount < m_inline.size())
                m_inline[m_inlineCount++] = std::move(frame.gpuFrame.frameLease);
            else
            {
                try
                {
                    if (!m_overflow)
                        m_overflow = std::make_shared<Batch>();
                    for (std::shared_ptr<const void>& lease : *m_overflow)
                    {
                        if (!lease)
                        {
                            lease = std::move(frame.gpuFrame.frameLease);
                            break;
                        }
                    }
                }
                catch (...) {}
            }
        }

        void take(std::optional<VideoFrame>& frame) noexcept
        {
            if (frame)
                take(*frame);
        }

        ~GpuRetirement() noexcept
        {
            if ((!m_inlineCount && !m_overflow) || !m_runtime)
                return;
            try
            {
                if (m_overflow)
                    m_runtime->retireVideoBuffer(std::static_pointer_cast<void>(m_overflow));
                if (m_inlineCount)
                    m_runtime->retireVideoBuffer(std::make_shared<Batch>(std::move(m_inline)));
            }
            catch (...)
            {
                // Allocation failed. The array will release its leases outside the lock.
            }
        }
        std::shared_ptr<Batch> m_overflow{};
    };

    // A borrowed output remains valid through the complete call, including
    // unlocked callbacks. Reentrant close is queued, never waited on.
    struct Call
    {
        explicit Call(const std::shared_ptr<Impl>& impl, bool opening = false, std::optional<uint64_t> expectedCloseEpoch = std::nullopt)
        {
            if (!impl || !impl->m_services)
                return;
            std::unique_lock runtimeLock{impl->m_services->m_mutex, std::defer_lock};
            if (opening)
                runtimeLock.lock();
            std::lock_guard lock{impl->m_mutex};
            if (opening)
            {
                if (expectedCloseEpoch.has_value() && impl->m_closeEpoch != *expectedCloseEpoch)
                    return;
                if (impl->m_services->m_shuttingDown || (impl->m_closing && !impl->m_closeComplete))
                    return;
                impl->m_closing = false;
                impl->m_asyncCloseRequested = false;
                impl->m_closeComplete = false;
                impl->m_closeOwner = {};
            }
            else if (impl->m_closing)
                return;
            m_impl = impl;
            ++m_impl->m_calls;
            ++t_sessionCalls;
        }

        ~Call()
        {
            if (!m_impl)
                return;
            --t_sessionCalls;
            bool finish{};
            {
                std::lock_guard lock{m_impl->m_mutex};
                if (!--m_impl->m_calls)
                {
                    m_impl->m_idle.notify_all();
                    finish = !m_impl->m_delivering && std::exchange(m_impl->m_deferredClose, false);
                }
            }
            if (finish)
                m_impl->finishClose();
        }

        explicit operator bool() const noexcept { return m_impl != nullptr; }
        std::shared_ptr<Impl> m_impl{};
    };

    struct Opening
    {
        explicit Opening(Impl& impl) : m_impl{impl}
        {
            std::lock_guard lock{impl.m_mutex};
            if (!impl.m_services || impl.m_opening.exchange(true))
                return;
            m_acquired = true;
            if (impl.m_visible)
            {
                impl.m_services->m_openingVisibleSessions.fetch_add(1U, std::memory_order_relaxed);
                m_countedVisible = true;
            }
            impl.m_openingVisibleAccounted = m_countedVisible;
        }
        ~Opening()
        {
            if (!m_acquired)
                return;
            std::lock_guard lock{m_impl.m_mutex};
            if (m_impl.m_openingVisibleAccounted && m_impl.m_services)
                m_impl.m_services->m_openingVisibleSessions.fetch_sub(1U, std::memory_order_relaxed);
            m_impl.m_openingVisibleAccounted = false;
            m_impl.m_opening = false;
        }
        Impl& m_impl;
        bool m_acquired{};
        bool m_countedVisible{};
    };

    void wakeAudio()
    {
        const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_audioStrand)};
        if (strand && !m_closing)
            strand->notifyWorkAvailable(m_services->m_decodeScheduler, DecodeDomain::Audio, DecodePriority::High);
    }

    void updateUrgencyLocked() noexcept
    {
        if (const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)})
        {
            // Keep one frame in reserve for the focus route. Readback and
            // B-frame reordering can each consume a full presentation tick.
            const std::size_t reserve{m_priority.load() == DecodePriority::High ? kFocusUrgentReserveFrames : 0U};
            strand->setUrgent(!m_closing && m_state == PlayerState::Playing && m_visible
                && m_info.hasVideo() && m_frames.size() <= reserve);
        }
    }

    void updateAudioWatchLocked() noexcept
    try
    {
        const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_audioStrand)};
        if (!strand)
        {
            m_audioWatchActive = false;
            return;
        }
        const bool watch{!m_closing && m_state == PlayerState::Playing && m_audible && m_audioRouter};
        if (watch == m_audioWatchActive)
            return;
        if (watch)
        {
            m_audioWatchActive = m_services->m_decodeScheduler.watchAudio(strand, [weak = weak_from_this()] {
                if (const std::shared_ptr<Impl> impl{weak.lock()})
                    impl->checkAudioConsumption();
            });
            return;
        }
        m_services->m_decodeScheduler.unwatchAudio(strand);
        m_audioWatchActive = false;
    }
    catch (...)
    {
        // Converting the lambda to std::function can allocate before watchAudio runs.
        m_audioWatchActive = false;
    }

    void stopDecodeLocked() noexcept
    {
        if (std::exchange(m_counted, false))
            --m_services->m_activeSessions;
        if (countVisibilityLocked())
            m_budgetBroadcastPending = true;
        updateAudioWatchLocked();
        if (const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)})
        {
            strand->setUrgent(false);
            strand->closeAsync();
        }
        if (const std::shared_ptr<DecodeStrand> audio{std::atomic_load(&m_audioStrand)})
            audio->closeAsync();
    }

    void checkAudioConsumption()
    {
        {
            std::lock_guard lock{m_mutex};
            if (!m_audioWatchActive
                || (!m_audioBlockedAt && !m_audio.m_drained
                    && !(m_backpressure == MediaType::Video && audioNeedsPacketsLocked())))
                return;
            const uint64_t sequence{m_audioRouter->consumptionSequence(m_audioTrackId)};
            if (m_audioBlockedAt ? sequence == *m_audioBlockedAt : sequence == m_lastDrainCheck)
                return;
            m_lastDrainCheck = sequence;
        }
        wakeAudio();
    }

    void wake(bool control = false)
    {
        bool audio{};
        {
            std::lock_guard lock{m_mutex};
            audio = m_audible || m_flushAudio || m_reconfigureAudio;
        }
        if (audio)
            wakeAudio();
        wakeVideo(control);
    }

    void flushOutputCurrentEpoch(std::optional<bool> paused = {})
    {
        std::lock_guard outputLock{m_outputMutex};
        IAudioOutput* output{};
        StreamEpoch epoch{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing)
                return;
            output = m_audioOutput;
            epoch = m_epoch;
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
    bool outputAttached(IAudioOutput* output)
    {
        std::lock_guard lock{m_mutex};
        return !m_closing && output && output == m_audioOutput;
    }

    void retireOutput()
    {
        std::lock_guard outputLock{m_outputMutex};
        IAudioOutput* output{};
        {
            std::lock_guard lock{m_mutex};
            output = std::exchange(m_audioOutput, nullptr);
        }
        if (!output)
            return;
        try { output->abort(); } catch (...) {}
        const bool cancelled{m_services->m_legacyAudio.cancelQueued(this)};
        {
            std::unique_lock lock{m_mutex};
            if (cancelled)
                m_legacyBusy = false;
            if (m_legacyThread != std::this_thread::get_id())
                m_legacyIdle.wait(lock, [this] { return !m_legacyBusy; });
        }
        try { output->stop(); } catch (...) {}
        try { output->close(); } catch (...) {}
        try { output->setDrainCallback({}); } catch (...) {}
    }

    Status rollbackOpen(Status status, StreamEpoch epoch)
    {
        // Complete the opening transition even if a concurrent closer is
        // waiting for the opening Call. Only one owner may run finishClose().
        retireOutput();
        fail(status, epoch);
        std::shared_ptr<IPlayerObserver> detached{};
        std::unique_lock lock{m_mutex};
        detached = std::move(m_playerObserver);
        m_events.clear();
        if (!m_closing.exchange(true))
        {
            stopDecodeLocked();
            ++m_closeEpoch;
            m_closeComplete = false;
            m_rollingBack = true;
            m_deferredClose = true;
        }
        m_idle.wait(lock, [this] { return !m_delivering; });
        return status;
    }

    void wakeVideo(bool control = false)
    {
        const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_strand)};
        if (!strand || m_closing)
            return;
        if (control)
            strand->notifyControlWorkAvailable(m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire));
        else
            strand->notifyWorkAvailable(m_services->m_decodeScheduler, m_domain.load(std::memory_order_acquire), m_priority.load());
    }

    bool countVisibilityLocked() noexcept
    {
        const bool counted{m_visible && !m_closing && m_state == PlayerState::Playing};
        if (std::exchange(m_visiblePlayingCounted, counted) == counted)
            return false;
        if (counted)
            m_services->m_visiblePlayingSessions.fetch_add(1U, std::memory_order_relaxed);
        else
            m_services->m_visiblePlayingSessions.fetch_sub(1U, std::memory_order_relaxed);
        return true;
    }

    std::size_t visibleRoutes() const noexcept
    {
        return std::max<std::size_t>(1U, m_services->m_visiblePlayingSessions.load(std::memory_order_relaxed));
    }

    int codecThreads() const noexcept
    {
        // Concurrent opens precede start(). Include admitted sessions so the
        // first GOP cannot create a private four-thread pool for each route.
        return ResourceMonitor::codecThreadCount(std::max(visibleRoutes(),
            m_services->m_openingVisibleSessions.load(std::memory_order_relaxed)), false);
    }

    void resetTierLocked() noexcept
    {
        m_lagRescue = {};
        m_ringEmptySince = {};
        m_counters.clockLagMs = m_counters.ringEmptyMs = 0.0;
        if (!m_visible || m_tierPolicy == DecodeTierPolicy::LockSuspended)
            m_counters.decodeTier = DecodeTier::Suspended;
        else if (m_tierPolicy == DecodeTierPolicy::LockKeyFrameOnly)
            m_counters.decodeTier = DecodeTier::KeyFrameOnly;
        else if (m_tierPolicy == DecodeTierPolicy::LockNonRef)
            m_counters.decodeTier = DecodeTier::DropNonRef;
        else
            m_counters.decodeTier = DecodeTier::Full;
    }

    // Only state transitions and event ordering are protected by the session
    // mutex. Observers may immediately re-enter all query methods.
    void stateLocked(PlayerState state)
    {
        if (m_state == state)
            return;
        m_state = state;
        if (countVisibilityLocked())
            m_budgetBroadcastPending = true;
        if (wantsHardwareLocked())
            m_checkFocus = true;
        if (state != PlayerState::Playing)
            resetTierLocked();
        updateUrgencyLocked();
        updateAudioWatchLocked();
        if (m_playerObserver)
            m_events.push_back({PlayerEventType::StateChanged, state, m_epoch});
    }

    void completeSeekLocked(double pts)
    {
        if (m_seekPendingEpoch != m_epoch)
            return;
        m_seekPendingEpoch = kInvalidEpoch;
        const bool silent{m_silentSeekEpoch == m_epoch};
        m_silentSeekEpoch = kInvalidEpoch;
        if (m_playerObserver && !silent)
            m_events.push_back({PlayerEventType::SeekCompleted, m_state, m_epoch, pts});
    }

    // Take pending notifications under this session's lock, then release it
    // before looking up another session or waking a strand.
    void publishChanges(std::unique_lock<std::mutex>& lock)
    {
        const bool broadcast{std::exchange(m_budgetBroadcastPending, false)};
        const bool released{std::exchange(m_hwSlotReleased, false)};
        const bool focus{m_checkFocus.load(std::memory_order_relaxed) && wantsHardwareLocked()};
        if (!broadcast && !released && !focus)
            return;
        lock.unlock();
        if (broadcast)
            m_services->scheduleBudgetUpdate();
        if (released)
            notifyWaitingFocus();
        if (focus)
            wakeVideo(true);
        lock.lock();
    }

    void deliverEvents(bool final = false)
    {
        std::unique_lock lock{m_mutex};
        publishChanges(lock);
        if (m_delivering || (m_closing && !final))
            return;
        m_delivering = true;
        // Keep the observer pinned through dispatch and release it after
        // unlocking.
        const std::shared_ptr<IPlayerObserver> observer{m_playerObserver};
        while (!m_events.empty())
        {
            const PlayerEvent event{std::move(m_events.front())};
            m_events.pop_front();
            if (!observer || (event.type == PlayerEventType::SeekCompleted && event.epoch != m_epoch))
                continue;
            lock.unlock();
            ++t_sessionCalls;
            observer->onEvent(event);
            --t_sessionCalls;
            lock.lock();
        }
        m_delivering = false;
        m_idle.notify_all();
        const bool finish{!m_calls && std::exchange(m_deferredClose, false)};
        lock.unlock();
        if (finish)
            finishClose();
    }

    Status fail(Status status, StreamEpoch epoch)
    {
        // Keep the reservation until finishClose actually closes the decoder.
        // An audio failure must never wait for driver teardown.
        if (DecodeScheduler::isWorkerThread() && DecodeScheduler::currentDomain() == DecodeDomain::Audio)
        {
            {
                std::lock_guard lock{m_mutex};
                if (m_closing || m_epoch != epoch || m_state == PlayerState::Error)
                    return status;
                m_sourceError = status;
            }
            wakeVideo(true);
            return status;
        }
        IAudioOutput* output{};
        std::shared_ptr<FFmpegFileSource> file{};
        AudioRouter* router{};
        AudioTrackId trackId{kInvalidAudioTrackId};
        GpuRetirement retire{m_services};
        bool closeVideo{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || m_epoch != epoch || m_state == PlayerState::Error)
                return status;
            m_lastStatus = status;
            file = m_fileSource;
            router = m_audioRouter;
            trackId = m_audioTrackId;
            m_clockEnabled = false;
            m_clocks.setPaused(true);
            m_pendingAudioFrame.reset();
            releaseQueuedGpuFramesLocked(false, retire);
            m_pendingConversion.reset();
            m_lastPreroll.reset();
            closeVideo = m_hwSlotHeld || m_counters.hardwareDecode;
            updateHardwareLocked({});
            m_backpressure = MediaType::Unknown;
            if (file)
                file->setDemandActive(false);
            if (router && trackId != kInvalidAudioTrackId)
            {
                router->setTrackPaused(trackId, true);
                router->advanceMinStreamEpoch(trackId, m_epoch + 1U);
            }
            if (m_playerObserver)
                m_events.push_back({PlayerEventType::Error, PlayerState::Error, epoch, kInvalidPts, status});
            stateLocked(PlayerState::Error);
            output = m_audioOutput;
        }
        if (closeVideo)
        {
            std::lock_guard videoLock{m_videoGate};
            m_videoDecoder.close();
        }
        if (file)
            file->cancel();
        if (output)
        {
            std::lock_guard outputLock{m_outputMutex};
            if (outputAttached(output))
                output->abort();
        }
        deliverEvents();
        return status;
    }

    bool hasConsumerLocked() const
    {
        return (m_visible && m_info.hasVideo()) || m_audible;
    }

    bool fileParkedLocked() const
    {
        return m_fileSource && !hasConsumerLocked();
    }

    void completeParkedSeekLocked()
    {
        if (!m_closing && active(m_state) && m_seekPendingEpoch == m_epoch && !hasConsumerLocked())
        {
            m_clocks.resetForEpoch(m_epoch, m_seekTargetSec, m_state == PlayerState::Paused);
            completeSeekLocked(m_seekTargetSec);
        }
    }

    // Change demand under the same lock as visibility, audio and queue watermarks.
    // A delayed pool wake rechecks this flag and cannot undo a later pause.
    bool updateFileDemandLocked()
    {
        if (!m_fileSource)
            return false;
        const bool demand{!m_closing && !m_pendingVisibleRestore && active(m_state) && !m_eof && !fileParkedLocked()
            && (!m_info.hasVideo() || m_counters.decodeTier != DecodeTier::Suspended || (!m_visible && m_audible))
            && m_backpressure == MediaType::Unknown};
        m_fileSource->setDemandActive(demand);
        return demand;
    }

    bool scanningForKeyLocked() const
    {
        return m_skipVideoUntilKey && m_resyncScanned < kResyncScanLimit;
    }

    bool audioNeedsPacketsLocked() const
    {
        return m_audible && m_state == PlayerState::Playing && !m_pendingAudioFrame
            && !m_audio.m_drained && m_audio.m_packets.empty()
            && (!m_audioRouter || m_audioRouter->queuedChunks(m_audioTrackId) <= kAudioLowChunks);
    }

    // Retain compressed references only. Focus changes can start decoding
    // from the current clock without disturbing already buffered video.
    void rememberAudioLocked(const MediaPacket& packet)
    {
        if (!m_fileSource || (!m_visible && !m_audible) || !isValidPts(packet.ptsSec)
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

    bool joinAudioLocked(double clock)
    {
        if (!m_fileSource || (!m_visible && !m_audible) || !isValidPts(clock))
            return false;
        if (m_audioHistory.empty())
            return !m_eof && m_visible && m_info.hasVideo() && std::abs(m_nextVideoPts - clock) <= kAudioJoinWindowSec;
        if (m_audioHistory.front().ptsSec > clock + kAudioJoinWindowSec
            || m_audioHistory.back().ptsSec < clock - kAudioJoinWindowSec)
            return false;

        // A compressed audio packet may span less than one video frame.
        // Restore the full suffix before returning to the normal watermarks.
        PacketQueue& queue{m_audio.m_packets};
        const base::PacketQueueLimits limits{queue.limits()};
        queue.setLimitsPreservingQueued({kAudioHistoryPackets, kAudioHistoryBytes, 0});
        const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_playbackRate)};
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

    bool onPacket(MediaPacket packet) noexcept override
    try
    {
        const bool video{packet.mediaType == MediaType::Video};
        bool accepted{};
        {
            std::unique_lock lock{m_mutex};
            const BudgetWake budget{updateBudgetsLocked()};
            if (budget.m_file || budget.m_video)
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
            const bool resumingVideo{video && m_skipVideoUntilKey && packet.isKeyFrame};
            if (video)
            {
                if (!m_info.hasVideo())
                    return true;
                if (!m_visible)
                    return true;
                if (m_skipVideoUntilKey && !packet.isKeyFrame)
                {
                    ++m_counters.droppedOverflowPackets;
                    ++m_resyncScanned;
                    return true;
                }
                m_skipVideoUntilKey = false;
                m_resyncScanned = 0;
            }
            else
            {
                if (!m_info.hasAudio() || packet.mediaType != MediaType::Audio)
                    return true;
                if (!m_audible)
                {
                    rememberAudioLocked(packet);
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
            PacketQueue& queue{video ? m_video.m_packets : m_audio.m_packets};
            const bool rescue{m_fileSource && video && (resumingVideo || audioNeedsPacketsLocked())};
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
                    m_skipVideoUntilKey = true;
                    return true;
                }
            }
            else if (!video && m_fileSource)
            {
                accepted = queue.tryPush(packet);
                if (accepted)
                    rememberAudioLocked(packet);
            }
            else
                accepted = queue.tryPush(std::move(packet));
            if (m_fileSource && (!accepted || queue.isAtHighWatermark()))
            {
                // Never let the full audio queue park a bounded scan for
                // the next IDR. Only discard overflow, not queued PCM.
                if (!video && scanningForKeyLocked())
                {
                    ++m_resyncScanned;
                    if (!accepted)
                        return true;
                }
                else if (!rescue || !audioNeedsPacketsLocked())
                {
                    m_backpressure = video ? MediaType::Video : MediaType::Audio;
                    m_fileSource->setDemandActive(false);
                }
            }
        }
        if (accepted)
        {
            if (video)
                wakeVideo();
            else
                wakeAudio();
        }
        return accepted;
    }
    catch (...)
    {
        return false;
    }

    void onConfigTransition(const MediaInfo& info, uint64_t configEpoch) noexcept override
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
            router = m_audioRouter;
            if (router && info.hasAudio() && m_audioRequested && m_audioTrackId == kInvalidAudioTrackId)
            {
                lock.unlock();
                candidate = router->registerTrack({}, true);
                lock.lock();
            }
            if (!m_closing && (!m_configReceived || configEpoch > m_configEpoch))
            {
                m_configReceived = true;
                m_configEpoch = configEpoch;
                ++m_audioGeneration;
                m_liveAnchor = kInvalidPts;
                m_info = info;
                m_audible = info.hasAudio() && m_audioRequested;
                if (router && m_audible && m_audioTrackId == kInvalidAudioTrackId)
                {
                    m_audioTrackId = std::exchange(candidate, kInvalidAudioTrackId);
                    m_audible = m_audioTrackId != kInvalidAudioTrackId;
                }
                if (!m_audible)
                    retired = std::exchange(m_audioTrackId, kInvalidAudioTrackId);
                updateAudioWatchLocked();
                m_clockEnabled = m_audible && m_state == PlayerState::Playing;
                const double clock{m_clocks.masterTimeSec()};
                epoch = advanceLocked(isValidPts(clock) ? clock : info.startSec, SeekMode::KeyFrame, false, retire);
                m_reconfigureAudio = true;
                m_reconfigureVideo = true;
                output = m_audioOutput;
            }
        }
        if (candidate != kInvalidAudioTrackId)
            router->unregisterTrack(candidate);
        if (retired != kInvalidAudioTrackId)
            router->unregisterTrack(retired);
        if (epoch == kInvalidEpoch)
            return;
        if (output)
            flushOutputCurrentEpoch();
        wake(true);
    }
    catch (...) {}

    void onEndOfStream(StreamEpoch epoch) noexcept override
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || (epoch != m_sourceEpoch && epoch != m_epoch))
                return;
            m_eof = true;
            if (m_frames.empty())
                resetTierLocked();
        }
        wake();
    }

    void onSourceError(const Status& status, StreamEpoch epoch) noexcept override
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

    // Only an unconsumed seek landing (or its EOF preroll candidate)
    // may pin a shared output while playback is paused.
    void releaseQueuedGpuFramesLocked(bool keepLanding, GpuRetirement& retire)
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
            && !(keepLanding && !m_landing && m_seekPendingEpoch == m_epoch))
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

    void clearPendingAudioLocked()
    {
        m_pendingAudioFrame.reset();
        m_pendingAudioOffset = 0;
        m_audioBlockedAt.reset();
        m_lastAudioSyncSec = kInvalidPts;
        m_lastAudioClockSequence = 0;
    }

    void resetTracksLocked(GpuRetirement& retire)
    {
        releaseQueuedGpuFramesLocked(false, retire);
        m_pendingVisibleRestore = false;
        m_restoreOnResume = false;
        m_pendingSparseRestore = false;
        m_video.reset();
        m_audio.reset();
        m_skipVideoUntilKey = false;
        m_resyncScanned = 0;
        m_audioHistory.clear();
        m_audioHistoryBytes = 0;
        resetTierLocked();
        m_pendingConversion.reset();
        m_lastVideoEndPts = kInvalidPts;
        m_frames.clear();
        updateUrgencyLocked();
        m_lastPreroll.reset();
        clearPendingAudioLocked();
        m_backpressure = MediaType::Unknown;
        m_eof = false;
        m_sourceError = {};
        m_landing = false;
        m_seekPendingEpoch = kInvalidEpoch;
        m_counters.audioState = m_audible ? AudioActivationState::WarmingUp : AudioActivationState::Dormant;
    }

    StreamEpoch advanceLocked(double target, SeekMode mode, bool seek, GpuRetirement& retire)
    {
        ++m_epoch;
        ++m_audioGeneration;
        if (m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
        {
            m_audioRouter->setTrackPaused(m_audioTrackId, true);
            m_audioRouter->advanceMinStreamEpoch(m_audioTrackId, m_epoch);
        }
        m_silentSeekEpoch = kInvalidEpoch;
        m_video.m_packets.clearBeforeEpoch(m_epoch);
        m_audio.m_packets.clearBeforeEpoch(m_epoch);
        resetTracksLocked(retire);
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
        {
            m_services->m_hwDevice->releaseHwSlot();
            m_hwSlotReleased = true;
        }
    }

    void updateHardwareLocked(const HwDecodeTelemetry& telemetry)
    {
        m_hwTelemetry = telemetry;
        m_counters.hardwareDecode = telemetry.state == HwDecodeState::HwActive;
        if (!m_counters.hardwareDecode)
            releaseHwSlotLocked();
        // Hiding a hardware stream releases its slot, but the teardown
        // quantum still belongs on its current worker group.
        if (!m_visible && !m_closing)
            return;
        m_domain.store(m_counters.hardwareDecode ? DecodeDomain::HardwareSubmit : DecodeDomain::SoftwareCompute,
            std::memory_order_release);
    }

    bool wantsHardwareLocked() const noexcept
    {
        return !m_closing && m_failedDeviceGeneration != m_services->m_hwDevice->generation()
            && m_visible && m_state == PlayerState::Playing && m_priority.load() == DecodePriority::High
            && m_hwPreference != HwDecodePreference::Disabled && m_counters.decodeTier != DecodeTier::Suspended
            && m_hwTelemetry.state == HwDecodeState::SwFallbackActive && m_hwTelemetry.rejectedOverCapacity;
    }

    void notifyWaitingFocus(const Impl* notified = nullptr)
    {
        try
        {
            for (const std::shared_ptr<PlaybackSession>& session : m_services->sessionSnapshot())
            {
                const std::shared_ptr<Impl>& focus{session->m_impl};
                if (focus.get() == this || focus.get() == notified || focus->m_priority.load() != DecodePriority::High)
                    continue;
                {
                    std::lock_guard lock{focus->m_mutex};
                    if (!focus->wantsHardwareLocked())
                        continue;
                    focus->m_checkFocus = true;
                }
                focus->wakeVideo(true);
            }
        }
        catch (...) {}
    }

    enum class YieldRank { Idle, Low, Normal, Ineligible };

    YieldRank yieldRankLocked() const noexcept
    {
        const DecodePriority priority{m_priority.load()};
        if (m_closing || !m_hwSlotHeld || !m_counters.hardwareDecode || priority == DecodePriority::High)
            return YieldRank::Ineligible;
        if (m_state != PlayerState::Playing)
            return m_state == PlayerState::Idle ? YieldRank::Ineligible : YieldRank::Idle;
        return priority == DecodePriority::Low ? YieldRank::Low : YieldRank::Normal;
    }

    // Registry and candidate locks never overlap with the requesting session.
    void requestHardwareSlot()
    {
        const std::vector<std::shared_ptr<PlaybackSession>> sessions{m_services->sessionSnapshot()};
        for (const YieldRank rank : {YieldRank::Idle, YieldRank::Low, YieldRank::Normal})
        {
            for (const std::shared_ptr<PlaybackSession>& session : sessions)
            {
                const std::shared_ptr<Impl>& candidate{session->m_impl};
                if (candidate.get() == this)
                    continue;
                {
                    std::lock_guard lock{candidate->m_mutex};
                    if (candidate->yieldRankLocked() != rank)
                        continue;
                    candidate->m_yieldTo = weak_from_this();
                }
                candidate->wakeVideo(true);
                return;
            }
        }
    }

    // This runs on the holder's strand even for Opened, EOF and Error.
    // Only inspect the requesting session before taking the holder's locks.
    void yieldHardwareSlot(const std::shared_ptr<Impl>& focus)
    {
        {
            std::lock_guard lock{focus->m_mutex};
            if (!focus->wantsHardwareLocked() || m_services->m_hwDevice->hasAvailableSlot())
                return;
        }
        {
            std::lock_guard videoLock{m_videoGate};
            std::unique_lock lock{m_mutex};
            if (yieldRankLocked() == YieldRank::Ineligible)
                return;
            m_waitingForKeyFrame = true;
            m_video.m_mayReceive = false;
            if (m_state == PlayerState::Playing && m_info.hasVideo() && m_sourceError.ok())
            {
                // Reopen on this strand before publishing the released slot.
                // Do not hold the session lock across driver or codec calls.
                const StreamEpoch epoch{m_epoch};
                const MediaInfo info{m_info};
                m_reconfigureVideo = false;
                m_flushVideo = false;
                lock.unlock();
                const Status status{openDecoders(info, false, true)};
                lock.lock();
                if (!status.ok() && m_epoch == epoch && !m_closing)
                    m_sourceError = status;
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
        focus->m_checkFocus = true;
        focus->wakeVideo(true);
        notifyWaitingFocus(focus.get());
    }

    Status openVideo(CodecInput input, double fps, int threads, bool yieldHardware)
    {
        EngineRuntimeConfig config{};
        {
            std::lock_guard lock{m_services->m_mutex};
            config = m_services->m_config;
        }
        HwDecodePreference preference{};
        HwDeviceContextPtr reserved{};
        GpuInteropMode interop{config.enableZeroCopy && m_services->m_hwDevice->hasHostDevice()
                ? GpuInteropMode::ZeroCopyD3D11 : GpuInteropMode::CpuOnly};
        {
            std::unique_lock lock{m_mutex};
            if (!m_visible || m_closing)
            {
                lock.unlock();
                m_videoDecoder.close();
                lock.lock();
                updateHardwareLocked({});
                return Status::Ok();
            }
            preference = m_failedDeviceGeneration == m_services->m_hwDevice->generation()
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
                    m_hwSlotHeld = m_services->m_hwDevice->tryAcquireHwSlot();
                if (m_hwSlotHeld)
                    reserved = m_services->m_hwDevice;
            }
        }
        const Status status{m_videoDecoder.open(input, fps, threads, std::move(reserved), preference, interop,
                                                config.adapterLuid, config.enableZeroCopyP010)};
        std::unique_lock lock{m_mutex};
        if (!m_visible || m_closing)
        {
            // Visibility can change while the driver allocates its surfaces.
            lock.unlock();
            m_videoDecoder.close();
            lock.lock();
            updateHardwareLocked({});
            return Status::Ok();
        }
        updateHardwareLocked(m_videoDecoder.telemetry());
        m_softwareThreads = m_counters.hardwareDecode ? 0 : m_videoDecoder.threadCount();
        m_requestedSoftwareThreads = threads;
        if (!yieldHardware && wantsHardwareLocked())
            m_checkFocus = true;
        return status;
    }

    Status openDecoders(const MediaInfo& info, bool audio, bool yieldHardware = false)
    {
        const int threads{codecThreads()};
        if (m_fileSource)
        {
            if (info.hasVideo())
            {
                const Status status{openVideo(m_fileSource->videoStream(), info.video.fps, threads, yieldHardware)};
                if (!status.ok())
                    return status;
            }
            return audio ? m_audioDecoder.open(m_fileSource->audioStream(), {}, threads) : Status::Ok();
        }

        if (info.hasVideo())
        {
            const Status status{openVideo(info.video, info.video.fps, threads, yieldHardware)};
            if (!status.ok())
                return status;
        }
        return audio ? m_audioDecoder.open(info.audio, {}, threads) : Status::Ok();
    }

    bool videoReadyLocked() const
    {
        const std::size_t capacity{m_frameCapacity};
        return m_info.hasVideo() && m_visible && m_counters.decodeTier != DecodeTier::Suspended
            && m_frames.size() < capacity
            && (m_state == PlayerState::Playing || m_seekPendingEpoch == m_epoch)
            && (m_pendingConversion || m_video.ready(m_eof));
    }

    bool audioReadyLocked() const
    {
        if (!m_audible || m_legacyBusy || m_legacyResult || m_audio.m_drained || (m_state == PlayerState::Paused && m_counters.audioState != AudioActivationState::WarmingUp))
            return false;
        if (m_pendingAudioFrame)
            return !m_audioBlockedAt || *m_audioBlockedAt != (m_audioRouter
                ? m_audioRouter->consumptionSequence(m_audioTrackId) : m_outputTicks.load());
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
        std::optional<MediaInfo> reopen{};
        bool keepSoftware{};
        int streamIndex{};
        std::shared_ptr<FFmpegFileSource> refill{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || (video ? m_flushVideo || !m_visible || m_counters.decodeTier == DecodeTier::Suspended : m_flushAudio || !m_audible))
                return Status::Ok();
            track.m_mayReceive = false;
            if (track.m_packets.tryPop(packet))
            {
                if (!m_eof && m_fileSource && track.m_packets.isBelowLowWatermark()
                    && (m_backpressure == MediaType::Unknown || m_backpressure == packet.mediaType
                        || (!video && m_backpressure == MediaType::Video && audioNeedsPacketsLocked())))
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
                // FFmpeg fixes thread_count at open. A layout change must not
                // let a background decoder take a slot released for the focus.
                if (video && packet.isKeyFrame && !m_counters.hardwareDecode)
                {
                    const bool wantsHardware{wantsHardwareLocked()};
                    const bool upgrade{wantsHardware && m_services->m_hwDevice->hasAvailableSlot()};
                    if (wantsHardware && !upgrade)
                        m_checkFocus = true;
                    const int threads{codecThreads()};
                    if (upgrade || (m_softwareThreads != threads && m_requestedSoftwareThreads != threads))
                    {
                        reopen = m_info;
                        keepSoftware = !upgrade;
                    }
                }
                if (!video && m_counters.audioState == AudioActivationState::WarmingUp && isValidPts(packet.ptsSec))
                {
                    const double clock{m_clocks.masterTimeSec()};
                    const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_playbackRate)};
                    const double earliest{m_audioRouter ? clock : clock - tolerance};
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
        // Keep this exact key packet alive across the switch. openVideo also
        // reopens software if the slot was taken or device creation failed.
        if (reopen)
        {
            const int threads{codecThreads()};
            if (keepSoftware)
            {
                const CodecInput input{m_fileSource ? CodecInput{m_fileSource->videoStream()} : CodecInput{reopen->video}};
                status = m_videoDecoder.reopenSoftware(input, threads);
            }
            else
                status = openDecoders(*reopen, false);
            if (!status.ok())
                return status;
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || !m_visible || m_flushVideo)
                return Status::Ok();
            if (keepSoftware)
            {
                m_softwareThreads = m_videoDecoder.threadCount();
                m_requestedSoftwareThreads = threads;
            }
            m_videoDecoder.setDecodeTier(m_counters.decodeTier);
        }
        if constexpr (std::is_same_v<Decoder, VideoDecoder>)
        {
            status = decoder.decodePacket(native, frame);
            if (status.code != ErrorCode::HardwareDecodeUnavailable || !packet.isKeyFrame)
                return status;
            // The final GOP may have no later IDR. Replay this packet once while
            // its native owner is still alive, then receive on the software strand.
            status = recoverSoftwareVideo(decoder.telemetry());
            if (!status.ok())
                return status;
            {
                std::lock_guard lock{m_mutex};
                if (!currentLocked(epoch) || m_flushVideo || !m_visible)
                    return Status::Ok();
                m_waitingForKeyFrame = false;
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

    // Called under the video gate. Keep packet queues, audio and epoch intact.
    Status recoverSoftwareVideo(const HwDecodeTelemetry& telemetry)
    {
        GpuRetirement retire{m_services};
        MediaInfo info{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing)
                return Status::Ok();
            m_failedDeviceGeneration = m_services->m_hwDevice->generation();
            updateHardwareLocked(telemetry);
            releaseQueuedGpuFramesLocked(false, retire);
            m_video.reset();
            m_waitingForKeyFrame = true;
            m_landing = false;
            m_lastVideoEndPts = kInvalidPts;
            info = m_info;
        }

        const int threads{codecThreads()};
        const CodecInput input{m_fileSource ? CodecInput{m_fileSource->videoStream()} : CodecInput{info.video}};
        const Status status{m_videoDecoder.reopenSoftware(input, threads)};
        if (status.ok())
        {
            std::lock_guard lock{m_mutex};
            m_softwareThreads = m_videoDecoder.threadCount();
            m_requestedSoftwareThreads = threads;
            m_videoDecoder.setDecodeTier(m_counters.decodeTier);
        }
        return status;
    }

    void decodeVideo(StreamEpoch epoch)
    {
        GpuRetirement retire{m_services};
        std::unique_lock videoLock{m_videoGate};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_flushVideo || m_reconfigureVideo || !videoReadyLocked())
                return;
            m_videoDecoder.setDecodeTier(m_counters.decodeTier);
        }
        VideoFrame frame{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_flushVideo)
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
            status = decodeStep(epoch, m_video, m_videoDecoder, frame);
        if (status.ok() && frame.data[0] && !frame.gpuFrame.valid()
            && frame.format != PixelFormat::Yuv420p && frame.format != PixelFormat::Nv12)
        {
            // At most one pending conversion per session. Keep the same serial
            // strand across the pool hop so seek/close cannot overtake the work.
            if (DecodeScheduler::currentDomain() != DecodeDomain::SoftwareCompute)
            {
                std::lock_guard lock{m_mutex};
                if (currentLocked(epoch) && !m_flushVideo)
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
            std::lock_guard lock{m_mutex};
            if (currentLocked(epoch) && m_visible && !m_flushVideo)
            {
                ++m_counters.droppedVideoFrames;
                m_video.m_mayReceive = true;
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
                fail(recovery, epoch);
            }
            return;
        }
        if (!status.ok() && status.code != ErrorCode::EndOfFile)
        {
            videoLock.unlock();
            fail(status, epoch);
            return;
        }

        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || m_flushVideo || !m_visible)
            return;
        // A pause can race with a decoder quantum. Do not publish a newly
        // decoded frame after the paused state has released queued leases.
        if (m_state == PlayerState::Paused && m_seekPendingEpoch == kInvalidEpoch
            && !(m_counters.presentedVideoFrames == 0U && m_landing))
            return;
        if (m_counters.hardwareDecode && telemetry.state != HwDecodeState::HwActive)
        {
            m_softwareThreads = m_videoDecoder.threadCount();
            m_requestedSoftwareThreads = m_softwareThreads;
        }
        updateHardwareLocked(telemetry);
        const auto periodSec{[this](const VideoFrame& picture) {
            return picture.durationSec > 0.0 ? picture.durationSec
                : (m_info.video.fps > 0.0 ? 1.0 / m_info.video.fps : 0.0);
        }};
        if (status.code == ErrorCode::EndOfFile)
        {
            m_video.m_drained = true;
            resetTierLocked();
            if (!m_lastPreroll)
            {
                if (m_seekPendingEpoch == epoch)
                {
                    m_seekPrerollTargetSec = kInvalidPts;
                    m_landing = false;
                    completeSeekLocked(m_seekTargetSec);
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
            ++m_counters.decodedVideoFrames;
            if (!isValidPts(frame.ptsSec))
                frame.ptsSec = m_nextVideoPts;
            m_nextVideoPts = frame.ptsSec + periodSec(frame);
            if (isValidPts(m_seekPrerollTargetSec) && frame.ptsSec < m_seekPrerollTargetSec - kSeekPrerollToleranceSec)
            {
                if (m_lastPreroll)
                    ++m_counters.droppedVideoFrames;
                retire.take(m_lastPreroll);
                m_lastPreroll = std::move(frame);
                return;
            }
            if (m_lastPreroll)
            {
                ++m_counters.droppedVideoFrames;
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
            if (m_audioRouter)
                m_lastDrainCheck = m_audioRouter->consumptionSequence(m_audioTrackId);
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
                    bool valid{};
                    {
                        std::lock_guard lock{self->m_mutex};
                        self->m_legacyThread = std::this_thread::get_id();
                        valid = !self->m_closing && self->currentLocked(result.epoch)
                            && result.generation == self->m_audioGeneration;
                    }
                    result.accepted = valid && job();
                }
                catch (...)
                {
                    result.accepted = false;
                }
                {
                    std::lock_guard lock{self->m_mutex};
                    self->m_legacyResult = result;
                    self->m_legacyThread = {};
                    self->m_legacyBusy = false;
                }
                self->m_legacyIdle.notify_all();
                self->wakeAudio();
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
        std::size_t offset{};
        submission.epoch = epoch;
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_flushAudio || !audioReadyLocked())
                return false;
            submission.generation = m_audioGeneration;
            m_audioDecoder.setFallbackPts(m_seekTargetSec);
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
                status = decodeStep(epoch, m_audio, m_audioDecoder, decodedFrame);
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
            fadeIn = m_counters.audioState == AudioActivationState::WarmingUp;
            if (router && fadeIn && !submission.eof && isValidPts(frame.ptsSec))
            {
                const double videoClock{m_clocks.masterTimeSec()};
                const double tolerance{kAudioCatchupToleranceSec * std::max(kDefaultPlaybackRate, m_playbackRate)};
                if (isValidPts(videoClock) && frame.ptsSec < videoClock - tolerance)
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
                        std::lock_guard lock{m_mutex};
                        if (currentLocked(epoch) && submission.generation == m_audioGeneration)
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
                        std::lock_guard lock{m_mutex};
                        if (!currentLocked(epoch) || submission.generation != m_audioGeneration)
                            return false;
                        router->setTrackPaused(trackId, m_state == PlayerState::Paused);
                        m_counters.audioState = AudioActivationState::Active;
                    }
                    offset += chunk.frameCount;
                }
            }
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || submission.generation != m_audioGeneration)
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
            if (!currentLocked(epoch) || m_pendingRateSeek || !m_eof || m_state != PlayerState::Playing || !m_frames.empty()
                || fileParkedLocked() || (m_visible && m_info.hasVideo() && !m_video.m_drained) || (m_audible && !m_audio.m_drained))
                return;
            output = m_audible ? m_audioOutput : nullptr;
            router = m_audible ? m_audioRouter : nullptr;
            trackId = m_audioTrackId;
            generation = m_audioGeneration;
        }
        if (output)
        {
            std::lock_guard outputLock{m_outputMutex};
            if (!outputAttached(output) || !output->isEofDrained(epoch))
                return;
        }
        if (router && trackId != kInvalidAudioTrackId && !router->isTrackEofDrained(trackId, epoch))
            return;
        std::lock_guard lock{m_mutex};
        if (currentLocked(epoch) && !m_pendingRateSeek && m_state == PlayerState::Playing && generation == m_audioGeneration
            && m_eof && m_frames.empty() && !fileParkedLocked()
            && (!m_visible || !m_info.hasVideo() || m_video.m_drained) && (!m_audible || m_audio.m_drained))
        {
            m_clockEnabled = false;
            m_clocks.setPaused(true);
            stateLocked(PlayerState::EndOfFile);
        }
    }

    void updateLagLocked(double clock)
    {
        if (!m_visible || !m_info.hasVideo() || m_state != PlayerState::Playing)
            return;
        if (m_video.m_drained || (m_eof && m_frames.empty()))
        {
            resetTierLocked();
            return;
        }
        const Clock::time_point now{Clock::now()};
        const double pts{m_frames.empty() ? m_lastVideoEndPts : m_frames.front().ptsSec};
        const double rateScale{std::max(kDefaultPlaybackRate, m_playbackRate)};
        m_counters.clockLagMs = isValidPts(clock) && isValidPts(pts)
            ? std::max(0.0, (clock - pts) / rateScale * kMillisecondsPerSecond) : 0.0;
        if (m_frames.empty() && isValidPts(m_lastVideoEndPts))
        {
            if (m_ringEmptySince == Clock::time_point{})
                m_ringEmptySince = now;
            m_counters.ringEmptyMs = std::chrono::duration<double, std::milli>{now - m_ringEmptySince}.count();
        }
        else
            m_counters.ringEmptyMs = 0.0;
        if (m_tierPolicy == DecodeTierPolicy::Auto)
            m_counters.decodeTier = m_lagRescue.update(m_counters.clockLagMs, now);
    }

    base::PacketQueueLimits queueLimitsLocked() const noexcept
    {
        const base::PacketQueueLimits limits{ResourceMonitor::packetQueueLimits(m_budgetRoutes)};
        return m_budgetPressure == MemoryPressureLevel::Critical
            ? ResourceMonitor::criticalPacketQueueLimits(limits) : limits;
    }

    struct BudgetWake
    {
        std::shared_ptr<FFmpegFileSource> m_file{};
        bool m_video{};

        void dispatch(Impl& session) const
        {
            if (m_file)
                session.m_services->m_demuxGroup.wake(m_file);
            if (m_video)
                session.wakeVideo();
        }
    };

    void refreshBudget()
    {
        BudgetWake wake{};
        {
            std::lock_guard lock{m_mutex};
            wake = updateBudgetsLocked();
        }
        wake.dispatch(*this);
    }

    BudgetWake updateBudgetsLocked()
    {
        const std::size_t routes{visibleRoutes()};
        const MemoryPressureLevel pressure{m_services->m_resourceMonitor.cachedMemoryPressure()};
        if ((routes == m_budgetRoutes && pressure == m_budgetPressure) || m_closing || !m_source)
            return {};
        BudgetWake wake{};
        const base::PacketQueueLimits previous{queueLimitsLocked()};
        m_budgetRoutes = routes;
        m_budgetPressure = pressure;
        m_frameCapacity = ResourceMonitor::frameRingDepth(routes);
        const base::PacketQueueLimits limits{queueLimitsLocked()};
        if (m_fileSource)
        {
            // Local/on-demand sources must not lose queued packets on watermark
            // shrink; pause demand and let the decoder drain naturally instead.
            m_video.m_packets.setLimitsPreservingQueued(limits);
            m_audio.m_packets.setLimitsPreservingQueued(limits);
            if (!m_eof && !scanningForKeyLocked() && !audioNeedsPacketsLocked()
                && (m_video.m_packets.isAtHighWatermark() || m_audio.m_packets.isAtHighWatermark()))
            {
                m_backpressure = m_video.m_packets.isAtHighWatermark() ? MediaType::Video : MediaType::Audio;
                m_fileSource->setDemandActive(false);
            }
            else if (m_backpressure != MediaType::Unknown && (limits.maxItems > previous.maxItems
                || limits.maxBytes > previous.maxBytes || limits.maxDurationUs > previous.maxDurationUs)
                && !m_video.m_packets.isAtHighWatermark() && !m_audio.m_packets.isAtHighWatermark())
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
            m_video.m_packets.setLimits(limits);
            m_audio.m_packets.setLimits(limits);
        }
        wake.m_video = videoReadyLocked();
        return wake;
    }

    Status syncAudioDecoder()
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
        const int threads{codecThreads()};
        return m_fileSource ? m_audioDecoder.open(m_fileSource->audioStream(), {}, threads)
                            : m_audioDecoder.open(audio, {}, threads);
    }

    void runAudioQuantum()
    {
        const Clock::time_point deadline{Clock::now() + kDecodeQuantumBudgetUs};
        StreamEpoch epoch{};
        Status error{};
        bool flush{};
        bool reconfigure{};
        bool reconfigureTempo{};
        double rate{};
        BudgetWake budget{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(m_epoch) || m_pendingRateSeek || !m_sourceError.ok())
                return;
            budget = updateBudgetsLocked();
            epoch = m_epoch;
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
            rate = m_playbackRate;
        }
        budget.dispatch(*this);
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
            fail(error, epoch);
            return;
        }
        for (std::size_t count{}; count < kAudioPacketsPerQuantum && Clock::now() < deadline; ++count)
        {
            if (!decodeAudio(epoch))
                break;
        }
        finishIfDrained(epoch);
        deliverEvents();
        bool more{};
        std::shared_ptr<FFmpegFileSource> refill{};
        {
            std::lock_guard lock{m_mutex};
            if (!currentLocked(epoch) || m_pendingRateSeek)
                return;
            more = audioReadyLocked() || m_legacyResult || m_flushAudio;
            // A previously blocked PCM frame may have consumed the last
            // packet before the interleaved video queue reached its limit.
            if (m_fileSource && m_backpressure == MediaType::Video && audioNeedsPacketsLocked())
            {
                m_backpressure = MediaType::Unknown;
                if (updateFileDemandLocked())
                    refill = m_fileSource;
            }
        }
        if (refill)
            m_services->m_demuxGroup.wake(refill);
        if (more)
            wakeAudio();
    }

    struct RetiredVideo
    {
        std::deque<MediaPacket> m_packets{};
        std::deque<MediaPacket> m_history{};
        std::deque<VideoFrame> m_frames{};
    };

    void clearVideoQueuesLocked(GpuRetirement& retire)
    {
        releaseQueuedGpuFramesLocked(false, retire);
        if (!m_visible && !m_retiredVideo && (!m_frames.empty() || !m_audioHistory.empty() || !m_video.m_packets.empty()))
        {
            // AVPacket buffers and software frames can be expensive to free.
            // Keep at most one detached batch until the next control quantum.
            try
            {
                auto retired{std::make_unique<RetiredVideo>()};
                retired->m_packets = m_video.m_packets.takeAll();
                if (!m_audible)
                    retired->m_history.swap(m_audioHistory);
                retired->m_frames.swap(m_frames);
                m_retiredVideo = std::move(retired);
            }
            catch (...)
            {
                m_frames.clear();
                m_video.m_packets.clear();
                if (!m_audible)
                    m_audioHistory.clear();
            }
        }
        else
        {
            m_frames.clear();
            m_video.m_packets.clear();
            if (!m_audible)
                m_audioHistory.clear();
        }
        if (!m_audible)
            m_audioHistoryBytes = 0;
        m_lastPreroll.reset();
        m_pendingConversion.reset();
        updateUrgencyLocked();
    }

    void runVideoQuantum()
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
            std::unique_lock lock{m_mutex};
            if (m_closing)
                return;
            if (m_retiredVideo || m_pendingVisibleRestore)
            {
                std::unique_ptr<RetiredVideo> retired{std::move(m_retiredVideo)};
                lock.unlock();
                retired.reset();
                dispatchVisibleRestore();
                lock.lock();
                if (m_closing)
                    return;
            }
            if (const std::shared_ptr<Impl> focus{m_yieldTo.lock()})
            {
                m_yieldTo.reset();
                lock.unlock();
                yieldHardwareSlot(focus);
                lock.lock();
                if (m_closing)
                    return;
            }
            epoch = m_epoch;
            error = m_sourceError;
            // A software route must not queue behind unrelated D3D11 submits.
            // Drop the session lock around the driver query and recheck intent.
            bool deviceRemoved{};
            if (m_hwSlotHeld || m_counters.hardwareDecode || (m_reconfigureVideo && m_failedDeviceGeneration))
            {
                lock.unlock();
                deviceRemoved = m_services->m_hwDevice->isDeviceRemoved();
                lock.lock();
                if (m_closing || m_epoch != epoch)
                    return;
            }
            const bool publishedHardware{m_hwSlotHeld || m_counters.hardwareDecode};
            if ((!m_visible && (publishedHardware || m_reconfigureVideo))
                || ((deviceRemoved || (m_reconfigureVideo && !active(m_state))) && publishedHardware))
            {
                lock.unlock();
                std::unique_lock videoLock{m_videoGate};
                lock.lock();
                if (m_closing || m_epoch != epoch)
                    return;
                if (!m_visible || !active(m_state))
                {
                    GpuRetirement retire{m_services};
                    // Preserve a reopen intent for start/replay after an idle
                    // device loss. A later show also schedules reconfiguration.
                    m_reconfigureVideo = m_visible;
                    m_flushVideo = false;
                    m_waitingForKeyFrame = true;
                    if (deviceRemoved && publishedHardware)
                        m_failedDeviceGeneration = m_services->m_hwDevice->generation();
                    lock.unlock();
                    m_videoDecoder.close();
                    lock.lock();
                    if (deviceRemoved)
                        releaseQueuedGpuFramesLocked(false, retire);
                    updateHardwareLocked({});
                    videoLock.unlock();
                    publishChanges(lock);
                    if (!error.ok())
                    {
                        lock.unlock();
                        fail(error, epoch);
                        deliverEvents();
                    }
                    return;
                }
                videoLock.unlock();
            }
            if (error.ok() && (!active(m_state) || !m_visible
                || (m_reopenAfterYield && m_state == PlayerState::Paused && m_seekPendingEpoch != m_epoch)))
                return;
            recoverDevice = deviceRemoved && (m_hwSlotHeld || m_counters.hardwareDecode
                || (m_reconfigureVideo && m_failedDeviceGeneration == m_services->m_hwDevice->generation()
                    && m_hwPreference != HwDecodePreference::Disabled && m_info.hasVideo()));
            if (recoverDevice)
            {
                m_failedDeviceGeneration = m_services->m_hwDevice->generation();
                m_reconfigureVideo = true;
                m_waitingForKeyFrame = true;
                m_video.reset();
                recoverSeek = m_fileSource && m_seekable && m_waitingForKeyFrame;
                if (recoverSeek)
                    recoverSeekTarget = presentationClockLocked();
            }
            if (m_checkFocus.load(std::memory_order_relaxed) && m_checkFocus.exchange(false)
                && wantsHardwareLocked() && !m_services->m_hwDevice->hasAvailableSlot())
                requestSlot = true;
            flush = std::exchange(m_flushVideo, false);
            reconfigure = std::exchange(m_reconfigureVideo, false);
            tier = m_counters.decodeTier;
            if (reconfigure)
            {
                yieldHardware = std::exchange(m_reopenAfterYield, false) && m_priority.load() != DecodePriority::High;
                if (m_visible)
                    info = m_info;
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
                    GpuRetirement retire{m_services};
                    const int threads{codecThreads()};
                    const CodecInput input{m_fileSource ? CodecInput{m_fileSource->videoStream()} : CodecInput{info.video}};
                    error = m_videoDecoder.recoverRemovedDevice(input, threads);
                    std::lock_guard lock{m_mutex};
                    releaseQueuedGpuFramesLocked(false, retire);
                    updateHardwareLocked(m_videoDecoder.telemetry());
                    m_softwareThreads = m_videoDecoder.threadCount();
                    m_requestedSoftwareThreads = threads;
                    if (recoverSeek && m_fileSource && isValidPts(recoverSeekTarget))
                        (void)m_services->m_demuxGroup.enqueueSeek(m_fileSource, recoverSeekTarget,
                            SeekMode::Accurate, epoch);
                }
                else if (!info.hasVideo())
                {
                    m_videoDecoder.close();
                    std::lock_guard lock{m_mutex};
                    updateHardwareLocked({});
                }
                else
                    error = openDecoders(info, false, yieldHardware);
            }
            else if (flush)
                m_videoDecoder.flush();
            m_videoDecoder.setDecodeTier(tier);
        }
        if (!error.ok())
        {
            fail(error, epoch);
            deliverEvents();
            return;
        }
        bool video{};
        BudgetWake budget{};
        {
            std::unique_lock lock{m_mutex};
            publishChanges(lock);
            if (!currentLocked(epoch))
                return;
            budget = updateBudgetsLocked();
            updateLagLocked(m_clocks.masterTimeSec());
            video = videoReadyLocked();
        }
        if (budget.m_file)
            m_services->m_demuxGroup.wake(budget.m_file);
        if (video)
            decodeVideo(epoch);
        finishIfDrained(epoch);
        deliverEvents();
        bool more{};
        {
            std::lock_guard lock{m_mutex};
            more = currentLocked(epoch) && (videoReadyLocked() || m_flushVideo);
        }
        if (more)
            wakeVideo();
    }

    double presentationClockLocked() const
    {
        if (!m_visible && m_audible && m_audioRouter && m_audioTrackId != kInvalidAudioTrackId)
        {
            const AudioClockSnapshot snapshot{m_audioRouter->readTrackClockSnapshot(m_audioTrackId)};
            if (snapshot.valid && snapshot.streamEpoch == m_epoch && isValidPts(snapshot.ptsSec))
                return snapshot.ptsSec;
        }
        return m_clocks.masterTimeSec();
    }

    void prepareVisibleRestoreLocked(double target, GpuRetirement& retire)
    {
        if (m_state != PlayerState::Playing || !isValidPts(target))
            return;
        target = std::max(target, m_info.startSec);
        if (m_info.durationSec > 0)
            target = std::min(target, m_info.startSec + m_info.durationSec);
        // Fence old packets immediately. Only the strand submits the seek.
        advanceLocked(target, SeekMode::Accurate, true, retire);
        m_silentSeekEpoch = m_sourceEpoch = m_epoch;
        m_pendingVisibleRestore = true;
        updateFileDemandLocked();
    }

    void dispatchVisibleRestore()
    {
        StreamEpoch epoch{};
        double target{};
        std::shared_ptr<FFmpegFileSource> file{};
        bool flushOutput{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || !std::exchange(m_pendingVisibleRestore, false))
                return;
            epoch = m_epoch;
            target = m_seekTargetSec;
            file = m_fileSource;
            flushOutput = m_audioOutput != nullptr;
            updateFileDemandLocked();
        }
        // Demux discards older epochs when a user seek overtakes this restore.
        if (flushOutput)
            flushOutputCurrentEpoch();
        if (!file)
            return;
        if (!m_services->m_demuxGroup.enqueueSeek(file, target, SeekMode::Accurate, epoch))
        {
            std::unique_lock lock{m_mutex};
            if (!currentLocked(epoch))
                return;
            resumeAfterFailedRestoreLocked(file->currentEpoch());
            if (updateFileDemandLocked())
            {
                lock.unlock();
                m_services->m_demuxGroup.wake(file);
            }
        }
        wakeAudio();
    }

    void restoreSparsePlayback()
    {
        double target{};
        StreamEpoch epoch{};
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || m_state != PlayerState::Playing || !std::exchange(m_pendingSparseRestore, false))
                return;
            target = m_clocks.masterTimeSec();
            epoch = m_epoch;
        }
        seek(target, SeekMode::Accurate, false, true, epoch);
    }

    void resumeAfterFailedRestoreLocked(StreamEpoch sourceEpoch)
    {
        m_sourceEpoch = sourceEpoch;
        m_seekPendingEpoch = kInvalidEpoch;
        m_silentSeekEpoch = kInvalidEpoch;
        m_seekPrerollTargetSec = kInvalidPts;
    }

    Status seek(double target, SeekMode mode, bool replay, bool silent = false,
                StreamEpoch restoreEpoch = kInvalidEpoch)
    {
        StreamEpoch epoch{};
        bool paused{};
        bool failed{false};
        StreamEpoch previousSourceEpoch{};
        Status failure{};
        std::shared_ptr<IMediaSource> source{};
        std::shared_ptr<FFmpegFileSource> file{};
        IAudioOutput* output{};
        GpuRetirement retire{m_services};
        {
            std::lock_guard controlLock{m_controlMutex};
            {
                std::lock_guard lock{m_mutex};
                // The control lock serializes the rate change with this seek. Clear the
                // fence before any early return, under the same lock as advanceLocked.
                m_pendingRateSeek = false;
                if (restoreEpoch != kInvalidEpoch && (m_epoch != restoreEpoch || !m_visible || m_audible
                    || m_counters.decodeTier == DecodeTier::Suspended || m_counters.decodeTier == DecodeTier::KeyFrameOnly))
                    return Status::Ok();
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
                if (replay && !fromEnd)
                    return m_replayEpoch == m_epoch ? Status::Ok()
                        : Status::Error(ErrorCode::InvalidArgument, "Replay requires end of file");
                paused = m_state == PlayerState::Paused || (fromEnd && !replay);
                epoch = advanceLocked(target, mode, true, retire);
                if (replay)
                {
                    m_replayEpoch = epoch;
                    m_cycleStart = m_counters;
                    m_cycleCorrectionSec = 0.0;
                    m_nextCorrection = Clock::now() + kCorrectionInterval;
                }
                if (silent)
                {
                    m_silentSeekEpoch = epoch;
                    // Audio routing may resync during pause. No video consumer
                    // is waiting for a landing frame for this internal seek.
                    if (paused)
                        m_seekPendingEpoch = kInvalidEpoch;
                }
                if (fromEnd)
                {
                    stateLocked(paused ? PlayerState::Paused : PlayerState::Playing);
                    m_clocks.setPaused(paused);
                }
                m_clockEnabled = !paused && m_audible;
                previousSourceEpoch = std::exchange(m_sourceEpoch, epoch);
                file = m_fileSource;
                updateFileDemandLocked();
                source = m_source;
                output = m_audioOutput;
            }
            if (output)
                flushOutputCurrentEpoch(paused);
            if (file)
            {
                if (!m_services->m_demuxGroup.enqueueSeek(file, target, mode, epoch))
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
        {
            std::lock_guard lock{m_mutex};
            if (m_epoch == epoch && !failed)
                completeParkedSeekLocked();
            else if (m_epoch == epoch && failed && silent)
                resumeAfterFailedRestoreLocked(previousSourceEpoch);
        }
        deliverEvents();
        if (failed)
            return silent ? failure : fail(failure, epoch);
        wake(true);
        return Status::Ok();
    }

    void finishOrDeferClose() noexcept
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_calls || m_delivering)
            {
                // The last Call or observer exit claims this under the same lock.
                m_deferredClose = true;
                return;
            }
        }
        finishClose();
    }

    void finishClose() noexcept;

    std::shared_ptr<EngineRuntimeInternal> m_services;
    std::shared_ptr<IMediaSource> m_source{};
    std::shared_ptr<FFmpegFileSource> m_fileSource{};
    std::shared_ptr<DecodeStrand> m_strand{};
    std::shared_ptr<DecodeStrand> m_audioStrand{};
    std::atomic<DecodeDomain> m_domain{DecodeDomain::SoftwareCompute};
    HwDecodePreference m_hwPreference{HwDecodePreference::Auto};
    HwDecodeTelemetry m_hwTelemetry{};
    bool m_hwSlotHeld{false};
    std::optional<uint64_t> m_failedDeviceGeneration{};
    int m_softwareThreads{};
    int m_requestedSoftwareThreads{};
    bool m_reopenAfterYield{};
    std::atomic<bool> m_checkFocus{};
    std::weak_ptr<Impl> m_yieldTo{};
    // Decoder work owns the gate. Visibility controls only publish intentions.
    std::mutex m_videoGate{};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    std::atomic<bool> m_closing{false};
    uint64_t m_closeEpoch{};
    uint64_t m_closeCompletedEpoch{};
    std::atomic<bool> m_clockEnabled{false};
    std::atomic<uint64_t> m_outputTicks{};
    double m_lastAudioSyncSec{kInvalidPts};
    uint64_t m_lastAudioClockSequence{};
    uint64_t m_lastDrainCheck{};
    SyncClockSet m_clocks{};
    double m_playbackRate{kDefaultPlaybackRate};
    mutable std::mutex m_mutex{};
    mutable std::recursive_mutex m_controlMutex{};
    // Serialize borrowed output controls only. Never hold m_mutex across
    // backend calls. Blocking pushFrame must remain interruptible by abort.
    std::recursive_mutex m_outputMutex{};
    IAudioOutput* m_audioOutput{};
    AudioRouter* m_audioRouter{};
    AudioTrackId m_audioTrackId{kInvalidAudioTrackId};
    std::shared_ptr<IPlayerObserver> m_playerObserver{};
    std::shared_ptr<std::atomic<bool>> m_openCancel{};
    bool m_rollingBack{};
    std::deque<PlayerEvent> m_events{};
    bool m_delivering{false};
    std::atomic<bool> m_opening{};
    bool m_openingVisibleAccounted{};
    std::size_t m_calls{};
    std::condition_variable m_idle{};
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
    uint64_t m_configEpoch{};
    double m_seekTargetSec{};
    double m_seekPrerollTargetSec{kInvalidPts};
    double m_nextVideoPts{};
    bool m_live{false};
    bool m_seekable{false};
    bool m_visible{true};
    bool m_legacyVideoSink{false};
    bool m_audible{false};
    bool m_audioWatchActive{};
    bool m_audioRequested{};
    bool m_configReceived{};
    bool m_counted{true};
    bool m_eof{false};
    bool m_landing{false};
    bool m_reconfigureAudio{false};
    bool m_reconfigureAudioTempo{true};
    bool m_skipVideoUntilKey{};
    std::size_t m_resyncScanned{};
    std::deque<MediaPacket> m_audioHistory{};
    std::size_t m_audioHistoryBytes{};
    bool m_reconfigureVideo{false};
    bool m_flushVideo{false};
    bool m_flushAudio{false};
    bool m_pendingRateSeek{false};
    bool m_waitingForKeyFrame{false};
    MediaType m_backpressure{MediaType::Unknown};
    DecodeTierPolicy m_tierPolicy{DecodeTierPolicy::Auto};
    LocalLagRescue m_lagRescue{};
    bool m_visiblePlayingCounted{};
    bool m_budgetBroadcastPending{};
    bool m_hwSlotReleased{};
    bool m_pendingSparseRestore{};
    bool m_pendingVisibleRestore{};
    bool m_restoreOnResume{};
    std::unique_ptr<RetiredVideo> m_retiredVideo{};
    std::size_t m_budgetRoutes{};
    MemoryPressureLevel m_budgetPressure{MemoryPressureLevel::None};
    Clock::time_point m_ringEmptySince{};
    Clock::time_point m_nextCorrection{};
    double m_cycleCorrectionSec{};
    double m_lastVideoEndPts{kInvalidPts};
    PlaybackSessionStats m_cycleStart{};
    StreamEpoch m_replayEpoch{kInvalidEpoch};
    std::optional<VideoFrame> m_pendingConversion{};
    Track m_video{};
    Track m_audio{};
    std::size_t m_frameCapacity{};
    std::deque<VideoFrame> m_frames{};
    std::optional<VideoFrame> m_lastPreroll{};
    std::optional<AudioFrame> m_pendingAudioFrame{};
    std::size_t m_pendingAudioOffset{};
    std::optional<uint64_t> m_audioBlockedAt{};
    uint64_t m_audioGeneration{};
    std::optional<Submission> m_legacyResult{};
    std::condition_variable m_legacyIdle{};
    bool m_legacyBusy{false};
    ThreadId m_legacyThread{};
    bool m_closeComplete{false};
    bool m_asyncCloseRequested{};
    bool m_deferredClose{};
    ThreadId m_closeOwner{};
    std::condition_variable m_closeDone{};

    // Strand-owned, never touched by controls until the strand is closed.
    VideoDecoder m_videoDecoder{};
    VideoConverter m_converter{};
    AudioDecoder m_audioDecoder{};
    AudioTimeStretcher m_audioStretcher{};
};

void EngineRuntimeInternal::broadcastBudgetUpdate()
{
    for (const std::shared_ptr<PlaybackSession>& session : sessionSnapshot())
        session->m_impl->refreshBudget();
}

void PlaybackSession::reclaimMemory(MemoryPressureLevel pressure)
{
    Impl::GpuRetirement retire{m_impl->m_services};
    Impl::BudgetWake wake{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing || !m_impl->m_source)
            return;
        if (pressure != MemoryPressureLevel::None && (!m_impl->m_visible || m_impl->m_state != PlayerState::Playing))
        {
            m_impl->m_audioHistory.clear();
            m_impl->m_audioHistoryBytes = 0;
            const bool idle{!m_impl->m_visible || m_impl->m_state == PlayerState::Opened
                || m_impl->m_state == PlayerState::EndOfFile || m_impl->m_state == PlayerState::Error};
            if (idle)
            {
                retire.take(m_impl->m_pendingConversion);
                retire.take(m_impl->m_lastPreroll);
                m_impl->m_pendingConversion.reset();
                m_impl->m_lastPreroll.reset();
                // Keep audible data and paused playback intact. Open push
                // streams can reacquire video references at the next key.
                if (!m_impl->m_video.m_packets.empty())
                {
                    m_impl->m_video.m_packets.clear();
                    m_impl->m_waitingForKeyFrame = true;
                }
                if (!m_impl->m_audible)
                    m_impl->m_audio.m_packets.clear();
                if (m_impl->m_backpressure == MediaType::Video || !m_impl->m_audible)
                    m_impl->m_backpressure = MediaType::Unknown;
            }
        }
        if (pressure == MemoryPressureLevel::Critical || m_impl->m_budgetPressure == MemoryPressureLevel::Critical)
            wake = m_impl->updateBudgetsLocked();
    }
    wake.dispatch(*m_impl);
}

PlaybackSession::PlaybackSession(std::shared_ptr<void> runtime)
    : m_impl{std::make_shared<Impl>(std::move(runtime))}
{
}

PlaybackSession::~PlaybackSession()
{
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_asyncCloseRequested || m_impl->m_closeComplete)
            return;
    }
    close();
}

Status PlaybackSession::open(const std::string& url, IAudioOutput* audioOutput,
                             std::shared_ptr<IPlayerObserver> observer)
{
    return openSource({}, &url, audioOutput, observer, false, false);
}

Status PlaybackSession::openForPlayer(const std::string& url, bool hasVideoSink, IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer)
{
    return openSource({}, &url, audioOutput, observer, true, hasVideoSink);
}

bool PlaybackSession::prepareOpen(uint64_t& observedCloseEpoch)
{
    if (!m_impl || !m_impl->m_services)
        return false;
    {
        std::lock_guard lock{m_impl->m_mutex};
        observedCloseEpoch = m_impl->m_closeEpoch;
        if (!m_impl->m_closing && m_impl->m_state == PlayerState::Idle && !m_impl->m_source)
            return true;
    }
    close();
    std::lock_guard lock{m_impl->m_mutex};
    observedCloseEpoch = m_impl->m_closeEpoch;
    return m_impl->m_closeComplete;
}

Status PlaybackSession::openWithSource(std::shared_ptr<IMediaSource> source, IAudioOutput* audioOutput,
                                       std::shared_ptr<IPlayerObserver> observer)
{
    if (!source)
        return Status::Error(ErrorCode::InvalidArgument, "Missing media source");
    return openSource(std::move(source), nullptr, audioOutput, observer, false, false);
}

Status PlaybackSession::openSource(std::shared_ptr<IMediaSource> source, const std::string* url,
                                   IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer,
                                   bool requireOutputs, bool hasVideoSink)
{
    Impl::GpuRetirement retire{m_impl->m_services};
    Impl::Opening opening{*m_impl};
    uint64_t observedCloseEpoch{};
    if (!opening.m_acquired || !prepareOpen(observedCloseEpoch))
        return Status::Error(ErrorCode::Aborted, "Concurrent session transition");
    Impl::Call call{m_impl, true, observedCloseEpoch};
    if (!call)
        return Status::Error(ErrorCode::Aborted, "Session or runtime closing");
    if (url)
    {
        auto file{std::make_shared<FFmpegFileSource>()};
        DemuxerOpenOptions options{};
        options.cancelFlag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (m_impl->m_closing)
                return Status::Error(ErrorCode::Aborted, "Session closing");
            m_impl->m_openCancel = options.cancelFlag;
        }
        Status status{m_impl->m_services->m_demuxGroup.open(file, *url, options)};
        {
            std::lock_guard lock{m_impl->m_mutex};
            m_impl->m_openCancel.reset();
            if (m_impl->m_closing)
                return Status::Error(ErrorCode::Aborted, "Session closing");
        }
        if (status.ok() && requireOutputs)
        {
            const MediaInfo info{file->mediaInfo()};
            if ((info.hasVideo() && !hasVideoSink) || (info.hasAudio() && !audioOutput))
                status = Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");
        }
        if (!status.ok())
        {
            {
                std::lock_guard lock{m_impl->m_mutex};
                m_impl->m_epoch = kInvalidEpoch;
                m_impl->m_info = {};
                m_impl->m_counters = {};
                m_impl->m_cycleStart = {};
                m_impl->m_clocks.resetForEpoch(kInvalidEpoch);
                m_impl->m_playerObserver = observer;
            }
            return m_impl->rollbackOpen(status, kInvalidEpoch);
        }
        source = std::move(file);
    }
    const MediaInfo info{source->mediaInfo()};
    const SourceCapabilities capabilities{source->capabilities()};
    if (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync)
        audioOutput = nullptr;
    const std::weak_ptr<Impl> weak{m_impl};
    const auto run{[weak](bool audio) {
        if (const std::shared_ptr<Impl> impl{weak.lock()})
        {
            try
            {
                if (audio)
                    impl->runAudioQuantum();
                else
                    impl->runVideoQuantum();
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
    }};
    auto strand{std::make_shared<DecodeStrand>([run] { run(false); })};
    std::shared_ptr<DecodeStrand> audioStrand{};
    if (info.hasAudio() || capabilities.deliveryMode == SourceDeliveryMode::PushAsync)
        audioStrand = std::make_shared<DecodeStrand>([run] { run(true); });
    {
        std::scoped_lock lock{m_impl->m_services->m_mutex, m_impl->m_mutex};
        if (m_impl->m_services->m_shuttingDown || m_impl->m_closing || m_impl->m_source)
            return Status::Error(ErrorCode::Aborted, "Concurrent session transition");
        m_impl->m_legacyVideoSink = requireOutputs && hasVideoSink;
        if (!std::exchange(m_impl->m_counted, true))
            ++m_impl->m_services->m_activeSessions;
        m_impl->m_source = source;
        m_impl->m_fileSource = std::dynamic_pointer_cast<FFmpegFileSource>(source);
        m_impl->m_info = info;
        m_impl->m_playerObserver = observer;
        m_impl->m_audioRouter = (audioOutput || (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync))
            ? nullptr
            : m_impl->m_services->m_audioRouter.get();
        m_impl->m_audioRequested = audioOutput != nullptr;
        m_impl->m_audible = info.hasAudio() && m_impl->m_audioRequested;
        m_impl->m_configReceived = false;
        m_impl->m_failedDeviceGeneration.reset();
        m_impl->m_live = capabilities.isLive;
        if (m_impl->m_live)
            m_impl->m_playbackRate = kDefaultPlaybackRate;
        m_impl->m_clocks.setRate(m_impl->m_playbackRate);
        m_impl->m_reconfigureAudioTempo = true;
        m_impl->m_seekable = capabilities.seekable && !capabilities.isLive;
        m_impl->m_lastStatus = {};
        m_impl->m_epoch = kInitialEpoch;
        m_impl->m_sourceEpoch = kInitialEpoch;
        m_impl->m_liveAnchor = kInvalidPts;
        m_impl->m_configEpoch = 0;
        m_impl->m_counters = {};
        m_impl->m_cycleStart = {};
        m_impl->m_cycleCorrectionSec = 0.0;
        m_impl->m_nextCorrection = Clock::now() + kCorrectionInterval;
        m_impl->m_replayEpoch = kInvalidEpoch;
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
        m_impl->m_reconfigureAudio = false;
        m_impl->m_reconfigureVideo = false;
        m_impl->m_legacyResult.reset();
        m_impl->resetTracksLocked(retire);
        m_impl->m_budgetRoutes = m_impl->visibleRoutes();
        m_impl->m_budgetPressure = m_impl->m_services->m_resourceMonitor.cachedMemoryPressure();
        const base::PacketQueueLimits limits{m_impl->queueLimitsLocked()};
        const base::PacketQueueOverflowPolicy policy{capabilities.isLive ? base::PacketQueueOverflowPolicy::DropToNextKeyFrame : base::PacketQueueOverflowPolicy::RejectWhenFull};
        m_impl->m_video.m_packets.reset(limits, policy);
        m_impl->m_audio.m_packets.reset(limits, policy);
        m_impl->m_frameCapacity = ResourceMonitor::frameRingDepth(m_impl->m_budgetRoutes);
        strand->setPriority(m_impl->m_priority.load());
        std::atomic_store(&m_impl->m_strand, strand);
        std::atomic_store(&m_impl->m_audioStrand, audioStrand);
    }

    Status status{};
    {
        std::lock_guard videoLock{m_impl->m_videoGate};
        status = m_impl->openDecoders(info, info.hasAudio() && audioOutput);
    }
    if (!status.ok())
    {
        return m_impl->rollbackOpen(status, kInitialEpoch);
    }
    if (audioOutput)
    {
        {
            std::lock_guard lock{m_impl->m_mutex};
            m_impl->m_audioOutput = audioOutput;
        }
        status = audioOutput->open(AudioSpec{}, [weak](double pts, StreamEpoch epoch) {
            const std::shared_ptr<Impl> impl{weak.lock()};
            if (!impl || impl->m_closing || !impl->m_clockEnabled)
                return;
            impl->m_clocks.m_audioClock.setPts(pts, epoch);
            ++impl->m_outputTicks;
            impl->wakeAudio();
        });
        if (!status.ok())
        {
            return m_impl->rollbackOpen(status, kInitialEpoch);
        }
        if (m_impl->m_closing)
            return m_impl->rollbackOpen(Status::Error(ErrorCode::Aborted, "Session closing"), kInitialEpoch);
        audioOutput->setDrainCallback([weak](StreamEpoch epoch) {
            if (const std::shared_ptr<Impl> impl{weak.lock()}; impl && !impl->m_closing && impl->m_clocks.m_audioClock.epoch() == epoch)
                impl->wakeAudio();
        });
    }
    if (!m_impl->m_closing)
        status = source->attachSink(m_impl.get(), kInitialEpoch);
    bool aborted{};
    StreamEpoch attachedEpoch{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        attachedEpoch = m_impl->m_epoch;
        aborted = m_impl->m_closing || m_impl->m_source != source;
        if (!aborted && status.ok())
        {
            status = m_impl->m_lastStatus;
            if (status.ok())
                m_impl->stateLocked(PlayerState::Opened);
        }
    }
    if (aborted)
        status = Status::Error(ErrorCode::Aborted, "Session closing");
    if (!status.ok())
    {
        return m_impl->rollbackOpen(status, attachedEpoch);
    }
    m_impl->deliverEvents();
    return Status::Ok();
}

Status PlaybackSession::start()
{
    Impl::Call call{m_impl};
    if (!m_impl->m_services)
        return Status::Error(ErrorCode::InvalidArgument, "Session unavailable");
    IAudioOutput* output{};
    std::shared_ptr<FFmpegFileSource> file{};
    {
        std::scoped_lock lock{m_impl->m_services->m_mutex, m_impl->m_mutex};
        if (m_impl->m_services->m_shuttingDown)
            return Status::Error(ErrorCode::Aborted, "Runtime stopped");
        if (!call || m_impl->m_closing || m_impl->m_state != PlayerState::Opened)
            return Status::Error(ErrorCode::InvalidArgument, "Player must be opened before start");
        output = m_impl->m_audioOutput;
        file = m_impl->m_fileSource;
        m_impl->m_clocks.resetForEpoch(m_impl->m_epoch,
            isValidPts(m_impl->m_liveAnchor) ? m_impl->m_liveAnchor : m_impl->m_info.startSec,
            false);
        m_impl->m_clockEnabled = m_impl->m_audible;
    }
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_outputMutex};
        if (m_impl->outputAttached(output))
            output->start();
    }
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::Aborted, "Session closing");
        m_impl->stateLocked(PlayerState::Playing);
        m_impl->updateFileDemandLocked();
    }
    m_impl->deliverEvents();
    if (file && !m_impl->m_closing)
        m_impl->m_services->m_demuxGroup.addSource(file, file->currentEpoch());
    m_impl->restoreSparsePlayback();
    m_impl->wake();
    return Status::Ok();
}

Status PlaybackSession::pause()
{
    Impl::GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    IAudioOutput* output{};
    std::optional<double> previewTarget{};
    SeekMode previewMode{SeekMode::Accurate};
    {
        // Fence the running seek before a decoder can publish its next frame.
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
        // Player's CPU video sink has a dedicated preview consumer. Reissue
        // its interrupted request as a paused seek after fencing playback.
        if (m_impl->m_legacyVideoSink && m_impl->m_seekPendingEpoch == m_impl->m_epoch
            && m_impl->m_silentSeekEpoch != m_impl->m_epoch)
        {
            previewTarget = m_impl->m_seekTargetSec;
            if (!isValidPts(m_impl->m_seekPrerollTargetSec))
                previewMode = SeekMode::KeyFrame;
        }
        else if (m_impl->m_legacyVideoSink && m_impl->m_landing
                 && m_impl->m_counters.presentedVideoFrames && !m_impl->m_frames.empty())
            previewTarget = m_impl->m_frames.front().ptsSec;
        m_impl->m_seekPendingEpoch = kInvalidEpoch;
        m_impl->m_silentSeekEpoch = kInvalidEpoch;
        if (m_impl->m_counters.presentedVideoFrames > 0U)
            m_impl->m_landing = false;
        m_impl->releaseQueuedGpuFramesLocked(true, retire);
        output = m_impl->m_audioOutput;
    }
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_outputMutex};
        if (m_impl->outputAttached(output))
            output->setPaused(true);
    }
    m_impl->deliverEvents();
    if (previewTarget && state() == PlayerState::Paused)
        return m_impl->seek(*previewTarget, previewMode, false);
    return Status::Ok();
}

Status PlaybackSession::replay()
{
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    std::lock_guard controlLock{m_impl->m_controlMutex};
    double start{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        start = m_impl->m_info.startSec;
    }
    return m_impl->seek(start, SeekMode::Accurate, true);
}

Status PlaybackSession::resume()
{
    Impl::GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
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
            if (m_impl->m_restoreOnResume && m_impl->m_visible)
                m_impl->prepareVisibleRestoreLocked(m_impl->m_clocks.masterTimeSec(), retire);
            output = m_impl->m_audioOutput;
        }
    }
    if (isValidPts(startSec))
        return m_impl->seek(startSec, SeekMode::Accurate, true);
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_outputMutex};
        if (m_impl->outputAttached(output))
            output->setPaused(false);
    }
    m_impl->restoreSparsePlayback();
    m_impl->deliverEvents();
    m_impl->wake();
    return Status::Ok();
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
        m_impl->m_reconfigureAudioTempo = true;
        if (!active(m_impl->m_state) || !m_impl->m_audible || !m_impl->m_info.hasAudio())
            return Status::Ok();

        const double clock{m_impl->m_clocks.masterTimeSec()};
        m_impl->m_flushAudio = true;
        if (m_impl->m_audioRouter && m_impl->m_audioTrackId != kInvalidAudioTrackId)
        {
            // Fence only the audio producer. Video keeps its epoch and queued frames.
            ++m_impl->m_audioGeneration;
            m_impl->m_audioRouter->setTrackPaused(m_impl->m_audioTrackId, true);
            m_impl->m_audioRouter->advanceMinAudioGeneration(m_impl->m_audioTrackId, m_impl->m_audioGeneration);
            m_impl->clearPendingAudioLocked();
            m_impl->m_counters.audioState = AudioActivationState::WarmingUp;
            m_impl->m_audio.reset();
            m_impl->m_audio.m_packets.clear();
            if (m_impl->joinAudioLocked(clock))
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
            ++m_impl->m_audioGeneration;
            m_impl->clearPendingAudioLocked();
            m_impl->m_counters.audioState = AudioActivationState::WarmingUp;
            if (!m_impl->m_audio.m_drained)
                m_impl->m_audio.reset();
        }
        m_impl->m_pendingRateSeek = restoreTarget.has_value();
    }
    if (restoreTarget)
        return m_impl->seek(*restoreTarget, SeekMode::Accurate, false, true);
    if (refill)
        m_impl->m_services->m_demuxGroup.wake(refill);
    m_impl->wakeAudio();
    return Status::Ok();
}

double PlaybackSession::playbackRate() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_playbackRate;
}

Status PlaybackSession::seek(double targetSec, SeekMode mode)
{
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    return m_impl->seek(targetSec, mode, false);
}

void PlaybackSession::close() noexcept
{
    closeImpl(false);
}

void PlaybackSession::closeAsync() noexcept
try
{
    if (!m_impl || !m_impl->m_services)
        return;
    const std::shared_ptr<PlaybackSession> self{weak_from_this().lock()};
    const std::shared_ptr<Impl> impl{m_impl};
    std::shared_ptr<IMediaSource> source{};
    std::shared_ptr<IPlayerObserver> observer{};
    AudioRouter* router{};
    AudioTrackId track{kInvalidAudioTrackId};
    {
        std::unique_lock lock{impl->m_mutex};
        ++impl->m_closeEpoch;
        if (impl->m_closing.exchange(true))
            return;
        if (impl->m_openCancel)
            impl->m_openCancel->store(true, std::memory_order_release);
        observer = std::move(impl->m_playerObserver);
        impl->m_events.clear();
        source = impl->m_source;
        router = impl->m_audioRouter;
        track = std::exchange(impl->m_audioTrackId, kInvalidAudioTrackId);
        impl->stopDecodeLocked();
        impl->m_asyncCloseRequested = true;
        impl->m_closeComplete = false;
        impl->m_closeOwner = std::this_thread::get_id();
        impl->publishChanges(lock);
    }
    if (router && track != kInvalidAudioTrackId)
        router->retireTrackAsync(track);
    // A live source can hold its callback mutex while entering onPacket().
    if (source)
        source->cancel();
    observer.reset();
    {
        std::lock_guard lock{impl->m_mutex};
        impl->m_closeOwner = {};
    }
    // post() also catches allocation failures. Keep the public session in the
    // runtime registry until teardown finishes, even after the UI drops it.
    if (!impl->m_services->m_closeDispatcher.post(impl.get(), [self, impl] { impl->finishClose(); }))
        impl->finishOrDeferClose();
}
catch (...) {}

void PlaybackSession::closeImpl(bool detachPlayer) noexcept
try
{
    if (!m_impl || !m_impl->m_services)
        return;
    const bool worker{detachPlayer || EngineRuntimeInternal::inCallback()};
    std::shared_ptr<IPlayerObserver> detached{};
    {
        std::unique_lock lock{m_impl->m_mutex};
        ++m_impl->m_closeEpoch;
        if (m_impl->m_openCancel)
            m_impl->m_openCancel->store(true, std::memory_order_release);
        if (detachPlayer)
        {
            detached = std::move(m_impl->m_playerObserver);
            m_impl->m_events.clear();
        }
        if (m_impl->m_closing.exchange(true))
        {
            if (detachPlayer)
            {
                lock.unlock();
                m_impl->retireOutput();
                return;
            }
            if (m_impl->m_closeComplete && m_impl->m_state == PlayerState::Error)
                m_impl->stateLocked(PlayerState::Stopped);
            if (!m_impl->m_calls && !m_impl->m_delivering && std::exchange(m_impl->m_deferredClose, false))
            {
                lock.unlock();
                m_impl->finishClose();
                return;
            }
            const ThreadId self{std::this_thread::get_id()};
            if (m_impl->m_closeOwner == self || worker)
                return;
            if (m_impl->m_closeComplete)
                return;
            const uint64_t targetCompleted{m_impl->m_closeCompletedEpoch + 1U};
            m_impl->m_closeDone.wait(lock, [this, targetCompleted] {
                return m_impl->m_closeCompletedEpoch >= targetCompleted;
            });
            return;
        }
        m_impl->stopDecodeLocked();
        m_impl->m_closeComplete = false;
        m_impl->m_closeOwner = worker ? ThreadId{} : std::this_thread::get_id();
        m_impl->publishChanges(lock);
    }
    const std::shared_ptr<Impl> impl{m_impl};
    if (detachPlayer)
        impl->retireOutput();
    // A callback can close itself or a different in-flight session. Waiting
    // on either here can deadlock the whole pool. Pin the implementation
    // until the independent runtime dispatcher has retired the strand.
    if (worker)
    {
        if (impl->m_services->m_closeDispatcher.post(impl.get(), [impl] { impl->finishClose(); }))
            return;
        // A rejected post cannot wait on the very Call/observer that asked
        // for close. Its last exit owns the fallback, outside the session lock.
        impl->finishOrDeferClose();
        return;
    }
    impl->finishClose();
}
catch (...) {}

void PlaybackSession::Impl::finishClose() noexcept
{
    try
    {
        {
            std::shared_ptr<IMediaSource> source{};
            std::shared_ptr<FFmpegFileSource> file{};
            AudioRouter* router{};
            AudioTrackId trackId{kInvalidAudioTrackId};
            {
                std::unique_lock lock{m_mutex};
                m_closeOwner = std::this_thread::get_id();
                // closeAsync already cancelled the source. Other close paths must
                // interrupt a blocked attachSink before waiting for its Call.
                source = m_source;
                const bool cancel{source && !m_asyncCloseRequested};
                lock.unlock();
                if (cancel)
                    source->cancel();
                lock.lock();
                m_idle.wait(lock, [this] { return !m_calls && !m_delivering; });
                m_clockEnabled = false;
                m_clocks.setPaused(true);
                file = m_fileSource;
                router = m_audioRouter;
                trackId = m_audioTrackId;
            }
            try { retireOutput(); } catch (...) {}
            if (source)
            {
                try
                {
                    if (file)
                        m_services->m_demuxGroup.removeSource(file);
                }
                catch (...) {}
                try { source->detachSink(); } catch (...) {}
            }
            const std::shared_ptr<DecodeStrand> strand{std::atomic_exchange(&m_strand, std::shared_ptr<DecodeStrand>{})};
            const std::shared_ptr<DecodeStrand> audioStrand{std::atomic_exchange(&m_audioStrand, std::shared_ptr<DecodeStrand>{})};
            try { if (strand) strand->close(); } catch (...) {}
            try { if (audioStrand) audioStrand->close(); } catch (...) {}
            try { if (router && trackId != kInvalidAudioTrackId) router->unregisterTrack(trackId); } catch (...) {}
            try { m_videoDecoder.close(); } catch (...) {}
            try { m_audioDecoder.close(); } catch (...) {}
            try { m_audioStretcher.reset(); } catch (...) {}
            GpuRetirement retire{m_services};
            try
            {
                std::lock_guard lock{m_mutex};
                releaseQueuedGpuFramesLocked(false, retire);
                updateHardwareLocked({});
                m_pendingSparseRestore = false;
                m_pendingVisibleRestore = false;
                m_restoreOnResume = false;
                m_reopenAfterYield = false;
                m_yieldTo.reset();
                m_checkFocus = false;
                m_legacyVideoSink = false;
                m_audioOutput = nullptr;
                m_audioRouter = nullptr;
                m_audioTrackId = kInvalidAudioTrackId;
                m_fileSource.reset();
                m_source.reset();
                m_retiredVideo.reset();
                m_frames.clear();
                m_pendingConversion.reset();
                m_lastPreroll.reset();
                m_pendingAudioFrame.reset();
                m_video.m_packets.clear();
                m_audio.m_packets.clear();
                m_audioHistory.clear();
                m_audioHistoryBytes = 0;
                m_backpressure = MediaType::Unknown;
                m_counters.audioState = AudioActivationState::Dormant;
                if (!std::exchange(m_rollingBack, false) && m_state != PlayerState::Idle)
                    stateLocked(PlayerState::Stopped);
            }
            catch (...) {}
        }
        deliverEvents(true);
    }
    catch (...)
    {
        // Notification allocation or a backend failure must not strand waiters.
    }
    std::shared_ptr<IPlayerObserver> detached{};
    try
    {
        std::lock_guard lock{m_mutex};
        detached = std::move(m_playerObserver);
        ++m_closeEpoch;
        m_closeOwner = {};
        m_closeComplete = true;
        ++m_closeCompletedEpoch;
    }
    catch (...)
    {
        // A failed native mutex cannot be used to publish session state.
    }
    m_closeDone.notify_all();
}

void PlaybackSession::notifyDeviceLost() noexcept
{
    if (!m_impl || !m_impl->m_services)
        return;
    try
    {
        m_impl->wakeVideo(true);
    }
    catch (...)
    {
    }
}

void PlaybackSession::setVisible(bool visible) noexcept
{
    try
    {
        Impl::GpuRetirement retire{m_impl->m_services};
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
            const double target{restore ? m_impl->presentationClockLocked() : kInvalidPts};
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
            m_impl->clearVideoQueuesLocked(retire);
            m_impl->m_lastVideoEndPts = kInvalidPts;
            m_impl->m_video.reset();
            m_impl->m_skipVideoUntilKey = false;
            m_impl->m_flushVideo = true;
            m_impl->m_waitingForKeyFrame = true;
            m_impl->m_landing = false;
            m_impl->m_reconfigureVideo = true;
            m_impl->resetTierLocked();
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
        m_impl->wakeVideo(true);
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
    const DecodePriority previous{m_impl->m_priority.exchange(priority, std::memory_order_acq_rel)};
    const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_impl->m_strand)};
    if (strand)
    {
        strand->setPriority(priority);
        if (priority == DecodePriority::High)
        {
            m_impl->m_checkFocus = true;
            m_impl->wakeVideo(true);
        }
    }
    if (previous == DecodePriority::High && priority != DecodePriority::High && m_impl->m_services)
        m_impl->notifyWaitingFocus();
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->updateUrgencyLocked();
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
        if (m_impl->m_closing || m_impl->m_tierPolicy == policy)
            return;
        const DecodeTier previous{m_impl->m_counters.decodeTier};
        m_impl->m_tierPolicy = policy;
        m_impl->resetTierLocked();
        const DecodeTier tier{m_impl->m_counters.decodeTier};
        if (tier == DecodeTier::Suspended || tier == DecodeTier::KeyFrameOnly)
            m_impl->m_pendingSparseRestore = false;
        if (tier != previous)
        {
            if (previous == DecodeTier::Suspended)
            {
                m_impl->m_checkFocus = true;
                m_impl->m_waitingForKeyFrame = true;
                m_impl->m_flushVideo = true;
            }
            // A manual key-only policy can read several GOPs ahead on muted VOD.
            // Refill skipped pictures once, at the running clock.
            if (previous == DecodeTier::KeyFrameOnly && tier != DecodeTier::Suspended
                && m_impl->m_fileSource && m_impl->m_seekable && !m_impl->m_audible && !m_impl->m_audioOutput
                && (active(m_impl->m_state) || m_impl->m_state == PlayerState::Opened)
                && m_impl->m_seekPendingEpoch == kInvalidEpoch && !m_impl->m_frames.empty() && m_impl->m_frames.back().ptsSec > m_impl->m_clocks.masterTimeSec() + kVideoDropLateThresholdSec)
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
        if (m_impl->m_closing || m_impl->m_hwPreference == preference)
            return;
        m_impl->m_hwPreference = preference;
        m_impl->m_hwTelemetry.requestedMode = preference;
        m_impl->m_reconfigureVideo = true;
        m_impl->m_flushVideo = true;
        m_impl->m_waitingForKeyFrame = true;
    }
    m_impl->wakeVideo(true);
}

void PlaybackSession::setAudioAudible(bool audible) noexcept
try
{
    Impl::Call call{m_impl};
    if (!call)
        return;
    std::unique_lock controlLock{m_impl->m_controlMutex};
    IAudioOutput* output{};
    AudioRouter* router{};
    AudioTrackId trackId{kInvalidAudioTrackId};
    StreamEpoch epoch{};
    std::shared_ptr<FFmpegFileSource> refill{};
    std::optional<double> restoreTarget{};
    double joinClock{kInvalidPts};
    bool replay{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_audioRequested = audible;
        if ((!m_impl->m_audioOutput && !m_impl->m_audioRouter) || m_impl->m_closing)
            return;
        if (!m_impl->m_info.hasAudio())
        {
            m_impl->m_audible = false;
            m_impl->updateAudioWatchLocked();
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
        m_impl->m_audio.reset();
        m_impl->m_audio.m_packets.clear();
        const bool parked{m_impl->fileParkedLocked()};
        replay = audible && m_impl->m_seekable && m_impl->m_state == PlayerState::EndOfFile;
        if (replay)
            restoreTarget = m_impl->m_info.startSec;
        else if (audible && active(m_impl->m_state) && m_impl->m_seekable)
        {
            const double clock{m_impl->m_clocks.masterTimeSec()};
            joinClock = clock;
            const bool joiningReplay{m_impl->m_replayEpoch == epoch && (m_impl->m_seekPendingEpoch == epoch
                || (m_impl->m_counters.presentedVideoFrames == m_impl->m_cycleStart.presentedVideoFrames
                    && m_impl->m_counters.decodedAudioFrames == m_impl->m_cycleStart.decodedAudioFrames))};
            if (!m_impl->joinAudioLocked(clock) && !joiningReplay && (parked || router))
                restoreTarget = clock;
        }
        ++m_impl->m_audioGeneration;
        m_impl->m_lastAudioSyncSec = kInvalidPts;
        m_impl->m_lastAudioClockSequence = 0;
        m_impl->m_audible = audible;
        m_impl->updateAudioWatchLocked();
        m_impl->m_clockEnabled = audible && m_impl->m_state == PlayerState::Playing;
        if (audible && !restoreTarget && isValidPts(joinClock))
            m_impl->m_clocks.m_audioClock.setPts(joinClock, epoch);
        m_impl->m_flushAudio = true;
        m_impl->m_reconfigureAudio = true;
        m_impl->m_pendingAudioFrame.reset();
        m_impl->m_pendingAudioOffset = 0;
        m_impl->m_audioBlockedAt.reset();
        m_impl->m_counters.audioState = audible ? AudioActivationState::WarmingUp : AudioActivationState::Draining;
        if (!audible)
            m_impl->m_clocks.resetForEpoch(epoch, m_impl->m_clocks.masterTimeSec(), m_impl->m_state != PlayerState::Playing);
        if (m_impl->m_backpressure == MediaType::Audio)
            m_impl->m_backpressure = MediaType::Unknown;
        m_impl->completeParkedSeekLocked();
        if (!restoreTarget && m_impl->updateFileDemandLocked())
            refill = m_impl->m_fileSource;
    }
    if (!audible)
    {
        if (output)
            m_impl->flushOutputCurrentEpoch();
        if (router && trackId != kInvalidAudioTrackId)
            router->unregisterTrack(trackId);
        std::lock_guard lock{m_impl->m_mutex};
        if (!m_impl->m_audible)
            m_impl->m_counters.audioState = AudioActivationState::Dormant;
    }
    if (restoreTarget && !m_impl->seek(*restoreTarget, SeekMode::Accurate, replay, true).ok())
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->updateFileDemandLocked())
            refill = m_impl->m_fileSource;
    }
    controlLock.unlock();
    m_impl->deliverEvents();
    if (refill)
        m_impl->m_services->m_demuxGroup.wake(refill);
    m_impl->wake(true);
}
catch (...) {}

AudioTrackId PlaybackSession::audioTrackId() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_audioTrackId;
}

Status PlaybackSession::switchStreamProfile(StreamProfile profile)
{
    Impl::GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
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
    StreamEpoch requested{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        requested = m_impl->m_epoch + 1U;
    }
    const Status status{source->switchProfile(profile, requested)};
    if (!status.ok())
        return status;
    IAudioOutput* output{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::Aborted, "Session closing");
        // A synchronous configuration callback may already have advanced it.
        if (m_impl->m_epoch < requested)
        {
            m_impl->advanceLocked(m_impl->m_clocks.masterTimeSec(), SeekMode::KeyFrame, false, retire);
            output = m_impl->m_audioOutput;
        }
        m_impl->m_sourceEpoch = requested;
    }
    if (output)
        m_impl->flushOutputCurrentEpoch();
    m_impl->wake(true);
    return status;
}

PolledVideoFrame PlaybackSession::pollDueFrame(double steadyNowSec)
{
    Impl::GpuRetirement retire{m_impl->m_services};
    PolledVideoFrame result{};
    bool wakeDecoder{false};
    AudioRouter* audioRouter{};
    AudioTrackId audioTrack{kInvalidAudioTrackId};
    uint64_t audioGeneration{};
    Impl::BudgetWake budget{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_services)
            budget = m_impl->updateBudgetsLocked();
        audioRouter = m_impl->m_audioRouter;
        audioTrack = m_impl->m_audioTrackId;
        audioGeneration = m_impl->m_audioGeneration;
    }
    budget.dispatch(*m_impl);
    if (audioRouter && audioTrack != kInvalidAudioTrackId && std::isfinite(steadyNowSec))
    {
        const AudioClockSnapshot snapshot{audioRouter->readTrackClockSnapshot(audioTrack)};
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (!m_impl->m_closing && m_impl->m_state == PlayerState::Playing && audioTrack == m_impl->m_audioTrackId
                && audioGeneration == m_impl->m_audioGeneration
                && snapshot.valid && isValidPts(snapshot.ptsSec) && snapshot.streamEpoch == m_impl->m_epoch
                && snapshot.sequence != m_impl->m_lastAudioClockSequence)
            {
                const double audioCurrent{m_impl->m_clocks.m_audioClock.getTimeSec(steadyNowSec)};
                const double measuredCurrent{isValidPts(audioCurrent) ? audioCurrent : m_impl->m_clocks.m_externalClock.getTimeSec(steadyNowSec)};
                const double current{isValidPts(measuredCurrent) ? measuredCurrent : snapshot.ptsSec};
                const double difference{snapshot.ptsSec - current};
                const double rateScale{std::max(kDefaultPlaybackRate, m_impl->m_playbackRate)};
                const double deadZone{kAudioSyncDeadZoneSec * rateScale};
                const double maxStep{kMaxAudioSyncStepSec * rateScale};
                double target{current};
                if (std::abs(difference) > deadZone)
                {
                    const double elapsed{isValidPts(m_impl->m_lastAudioSyncSec)
                            ? std::max(0.0, steadyNowSec - m_impl->m_lastAudioSyncSec)
                            : 0.0};
                    const double step{difference * std::min(1.0, elapsed / kAudioSyncWindowSec)};
                    target = current + std::clamp(step, -maxStep, maxStep);
                }
                m_impl->m_clocks.m_audioClock.setPts(target, snapshot.streamEpoch);
                m_impl->m_lastAudioSyncSec = steadyNowSec;
                m_impl->m_lastAudioClockSequence = snapshot.sequence;
            }
        }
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
        if (!validTime || m_impl->m_closing || !active(m_impl->m_state))
            return result;
        while (!m_impl->m_frames.empty() && !m_impl->m_frames.front().valid())
        {
            retire.take(m_impl->m_frames.front());
            m_impl->m_frames.pop_front();
            m_impl->updateUrgencyLocked();
            m_impl->m_landing = false;
            ++m_impl->m_counters.droppedVideoFrames;
            m_impl->wakeVideo();
        }
        m_impl->updateLagLocked(result.masterClockSec);
        if (m_impl->m_frames.empty() || m_impl->m_counters.decodeTier == DecodeTier::Suspended)
            return result;
        const double rateScale{std::max(kDefaultPlaybackRate, m_impl->m_playbackRate)};
        const double earlyToleranceSec{kPresentEarlyToleranceSec * m_impl->m_playbackRate};
        const double dropLateThresholdSec{kVideoDropLateThresholdSec * rateScale};
        if (!m_impl->m_landing)
        {
            if (m_impl->m_state == PlayerState::Paused || m_impl->m_frames.front().ptsSec > result.masterClockSec + earlyToleranceSec)
                return result;
            // Muted VOD has no audio deadline. Preserve individual PTSs
            // across a short poll stall, then catch up on successive pulls.
            // Live, audio-master and seriously late playback skip as usual.
            const bool bufferedPlayback{m_impl->m_fileSource && !m_impl->m_live && !m_impl->m_audible
                && result.masterClockSec - m_impl->m_frames.front().ptsSec <= dropLateThresholdSec};
            while (!bufferedPlayback && m_impl->m_frames.size() > 1)
            {
                const bool nextDue{m_impl->m_frames[1].ptsSec <= result.masterClockSec};
                const bool frontLate{result.masterClockSec - m_impl->m_frames.front().ptsSec > dropLateThresholdSec};
                if (!nextDue && !frontLate)
                    break;
                retire.take(m_impl->m_frames.front());
                m_impl->m_frames.pop_front();
                ++result.droppedInPoll;
            }
            const double late{result.masterClockSec - m_impl->m_frames.front().ptsSec};
            if (result.droppedInPoll && m_impl->m_fileSource && !m_impl->m_audible && !m_impl->m_live
                && late > kCorrectionLagSec && Clock::now() >= m_impl->m_nextCorrection
                && m_impl->m_cycleCorrectionSec < kCycleCorrectionLimitSec)
            {
                const double step{std::min(kMaxClockCorrectionSec, kCycleCorrectionLimitSec - m_impl->m_cycleCorrectionSec)};
                result.masterClockSec -= step;
                m_impl->m_clocks.m_externalClock.setPts(result.masterClockSec, m_impl->m_epoch);
                m_impl->m_nextCorrection = Clock::now() + kCorrectionInterval;
                m_impl->m_cycleCorrectionSec += step;
                m_impl->m_counters.clockCorrectionSec += step;
                ++m_impl->m_counters.clockCorrections;
            }
        }
        m_impl->m_counters.droppedVideoFrames += result.droppedInPoll;
        wakeDecoder = result.droppedInPoll > 0U;
        if (m_impl->m_landing || m_impl->m_frames.front().ptsSec <= result.masterClockSec + earlyToleranceSec)
        {
            result.frame = std::move(m_impl->m_frames.front());
            m_impl->m_frames.pop_front();
            m_impl->updateUrgencyLocked();
            m_impl->m_landing = false;
            if (m_impl->m_state == PlayerState::Paused)
                m_impl->releaseQueuedGpuFramesLocked(false, retire);
            result.result = FramePollResult::FrameReady;
            ++m_impl->m_counters.presentedVideoFrames;
            wakeDecoder = true;
        }
    }
    if (wakeDecoder)
        m_impl->wakeVideo();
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
    if (m_impl->m_visiblePlayingCounted)
        ++result.visibleSessions;
    // A retired decoder still reserves capacity until its strand closes the
    // codec. It is no longer an active hardware route for the UI.
    if (m_impl->m_visible && m_impl->m_counters.hardwareDecode && m_impl->m_hwSlotHeld)
        ++result.activeHwSessions;
    if (m_impl->m_counters.decodeTier == DecodeTier::DropNonRef || m_impl->m_counters.decodeTier == DecodeTier::KeyFrameOnly)
        ++result.degradedSessionCount;
    result.totalQueuedPacketBytes += m_impl->m_video.m_packets.stats().bytes + m_impl->m_audio.m_packets.stats().bytes;
}

PlaybackSessionStats PlaybackSession::stats() const
{
    std::lock_guard lock{m_impl->m_mutex};
    PlaybackSessionStats result{m_impl->m_counters};
    result.cycleDecodedVideoFrames = result.decodedVideoFrames - m_impl->m_cycleStart.decodedVideoFrames;
    result.cyclePresentedVideoFrames = result.presentedVideoFrames - m_impl->m_cycleStart.presentedVideoFrames;
    result.cycleDroppedVideoFrames = result.droppedVideoFrames - m_impl->m_cycleStart.droppedVideoFrames;
    result.cycleDecodedAudioFrames = result.decodedAudioFrames - m_impl->m_cycleStart.decodedAudioFrames;
    result.streamEpoch = m_impl->m_epoch;
    result.visible = m_impl->m_visible;
    result.hardwareDecode = result.hardwareDecode && m_impl->m_visible && !m_impl->m_closing;
    result.masterClockSec = m_impl->presentationClockLocked();
    result.playbackRate = m_impl->m_playbackRate;
    const base::PacketQueueStats video{m_impl->m_video.m_packets.stats()};
    const base::PacketQueueStats audio{m_impl->m_audio.m_packets.stats()};
    result.queuedPacketItems = video.items + audio.items;
    result.queuedPacketBytes = video.bytes + audio.bytes;
    result.queuedDurationUs = video.durationUs + audio.durationUs;
    result.droppedStalePackets += video.droppedStaleEpoch + audio.droppedStaleEpoch;
    result.droppedOverflowPackets += video.droppedOverflow + audio.droppedOverflow;
    return result;
}

HwDecodeTelemetry PlaybackSession::hwDecodeTelemetry() const
{
    std::lock_guard lock{m_impl->m_mutex};
    HwDecodeTelemetry result{m_impl->m_visible && !m_impl->m_closing ? m_impl->m_hwTelemetry : HwDecodeTelemetry{}};
    result.requestedMode = m_impl->m_hwPreference;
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

Status PlaybackSession::status() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_lastStatus;
}
} // namespace mymedia::engine
