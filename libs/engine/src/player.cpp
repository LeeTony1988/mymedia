#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/player.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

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

struct Player::Impl final : IPlayerObserver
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

    void onEvent(const PlayerEvent& event) noexcept override
    {
        bool defer{false};
        {
            std::lock_guard lock{m_pumpMutex};
            if (event.type == PlayerEventType::StateChanged)
                m_playing = event.state == PlayerState::Playing;
            // The pull API reports a seek when its frame is available. A push
            // client must already have received that frame when notified.
            if (event.type == PlayerEventType::SeekCompleted && m_videoSink && m_deliveredEpoch != event.epoch)
            {
                m_pendingSeek = event;
                defer = true;
            }
        }
        m_pumpChanged.notify_one();
        if (!defer && m_observer)
            m_observer->onEvent(event);
    }

    void pump()
    {
        for (;;)
        {
            {
                std::unique_lock lock{m_pumpMutex};
                if (!m_playing && !m_pendingSeek)
                    m_pumpChanged.wait(lock, [this] { return m_stopping || m_playing || m_pendingSeek; });
                else
                    m_pumpChanged.wait_for(lock, kPumpInterval, [this] { return m_stopping || m_pendingSeek; });
                if (m_stopping)
                    return;
            }
            const double now{std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count()};
            PolledVideoFrame polled{m_session->pollDueFrame(now)};
            if (polled.result != FramePollResult::FrameReady)
            {
                const StreamEpoch current{m_session->stats().streamEpoch};
                std::lock_guard lock{m_pumpMutex};
                if (m_pendingSeek && m_pendingSeek->epoch != current)
                    m_pendingSeek.reset();
                continue;
            }

            const StreamEpoch epoch{polled.frame.epoch};
            if (epoch != m_session->stats().streamEpoch)
                continue;
            m_videoSink->onVideoFrame(std::move(polled.frame));
            std::optional<PlayerEvent> completed{};
            {
                std::lock_guard lock{m_pumpMutex};
                m_deliveredEpoch = epoch;
                if (m_pendingSeek && m_pendingSeek->epoch == epoch)
                    completed = std::exchange(m_pendingSeek, std::nullopt);
            }
            if (completed && m_observer && m_session->stats().streamEpoch == epoch)
            {
                completed->state = m_session->state();
                m_observer->onEvent(*completed);
            }
        }
    }

    void stopPump()
    {
        {
            std::lock_guard lock{m_pumpMutex};
            m_stopping = true;
        }
        m_pumpChanged.notify_one();
        if (m_pump.joinable())
            m_pump.join();
    }

    void startPump()
    {
        if (!m_videoSink || m_pump.joinable())
            return;
        {
            std::lock_guard lock{m_pumpMutex};
            m_stopping = false;
        }
        m_pump = std::thread{&Impl::pump, this};
    }

    std::shared_ptr<EngineRuntime> m_runtime{};
    std::shared_ptr<PlaybackSession> m_session{};
    IVideoSink* m_videoSink{};
    IPlayerObserver* m_observer{};
    std::mutex m_pumpMutex{};
    std::condition_variable m_pumpChanged{};
    std::thread m_pump{};
    std::optional<PlayerEvent> m_pendingSeek{};
    StreamEpoch m_deliveredEpoch{kInvalidEpoch};
    bool m_playing{false};
    bool m_stopping{false};
};

Player::Player()
    : m_impl{std::make_unique<Impl>()}
{
}

Player::Player(std::shared_ptr<EngineRuntime> runtime)
    : m_impl{std::make_unique<Impl>(std::move(runtime))}
{
}

Player::~Player()
{
    stop();
}

base::Status Player::open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    stop();
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    m_impl->m_videoSink = videoSink;
    m_impl->m_observer = observer;
    m_impl->m_deliveredEpoch = kInvalidEpoch;
    m_impl->m_pendingSeek.reset();
    const base::Status status{m_impl->m_session->openForPlayer(url, videoSink != nullptr, audioOutput, m_impl.get())};
    if (status.ok() && !m_impl->m_session->mediaInfo().hasVideo())
        m_impl->m_videoSink = nullptr;
    return status;
}

base::Status Player::start()
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    const base::Status status{m_impl->m_session->start()};
    if (status.ok())
        m_impl->startPump();
    return status;
}

base::Status Player::pause()
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return m_impl->m_session->pause();
}

base::Status Player::resume()
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return m_impl->m_session->resume();
}

base::Status Player::seek(double targetSec, SeekMode mode)
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return m_impl->m_session->seek(targetSec, mode);
}

void Player::stop()
{
    m_impl->stopPump();
    if (m_impl->m_session)
        m_impl->m_session->close();
    m_impl->m_observer = nullptr;
    m_impl->m_videoSink = nullptr;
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
    return {stats.decodedVideoFrames, stats.presentedVideoFrames, stats.droppedVideoFrames, stats.decodedAudioFrames, stats.masterClockSec, stats.streamEpoch};
}

base::Status Player::status() const
{
    if (!m_impl->m_session)
        return base::Status::Error(base::ErrorCode::InternalError, "Playback session unavailable");
    return m_impl->m_session->status();
}
} // namespace mymedia::engine
