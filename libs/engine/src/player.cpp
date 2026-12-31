#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include "engine_runtime_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::milliseconds kPumpInterval{5};
constexpr std::size_t kSinglePlayerHardwareWorkers{1};
constexpr std::size_t kSinglePlayerSoftwareWorkers{2};

EngineRuntimeConfig playerConfig()
{
    EngineRuntimeConfig config{};
    config.hwDecodeWorkers = kSinglePlayerHardwareWorkers;
    config.swDecodeWorkers = kSinglePlayerSoftwareWorkers;
    return config;
}
} // namespace

struct Player::Impl final : IPlayerObserver, std::enable_shared_from_this<Player::Impl>
{
    Impl()
    {
        m_runtime = std::make_shared<EngineRuntime>(playerConfig());
        if (m_runtime)
            m_session = m_runtime->createSession();
    }

    explicit Impl(std::shared_ptr<EngineRuntime> runtime)
        : m_runtime{std::move(runtime)}
    {
        if (m_runtime)
            m_session = m_runtime->createSession();
    }

    // Serialize external calls, including reentrant stop, independently of the
    // pump condition. Never wait for the pump or the session under this gate.
    void onEvent(const PlayerEvent& event) noexcept override
    {
        // stop() can disconnect the observer recursively during onEvent().
        std::shared_ptr<IPlayerObserver> observer{};
        std::lock_guard callbackLock{m_callbacks};
        bool defer{};
        {
            std::lock_guard lock{m_pumpMutex};
            if (event.type == PlayerEventType::StateChanged)
            {
                m_playing = event.state == PlayerState::Playing;
                if (event.state == PlayerState::Error || event.state == PlayerState::EndOfFile
                    || event.state == PlayerState::Stopped)
                    m_pendingSeek.reset();
            }
            if (!m_stopping && event.type == PlayerEventType::SeekCompleted && m_videoSink
                && m_deliveredEpoch != event.epoch)
            {
                m_pendingSeek = event;
                defer = true;
            }
        }
        m_pumpChanged.notify_one();
        if (!defer)
        {
            observer = m_observer;
            if (observer)
                observer->onEvent(event);
        }
    }

    void pump(uint64_t generation)
    {
        const auto stopped{[this, generation] { return m_stopping || generation != m_generation; }};
        for (;;)
        {
            {
                std::unique_lock lock{m_pumpMutex};
                if (!m_playing && !m_pendingSeek)
                    m_pumpChanged.wait(lock, [&] { return stopped() || m_playing || m_pendingSeek; });
                else
                    m_pumpChanged.wait_for(lock, kPumpInterval, stopped);
                if (stopped())
                    return;
            }
            const double now{std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count()};
            PolledVideoFrame polled{m_session->pollDueFrame(now)};
            const StreamEpoch current{m_session->stats().streamEpoch};
            std::shared_ptr<IPlayerObserver> observer{};
            std::lock_guard callbackLock{m_callbacks};
            {
                std::lock_guard lock{m_pumpMutex};
                if (stopped())
                    return;
                if (m_pendingSeek && m_pendingSeek->epoch < std::max(current, m_minPublishEpoch))
                    m_pendingSeek.reset();
            }
            const StreamEpoch epoch{polled.frame.epoch};
            if (polled.result != FramePollResult::FrameReady || epoch != current
                || epoch < m_minPublishEpoch || !m_videoSink)
                continue;
            m_videoSink->onVideoFrame(std::move(polled.frame));
            std::optional<PlayerEvent> completed{};
            {
                std::lock_guard lock{m_pumpMutex};
                if (stopped())
                    return;
                m_deliveredEpoch = epoch;
                if (m_pendingSeek && m_pendingSeek->epoch == epoch)
                    completed = std::exchange(m_pendingSeek, std::nullopt);
            }
            if (completed && m_observer && m_session->stats().streamEpoch == epoch)
            {
                completed->state = m_session->state();
                observer = m_observer;
                observer->onEvent(*completed);
            }
        }
    }

    void disconnect()
    {
        std::shared_ptr<IPlayerObserver> detached{};
        std::lock_guard callbackLock{m_callbacks};
        m_videoSink = nullptr;
        detached = std::move(m_observer);
    }

    void stop()
    {
        std::thread pumpThread{};
        bool callback{EngineRuntimeInternal::inCallback()};
        {
            std::lock_guard lock{m_pumpMutex};
            callback = callback || m_pumpId == std::this_thread::get_id();
            m_stopping = true;
            m_playing = false;
            m_pendingSeek.reset();
            ++m_generation;
            pumpThread = std::move(m_pump);
        }
        m_pumpChanged.notify_all();
        if (pumpThread.joinable())
        {
            if (callback)
                pumpThread.detach();
            else
                pumpThread.join();
        }
        if (callback)
            disconnect();
        if (m_session)
            m_session->closeImpl(callback);
        disconnect();
    }

