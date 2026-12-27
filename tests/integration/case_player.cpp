#include <gtest/gtest.h>
#include <mymedia/engine/player.h>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
using namespace mymedia;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr std::chrono::seconds kStateTimeout{5};
constexpr std::chrono::milliseconds kStatePollInterval{5};

class PlayerTest : public testing::Test
{
protected:
    static inline fs::path m_directory{};
    static inline std::string m_clip{}, m_videoOnly{}, m_audioOnly{};

    static void SetUpTestSuite()
    {
        m_directory = fs::path{MYMEDIA_TEST_TEMP_DIR} / ("player-" + std::to_string(Clock::now().time_since_epoch().count()));
        ASSERT_TRUE(fs::create_directory(m_directory));
        m_clip = (m_directory / "clip.mp4").string();
        m_videoOnly = (m_directory / "video.mp4").string();
        m_audioOnly = (m_directory / "audio.mp4").string();
        std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE
                            "\" -nostdin -v error -f lavfi -i testsrc2=size=128x96:rate=24:duration=1 -f lavfi -i sine=frequency=440:sample_rate=44100:duration=1 "
                            "-map 0:v -map 1:a -c:v libx264 -pix_fmt yuv422p -bf 2 -c:a aac \""
            + m_clip +
            "\" "
            "-map 0:v -an -c:v mpeg4 -t 0.5 \""
            + m_videoOnly +
            "\" "
            "-map 1:a -vn -c:a aac -t 0.5 \""
            + m_audioOnly + "\""};
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        ASSERT_EQ(std::system(command.c_str()), 0);
    }

    static void TearDownTestSuite()
    {
        if (!m_clip.empty())
            fs::remove(m_clip);
        if (!m_videoOnly.empty())
            fs::remove(m_videoOnly);
        if (!m_audioOnly.empty())
            fs::remove(m_audioOnly);
        if (!m_clip.empty())
            fs::remove(m_directory);
    }
};

struct VideoSink final : engine::IVideoSink
{
    std::vector<double> m_pts{};

    void onVideoFrame(engine::VideoFrame frame) override
    {
        m_pts.push_back(frame.ptsSec);
    }
};

struct AudioOutput final : engine::IAudioOutput
{
    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    bool m_block{false}, m_aborted{false}, m_entered{false}, m_drained{false}, m_closed{false}, m_rejectFrames{false};
    base::ErrorCode m_openCode{base::ErrorCode::Ok};
    ClockUpdateCallback m_update{};
    Clock::time_point m_startTime{};

    base::Status open(const engine::AudioSpec&, ClockUpdateCallback callback) override
    {
        if (m_openCode != base::ErrorCode::Ok)
            return base::Status::Error(m_openCode, "Audio output open rejected");
        m_update = std::move(callback);
        return base::Status::Ok();
    }

    void start() override
    {
        m_startTime = Clock::now();
    }

    void stop() override {}

    void setPaused(bool) override {}
    void setVolume(float) override {}
    void setMuted(bool) override {}

    void flush(engine::StreamEpoch) override {}

    void close() override
    {
        m_closed = true;
        m_update = {};
    }

    void setEof(engine::StreamEpoch) override
    {
        m_drained = true;
    }

    void abort() override
    {
        std::lock_guard lock{m_mutex};
        m_aborted = true;
        m_changed.notify_all();
    }

    bool pushFrame(engine::AudioFrame frame) override
    {
        std::unique_lock lock{m_mutex};
        m_entered = true;
        m_changed.notify_all();
        if (m_rejectFrames)
            return false;
        if (m_block)
            m_changed.wait(lock, [this] { return m_aborted; });
        else
            m_changed.wait_until(lock, m_startTime + std::chrono::duration<double>(frame.ptsSec), [this] { return m_aborted; });
        if (m_aborted)
            return false;
        m_update(frame.ptsSec, frame.epoch);
        return true;
    }
};

testing::AssertionResult waitForState(const engine::Player& player, engine::PlayerState expected)
{
    const Clock::time_point deadline{Clock::now() + kStateTimeout};
    engine::PlayerState current{player.state()};
    while (current != expected && current != engine::PlayerState::EndOfFile
        && current != engine::PlayerState::Error && current != engine::PlayerState::Stopped
        && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(kStatePollInterval);
        current = player.state();
    }
    if (current == expected)
        return testing::AssertionSuccess();
    const base::Status status{player.status()};
    return testing::AssertionFailure() << "Expected state " << static_cast<int>(expected)
                                       << ", observed " << static_cast<int>(current)
                                       << ", status " << static_cast<int>(status.code) << " " << status.message;
}

TEST_F(PlayerTest, PlayerPacesFramesAndDrainsBothStreams)
{
    AudioOutput audio{};
    VideoSink video{};
    engine::Player player{};
    ASSERT_TRUE(player.open(m_clip, &video, &audio).ok());
    ASSERT_TRUE(player.start().ok());
    const engine::PlayerStats initial{player.stats()};
    ASSERT_TRUE(waitForState(player, engine::PlayerState::EndOfFile));
    const engine::PlayerStats stats{player.stats()};
    player.stop();
    ASSERT_TRUE(player.status().ok()) << player.status().message;
    EXPECT_TRUE(audio.m_drained && audio.m_closed);
    EXPECT_GE(Clock::now() - audio.m_startTime, 850ms);
    EXPECT_GT(stats.masterClockSec, initial.masterClockSec + 0.8);
    EXPECT_EQ(stats.decodedVideoFrames, 24u);
    EXPECT_GT(stats.decodedAudioFrames, 40u);
    EXPECT_EQ(stats.presentedVideoFrames, video.m_pts.size());
    EXPECT_EQ(stats.presentedVideoFrames + stats.droppedVideoFrames, 24u);
    ASSERT_GT(video.m_pts.size(), 12u);
    EXPECT_GT(video.m_pts.back(), 0.9);
}

