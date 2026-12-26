#include <gtest/gtest.h>
#include <future>
#include "sdl_audio_output.h"

namespace
{
using namespace mymedia;
using namespace std::chrono_literals;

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
    ASSERT_TRUE(audio.open({}, [&](double pts) { timestamps.push_back(pts); }).ok()) << SDL_GetError();
    engine::AudioFrame frame{};
    frame.sampleCount = 2400;
    frame.pcmData.resize(frame.sampleCount * 4, 42);
    frame.ptsSec = 1.5;
    ASSERT_TRUE(audio.pushFrame(std::move(frame)));
    audio.start();
    std::future<void> drain{std::async(std::launch::async, [&] { audio.setEof(); })};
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
} // namespace