    void startPump()
    {
        std::lock_guard callbackLock{m_callbacks};
        std::lock_guard lock{m_pumpMutex};
        if (!m_videoSink || m_stopping || m_pump.joinable())
            return;
        m_pump = std::thread{[self = shared_from_this(), generation = m_generation] {
            try
            {
                self->pump(generation);
            }
            catch (...)
            {
                std::fputs("Video sink failed, stopping playback\n", stderr);
                // stop() recognizes the pump thread and disconnects borrowed outputs.
                self->stop();
            }
            std::lock_guard guard{self->m_pumpMutex};
            if (self->m_pumpId == std::this_thread::get_id())
                self->m_pumpId = {};
        }};
        m_pumpId = m_pump.get_id();
    }

    std::recursive_mutex m_callbacks{};
    uint64_t m_generation{};
    std::thread::id m_pumpId{};
    std::shared_ptr<EngineRuntime> m_runtime{};
    std::shared_ptr<PlaybackSession> m_session{};
    IVideoSink* m_videoSink{};
    std::shared_ptr<IPlayerObserver> m_observer{};
    std::mutex m_pumpMutex{};
    std::condition_variable m_pumpChanged{};
    std::thread m_pump{};
    std::optional<PlayerEvent> m_pendingSeek{};
    StreamEpoch m_deliveredEpoch{kInvalidEpoch};
    StreamEpoch m_minPublishEpoch{kInvalidEpoch};
    bool m_playing{false};
    bool m_stopping{false};
};

Player::Player()
    : m_impl{std::make_shared<Impl>()}
{
}

Player::Player(std::shared_ptr<EngineRuntime> runtime)
    : m_impl{std::make_shared<Impl>(std::move(runtime))}
{
}

Player::~Player()
{
    stop();
}

base::Status Player::open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput,
                          std::shared_ptr<IPlayerObserver> observer)
{
    const std::shared_ptr<Impl> impl{m_impl};
    impl->stop();
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    {
        std::lock_guard callbackLock{impl->m_callbacks};
        std::lock_guard lock{impl->m_pumpMutex};
        impl->m_videoSink = videoSink;
        impl->m_observer = std::move(observer);
        impl->m_deliveredEpoch = kInvalidEpoch;
        impl->m_minPublishEpoch = kInvalidEpoch;
        impl->m_stopping = false;
    }
    const base::Status status{impl->m_session->openForPlayer(url, videoSink != nullptr, audioOutput, impl)};
    if (!status.ok())
        impl->disconnect(); // openForPlayer rolls back the session before returning.
    else if (!impl->m_session->mediaInfo().hasVideo())
    {
        std::lock_guard callbackLock{impl->m_callbacks};
        impl->m_videoSink = nullptr;
    }
    return status;
}

base::Status Player::start()
{
    const std::shared_ptr<Impl> impl{m_impl};
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    const base::Status status{impl->m_session->start()};
    if (status.ok())
        impl->startPump();
    return status;
}

base::Status Player::pause()
{
    const std::shared_ptr<Impl> impl{m_impl};
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return impl->m_session->pause();
}

base::Status Player::resume()
{
    const std::shared_ptr<Impl> impl{m_impl};
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return impl->m_session->resume();
}

base::Status Player::setPlaybackRate(double rate)
{
    const std::shared_ptr<Impl> impl{m_impl};
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return impl->m_session->setPlaybackRate(rate);
}

double Player::playbackRate() const noexcept
{
    return m_impl->m_session ? m_impl->m_session->playbackRate() : kDefaultPlaybackRate;
}

base::Status Player::seek(double targetSec, SeekMode mode)
{
    const std::shared_ptr<Impl> impl{m_impl};
    if (!impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    uint64_t generation{};
    {
        std::lock_guard lock{impl->m_pumpMutex};
        generation = impl->m_generation;
    }
    // Wait for the session without holding either gate. Commit the floor
    // beside sink delivery, including seeks made recursively by the sink.
    const base::Status status{impl->m_session->seek(targetSec, mode)};
    if (status.ok())
    {
        const StreamEpoch committed{impl->m_session->stats().streamEpoch};
        std::lock_guard callbackLock{impl->m_callbacks};
        std::lock_guard lock{impl->m_pumpMutex};
        if (generation == impl->m_generation)
        {
            impl->m_minPublishEpoch = std::max(impl->m_minPublishEpoch, committed);
            if (impl->m_pendingSeek && impl->m_pendingSeek->epoch < impl->m_minPublishEpoch)
                impl->m_pendingSeek.reset();
        }
    }
    return status;
}

void Player::stop()
{
    const std::shared_ptr<Impl> impl{m_impl};
    impl->stop();
}

PlayerState Player::state() const
{
    if (!m_impl->m_session)
        return PlayerState::Error;
    return m_impl->m_session->state();
}

bool Player::isFinished() const
{
    if (!m_impl->m_session)
        return true;
    return m_impl->m_session->isFinished();
}

MediaInfo Player::mediaInfo() const
{
    if (!m_impl->m_session)
        return {};
    return m_impl->m_session->mediaInfo();
}

PlayerStats Player::stats() const
{
    if (!m_impl->m_session)
        return {};
    const PlaybackSessionStats stats{m_impl->m_session->stats()};
    return {stats.decodedVideoFrames, stats.presentedVideoFrames, stats.droppedVideoFrames, stats.decodedAudioFrames,
            stats.masterClockSec, stats.streamEpoch, stats.playbackRate};
}

base::Status Player::status() const
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return m_impl->m_session->status();
}
} // namespace mymedia::engine
