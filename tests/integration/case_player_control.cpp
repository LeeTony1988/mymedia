#include <stdexcept>
#include <gtest/gtest.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <mymedia/audio_sdl/sdl_audio_output.h>

namespace
{
using namespace mymedia;
using mymedia::audio_sdl::SdlAudioOutput;
using namespace mymedia::engine;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr auto kTimeout{5s};
constexpr auto kStopLimit{1s};
constexpr auto kFreezeWindow{250ms};
constexpr auto kBriefPlayback{150ms};
constexpr auto kPreviewWindow{150ms};
constexpr auto kEofWindow{100ms};
constexpr auto kSdlFreezeWindow{120ms};
constexpr double kFrozenTolerance{0.005};
constexpr double kResumeTolerance{0.075};
constexpr double kSeekTolerance{0.10};
constexpr double kRestartTolerance{0.15};
constexpr double kStart{0.0};
constexpr double kShortDuration{1.0};
constexpr double kPrecisionTarget{1.6};
constexpr double kKeyFrame{1.0};
constexpr double kKeyFrameTolerance{0.25};
constexpr double kPreviewTarget{1.75};
constexpr double kEofTarget{0.4};
constexpr double kSingleTrackTarget{1.2};
constexpr double kBeforeStart{-5.0};
constexpr double kPastEnd{100.0};
constexpr double kLowTarget{0.2};
constexpr double kHighTarget{2.5};
constexpr double kPlayingTarget{1.8};
constexpr double kPausedTarget{1.4};
constexpr int kPlayingRequests{20};
constexpr int kPausedRequests{15};
constexpr std::size_t kQueryReaders{2};
constexpr int kReopenRounds{12};
constexpr auto kReopenPlayback{10ms};
constexpr double kResumeThenSeekTarget{0.65};
constexpr int kSeekPauseRounds{5};
constexpr int kOverwriteEnvironment{1};

struct Stamp
{
    double ptsSec{};
    StreamEpoch epoch{};
    bool paused{};
};

class MockVideoSink final : public IVideoSink
{
public:
    void reset()
    {
        std::lock_guard lock{m_mutex};
        m_frames.clear();
    }

    void onVideoFrame(VideoFrame frame) override
    {
        std::lock_guard lock{m_mutex};
        m_frames.push_back({frame.ptsSec, frame.epoch});
    }

    std::vector<Stamp> frames(StreamEpoch epoch) const
    {
        std::lock_guard lock{m_mutex};
        std::vector<Stamp> result{};
        for (const Stamp& frame : m_frames)
            if (frame.epoch == epoch)
                result.push_back(frame);
        return result;
    }

    bool ordered() const
    {
        std::lock_guard lock{m_mutex};
        return std::is_sorted(m_frames.begin(), m_frames.end(), [](const Stamp& a, const Stamp& b) {
            return a.epoch < b.epoch;
        });
    }

private:
    mutable std::mutex m_mutex{};
    std::vector<Stamp> m_frames{};
};

class MockObserver final : public IPlayerObserver
{
public:
    explicit MockObserver(const Player& player)
        : m_player{player}
    {
    }

    void onEvent(const PlayerEvent& event) noexcept override
    {
        // Both queries take player locks. Re-enter before acquiring any test lock.
        const PlayerState state{m_player.state()};
        const PlayerStats stats{m_player.stats()};
        std::lock_guard lock{m_mutex};
        m_events.push_back(event);
        m_lastState = state;
        m_lastEpoch = stats.epoch;
        m_changed.notify_all();
    }

    template <typename Predicate>
    std::optional<PlayerEvent> waitFor(Predicate matches, Clock::time_point deadline)
    {
        std::unique_lock lock{m_mutex};
        std::optional<PlayerEvent> result{};
        m_changed.wait_until(lock, deadline, [&] {
            for (const PlayerEvent& event : m_events)
            {
                if (event.type == PlayerEventType::Error)
                    return true;
                if (matches(event))
                {
                    result = event;
                    return true;
                }
            }
            return false;
        });
        return result;
    }

    std::vector<PlayerState> states() const
    {
        std::lock_guard lock{m_mutex};
        std::vector<PlayerState> result{};
        for (const PlayerEvent& event : m_events)
            if (event.type == PlayerEventType::StateChanged)
                result.push_back(event.state);
        return result;
    }

    std::vector<StreamEpoch> completed() const
    {
        std::lock_guard lock{m_mutex};
        std::vector<StreamEpoch> result{};
        for (const PlayerEvent& event : m_events)
            if (event.type == PlayerEventType::SeekCompleted)
                result.push_back(event.epoch);
        return result;
    }

    void clear()
    {
        std::lock_guard lock{m_mutex};
        m_events.clear();
    }

    void printTrace() const
    {
        std::lock_guard lock{m_mutex};
        std::cerr << "Observer trace (type, state, epoch, pts):";
        for (const PlayerEvent& event : m_events)
            std::cerr << " (" << static_cast<int>(event.type) << ", " << static_cast<int>(event.state) << ", " << event.epoch << ", " << event.positionSec << ")";
        std::cerr << " last readback state=" << static_cast<int>(m_lastState) << " epoch=" << m_lastEpoch << '\n';
    }

private:
    const Player& m_player;
    mutable std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::vector<PlayerEvent> m_events{};
    PlayerState m_lastState{PlayerState::Idle};
    StreamEpoch m_lastEpoch{kInvalidEpoch};
};

class MockAudioOutput final : public IAudioOutput
{
public:
    ~MockAudioOutput() override
    {
        close();
    }

