#include <gtest/gtest.h>
#include <mymedia/engine/player.h>
#include <cmath>
#include <future>
#include <mutex>
#include <thread>
#include <vector>
#include "sdl_audio_output.h"

namespace
{
using namespace mymedia;
using namespace std::chrono_literals;

constexpr std::size_t kExpectedAudioSlotCount{16};
constexpr int kLargeFrameSampleCount{2400};
constexpr int kSmallFrameSampleCount{1024};
constexpr std::size_t kLargeFrameByteCount{9600};
constexpr std::size_t kSmallFrameByteCount{4096};
constexpr uint8_t kPcmByteValue{42};
constexpr engine::StreamEpoch kEpochIncrement{1};
constexpr engine::StreamEpoch kSecondEpoch{engine::kInitialEpoch + kEpochIncrement};
constexpr engine::StreamEpoch kThirdEpoch{kSecondEpoch + kEpochIncrement};
constexpr double kInitialFramePtsSec{1.0};
constexpr double kPausedFramePtsSec{2.0};
constexpr double kFreshFramePtsSec{3.0};
constexpr std::size_t kRapidFlushEpochCount{10};
constexpr engine::StreamEpoch kRapidFlushLastEpoch{
    engine::kInitialEpoch + static_cast<engine::StreamEpoch>(kRapidFlushEpochCount) - kEpochIncrement};
constexpr std::chrono::milliseconds kPauseObservation{60};
constexpr std::chrono::milliseconds kBlockedObservation{20};
constexpr std::chrono::milliseconds kOperationTimeout{500};
constexpr std::chrono::seconds kDrainTimeout{3};
constexpr std::chrono::milliseconds kPlaybackSlice{15};

engine::AudioFrame makeAudioFrame(engine::StreamEpoch epoch, int sampleCount, double ptsSec)
{
    engine::AudioFrame frame{};
    frame.sampleCount = sampleCount;
    frame.ptsSec = ptsSec;
    frame.epoch = epoch;
    frame.pcmData.resize(static_cast<std::size_t>(sampleCount) * static_cast<std::size_t>(frame.spec.channels)
            * static_cast<std::size_t>(frame.spec.bytesPerSample()),
        kPcmByteValue);
    return frame;
}

class ClockUpdateRecorder final
{
public:
    void record(engine::StreamEpoch epoch)
    {
        std::lock_guard lock{m_mutex};
        m_epochs.push_back(epoch);
    }

    std::vector<engine::StreamEpoch> epochs() const
    {
        std::lock_guard lock{m_mutex};
        return m_epochs;
    }

private:
    mutable std::mutex m_mutex{};
    std::vector<engine::StreamEpoch> m_epochs{};
};

class MinimalObserver final : public engine::IPlayerObserver
{
public:
    void onEvent(const engine::PlayerEvent&) noexcept override {}
};

class SdlAudioOutputTest : public testing::Test
{
protected:
    void SetUp() override
    {
        SDL_SetMainReady();
        SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
        ASSERT_EQ(SDL_Init(SDL_INIT_AUDIO), 0) << SDL_GetError();
    }