TEST_F(PlayerTest, StopInterruptsBlockedOutputAndAllowsVideoOnlyReplay)
{
    AudioOutput audio{};
    audio.m_block = true;
    VideoSink video{};
    engine::Player player{};
    ASSERT_TRUE(player.open(m_clip, &video, &audio).ok());
    ASSERT_TRUE(player.start().ok());
    {
        std::unique_lock lock{audio.m_mutex};
        ASSERT_TRUE(audio.m_changed.wait_for(lock, 3s, [&] { return audio.m_entered; }));
    }
    const Clock::time_point before{Clock::now()};
    player.stop();
    EXPECT_LT(Clock::now() - before, 1s);
    EXPECT_TRUE(audio.m_aborted && audio.m_closed);
    EXPECT_FALSE(audio.m_drained);
    EXPECT_TRUE(player.status().ok());
    video.m_pts.clear();
    ASSERT_TRUE(player.open(m_videoOnly, &video, nullptr).ok());
    ASSERT_FALSE(player.mediaInfo().hasAudio());
    const Clock::time_point started{Clock::now()};
    ASSERT_TRUE(player.start().ok());
    ASSERT_TRUE(waitForState(player, engine::PlayerState::EndOfFile));
    player.stop();
    EXPECT_GE(Clock::now() - started, 400ms);
    ASSERT_FALSE(video.m_pts.empty());
    EXPECT_GT(video.m_pts.back(), 0.4);
    EXPECT_TRUE(player.status().ok());
}

TEST_F(PlayerTest, RejectsMissingFilesAndOutputs)
{
    engine::Player player{};
    EXPECT_EQ(player.open(m_clip + ".missing", nullptr, nullptr).code, base::ErrorCode::OpenFailed);
    EXPECT_EQ(player.open(m_clip, nullptr, nullptr).code, base::ErrorCode::InvalidArgument);
    EXPECT_FALSE(player.start().ok());
    player.stop();
    player.stop();
}

TEST_F(PlayerTest, PlaysAudioOnlyClipAndDrainsAudioOutput)
{
    AudioOutput audio{};
    engine::Player player{};
    const base::Status openStatus{player.open(m_audioOnly, nullptr, &audio)};
    ASSERT_TRUE(openStatus.ok()) << openStatus.message;
    EXPECT_TRUE(player.mediaInfo().hasAudio());
    EXPECT_FALSE(player.mediaInfo().hasVideo());
    ASSERT_TRUE(player.start().ok());
    ASSERT_TRUE(waitForState(player, engine::PlayerState::EndOfFile));
    const engine::PlayerStats stats{player.stats()};
    player.stop();
    EXPECT_TRUE(player.status().ok()) << player.status().message;
    EXPECT_GT(stats.decodedAudioFrames, 0u);
    EXPECT_EQ(stats.decodedVideoFrames, 0u);
    EXPECT_EQ(stats.presentedVideoFrames, 0u);
    EXPECT_TRUE(audio.m_drained);
    EXPECT_TRUE(audio.m_closed);
}

TEST_F(PlayerTest, PropagatesAudioOutputOpenFailure)
{
    AudioOutput audio{};
    audio.m_openCode = base::ErrorCode::OpenFailed;
    VideoSink video{};
    engine::Player player{};
    const base::Status openStatus{player.open(m_clip, &video, &audio)};
    EXPECT_FALSE(openStatus.ok());
    EXPECT_EQ(openStatus.code, base::ErrorCode::OpenFailed) << openStatus.message;
    const base::Status startStatus{player.start()};
    EXPECT_EQ(startStatus.code, base::ErrorCode::InvalidArgument) << startStatus.message;
    player.stop();
    player.stop();
}

TEST_F(PlayerTest, AbortsWhenAudioOutputRejectsFrame)
{
    AudioOutput audio{};
    audio.m_rejectFrames = true;
    engine::Player player{};
    ASSERT_TRUE(player.open(m_audioOnly, nullptr, &audio).ok());
    ASSERT_TRUE(player.start().ok());
    ASSERT_TRUE(waitForState(player, engine::PlayerState::Error));
    EXPECT_TRUE(player.isFinished());
    const base::Status status{player.status()};
    player.stop();
    EXPECT_EQ(status.code, base::ErrorCode::Aborted) << status.message;
    EXPECT_TRUE(audio.m_aborted);
    EXPECT_TRUE(audio.m_closed);
    EXPECT_FALSE(audio.m_drained);
}

TEST_F(PlayerTest, EnforcesStartStateMachineAndIdempotentStop)
{
    engine::Player idlePlayer{};
    const base::Status idleStart{idlePlayer.start()};
    EXPECT_EQ(idleStart.code, base::ErrorCode::InvalidArgument) << idleStart.message;
    idlePlayer.stop();
    idlePlayer.stop();

    AudioOutput audio{};
    audio.m_block = true;
    engine::Player player{};
    ASSERT_TRUE(player.open(m_audioOnly, nullptr, &audio).ok());
    ASSERT_TRUE(player.start().ok());
    const base::Status repeatedStart{player.start()};
    EXPECT_EQ(repeatedStart.code, base::ErrorCode::InvalidArgument) << repeatedStart.message;
    const Clock::time_point before{Clock::now()};
    player.stop();
    EXPECT_LT(Clock::now() - before, 2s);
    player.stop();
    player.stop();
    const base::Status startAfterStop{player.start()};
    EXPECT_EQ(startAfterStop.code, base::ErrorCode::InvalidArgument) << startAfterStop.message;
    EXPECT_TRUE(player.status().ok()) << player.status().message;
}
} // namespace
