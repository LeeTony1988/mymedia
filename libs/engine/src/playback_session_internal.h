#ifndef MYMEDIA_ENGINE_PLAYBACK_SESSION_INTERNAL_H
#define MYMEDIA_ENGINE_PLAYBACK_SESSION_INTERNAL_H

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

#include "session_video.h"
#include "session_audio.h"

namespace mymedia::engine
{
using Clock = std::chrono::steady_clock;
extern thread_local std::size_t t_sessionCalls;
inline bool active(PlayerState state)
{
    return state == PlayerState::Playing || state == PlayerState::Paused;
}

struct PlaybackSession::Impl final : IMediaPacketSink, std::enable_shared_from_this<Impl>
{
    explicit Impl(std::shared_ptr<EngineRuntimeInternal> runtime)
        : m_services{std::move(runtime)}
    {
        if (m_services)
        {
            m_video.m_hwPreference = m_services->m_config.hwDecodePreference;
            m_video.m_hwTelemetry.requestedMode = m_video.m_hwPreference;
            ++m_services->m_activeSessions;
        }
    }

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

    struct BudgetWake
    {
        std::shared_ptr<FFmpegFileSource> m_file{};
        bool m_videoReady{};

        void dispatch(Impl& session) const
        {
            if (m_file)
                session.m_services->m_demuxGroup.wake(m_file);
            if (m_videoReady)
                session.m_video.wakeVideo();
        }
    };

    void stopDecodeLocked() noexcept;
    void wake(bool control = false);
    Status rollbackOpen(Status status, StreamEpoch epoch);
    bool countVisibilityLocked() noexcept;
    std::size_t visibleRoutes() const noexcept;
    int codecThreads() const noexcept;
    void stateLocked(PlayerState state);
    void completeSeekLocked(double pts);
    void publishChanges(std::unique_lock<std::mutex>& lock);
    void deliverEvents(bool final = false);
    Status fail(Status status, StreamEpoch epoch);
    void resetTracksLocked(GpuRetirement& retire);
    StreamEpoch advanceLocked(double target, SeekMode mode, bool seek, GpuRetirement& retire);
    Status openDecoders(const MediaInfo& info, bool audio, bool yieldHardware = false);
    bool currentLocked(StreamEpoch epoch) const;
    void finishIfDrained(StreamEpoch epoch);
    void prepareVisibleRestoreLocked(double target, GpuRetirement& retire);
    void dispatchVisibleRestore();
    void restoreSparsePlayback();
    void resumeAfterFailedRestoreLocked(StreamEpoch sourceEpoch);
    Status seek(double target, SeekMode mode, bool replay, bool silent = false, StreamEpoch restoreEpoch = kInvalidEpoch);
    void finishOrDeferClose() noexcept;
    bool hasConsumerLocked() const;
    bool fileParkedLocked() const;
    void completeParkedSeekLocked();
    bool updateFileDemandLocked();
    bool onPacket(MediaPacket packet) noexcept override;
    void onConfigTransition(const MediaInfo& info, uint64_t configEpoch) noexcept override;
    void onEndOfStream(StreamEpoch epoch) noexcept override;
    void onSourceError(const Status& status, StreamEpoch epoch) noexcept override;
    base::PacketQueueLimits queueLimitsLocked() const noexcept;
    void refreshBudget();
    BudgetWake updateBudgetsLocked();
    void onDiscontinuity() noexcept override;
    template <typename Decoder, typename Frame>
    Status decodeStep(StreamEpoch epoch, Track& track, Decoder& decoder, Frame& frame);
    void finishClose() noexcept;

    std::shared_ptr<EngineRuntimeInternal> m_services;
    std::shared_ptr<IMediaSource> m_source{};
    std::shared_ptr<FFmpegFileSource> m_fileSource{};
    std::atomic<bool> m_closing{false};
    uint64_t m_closeEpoch{};
    uint64_t m_closeCompletedEpoch{};
    SyncClockSet m_clocks{};
    double m_playbackRate{kDefaultPlaybackRate};
    mutable std::mutex m_mutex{};
    mutable std::recursive_mutex m_controlMutex{};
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
    bool m_live{false};
    bool m_seekable{false};
    bool m_visible{true};
    bool m_configReceived{};
    bool m_counted{true};
    bool m_eof{false};
    bool m_pendingRateSeek{false};
    MediaType m_backpressure{MediaType::Unknown};
    bool m_visiblePlayingCounted{};
    bool m_budgetBroadcastPending{};
    bool m_pendingSparseRestore{};
    bool m_pendingVisibleRestore{};
    bool m_restoreOnResume{};
    std::size_t m_budgetRoutes{};
    MemoryPressureLevel m_budgetPressure{MemoryPressureLevel::None};
    PlaybackSessionStats m_cycleStart{};
    StreamEpoch m_replayEpoch{kInvalidEpoch};
    bool m_closeComplete{false};
    bool m_asyncCloseRequested{};
    bool m_deferredClose{};
    ThreadId m_closeOwner{};
    std::condition_variable m_closeDone{};

    SessionVideo m_video{*this};
    SessionAudio m_audio{*this};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYBACK_SESSION_INTERNAL_H