    base::Status open(const AudioSpec&, ClockUpdateCallback update) override
    {
        std::lock_guard lock{m_mutex};
        m_update = std::move(update);
        m_epoch = kInitialEpoch;
        m_aborted = false;
        m_paused = true;
        m_eof = false;
        m_pending.clear();
        m_pushed.clear();
        m_updates.clear();
        m_flushes.clear();
        m_pauseCalls.clear();
        return base::Status::Ok();
    }

    void start() override
    {
        setPaused(false);
        m_device = std::thread{&MockAudioOutput::play, this};
    }

    void stop() override
    {
        setPaused(true);
    }

    void close() override
    {
        abort();
        if (m_device.joinable())
            m_device.join();
        m_update = {};
    }

    void setPaused(bool paused) override
    {
        std::lock_guard lock{m_mutex};
        m_paused = paused;
        if (paused)
            m_pauseCalls.push_back(m_epoch);
        m_changed.notify_all();
    }

    void setVolume(float) override {}
    void setMuted(bool) override {}

    bool paused() const
    {
        std::lock_guard lock{m_mutex};
        return m_paused;
    }

    void flush(StreamEpoch epoch) override
    {
        std::lock_guard lock{m_mutex};
        m_pending.clear();
        m_epoch = epoch;
        m_flushes.push_back(epoch);
        m_eof = false;
        m_changed.notify_all();
    }

    bool pushFrame(AudioFrame frame) override
    {
        if (!frame.valid())
            return false;
        std::unique_lock lock{m_mutex};
        m_changed.wait(lock, [&] {
            return m_aborted || m_eof || frame.epoch != m_epoch || m_pending.size() < kCapacity;
        });
        if (m_aborted || m_eof || frame.epoch != m_epoch)
            return false;
        m_pushed.push_back({frame.ptsSec, frame.epoch, m_paused});
        m_pending.push_back(std::move(frame));
        m_changed.notify_all();
        return true;
    }

    void setEof(StreamEpoch epoch) override
    {
        std::unique_lock lock{m_mutex};
        if (m_aborted || epoch != m_epoch)
            return;
        m_eof = true;
        m_changed.notify_all();
        m_changed.wait(lock, [&] { return m_aborted || epoch != m_epoch || m_pending.empty(); });
    }

    void abort() override
    {
        std::lock_guard lock{m_mutex};
        m_aborted = true;
        m_changed.notify_all();
    }

    void checkPrefill(StreamEpoch epoch, double target)
    {
        std::unique_lock lock{m_mutex};
        const auto inEpoch{[epoch](const Stamp& frame) { return frame.epoch == epoch; }};
        ASSERT_TRUE(m_changed.wait_for(lock, kTimeout, [&] {
            return m_aborted || std::any_of(m_pushed.begin(), m_pushed.end(), inEpoch);
        }));
        ASSERT_FALSE(m_aborted);
        EXPECT_TRUE(m_paused);
        EXPECT_EQ(std::count(m_flushes.begin(), m_flushes.end(), epoch), 1);
        EXPECT_NE(std::find(m_pauseCalls.begin(), m_pauseCalls.end(), epoch), m_pauseCalls.end());
        const auto first{std::find_if(m_pushed.begin(), m_pushed.end(), inEpoch)};
        ASSERT_NE(first, m_pushed.end());
        EXPECT_TRUE(first->paused);
        EXPECT_NEAR(first->ptsSec, target, kSeekTolerance);
        EXPECT_TRUE(std::none_of(m_updates.begin(), m_updates.end(), inEpoch));
    }

    std::vector<Stamp> updates() const
    {
        std::lock_guard lock{m_mutex};
        return m_updates;
    }

private:
    // Keep the front slot until playback finishes so EOF also waits for in-flight PCM.
    void play()
    {
        std::unique_lock lock{m_mutex};
        Clock::time_point deadline{};
        StreamEpoch playing{kInvalidEpoch};
        while (!m_aborted)
        {
            if (m_paused || m_pending.empty())
                playing = kInvalidEpoch;
            m_changed.wait(lock, [&] { return m_aborted || (!m_paused && !m_pending.empty()); });
            if (m_aborted)
                break;
            const StreamEpoch epoch{m_epoch};
            // Accumulate sample durations, not scheduler delays between callbacks.
            if (playing != epoch)
            {
                deadline = Clock::now();
                playing = epoch;
            }
            const double pts{m_pending.front().ptsSec};
            const double duration{static_cast<double>(m_pending.front().sampleCount) / m_pending.front().spec.sampleRate};
            deadline += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>{duration});
            if (m_changed.wait_until(lock, deadline, [&] {
                    return m_aborted || m_paused || m_epoch != epoch;
                }))
                continue;
            const double end{pts + duration};
            m_updates.push_back({end, epoch});
            lock.unlock();
            m_update(end, epoch);
            lock.lock();
            if (m_epoch == epoch)
                m_pending.pop_front();
            m_changed.notify_all();
        }
    }

