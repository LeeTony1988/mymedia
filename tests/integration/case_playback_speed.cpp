#include "integration/scoped_test_file.h"
#include "integration/stage_b_audio.h"
#include "integration/stage_b_media.h"
#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <mymedia/engine/player.h>
#include <atomic>
#include <cmath>
#include <limits>

namespace
{
using namespace std::chrono_literals;
using namespace mymedia::engine;
using mymedia::base::ErrorCode;
using mymedia::base::Status;
using mymedia::tests::ScopedTestFile;
using stage_b::nowSec;

constexpr int kClipSeconds{4};
constexpr int kSwitchSeconds{6};
constexpr int kWidth{320};
constexpr int kHeight{180};
constexpr double kHalf{0.5};
constexpr double kMedium{1.5};
constexpr double kDouble{2.0};
constexpr double kRelativeTolerance{0.20};
constexpr double kMaxJumpSec{0.25};
constexpr double kMaxSyncErrorSec{0.20};
constexpr double kTimeoutSec{14.0};
constexpr double kWarmupSec{0.15};
constexpr double kMeasureSec{1.0};
constexpr double kSwitchWindowSec{0.6};
constexpr double kSlowWindowSec{0.8};
constexpr std::chrono::milliseconds kPauseWindow{150ms};

void generateClip(const ScopedTestFile& file, int seconds)
{
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\" -nostdin -v error -y -f lavfi -i \"testsrc2=size="
        + std::to_string(kWidth) + "x" + std::to_string(kHeight) + ":rate=" + std::to_string(stage_b::kFps)
        + "\" -f lavfi -i \"sine=frequency=" + std::to_string(stage_b::kToneHz)
        + ":sample_rate=" + std::to_string(kDefaultAudioSampleRate) + "\" -t " + std::to_string(seconds)
        + " -c:v libx264 -preset ultrafast -pix_fmt yuv420p -bf 0 -g " + std::to_string(stage_b::kGopFrames)
        + " -c:a aac -ac " + std::to_string(kDefaultAudioChannels) + " \"" + file.path() + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    ASSERT_EQ(std::system(command.c_str()), EXIT_SUCCESS) << command;
}

class RoutedPlayback
{
public:
    void start(const ScopedTestFile& file, double rate)
    {
        ASSERT_TRUE(m_runtime.attachAudioDevice(&m_device).ok());
        m_session = m_runtime.createSession();
        ASSERT_NE(m_session, nullptr);
        m_session->setHwDecodePreference(HwDecodePreference::Disabled);
        ASSERT_TRUE(m_session->setPlaybackRate(rate).ok());
        const Status opened{m_session->open(file.path())};
        ASSERT_TRUE(opened.ok()) << opened.message;
        ASSERT_TRUE(m_session->mediaInfo().hasAudio());
        ASSERT_TRUE(m_session->mediaInfo().hasVideo());
        m_session->setAudioAudible(true);
        ASSERT_NE(m_session->audioTrackId(), kInvalidAudioTrackId);
        m_runtime.audioRouter()->setFocusTrack(m_session->audioTrackId());
        ASSERT_TRUE(m_runtime.audioRouter()->start().ok());
        m_start = nowSec();
        ASSERT_TRUE(m_session->start().ok());
        ASSERT_EQ(m_session->playbackRate(), rate);
        ASSERT_EQ(m_session->stats().playbackRate, rate);
    }

    void pollFor(double seconds)
    {
        const double until{nowSec() + seconds};
        while (nowSec() < until && m_session->state() == PlayerState::Playing)
        {
            const PolledVideoFrame frame{m_session->pollDueFrame(nowSec())};
            if (frame.result == FramePollResult::FrameReady)
            {
                ASSERT_TRUE(isValidPts(frame.frame.ptsSec));
                if (isValidPts(m_lastPts))
                    ASSERT_GT(frame.frame.ptsSec, m_lastPts);
                m_lastPts = frame.frame.ptsSec;
            }
            std::this_thread::sleep_for(stage_b::kPollInterval);
        }
    }

    uint64_t consumed()
    {
        return m_runtime.audioRouter()->consumptionSequence(m_session->audioTrackId());
    }