    void TearDown() override
    {
        SDL_Quit();
    }
};

TEST_F(SdlAudioOutputTest, DrainsPartialBuffersAndReportsPlaybackPosition)
{
    SdlAudioOutput audio{};
    std::vector<double> timestamps{};
    timestamps.reserve(3);
    ASSERT_TRUE(audio.open({}, [&](double pts, engine::StreamEpoch epoch) {
                         (void)epoch;
                         timestamps.push_back(pts);
                     })
            .ok())
        << SDL_GetError();
    engine::AudioFrame frame{};
    frame.sampleCount = 2400;
    frame.pcmData.resize(frame.sampleCount * 4, 42);
    frame.ptsSec = 1.5;
    ASSERT_TRUE(audio.pushFrame(std::move(frame)));
    audio.start();
    std::future<void> drain{std::async(std::launch::async, [&] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status ready{drain.wait_for(3s)};
    audio.abort();
    drain.get();
    audio.stop();
    audio.close();
    EXPECT_EQ(ready, std::future_status::ready);
    EXPECT_EQ(audio.playedBytes(), 9600u);
    ASSERT_EQ(timestamps.size(), 3u);
    EXPECT_NEAR(timestamps.front(), 1.5 - 1024.0 / 48000, 0.0001);
    EXPECT_NEAR(timestamps.back(), 1.5 + 1024.0 / 48000, 0.0001);
}

TEST_F(SdlAudioOutputTest, RejectsUnsupportedAudioSpecs)
{
    SdlAudioOutput audio{};
    const engine::AudioSpec wrongRate{44100, 2, engine::SampleFormat::S16};
    const engine::AudioSpec mono{48000, 1, engine::SampleFormat::S16};
    const engine::AudioSpec unknownFormat{48000, 2, engine::SampleFormat::Unknown};

    const base::Status rateStatus{audio.open(wrongRate, {})};
    EXPECT_EQ(rateStatus.code, base::ErrorCode::NotSupported) << rateStatus.message;
    const base::Status monoStatus{audio.open(mono, {})};
    EXPECT_EQ(monoStatus.code, base::ErrorCode::NotSupported) << monoStatus.message;
    const base::Status formatStatus{audio.open(unknownFormat, {})};
    EXPECT_EQ(formatStatus.code, base::ErrorCode::NotSupported) << formatStatus.message;
    EXPECT_EQ(audio.playedBytes(), 0u);

    audio.start();
    audio.stop();
    audio.close();
    EXPECT_EQ(audio.playedBytes(), 0u);
}

TEST_F(SdlAudioOutputTest, PausePreservesBufferedPcmAndResumesWithoutLoss)
{
    SdlAudioOutput audio{};
    ClockUpdateRecorder recorder{};
    ASSERT_TRUE(audio.open({}, [&recorder](double, engine::StreamEpoch epoch) { recorder.record(epoch); }).ok())
        << SDL_GetError();
    audio.setPaused(true);
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kLargeFrameSampleCount, kPausedFramePtsSec)));

    std::this_thread::sleep_for(kPauseObservation);
    EXPECT_EQ(audio.playedBytes(), 0u);
    EXPECT_TRUE(recorder.epochs().empty());

    audio.setPaused(false);
    std::future<void> drain{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status drainStatus{drain.wait_for(kDrainTimeout)};
    if (drainStatus != std::future_status::ready)
        audio.abort();
    drain.get();
    EXPECT_EQ(drainStatus, std::future_status::ready);
    EXPECT_EQ(audio.playedBytes(), kLargeFrameByteCount);
    for (const engine::StreamEpoch epoch : recorder.epochs())
        EXPECT_EQ(epoch, engine::kInitialEpoch);
    audio.close();
}

TEST_F(SdlAudioOutputTest, FlushClearsPcmUnblocksBlockedPushAndAcceptsNewEpoch)
{
    SdlAudioOutput audio{};
    ClockUpdateRecorder recorder{};
    ASSERT_TRUE(audio.open({}, [&recorder](double, engine::StreamEpoch epoch) { recorder.record(epoch); }).ok())
        << SDL_GetError();
    audio.setPaused(true);
    for (std::size_t index{0}; index < kExpectedAudioSlotCount; ++index)
        ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));

    std::future<bool> blockedPush{std::async(std::launch::async, [&audio] {
        return audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec));
    })};
    const std::future_status blockedStatus{blockedPush.wait_for(kBlockedObservation)};
    EXPECT_EQ(blockedStatus, std::future_status::timeout);

    const engine::StreamEpoch nextEpoch{kSecondEpoch};
    audio.flush(nextEpoch);
    const std::future_status unblockedStatus{blockedPush.wait_for(kOperationTimeout)};
    if (unblockedStatus != std::future_status::ready)
        audio.abort();
    const bool blockedResult{blockedPush.get()};
    EXPECT_EQ(unblockedStatus, std::future_status::ready);
    EXPECT_FALSE(blockedResult);
    EXPECT_FALSE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(nextEpoch, kSmallFrameSampleCount, kFreshFramePtsSec)));

    audio.setPaused(false);
    std::future<void> drain{std::async(std::launch::async, [&audio, nextEpoch] { audio.setEof(nextEpoch); })};
    const std::future_status drainStatus{drain.wait_for(kDrainTimeout)};
    if (drainStatus != std::future_status::ready)
        audio.abort();
    drain.get();
    EXPECT_EQ(drainStatus, std::future_status::ready);
    EXPECT_EQ(audio.playedBytes(), kSmallFrameByteCount);
    for (const engine::StreamEpoch epoch : recorder.epochs())
        EXPECT_EQ(epoch, nextEpoch);
    audio.close();
}