    static constexpr std::size_t kCapacity{8};
    mutable std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::thread m_device{};
    ClockUpdateCallback m_update{};
    StreamEpoch m_epoch{kInvalidEpoch};
    bool m_aborted{true};
    bool m_paused{true};
    bool m_eof{false};
    std::deque<AudioFrame> m_pending{};
    std::vector<Stamp> m_pushed{}, m_updates{};
    std::vector<StreamEpoch> m_flushes{}, m_pauseCalls{};
};

class PlayerControlTest : public testing::Test
{
protected:
    static inline fs::path m_directory{};
    static inline std::string m_seekClip{}, m_shortClip{}, m_videoOnly{}, m_audioOnly{};

    static void SetUpTestSuite()
    {
        m_directory = fs::path{MYMEDIA_TEST_TEMP_DIR} / ("player-control-" + std::to_string(Clock::now().time_since_epoch().count()));
        ASSERT_TRUE(fs::create_directory(m_directory));
        m_seekClip = (m_directory / "seek.mp4").string();
        m_shortClip = (m_directory / "short.mp4").string();
        m_videoOnly = (m_directory / "video.mp4").string();
        m_audioOnly = (m_directory / "audio.mp4").string();

        const std::string video{" -map 0:v -c:v libx264 -g 24 -sc_threshold 0 "};
        const std::string audio{" -map 1:a -c:a aac "};
        std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE
                            "\" -nostdin -v error "
                            "-f lavfi -i testsrc2=size=128x96:rate=24:duration=3 "
                            "-f lavfi -i sine=frequency=440:sample_rate=48000:duration=3"
            + video + audio + "-t 3 \"" + m_seekClip + "\""
            + video + audio + "-t 1 \"" + m_shortClip + "\""
            + video + "-an -t 2 \"" + m_videoOnly + "\""
            + audio + "-vn -t 2 \"" + m_audioOnly + "\""};
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        ASSERT_EQ(std::system(command.c_str()), EXIT_SUCCESS);
    }

    static void TearDownTestSuite()
    {
        if (m_seekClip.empty())
            return;
        for (const std::string& clip : {m_seekClip, m_shortClip, m_videoOnly, m_audioOnly})
            fs::remove(clip);
        EXPECT_TRUE(fs::remove(m_directory));
    }

    void TearDown() override
    {
        if (HasFailure())
        {
            m_observer->printTrace();
            std::cerr << "Player epoch=" << m_player.stats().epoch << " status=" << m_player.status().message << '\n';
        }
        m_player.stop();
        if (m_usingSdl)
        {
            SDL_Quit();
            EXPECT_EQ(SDL_WasInit(SDL_INIT_AUDIO), 0u);
        }
    }

    void play(const std::string& clip)
    {
        m_observer->clear();
        m_video.reset();
        IAudioOutput* audio{&m_audio};
        if (m_usingSdl)
            audio = &m_sdl;
        const base::Status opened{m_player.open(clip, clip == m_audioOnly ? nullptr : &m_video, clip == m_videoOnly ? nullptr : audio, m_observer)};
        ASSERT_TRUE(opened.ok()) << opened.message;
        ASSERT_TRUE(m_player.start().ok());
        ASSERT_EQ(m_player.state(), PlayerState::Playing);
        ASSERT_EQ(m_player.stats().epoch, kInitialEpoch);
    }

    void waitForEof()
    {
        const StreamEpoch epoch{m_player.stats().epoch};
        ASSERT_TRUE(m_observer->waitFor([epoch](const PlayerEvent& event) {
            return event.type == PlayerEventType::StateChanged && event.state == PlayerState::EndOfFile && event.epoch == epoch;
        },
            Clock::now() + kTimeout))
            << m_player.status().message;
        EXPECT_TRUE(m_player.isFinished());
        EXPECT_EQ(m_player.state(), PlayerState::EndOfFile);
        EXPECT_TRUE(m_player.status().ok()) << m_player.status().message;
    }

    void checkLanding(StreamEpoch previous, PlayerState expected, double target, double tolerance = kSeekTolerance, Clock::time_point deadline = Clock::now() + kTimeout)
    {
        const std::optional<PlayerEvent> completed{m_observer->waitFor([&](const PlayerEvent& event) {
            return event.type == PlayerEventType::SeekCompleted && event.epoch > previous && std::abs(event.positionSec - target) <= tolerance;
        },
            deadline)};
        ASSERT_TRUE(completed) << "Expected target " << target << " after epoch " << previous << " " << m_player.status().message;
        EXPECT_EQ(completed->state, expected);
        EXPECT_EQ(m_player.state(), expected);
        EXPECT_FALSE(m_player.isFinished());
        EXPECT_EQ(m_player.stats().epoch, completed->epoch);
        EXPECT_TRUE(m_player.status().ok()) << m_player.status().message;
        if (m_player.mediaInfo().hasVideo())
        {
            const std::vector<Stamp> frames{m_video.frames(completed->epoch)};
            ASSERT_FALSE(frames.empty());
            EXPECT_NEAR(frames.front().ptsSec, target, tolerance);
            EXPECT_DOUBLE_EQ(frames.front().ptsSec, completed->positionSec);
            if (expected == PlayerState::Paused)
                EXPECT_EQ(frames.size(), 1u);
        }
    }

    void seekPaused(double target)
    {
        const StreamEpoch previous{m_player.stats().epoch};
        ASSERT_TRUE(m_player.seek(target, SeekMode::Accurate).ok());
        checkLanding(previous, PlayerState::Paused, target);
    }

    void replay()
    {
        ASSERT_EQ(m_player.state(), PlayerState::EndOfFile);
        const StreamEpoch previous{m_player.stats().epoch};
        ASSERT_TRUE(m_player.resume().ok());
        ASSERT_NO_FATAL_FAILURE(checkLanding(previous, PlayerState::Playing, kStart, kRestartTolerance));
        const StreamEpoch epoch{m_player.stats().epoch};
        ASSERT_NO_FATAL_FAILURE(waitForEof());
        if (!m_player.mediaInfo().hasVideo())
        {
            const std::vector<Stamp> updates{m_audio.updates()};
            const auto first{std::find_if(updates.begin(), updates.end(), [epoch](const Stamp& update) { return update.epoch == epoch; })};
            ASSERT_NE(first, updates.end());
            EXPECT_NEAR(first->ptsSec, kStart, kRestartTolerance);
        }
    }

    void burst(int count, double target, PlayerState state)
    {
        const Clock::time_point deadline{Clock::now() + kTimeout};
        StreamEpoch previous{m_player.stats().epoch};
        for (int index{}; index < count; ++index)
        {
            const double position{index == count - 1 ? target : (index % 2 == 0 ? kLowTarget : kHighTarget)};
            ASSERT_TRUE(m_player.seek(position, SeekMode::Accurate).ok());
            if (index != count - 1)
            {
                const StreamEpoch current{m_player.stats().epoch};
                EXPECT_GE(current, previous);
                previous = current;
            }
        }
        ASSERT_NO_FATAL_FAILURE(checkLanding(previous, state, target, kSeekTolerance, deadline));
        EXPECT_LT(Clock::now(), deadline);
        const StreamEpoch settled{m_player.stats().epoch};
        std::this_thread::sleep_for(kPreviewWindow);
        EXPECT_EQ(m_player.stats().epoch, settled);
        EXPECT_EQ(m_player.state(), state);
        EXPECT_TRUE(m_player.status().ok()) << m_player.status().message;
        const std::vector<StreamEpoch> completed{m_observer->completed()};
        ASSERT_FALSE(completed.empty());
        EXPECT_EQ(completed.back(), settled);
        EXPECT_EQ(std::adjacent_find(completed.begin(), completed.end(), std::greater_equal<StreamEpoch>{}), completed.end());
        EXPECT_TRUE(m_video.ordered());
        if (state == PlayerState::Paused)
            EXPECT_EQ(m_video.frames(settled).size(), 1u);
    }

    void invalidControls(PlayerState state)
    {
        ASSERT_EQ(m_player.state(), state);
        EXPECT_EQ(m_player.pause().code, base::ErrorCode::InvalidArgument);
        EXPECT_EQ(m_player.resume().code, base::ErrorCode::InvalidArgument);
        EXPECT_EQ(m_player.seek(kStart).code, base::ErrorCode::InvalidArgument);
        EXPECT_EQ(m_player.state(), state);
    }

    void fastStop()
    {
        const Clock::time_point start{Clock::now()};
        m_player.stop();
        EXPECT_LT(Clock::now() - start, kStopLimit);
        EXPECT_EQ(m_player.state(), PlayerState::Stopped);
        EXPECT_TRUE(m_player.status().ok()) << m_player.status().message;
        const std::vector<PlayerState> states{m_observer->states()};
        ASSERT_FALSE(states.empty());
        EXPECT_EQ(states.back(), PlayerState::Stopped);
        EXPECT_EQ(std::count(states.begin(), states.end(), PlayerState::Stopped), 1);
    }

    MockAudioOutput m_audio{};
    MockVideoSink m_video{};
    SdlAudioOutput m_sdl{};
    bool m_usingSdl{false};
    Player m_player{};
    std::shared_ptr<MockObserver> m_observer{std::make_shared<MockObserver>(m_player)};
};