    void finish()
    {
        ASSERT_NO_FATAL_FAILURE(pollFor(kTimeoutSec));
        m_elapsed = nowSec() - m_start;
        EXPECT_EQ(m_session->state(), PlayerState::EndOfFile) << m_session->status().message;
        EXPECT_TRUE(m_session->status().ok()) << m_session->status().message;
        EXPECT_GT(m_session->stats().decodedAudioFrames, 0U);
        EXPECT_GT(m_session->stats().presentedVideoFrames, 0U);
        EXPECT_GT(consumed(), 0U);
        m_session->close();
        m_session.reset();
        m_runtime.detachAudioDevice();
        EXPECT_EQ(m_runtime.activeSessionCount(), 0U);
        EXPECT_EQ(m_runtime.outstandingLeases(), 0U);
        EXPECT_EQ(m_runtime.audioRouter()->stats().activeTrackCount, 0U);
    }

    mymedia::audio_sdl::SdlAudioDevice m_device{};
    EngineRuntime m_runtime{};
    stage_b::Session m_session{};
    double m_start{};
    double m_elapsed{};
    double m_lastPts{kInvalidPts};
};

TEST(PlaybackSpeedTest, Int01RealTimePacingAndEof)
{
    constexpr double kRates[]{kHalf, kDefaultPlaybackRate, kMedium, kDouble, 2.5, 3.0};
    constexpr double kDoubleDeadlineSec{3.2};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    ScopedTestFile clip{"pacing.mp4"};
    ASSERT_NO_FATAL_FAILURE(generateClip(clip, kClipSeconds));
    double previousSlope{};
    double previousElapsed{std::numeric_limits<double>::infinity()};
    for (double rate : kRates)
    {
        SCOPED_TRACE(rate);
        RoutedPlayback playback{};
        ASSERT_NO_FATAL_FAILURE(playback.start(clip, rate));
        ASSERT_NO_FATAL_FAILURE(playback.pollFor(kWarmupSec));
        const double start{nowSec()};
        const double initial{playback.m_session->stats().masterClockSec};
        ASSERT_NO_FATAL_FAILURE(playback.pollFor(kMeasureSec));
        const PlaybackSessionStats stats{playback.m_session->stats()};
        const double slope{(stats.masterClockSec - initial) / (nowSec() - start)};
        EXPECT_EQ(stats.playbackRate, rate);
        EXPECT_GT(stats.presentedVideoFrames, 0U);
        EXPECT_GT(playback.consumed(), 0U);
        EXPECT_NEAR(slope, rate, kRelativeTolerance * rate);
        EXPECT_GT(slope, previousSlope);
        ASSERT_NO_FATAL_FAILURE(playback.finish());
        const double expectedSec{kClipSeconds / rate};
        EXPECT_NEAR(playback.m_elapsed, expectedSec, expectedSec * kRelativeTolerance);
        EXPECT_LT(playback.m_elapsed, previousElapsed);
        if (rate == kDouble)
            EXPECT_LT(playback.m_elapsed, kDoubleDeadlineSec);
        std::cout << "[INT01] rate=" << rate << " slope=" << slope << " elapsed=" << playback.m_elapsed
                  << " lastPts=" << playback.m_lastPts << " leases=" << playback.m_runtime.outstandingLeases() << '\n';
        previousSlope = slope;
        previousElapsed = playback.m_elapsed;
    }
}

TEST(PlaybackSpeedTest, Int02ContinuousSwitchAndSync)
{
    constexpr double kSequence[]{kDouble, kHalf, kMedium, kDefaultPlaybackRate};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    ScopedTestFile clip{"switch.mp4"};
    ASSERT_NO_FATAL_FAILURE(generateClip(clip, kSwitchSeconds));
    RoutedPlayback playback{};
    ASSERT_NO_FATAL_FAILURE(playback.start(clip, kDefaultPlaybackRate));
    ASSERT_NO_FATAL_FAILURE(playback.pollFor(kSwitchWindowSec));
    PlaybackSession& session{*playback.m_session};
    for (double rate : kSequence)
    {
        SCOPED_TRACE(rate);
        const PlaybackSessionStats before{session.stats()};
        const uint64_t consumed{playback.consumed()};
        ASSERT_TRUE(session.setPlaybackRate(rate).ok());
        const PlaybackSessionStats switched{session.stats()};
        const double jump{std::abs(switched.masterClockSec - before.masterClockSec)};
        EXPECT_LT(jump, kMaxJumpSec);
        ASSERT_EQ(switched.playbackRate, rate);
        ASSERT_EQ(session.playbackRate(), rate);
        ASSERT_NO_FATAL_FAILURE(playback.pollFor(rate == kHalf ? kSlowWindowSec : kSwitchWindowSec));
        const PlaybackSessionStats after{session.stats()};
        EXPECT_EQ(session.state(), PlayerState::Playing);
        EXPECT_GT(after.decodedAudioFrames, before.decodedAudioFrames);
        EXPECT_GT(after.presentedVideoFrames, before.presentedVideoFrames);
        EXPECT_GT(playback.consumed(), consumed);
        const double drift{std::abs(playback.m_lastPts - after.masterClockSec)};
        EXPECT_LT(drift, kMaxSyncErrorSec);
        std::cout << "[INT02] rate=" << rate << " jump=" << jump << " drift=" << drift
                  << " decoded=" << after.decodedAudioFrames << " consumed=" << playback.consumed() << '\n';
    }
    ASSERT_NO_FATAL_FAILURE(playback.finish());
}

TEST(PlaybackSpeedTest, Int03PausedSeekAndResume)
{
    constexpr double kSeekSec{1.0};
    constexpr double kFrameSec{1.0 / stage_b::kFps};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    ScopedTestFile clip{"seek.mp4"};
    ASSERT_NO_FATAL_FAILURE(generateClip(clip, kClipSeconds));
    RoutedPlayback playback{};
    ASSERT_NO_FATAL_FAILURE(playback.start(clip, kDefaultPlaybackRate));
    ASSERT_NO_FATAL_FAILURE(playback.pollFor(kSwitchWindowSec));
    PlaybackSession& session{*playback.m_session};
    ASSERT_TRUE(session.pause().ok());
    const double frozen{session.stats().masterClockSec};
    ASSERT_TRUE(session.setPlaybackRate(kDouble).ok());
    std::this_thread::sleep_for(kPauseWindow);
    EXPECT_EQ(session.stats().masterClockSec, frozen);
    ASSERT_TRUE(session.seek(kSeekSec, SeekMode::Accurate).ok());
    ASSERT_EQ(session.state(), PlayerState::Paused);
    EXPECT_EQ(session.playbackRate(), kDouble);
    EXPECT_NEAR(session.stats().masterClockSec, kSeekSec, kFrameSec);
    const double deadline{nowSec() + kTimeoutSec};
    PolledVideoFrame landing{};
    do
    {
        landing = session.pollDueFrame(nowSec());
        if (landing.result == FramePollResult::FrameReady)
            break;
        std::this_thread::sleep_for(stage_b::kPollInterval);
    } while (nowSec() < deadline);
    ASSERT_EQ(landing.result, FramePollResult::FrameReady);
    EXPECT_EQ(landing.frame.epoch, session.stats().streamEpoch);
    EXPECT_NEAR(landing.frame.ptsSec, kSeekSec, kFrameSec);
    EXPECT_EQ(session.state(), PlayerState::Paused);
    playback.m_lastPts = landing.frame.ptsSec;
    landing = {};
    const double resume{nowSec()};
    ASSERT_TRUE(session.resume().ok());
    EXPECT_EQ(session.playbackRate(), kDouble);
    EXPECT_EQ(session.stats().playbackRate, kDouble);
    ASSERT_NO_FATAL_FAILURE(playback.pollFor(kMeasureSec));
    const double slope{(session.stats().masterClockSec - kSeekSec) / (nowSec() - resume)};
    EXPECT_NEAR(slope, kDouble, kDouble * kRelativeTolerance);
    ASSERT_NO_FATAL_FAILURE(playback.finish());
    const double elapsed{playback.m_elapsed - (resume - playback.m_start)};
    constexpr double kExpectedSec{(kClipSeconds - kSeekSec) / kDouble};
    EXPECT_NEAR(elapsed, kExpectedSec, kExpectedSec * kRelativeTolerance);
    std::cout << "[INT03] slope=" << slope << " resumeToEof=" << elapsed << '\n';
}

class CountingSink final : public IVideoSink
{
public:
    void onVideoFrame(VideoFrame) override { ++m_frames; }
    std::atomic<unsigned> m_frames{};
};

TEST(PlaybackSpeedTest, Int04PlayerWithSdlOutput)
{
    constexpr double kInvalidRates[]{0.0, -1.0, kMaxPlaybackRate + 1.0};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    ScopedTestFile clip{"player.mp4"};
    ASSERT_NO_FATAL_FAILURE(generateClip(clip, kClipSeconds));
    CountingSink sink{};
    mymedia::audio_sdl::SdlAudioOutput output{};
    Player player{};
    ASSERT_TRUE(player.open(clip.path(), &sink, &output).ok());
    ASSERT_TRUE(player.setPlaybackRate(kMedium).ok());
    ASSERT_TRUE(player.start().ok());
    std::this_thread::sleep_for(std::chrono::duration<double>{kSwitchWindowSec});
    EXPECT_EQ(player.playbackRate(), kMedium);
    EXPECT_EQ(player.stats().playbackRate, kMedium);
    EXPECT_GT(output.playedBytes(), 0U);
    EXPECT_GT(sink.m_frames.load(), 0U);
    ASSERT_TRUE(player.setPlaybackRate(kDouble).ok());
    for (double rate : kInvalidRates)
    {
        EXPECT_EQ(player.setPlaybackRate(rate).code, ErrorCode::InvalidArgument);
        EXPECT_EQ(player.playbackRate(), kDouble);
        EXPECT_EQ(player.stats().playbackRate, kDouble);
    }
    const double deadline{nowSec() + kTimeoutSec};
    while (!player.isFinished() && nowSec() < deadline)
        std::this_thread::sleep_for(stage_b::kPollInterval);
    EXPECT_EQ(player.state(), PlayerState::EndOfFile) << player.status().message;
    EXPECT_TRUE(player.status().ok());
    EXPECT_GT(player.stats().decodedAudioFrames, 0U);
    EXPECT_GT(output.playedBytes(), 0U);
    EXPECT_GT(player.stats().presentedVideoFrames, 0U);
    player.stop();
}

class LiveSource final : public IMediaSource
{
public:
    SourceCapabilities capabilities() const noexcept override { return {SourceDeliveryMode::PushAsync, true}; }
    MediaInfo mediaInfo() const override
    {
        constexpr int kAudioIndex{0};
        MediaInfo info{};
        info.audio = {kAudioIndex, kDefaultAudioSampleRate, kDefaultAudioChannels, "pcm_s16le"};
        return info;
    }
    Status attachSink(IMediaPacketSink*, StreamEpoch) override { return Status::Ok(); }
    void detachSink() noexcept override {}
    Status pullBatch(std::size_t, StreamEpoch, bool&) override { return Status::Error(ErrorCode::NotSupported, "Push only"); }
    Status requestSeek(double, SeekMode, StreamEpoch) override { return Status::Error(ErrorCode::NotSupported, "Live"); }
    Status switchProfile(StreamProfile, StreamEpoch) override { return Status::Error(ErrorCode::NotSupported, "Live"); }
    void setDemandActive(bool) noexcept override {}
    void cancel() noexcept override {}
};

TEST(PlaybackSpeedTest, Int05BoundariesAndLiveSource)
{
    constexpr double kBounds[]{0.1, 16.0};
    constexpr double kInvalidRates[]{0.0, -2.0, kMinPlaybackRate - 0.01, kMaxPlaybackRate + 0.01,
                                     std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()};
    EngineRuntime runtime{};
    const stage_b::Session session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    for (double rate : kBounds)
    {
        ASSERT_TRUE(session->setPlaybackRate(rate).ok());
        EXPECT_EQ(session->playbackRate(), rate);
        EXPECT_EQ(session->stats().playbackRate, rate);
    }
    for (double rate : kInvalidRates)
    {
        EXPECT_EQ(session->setPlaybackRate(rate).code, ErrorCode::InvalidArgument);
        EXPECT_EQ(session->playbackRate(), kMaxPlaybackRate);
    }
    ASSERT_TRUE(session->setPlaybackRate(kDouble).ok());
    ASSERT_TRUE(session->openWithSource(std::make_shared<LiveSource>()).ok());
    EXPECT_EQ(session->playbackRate(), kDefaultPlaybackRate);
    EXPECT_EQ(session->setPlaybackRate(kMedium).code, ErrorCode::NotSupported);
    EXPECT_TRUE(session->setPlaybackRate(kDefaultPlaybackRate).ok());
    EXPECT_EQ(session->playbackRate(), kDefaultPlaybackRate);
    EXPECT_EQ(session->stats().playbackRate, kDefaultPlaybackRate);
    session->close();
}
} // namespace