TEST_F(SdlAudioOutputTest, SetEofIgnoresStaleEpochAndIsInterruptedByFlush)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
    audio.setPaused(true);
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
    audio.flush(kSecondEpoch);

    std::future<void> staleEof{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status staleStatus{staleEof.wait_for(kOperationTimeout)};
    EXPECT_EQ(staleStatus, std::future_status::ready);
    if (staleStatus != std::future_status::ready)
    {
        audio.abort();
        staleEof.get();
        audio.close();
        return;
    }
    staleEof.get();
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(kSecondEpoch, kSmallFrameSampleCount, kPausedFramePtsSec)));

    std::future<void> activeEof{std::async(std::launch::async, [&audio] { audio.setEof(kSecondEpoch); })};
    const std::future_status activeStatus{activeEof.wait_for(kBlockedObservation)};
    EXPECT_EQ(activeStatus, std::future_status::timeout);
    audio.flush(kThirdEpoch);
    const std::future_status interruptedStatus{activeEof.wait_for(kOperationTimeout)};
    if (interruptedStatus != std::future_status::ready)
        audio.abort();
    activeEof.get();
    EXPECT_EQ(interruptedStatus, std::future_status::ready);
    EXPECT_TRUE(audio.pushFrame(makeAudioFrame(kThirdEpoch, kSmallFrameSampleCount, kFreshFramePtsSec)));
    audio.close();
}

TEST_F(SdlAudioOutputTest, RapidFlushDuringActivePlaybackReportsValidEpochsWithoutDeadlock)
{
    SdlAudioOutput audio{};
    ClockUpdateRecorder recorder{};
    ASSERT_TRUE(audio.open({}, [&recorder](double, engine::StreamEpoch epoch) { recorder.record(epoch); }).ok())
        << SDL_GetError();
    audio.start();
    for (std::size_t index{0}; index < kRapidFlushEpochCount; ++index)
    {
        const engine::StreamEpoch epoch{engine::kInitialEpoch + static_cast<engine::StreamEpoch>(index)};
        ASSERT_TRUE(audio.pushFrame(makeAudioFrame(epoch, kSmallFrameSampleCount, static_cast<double>(index))));
        std::this_thread::sleep_for(kPlaybackSlice);
        audio.flush(epoch + kEpochIncrement);
    }
    audio.close();

    const std::vector<engine::StreamEpoch> epochs{recorder.epochs()};
    for (const engine::StreamEpoch epoch : epochs)
    {
        EXPECT_GE(epoch, engine::kInitialEpoch);
        EXPECT_LE(epoch, kRapidFlushLastEpoch);
        EXPECT_NE(epoch, engine::kInvalidEpoch);
    }
}

TEST_F(SdlAudioOutputTest, PublicM2ContractDefaultsAndZeroFfmpegCompilation)
{
    const engine::PlayerEvent event{};
    EXPECT_EQ(event.type, engine::PlayerEventType::StateChanged);
    EXPECT_EQ(event.state, engine::PlayerState::Idle);
    EXPECT_EQ(event.epoch, engine::kInvalidEpoch);
    EXPECT_TRUE(std::isnan(event.positionSec));
    EXPECT_EQ(event.error.code, base::ErrorCode::Ok);

    const engine::VideoFrame videoFrame{};
    const engine::AudioFrame audioFrame{};
    const engine::PlayerStats stats{};
    EXPECT_EQ(videoFrame.epoch, engine::kInitialEpoch);
    EXPECT_EQ(audioFrame.epoch, engine::kInitialEpoch);
    EXPECT_EQ(stats.epoch, engine::kInvalidEpoch);

    const engine::PlayerState state{};
    const engine::SeekMode seekMode{};
    EXPECT_EQ(state, engine::PlayerState::Idle);
    EXPECT_EQ(seekMode, engine::SeekMode::Accurate);

    MinimalObserver observer{};
    observer.onEvent(event);
}
} // namespace