TEST_F(PlayerControlTest, WorkerObserverCanStopOrDestroyPlayerAndReleaseAudio)
{
    struct EndObserver final : IPlayerObserver
    {
        void onEvent(const PlayerEvent& event) noexcept override
        {
            if (event.type != PlayerEventType::StateChanged || event.state != PlayerState::EndOfFile)
                return;
            const std::function<void()> callback{std::move(m_onEnd)};
            callback();
        }

        std::function<void()> m_onEnd{};
    };
    for (bool destroy : {false, true})
    {
        auto observer{std::make_shared<EndObserver>()};
        const std::weak_ptr<EndObserver> lifetime{observer};
        std::promise<std::thread::id> completed{};
        std::future<std::thread::id> done{completed.get_future()};
        auto output{std::make_unique<MockAudioOutput>()};
        auto player{std::make_unique<Player>()};
        observer->m_onEnd = [&] {
            if (destroy)
                player.reset();
            else
                player->stop();
            EXPECT_FALSE(lifetime.expired());
            output.reset();
            completed.set_value(std::this_thread::get_id());
        };
        ASSERT_TRUE(player->open(m_audioOnly, nullptr, output.get(), std::move(observer)).ok());
        ASSERT_TRUE(player->start().ok());
        ASSERT_EQ(done.wait_for(kTimeout), std::future_status::ready);
        EXPECT_NE(done.get(), std::this_thread::get_id());
        EXPECT_FALSE(output);
        if (player)
        {
            player->stop();
            EXPECT_EQ(player->state(), PlayerState::Stopped);
        }
    }
}

TEST_F(PlayerControlTest, ThrowingVideoSinkStopsPumpAndAllowsReopen)
{
    struct ThrowingSink final : IVideoSink
    {
        void onVideoFrame(VideoFrame) override
        {
            m_called.set_value();
            throw std::runtime_error{"Video sink rejected frame"};
        }
        std::promise<void> m_called{};
    } sink{};
    Player player{};
    ASSERT_TRUE(player.open(m_videoOnly, &sink, nullptr).ok());
    ASSERT_TRUE(player.start().ok());
    ASSERT_EQ(sink.m_called.get_future().wait_for(kTimeout), std::future_status::ready);
    const Clock::time_point deadline{Clock::now() + kTimeout};
    while (player.state() != PlayerState::Stopped && Clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(player.state(), PlayerState::Stopped);
    player.stop();
    ASSERT_TRUE(player.open(m_videoOnly, &m_video, nullptr).ok());
    player.stop();
}

TEST_F(PlayerControlTest, SeekCommitWaitsForInFlightDeliveryAndFencesLaterFrames)
{
    struct BlockingSink final : IVideoSink
    {
        void onVideoFrame(VideoFrame frame) override
        {
            if (m_first.exchange(false))
            {
                m_entered.set_value();
                m_resume.get_future().wait_for(kTimeout);
            }
            if (frame.epoch < m_floor.load())
                ++m_stale;
            if (frame.epoch > kInitialEpoch && !m_landed.exchange(true))
                m_landing.set_value(frame.epoch);
        }
        std::atomic<bool> m_first{true};
        std::atomic<bool> m_landed{};
        std::atomic<StreamEpoch> m_floor{kInitialEpoch};
        std::atomic<unsigned> m_stale{};
        std::promise<void> m_entered{}, m_resume{};
        std::promise<StreamEpoch> m_landing{};
    } sink{};
    Player player{};
    ASSERT_TRUE(player.open(m_videoOnly, &sink, nullptr).ok());
    ASSERT_TRUE(player.start().ok());
    ASSERT_EQ(sink.m_entered.get_future().wait_for(kTimeout), std::future_status::ready);
    auto seek{std::async(std::launch::async, [&] {
        const base::Status status{player.seek(kSingleTrackTarget)};
        sink.m_floor = player.stats().epoch;
        return status;
    })};
    const Clock::time_point deadline{Clock::now() + kStopLimit};
    while (player.stats().epoch == kInitialEpoch && Clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_GT(player.stats().epoch, kInitialEpoch);
    EXPECT_EQ(seek.wait_for(0ms), std::future_status::timeout);
    sink.m_resume.set_value();
    ASSERT_TRUE(seek.get().ok());
    std::future<StreamEpoch> landing{sink.m_landing.get_future()};
    ASSERT_EQ(landing.wait_for(kTimeout), std::future_status::ready);
    EXPECT_EQ(landing.get(), sink.m_floor.load());
    player.stop();
    EXPECT_EQ(sink.m_stale.load(), 0U);
}

TEST_F(PlayerControlTest, PumpCallbackStopsAndReleasesAudio)
{
    struct StoppingSink final : IVideoSink
    {
        void onVideoFrame(VideoFrame) override
        {
            ++m_calls;
            m_player.stop();
            m_output.reset();
            m_returned.set_value();
        }
        std::promise<void> m_returned{};
        std::atomic<unsigned> m_calls{};
        std::unique_ptr<MockAudioOutput> m_output{std::make_unique<MockAudioOutput>()};
        Player m_player{};
    } sink{};
    ASSERT_TRUE(sink.m_player.open(m_seekClip, &sink, sink.m_output.get()).ok());
    ASSERT_TRUE(sink.m_player.start().ok());
    ASSERT_EQ(sink.m_returned.get_future().wait_for(kTimeout), std::future_status::ready);
    sink.m_player.stop();
    EXPECT_EQ(sink.m_calls.load(), 1U);
    EXPECT_EQ(sink.m_player.state(), PlayerState::Stopped);
}

TEST_F(PlayerControlTest, FailedOpenReleasesSharedObserverAndBorrowedOutput)
{
    auto observer{std::make_shared<MockObserver>(m_player)};
    const std::weak_ptr<MockObserver> lifetime{observer};
    auto output{std::make_unique<MockAudioOutput>()};
    EXPECT_FALSE(m_player.open(m_seekClip, nullptr, output.get(), std::move(observer)).ok());
    EXPECT_TRUE(lifetime.expired());
    output.reset();
    EXPECT_EQ(m_player.state(), PlayerState::Error);
    m_player.stop();
    EXPECT_EQ(m_player.state(), PlayerState::Stopped);
}

TEST_F(PlayerControlTest, PauseAndResumeFreezeClockAndPreservePlaybackWithoutJump)
{
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    std::this_thread::sleep_for(kFreezeWindow);
    ASSERT_TRUE(m_player.pause().ok());
    ASSERT_EQ(m_player.state(), PlayerState::Paused);
    EXPECT_TRUE(m_audio.paused());
    const std::vector<PlayerState> expected{PlayerState::Opened, PlayerState::Playing, PlayerState::Paused};
    EXPECT_EQ(m_observer->states(), expected);

    const PlayerStats frozen{m_player.stats()};
    const std::size_t presented{m_video.frames(frozen.epoch).size()};
    const std::size_t updates{m_audio.updates().size()};
    EXPECT_GT(presented, 0u);
    EXPECT_GT(updates, 0u);
    std::this_thread::sleep_for(kFreezeWindow);
    EXPECT_NEAR(m_player.stats().masterClockSec, frozen.masterClockSec, kFrozenTolerance);
    EXPECT_EQ(m_video.frames(frozen.epoch).size(), presented);
    EXPECT_EQ(m_player.stats().presentedVideoFrames, frozen.presentedVideoFrames);
    EXPECT_EQ(m_audio.updates().size(), updates);
    ASSERT_TRUE(m_player.pause().ok());
    EXPECT_EQ(m_observer->states(), expected);

    ASSERT_TRUE(m_player.resume().ok());
    EXPECT_EQ(m_player.state(), PlayerState::Playing);
    EXPECT_FALSE(m_audio.paused());
    EXPECT_NEAR(m_player.stats().masterClockSec, frozen.masterClockSec, kResumeTolerance);
    std::this_thread::sleep_for(kBriefPlayback);
    EXPECT_GT(m_player.stats().masterClockSec, frozen.masterClockSec);
    EXPECT_GT(m_video.frames(frozen.epoch).size(), presented);
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    EXPECT_EQ(m_player.stats().epoch, frozen.epoch);
}

TEST_F(PlayerControlTest, AccurateSeekVsKeyFrameSeekPrecision)
{
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    ASSERT_TRUE(m_player.seek(kPrecisionTarget, SeekMode::Accurate).ok());
    ASSERT_NO_FATAL_FAILURE(checkLanding(kInitialEpoch, PlayerState::Playing, kPrecisionTarget));
    const StreamEpoch accurate{m_player.stats().epoch};
    ASSERT_TRUE(m_player.seek(kPrecisionTarget, SeekMode::KeyFrame).ok());
    ASSERT_NO_FATAL_FAILURE(checkLanding(accurate, PlayerState::Playing, kKeyFrame, kKeyFrameTolerance));
}

TEST_F(PlayerControlTest, PausedStateSeekRendersPreviewFrameAndPrefillsAudioSilently)
{
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    std::this_thread::sleep_for(kBriefPlayback);
    ASSERT_TRUE(m_player.pause().ok());
    std::this_thread::sleep_for(kPreviewWindow);
    ASSERT_NO_FATAL_FAILURE(seekPaused(kPreviewTarget));
    const StreamEpoch epoch{m_player.stats().epoch};
    ASSERT_NO_FATAL_FAILURE(m_audio.checkPrefill(epoch, kPreviewTarget));
    const std::size_t updates{m_audio.updates().size()};
    std::this_thread::sleep_for(kPreviewWindow);
    EXPECT_EQ(m_video.frames(epoch).size(), 1u);
    EXPECT_EQ(m_audio.updates().size(), updates);
    ASSERT_TRUE(m_player.resume().ok());
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    EXPECT_GT(m_video.frames(epoch).size(), 1u);
    EXPECT_GT(m_audio.updates().size(), updates);
}

TEST_F(PlayerControlTest, RapidConsecutiveSeeksLatestWinsCoalescingStress)
{
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    ASSERT_NO_FATAL_FAILURE(burst(kPlayingRequests, kPlayingTarget, PlayerState::Playing));
    ASSERT_TRUE(m_player.pause().ok());
    ASSERT_NO_FATAL_FAILURE(burst(kPausedRequests, kPausedTarget, PlayerState::Paused));
}

TEST_F(PlayerControlTest, EofKeepAliveSupportsSeekBackAndResumeReplay)
{
    ASSERT_NO_FATAL_FAILURE(play(m_shortClip));
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    std::this_thread::sleep_for(kEofWindow);
    ASSERT_EQ(m_player.state(), PlayerState::EndOfFile);
    ASSERT_TRUE(m_player.isFinished());
    ASSERT_NO_FATAL_FAILURE(seekPaused(kEofTarget));
    ASSERT_TRUE(m_player.resume().ok());
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    ASSERT_NO_FATAL_FAILURE(replay());
    const std::vector<PlayerState> expected{
        PlayerState::Opened, PlayerState::Playing, PlayerState::EndOfFile, PlayerState::Paused, PlayerState::Playing, PlayerState::EndOfFile, PlayerState::Playing, PlayerState::EndOfFile};
    EXPECT_EQ(m_observer->states(), expected);
}

TEST_F(PlayerControlTest, OutOfRangeSeekClampsAndNearEndNeverBlackScreens)
{
    ASSERT_NO_FATAL_FAILURE(play(m_shortClip));
    ASSERT_TRUE(m_player.seek(kBeforeStart, SeekMode::Accurate).ok());
    ASSERT_NO_FATAL_FAILURE(checkLanding(kInitialEpoch, PlayerState::Playing, kStart, kRestartTolerance));
    ASSERT_TRUE(m_player.pause().ok());
    const StreamEpoch previous{m_player.stats().epoch};
    ASSERT_TRUE(m_player.seek(kPastEnd, SeekMode::Accurate).ok());
    ASSERT_NO_FATAL_FAILURE(checkLanding(previous, PlayerState::Paused, kShortDuration));
}

TEST_F(PlayerControlTest, VideoOnlyAndAudioOnlyPauseSeekAndEofReplay)
{
    for (const std::string& clip : {m_videoOnly, m_audioOnly})
    {
        SCOPED_TRACE(clip);
        ASSERT_NO_FATAL_FAILURE(play(clip));
        EXPECT_EQ(m_player.mediaInfo().hasVideo(), clip == m_videoOnly);
        EXPECT_EQ(m_player.mediaInfo().hasAudio(), clip == m_audioOnly);
        std::this_thread::sleep_for(kBriefPlayback);
        ASSERT_TRUE(m_player.pause().ok());
        ASSERT_EQ(m_player.state(), PlayerState::Paused);
        const double frozen{m_player.stats().masterClockSec};
        EXPECT_GT(frozen, kStart);
        std::this_thread::sleep_for(kPreviewWindow);
        EXPECT_NEAR(m_player.stats().masterClockSec, frozen, kFrozenTolerance);
        ASSERT_NO_FATAL_FAILURE(seekPaused(kSingleTrackTarget));
        if (clip == m_audioOnly)
        {
            ASSERT_NO_FATAL_FAILURE(m_audio.checkPrefill(m_player.stats().epoch, kSingleTrackTarget));
            EXPECT_EQ(m_player.stats().presentedVideoFrames, 0u);
            EXPECT_TRUE(m_video.frames(kInitialEpoch).empty());
        }
        ASSERT_TRUE(m_player.resume().ok());
        ASSERT_NO_FATAL_FAILURE(waitForEof());
        ASSERT_NO_FATAL_FAILURE(replay());
        m_player.stop();
    }
}

TEST_F(PlayerControlTest, InvalidStateControlCallsLockFreeObserverAndFastStop)
{
    ASSERT_NO_FATAL_FAILURE(invalidControls(PlayerState::Idle));
    ASSERT_TRUE(m_player.open(m_seekClip, &m_video, &m_audio, m_observer).ok());
    ASSERT_NO_FATAL_FAILURE(invalidControls(PlayerState::Opened));
    ASSERT_TRUE(m_player.start().ok());
    EXPECT_EQ(m_player.seek(kInvalidPts).code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(m_player.seek(std::numeric_limits<double>::infinity()).code, base::ErrorCode::InvalidArgument);
    ASSERT_TRUE(m_player.pause().ok());
    ASSERT_NO_FATAL_FAILURE(fastStop());
    ASSERT_NO_FATAL_FAILURE(invalidControls(PlayerState::Stopped));
    ASSERT_FALSE(m_player.open(m_seekClip + ".missing", &m_video, &m_audio, m_observer).ok());
    ASSERT_NO_FATAL_FAILURE(invalidControls(PlayerState::Error));
    m_player.stop();

    ASSERT_NO_FATAL_FAILURE(play(m_shortClip));
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    ASSERT_NO_FATAL_FAILURE(fastStop());

    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    for (int index{}; index < kPlayingRequests; ++index)
        ASSERT_TRUE(m_player.seek(index % 2 == 0 ? kLowTarget : kHighTarget).ok());
    ASSERT_NO_FATAL_FAILURE(fastStop());
}

TEST_F(PlayerControlTest, EndToEndRealSdlAudioOutputPauseSeekAndReplay)
{
    SDL_SetMainReady();
    ASSERT_EQ(SDL_setenv("SDL_AUDIODRIVER", "dummy", kOverwriteEnvironment), 0);
    m_usingSdl = true;
    ASSERT_EQ(SDL_Init(SDL_INIT_AUDIO), 0) << SDL_GetError();
    ASSERT_STREQ(SDL_GetCurrentAudioDriver(), "dummy");
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    std::this_thread::sleep_for(kBriefPlayback);
    ASSERT_TRUE(m_player.pause().ok());
    ASSERT_EQ(m_player.state(), PlayerState::Paused);
    const uint64_t frozen{m_sdl.playedBytes()};
    ASSERT_GT(frozen, 0u);
    std::this_thread::sleep_for(kSdlFreezeWindow);
    EXPECT_EQ(m_sdl.playedBytes(), frozen);
    ASSERT_NO_FATAL_FAILURE(seekPaused(kPlayingTarget));
    std::this_thread::sleep_for(kSdlFreezeWindow);
    EXPECT_EQ(m_sdl.playedBytes(), frozen);
    EXPECT_EQ(m_video.frames(m_player.stats().epoch).size(), 1u);
    ASSERT_TRUE(m_player.resume().ok());
    ASSERT_NO_FATAL_FAILURE(waitForEof());
    const uint64_t beforeReplay{m_sdl.playedBytes()};
    EXPECT_GT(beforeReplay, frozen);
    ASSERT_NO_FATAL_FAILURE(replay());
    EXPECT_GT(m_sdl.playedBytes(), beforeReplay);
    ASSERT_NO_FATAL_FAILURE(fastStop());
}

TEST_F(PlayerControlTest, ConcurrentQueriesDuringRepeatedOpenStartStopRemainSafe)
{
    std::atomic<bool> done{false};
    std::array<std::thread, kQueryReaders> readers{};
    for (std::thread& reader : readers)
    {
        reader = std::thread{[&] {
            bool sawBothTracks{false};
            while (!done.load())
            {
                m_player.state();
                m_player.isFinished();
                m_player.stats();
                const MediaInfo info{m_player.mediaInfo()};
                m_player.status();
                // Only fields from the same snapshot must agree across control calls.
                const bool video{!info.video.codec.empty()};
                const bool audio{!info.audio.codec.empty()};
                ASSERT_EQ(info.hasVideo(), video);
                ASSERT_EQ(info.hasAudio(), audio);
                sawBothTracks |= video && audio;
            }
            EXPECT_TRUE(sawBothTracks);
        }};
    }

    const std::string missingFile{(m_directory / "missing.mp4").string()};
    for (int round{}; round < kReopenRounds; ++round)
    {
        SCOPED_TRACE(round);
        for (const std::string& clip : {m_shortClip, m_videoOnly, m_audioOnly})
        {
            SCOPED_TRACE(clip);
            play(clip);
            if (clip == m_shortClip)
                std::this_thread::sleep_for(kReopenPlayback);
            m_player.stop();
            EXPECT_EQ(m_player.state(), PlayerState::Stopped);
            EXPECT_TRUE(m_player.status().ok()) << m_player.status().message;
        }
        EXPECT_FALSE(m_player.open(missingFile, &m_video, &m_audio).ok());
        EXPECT_EQ(m_player.state(), PlayerState::Error);
        m_player.stop();
    }
    done.store(true);
    for (std::thread& reader : readers)
        reader.join();
    EXPECT_EQ(m_player.state(), PlayerState::Stopped);
    EXPECT_TRUE(m_player.isFinished());
}

TEST_F(PlayerControlTest, MediaInfoSnapshotRemainsIndependentAfterStopAndReopen)
{
    static_assert(std::is_same_v<decltype(m_player.mediaInfo()), engine::MediaInfo>);
    ASSERT_TRUE(m_player.open(m_seekClip, &m_video, &m_audio).ok());
    const engine::MediaInfo snapshot{m_player.mediaInfo()};
    ASSERT_TRUE(snapshot.hasVideo());
    const int width{snapshot.video.width};
    const std::string codec{snapshot.video.codec};
    ASSERT_GT(width, 0);
    ASSERT_FALSE(codec.empty());

    m_player.stop();
    ASSERT_TRUE(m_player.open(m_audioOnly, nullptr, &m_audio).ok());
    EXPECT_FALSE(m_player.mediaInfo().hasVideo());
    EXPECT_TRUE(m_player.mediaInfo().hasAudio());
    EXPECT_TRUE(snapshot.hasVideo());
    EXPECT_EQ(snapshot.video.width, width);
    EXPECT_EQ(snapshot.video.codec, codec);
}

TEST_F(PlayerControlTest, EofAsyncSeekAndResumeCombinationsHonorTargetAndPlayIntent)
{
    ASSERT_NO_FATAL_FAILURE(play(m_shortClip));
    ASSERT_NO_FATAL_FAILURE(waitForEof());

    const StreamEpoch initial{m_player.stats().epoch};
    const base::Status seekFirst{m_player.seek(kEofTarget, SeekMode::Accurate)};
    const base::Status resumeSecond{m_player.resume()};
    ASSERT_TRUE(seekFirst.ok()) << seekFirst.message;
    ASSERT_TRUE(resumeSecond.ok()) << resumeSecond.message;
    ASSERT_NO_FATAL_FAILURE(checkLanding(initial, PlayerState::Playing, kEofTarget));
    ASSERT_NO_FATAL_FAILURE(waitForEof());

    const StreamEpoch previous{m_player.stats().epoch};
    const base::Status resumeFirst{m_player.resume()};
    const base::Status seekSecond{m_player.seek(kResumeThenSeekTarget, SeekMode::Accurate)};
    ASSERT_TRUE(resumeFirst.ok()) << resumeFirst.message;
    ASSERT_TRUE(seekSecond.ok()) << seekSecond.message;
    ASSERT_NO_FATAL_FAILURE(checkLanding(previous, PlayerState::Playing, kResumeThenSeekTarget));
    ASSERT_NO_FATAL_FAILURE(waitForEof());
}

TEST_F(PlayerControlTest, PauseDuringActiveSeekPreservesPreviewAndOrderedStateEvents)
{
    ASSERT_NO_FATAL_FAILURE(play(m_seekClip));
    for (int round{}; round < kSeekPauseRounds; ++round)
    {
        SCOPED_TRACE(round);
        if (round != 0)
            ASSERT_TRUE(m_player.resume().ok());
        ASSERT_EQ(m_player.state(), PlayerState::Playing);
        const StreamEpoch previous{m_player.stats().epoch};
        const base::Status seek{m_player.seek(kPlayingTarget, SeekMode::Accurate)};
        const base::Status pause{m_player.pause()};
        ASSERT_TRUE(seek.ok()) << seek.message;
        ASSERT_TRUE(pause.ok()) << pause.message;
        ASSERT_NO_FATAL_FAILURE(checkLanding(previous, PlayerState::Paused, kPlayingTarget));
        const std::vector<PlayerState> states{m_observer->states()};
        ASSERT_FALSE(states.empty());
        EXPECT_EQ(states.back(), PlayerState::Paused);
        EXPECT_EQ(states.back(), m_player.state());
    }
}
} // namespace
