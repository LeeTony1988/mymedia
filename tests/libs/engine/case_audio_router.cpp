#include "integration/stage_b_media.h"
#include "integration/stage_b_audio.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <future>
#include <limits>
#include <stdexcept>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
constexpr std::size_t kTrackCount{16};
constexpr std::size_t kFadeFrames{480};
constexpr std::size_t kChannels{kDefaultAudioChannels};
constexpr std::size_t kTimingBlocks{256};
constexpr std::size_t kRetirementRounds{100};
constexpr std::size_t kRenderSlice{64};
constexpr std::size_t kOversizedRenderFrames{kMaxPcmChunkFrames * 2U};
constexpr auto kRetirementDeadline{5s};
constexpr auto kDeviceWindow{200ms};
constexpr auto kBeforeSwitch{400ms};
constexpr auto kAfterSwitch{1000ms};
constexpr auto kConvergence{200ms};
constexpr double kMaxClockStepSec{0.025};
constexpr double kLatencySec{0.010};
constexpr double kPi{3.141592653589793};
constexpr double kFrequencyHz{100.0};
constexpr int16_t kFullScale{std::numeric_limits<int16_t>::max()};
constexpr int16_t kQuiet{3000};
constexpr int16_t kLoud{12000};
constexpr double kLsb{1.0};
constexpr StreamEpoch kNextEpoch{kInitialEpoch + 1U};
constexpr double kStartPts{1.0};
using Block = std::array<int16_t, kFadeFrames * kChannels>;

AudioPcmChunk tone(int16_t level, bool fade = false)
{
    AudioPcmChunk chunk{};
    chunk.frameCount = kFadeFrames;
    chunk.samples.fill(level);
    chunk.streamEpoch = kInitialEpoch;
    chunk.startMediaPtsSec = kStartPts;
    chunk.endMediaPtsSec = kStartPts + static_cast<double>(chunk.frameCount) / kDefaultAudioSampleRate;
    chunk.fadeIn = fade;
    return chunk;
}

constexpr double kMediaClockToleranceSec{1e-6};

void checkRateClock(double rate, bool explicitEnd)
{
    constexpr std::size_t kSamples{1024};
    constexpr double kOutputLatencySec{0.020};
    constexpr double kMediaStartSec{10.0};
    constexpr double kDurationSec{static_cast<double>(kSamples) / kDefaultAudioSampleRate};
    double reported{kInvalidPts};
    StreamEpoch epoch{kInvalidEpoch};
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack([&](double pts, StreamEpoch current) {
        reported = pts;
        epoch = current;
    })};
    ASSERT_NE(id, kInvalidAudioTrackId);
    AudioPcmChunk chunk{tone(kLoud)};
    chunk.frameCount = kSamples;
    chunk.startMediaPtsSec = kMediaStartSec;
    chunk.endMediaPtsSec = explicitEnd ? kMediaStartSec + rate * kDurationSec : kInvalidPts;
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    std::array<int16_t, kSamples * kChannels> output{};
    router.renderBlockForTest(output.data(), kSamples, kOutputLatencySec);
    const AudioClockSnapshot snapshot{router.readTrackClockSnapshot(id)};
    const double expected{kMediaStartSec + (kDurationSec - kOutputLatencySec) * rate};
    EXPECT_TRUE(snapshot.valid);
    EXPECT_EQ(snapshot.streamEpoch, kInitialEpoch);
    EXPECT_EQ(epoch, kInitialEpoch);
    EXPECT_NEAR(snapshot.ptsSec, expected, kMediaClockToleranceSec);
    EXPECT_NEAR(reported, expected, kMediaClockToleranceSec);
}

TEST(AudioRouterTest, PlaybackSpeedAr01MediaLatency)
{
    constexpr double kRates[]{2.0, 0.5};
    for (double rate : kRates)
        checkRateClock(rate, true);
}

TEST(AudioRouterTest, PlaybackSpeedAr02LegacyMissingEndPts)
{
    checkRateClock(kDefaultPlaybackRate, false);
}

TEST(AudioRouterTest, PlaybackSpeedAr03GenerationInvalidatesQueueClockAndEof)
{
    constexpr uint64_t kFirstGeneration{1};
    constexpr uint64_t kNextGeneration{kFirstGeneration + 1};
    constexpr std::size_t kQueuedCount{2};
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack()};
    ASSERT_NE(id, kInvalidAudioTrackId);
    AudioPcmChunk chunk{tone(kLoud)};
    chunk.audioGeneration = kFirstGeneration;
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    Block block{};
    router.renderBlockForTest(block.data(), chunk.frameCount, kLatencySec);
    ASSERT_TRUE(router.readTrackClockSnapshot(id).valid);
    for (std::size_t index{}; index < kQueuedCount; ++index)
        ASSERT_TRUE(router.tryPushChunk(id, chunk));
    router.markTrackEof(id, kInitialEpoch);
    ASSERT_EQ(router.queuedChunks(id), kQueuedCount);
    router.advanceMinAudioGeneration(id, kNextGeneration);
    EXPECT_EQ(router.queuedChunks(id), 0U);
    EXPECT_FALSE(router.readTrackClockSnapshot(id).valid);
    EXPECT_FALSE(router.isTrackEofDrained(id, kInitialEpoch));
    EXPECT_FALSE(router.tryPushChunk(id, chunk));
    chunk.audioGeneration = kNextGeneration;
    chunk.samples.fill(kQuiet);
    chunk.startMediaPtsSec += kStartPts;
    chunk.endMediaPtsSec += kStartPts;
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    router.renderBlockForTest(block.data(), chunk.frameCount, kLatencySec);
    EXPECT_EQ(block.front(), kQuiet);
    EXPECT_EQ(router.queuedChunks(id), 0U);
    const AudioClockSnapshot snapshot{router.readTrackClockSnapshot(id)};
    EXPECT_TRUE(snapshot.valid);
    EXPECT_NEAR(snapshot.ptsSec, chunk.endMediaPtsSec - kLatencySec, kMediaClockToleranceSec);
    EXPECT_FALSE(router.isTrackEofDrained(id, kInitialEpoch));
    router.markTrackEof(id, kInitialEpoch);
    EXPECT_TRUE(router.isTrackEofDrained(id, kInitialEpoch));
}

TEST(AudioRouterTest, StartIsIdempotentAndRollsBackThrowingDevice)
{
    struct Device final : IAudioDevice
    {
        mymedia::base::Status open(const AudioSpec&, std::size_t, AudioRenderCallback, void*) override
        {
            ++m_opens;
            return {};
        }
        void start() override
        {
            if (m_fail)
                throw std::runtime_error{"Device unavailable"};
        }
        void stop() override {}
        void close() override { ++m_closes; }
        double outputLatencySec() const noexcept override { return 0.0; }
        bool m_fail{true};
        unsigned m_opens{}, m_closes{};
    } device{};
    AudioRouter router{};
    ASSERT_TRUE(router.attachDevice(&device).ok());
    EXPECT_FALSE(router.start().ok());
    EXPECT_EQ(device.m_closes, 1U);
    device.m_fail = false;
    ASSERT_TRUE(router.start().ok());
    EXPECT_TRUE(router.start().ok());
    EXPECT_EQ(device.m_opens, 2U);
    router.stop();
    EXPECT_EQ(device.m_closes, device.m_opens);
}

TEST(AudioRouterTest, FirstClockSampleAndReusedSlotHaveIndependentCounters)
{
    AudioRouter router{};
    EXPECT_DOUBLE_EQ(router.stats().callbackDurationMaxUs, 0.0);
    const AudioTrackId first{router.registerTrack([](double, StreamEpoch) {
        std::this_thread::sleep_for(1ms);
    })};
    ASSERT_TRUE(router.tryPushChunk(first, tone(kLoud)));
    Block block{};
    router.renderBlockForTest(block.data(), kFadeFrames, kLatencySec);
    const AudioRouterStats stats{router.stats()};
    EXPECT_GT(stats.callbackDurationMaxUs, 0.0);
    EXPECT_EQ(stats.callbackDurationP50Us, stats.callbackDurationMaxUs);
    EXPECT_EQ(stats.callbackDurationP95Us, stats.callbackDurationMaxUs);
    EXPECT_EQ(stats.callbackDurationP99Us, stats.callbackDurationMaxUs);
    EXPECT_GT(router.consumptionSequence(first), 0U);
    router.unregisterTrack(first);
    const AudioTrackId next{router.registerTrack()};
    EXPECT_EQ(router.consumptionSequence(next), 0U);
    router.unregisterTrack(next);
}

TEST(AudioRouterTest, OversizedRenderBlockIsChunkedWithoutBufferOverflow)
{
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack()};
    ASSERT_NE(id, kInvalidAudioTrackId);
    ASSERT_TRUE(router.tryPushChunk(id, tone(kLoud)));
    std::vector<int16_t> output(kOversizedRenderFrames * kChannels, 0);
    router.renderBlockForTest(output.data(), kOversizedRenderFrames, kLatencySec);
    for (std::size_t frame{}; frame < kFadeFrames; ++frame)
    {
        EXPECT_EQ(output[frame * kChannels], kLoud);
        EXPECT_EQ(output[frame * kChannels + 1U], kLoud);
    }
    EXPECT_EQ(router.stats().callbackCount, 2U);
}

TEST(AudioRouterTest, LockFreeSpsc16TracksAnd17thRejectedWithHeadroomLimiter)
{
    AudioRouter router{};
    router.setMixMode(AudioMixMode::MixAll);
    std::array<AudioTrackId, kTrackCount> ids{};
    for (AudioTrackId& id : ids)
    {
        id = router.registerTrack();
        ASSERT_NE(id, kInvalidAudioTrackId);
    }
    EXPECT_EQ(router.registerTrack(), kInvalidAudioTrackId);
    AudioPcmChunk input{tone(0)};
    for (std::size_t frame{}; frame < input.frameCount; ++frame)
    {
        const double phase{2.0 * kPi * kFrequencyHz * static_cast<double>(frame) / kDefaultAudioSampleRate};
        const int16_t sample{static_cast<int16_t>(std::lround(kFullScale * std::sin(phase)))};
        std::fill_n(input.samples.data() + frame * kChannels, kChannels, sample);
    }
    Block output{};
    for (std::size_t block{}; block < kTimingBlocks; ++block)
    {
        for (const AudioTrackId id : ids)
            ASSERT_TRUE(router.tryPushChunk(id, input));
        router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    }
    const AudioRouterStats stats{router.stats()};
    std::size_t railFrames{};
    for (std::size_t i{}; i < output.size(); i += kChannels)
    {
        const double mixed{input.samples[i] * std::sqrt(static_cast<double>(kTrackCount))};
        ASSERT_EQ(output[i], output[i + 1U]);
        if (std::abs(mixed) <= 0.90 * kFullScale)
            ASSERT_NEAR(output[i], mixed, kLsb);
        else
        {
            ASSERT_GT(output[i] * mixed, 0.0);
            if (std::abs(static_cast<int>(output[i])) >= kFullScale)
                ++railFrames;
        }
    }
    std::cout << "[B2] tracks=" << stats.audibleTrackCount << " blocks=" << stats.callbackCount
              << " p99_us=" << stats.callbackDurationP99Us << " underruns=" << stats.underrunCount
              << " railFrames=" << railFrames << "/" << kFadeFrames << std::endl;
    // A transparent limiter must not flatten most of a full cycle to the two integer rails.
    EXPECT_LT(railFrames, kFadeFrames / 2U);
    EXPECT_EQ(stats.audibleTrackCount, kTrackCount);
    EXPECT_EQ(stats.callbackCount, kTimingBlocks);
    EXPECT_LT(stats.callbackDurationP99Us, stage_b::kCallbackLimitUs);
    EXPECT_EQ(stats.underrunCount, 0U);
}

TEST(AudioRouterTest, FocusOnlyMixAllMuteSoloAnd10msFadeInAntiPop)
{
    AudioRouter router{};
    const AudioTrackId first{router.registerTrack()};
    const AudioTrackId second{router.registerTrack()};
    ASSERT_NE(first, kInvalidAudioTrackId);
    ASSERT_NE(second, kInvalidAudioTrackId);
    router.setMixMode(AudioMixMode::FocusOnly);
    router.setFocusTrack(second);
    ASSERT_TRUE(router.tryPushChunk(first, tone(kQuiet)));
    ASSERT_TRUE(router.tryPushChunk(second, tone(kLoud, true)));
    Block output{};
    router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    EXPECT_EQ(router.stats().audibleTrackCount, 1U);
    double maxError{};
    for (std::size_t frame{}; frame < kFadeFrames; ++frame)
    {
        const double expected{kLoud * static_cast<double>(frame) / kFadeFrames};
        for (std::size_t channel{}; channel < kChannels; ++channel)
            maxError = std::max(maxError, std::abs(output[frame * kChannels + channel] - expected));
    }
    std::cout << "[B2] focus audible=" << router.stats().audibleTrackCount << " fade frames=" << kFadeFrames
              << " first=" << output.front() << " last=" << output.back() << " maxError=" << maxError << std::endl;
    EXPECT_LE(maxError, kLsb);
    const auto verify = [&](std::size_t count, double expected) {
        EXPECT_TRUE(router.tryPushChunk(first, tone(kQuiet)));
        EXPECT_TRUE(router.tryPushChunk(second, tone(kLoud)));
        router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
        EXPECT_EQ(router.stats().audibleTrackCount, count);
        EXPECT_TRUE(std::all_of(output.begin(), output.end(), [expected](int16_t value) {
            return std::abs(value - expected) <= kLsb;
        })) << output.front();
    };
    verify(1U, kLoud);
    router.setMixMode(AudioMixMode::MixAll);
    verify(2U, (kQuiet + kLoud) / std::sqrt(2.0));
    router.setTrackMuted(second, true);
    verify(1U, kQuiet);
    router.setTrackMuted(second, false);
    router.setTrackSolo(second, true);
    verify(1U, kLoud);
    router.setTrackSolo(second, false);
    verify(2U, (kQuiet + kLoud) / std::sqrt(2.0));
}

TEST(AudioRouterTest, EpochAdvancementDropsStaleChunksAndUnderrunPreservesClock)
{
    unsigned ticks{};
    StreamEpoch epoch{kInvalidEpoch};
    double clock{kInvalidPts};
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack([&](double pts, StreamEpoch observed) {
        ++ticks;
        epoch = observed;
        clock = pts;
    })};
    ASSERT_NE(id, kInvalidAudioTrackId);
    router.setFocusTrack(id);
    AudioPcmChunk chunk{tone(kLoud)};
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    router.advanceMinStreamEpoch(id, kNextEpoch);
    Block output{};
    output.fill(kLoud);
    router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    EXPECT_EQ(output, Block{});
    EXPECT_EQ(ticks, 0U);
    chunk.streamEpoch = kNextEpoch;
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    EXPECT_EQ(output.front(), kLoud);
    EXPECT_EQ(epoch, kNextEpoch);
    EXPECT_EQ(ticks, 1U);
    EXPECT_DOUBLE_EQ(clock, chunk.endMediaPtsSec - kLatencySec);
    const double last{clock};
    const uint64_t before{router.stats().underrunCount};
    router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    EXPECT_EQ(output, Block{});
    EXPECT_GT(router.stats().underrunCount, before);
    EXPECT_EQ(ticks, 1U);
    EXPECT_DOUBLE_EQ(clock, last);
}

TEST(AudioRouterTest, CallbackCanRetireItsOwnTrackAndReuseSlot)
{
    AudioRouter router{};
    AudioTrackId track{};
    unsigned calls{};
    track = router.registerTrack([&](double, StreamEpoch) {
        ++calls;
        router.unregisterTrack(track);
    });
    ASSERT_NE(track, kInvalidAudioTrackId);
    ASSERT_TRUE(router.tryPushChunk(track, tone(kLoud)));
    ASSERT_TRUE(router.tryPushChunk(track, tone(kLoud)));
    constexpr std::size_t kTwoPeriods{kFadeFrames * 2U};
    std::array<int16_t, kTwoPeriods * kChannels> output{};
    router.renderBlockForTest(output.data(), kTwoPeriods, kLatencySec);
    EXPECT_EQ(calls, 1U);
    EXPECT_FALSE(router.tryPushChunk(track, tone(kQuiet)));
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
    for (std::size_t index{}; index < kMaxAudioRouterTracks; ++index)
        EXPECT_NE(router.registerTrack(), kInvalidAudioTrackId);
}

TEST(AudioRouterTest, AsyncRetirementStopsMixingAndDefersSlotReuseUntilCallbackReturns)
{
    constexpr std::size_t kSurvivors{kTrackCount - 1U};
    std::promise<void> entered{};
    std::promise<void> release{};
    std::future<void> resume{release.get_future()};
    std::future_status callbackResult{std::future_status::timeout};
    unsigned callbacks{};
    AudioRouter router{};
    router.setMixMode(AudioMixMode::MixAll);
    const AudioTrackId retiring{router.registerTrack([&](double, StreamEpoch) {
        if (++callbacks == 1U)
        {
            entered.set_value();
            callbackResult = resume.wait_for(kRetirementDeadline);
        }
    })};
    ASSERT_NE(retiring, kInvalidAudioTrackId);
    ASSERT_TRUE(router.tryPushChunk(retiring, tone(kLoud)));
    ASSERT_TRUE(router.tryPushChunk(retiring, tone(kLoud)));
    std::array<AudioTrackId, kSurvivors> survivors{};
    for (AudioTrackId& id : survivors)
    {
        id = router.registerTrack();
        ASSERT_NE(id, kInvalidAudioTrackId);
        ASSERT_TRUE(router.tryPushChunk(id, tone(kQuiet)));
    }
    ASSERT_EQ(router.stats().audibleTrackCount, kTrackCount);
    ASSERT_EQ(router.registerTrack(), kInvalidAudioTrackId);

    Block output{};
    std::future<void> rendering{std::async(std::launch::async, [&] {
        router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    })};
    ASSERT_EQ(entered.get_future().wait_for(kRetirementDeadline), std::future_status::ready);
    // A synchronous retirement would block until the callback's deadline.
    router.retireTrackAsync(retiring);
    EXPECT_EQ(router.stats().activeTrackCount, kSurvivors);
    EXPECT_EQ(router.stats().audibleTrackCount, kSurvivors);
    EXPECT_FALSE(router.tryPushChunk(retiring, tone(kLoud)));
    EXPECT_FALSE(router.readTrackClockSnapshot(retiring).valid);
    EXPECT_EQ(router.registerTrack(), kInvalidAudioTrackId);
    release.set_value();
    rendering.get();
    ASSERT_EQ(callbackResult, std::future_status::ready);

    const auto verifyQuietMix{[&](std::size_t count) {
        for (const AudioTrackId id : survivors)
            ASSERT_TRUE(router.tryPushChunk(id, tone(kQuiet)));
        router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
        const double expected{kQuiet * std::sqrt(static_cast<double>(count))};
        for (const int16_t sample : output)
            ASSERT_NEAR(sample, expected, kLsb);
        EXPECT_EQ(callbacks, 1U);
    }};
    ASSERT_NO_FATAL_FAILURE(verifyQuietMix(kSurvivors));
    const AudioTrackId replacement{router.registerTrack()};
    ASSERT_NE(replacement, kInvalidAudioTrackId);
    ASSERT_NE(replacement, retiring);
    EXPECT_EQ(router.queuedChunks(replacement), 0U);
    router.retireTrackAsync(retiring);
    EXPECT_FALSE(router.tryPushChunk(retiring, tone(kLoud)));
    ASSERT_TRUE(router.tryPushChunk(replacement, tone(kQuiet)));
    ASSERT_NO_FATAL_FAILURE(verifyQuietMix(kTrackCount));
}

TEST(AudioRouterTest, SilentConsumptionPublishesClockAndEpochImmediatelyInvalidatesIt)
{
    AudioRouter router{};
    const AudioTrackId track{router.registerTrack()};
    const AudioTrackId other{router.registerTrack()};
    router.setMixMode(AudioMixMode::MixAll);
    Block output{};
    AudioPcmChunk chunk{tone(kQuiet)};
    double last{kInvalidPts};
    for (const bool muted : {true, false})
    {
        router.setTrackMuted(track, muted);
        router.setTrackSolo(other, !muted);
        ASSERT_TRUE(router.tryPushChunk(track, chunk));
        router.renderBlockForTest(output.data(), chunk.frameCount, kLatencySec);
        const AudioClockSnapshot snapshot{router.readTrackClockSnapshot(track)};
        ASSERT_TRUE(snapshot.valid);
        EXPECT_TRUE(!isValidPts(last) || snapshot.ptsSec > last);
        last = snapshot.ptsSec;
        chunk.startMediaPtsSec += kStartPts;
        chunk.endMediaPtsSec += kStartPts;
    }
    router.advanceMinStreamEpoch(track, kNextEpoch);
    EXPECT_FALSE(router.readTrackClockSnapshot(track).valid);
}

TEST(AudioRouterTest, MutedTracksDrainAtDeviceRateAndPausedTracksRetainAudio)
{
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack()};
    AudioPcmChunk chunk{tone(kQuiet)};
    ASSERT_TRUE(router.tryPushChunk(id, chunk));
    router.markTrackEof(id, chunk.streamEpoch);
    router.setTrackPaused(id, true);
    Block output{};
    const uint64_t start{router.consumptionSequence(id)};
    router.renderBlockForTest(output.data(), chunk.frameCount, kLatencySec);
    EXPECT_EQ(router.consumptionSequence(id), start);
    router.setTrackMuted(id, true);
    router.setTrackPaused(id, false);
    router.renderBlockForTest(output.data(), chunk.frameCount, kLatencySec);
    EXPECT_EQ(router.consumptionSequence(id), start + 1U);
    EXPECT_TRUE(router.isTrackEofDrained(id, chunk.streamEpoch));
    EXPECT_TRUE(std::all_of(output.begin(), output.end(), [](int16_t sample) { return sample == 0; }));
    EXPECT_EQ(router.stats().underrunCount, 0U);
}

TEST(AudioRouterTest, FullPausedRingAcceptsNewEpochWithoutRender)
{
    AudioRouter router{};
    const AudioTrackId id{router.registerTrack({}, true)};
    AudioPcmChunk chunk{tone(kQuiet)};
    std::size_t pushed{};
    while (router.tryPushChunk(id, chunk))
        ++pushed;
    ASSERT_GT(pushed, 0U);
    router.advanceMinStreamEpoch(id, kNextEpoch);
    router.advanceMinStreamEpoch(id, kInitialEpoch);
    EXPECT_FALSE(router.tryPushChunk(id, chunk));
    chunk.streamEpoch = kNextEpoch;
    EXPECT_TRUE(router.tryPushChunk(id, chunk));
    router.setTrackPaused(id, false);
    Block output{};
    router.renderBlockForTest(output.data(), kFadeFrames, kLatencySec);
    EXPECT_EQ(output.front(), kQuiet);
    EXPECT_EQ(router.readTrackClockSnapshot(id).streamEpoch, kNextEpoch);
}

TEST(AudioRouterTest, ConcurrentUnregisterRetiringSafeAndSdlAudioDeviceDummy)
{
    AudioRouter router{};
    router.setMixMode(AudioMixMode::MixAll);
    std::atomic<bool> stop{};
    std::atomic<unsigned> renders{};
    std::atomic<unsigned> staleCallbacks{};
    std::atomic<unsigned> clockUpdates{};
    std::atomic<std::size_t> generation{};
    const stage_b::Clock::time_point start{stage_b::Clock::now()};
    std::thread renderer{[&] {
        Block output{};
        while (!stop.load())
        {
            router.renderBlockForTest(output.data(), kRenderSlice, kLatencySec);
            ++renders;
            std::this_thread::yield();
        }
    }};
    AudioPcmChunk chunk{tone(kQuiet)};
    chunk.frameCount = kRenderSlice;
    chunk.endMediaPtsSec = chunk.startMediaPtsSec + static_cast<double>(kRenderSlice) / kDefaultAudioSampleRate;
    std::size_t rounds{};
    for (; rounds < kRetirementRounds; ++rounds)
    {
        generation = rounds;
        const AudioTrackId id{router.registerTrack([&, current = rounds](double, StreamEpoch) {
            if (generation.load() != current)
                ++staleCallbacks;
            ++clockUpdates;
        })};
        if (id == kInvalidAudioTrackId || !router.tryPushChunk(id, chunk))
            break;
        while (clockUpdates.load() <= rounds && stage_b::Clock::now() - start < kRetirementDeadline)
            std::this_thread::yield();
        router.unregisterTrack(id);
        generation = kRetirementRounds;
        if (stage_b::Clock::now() - start >= kRetirementDeadline || router.tryPushChunk(id, chunk))
            break;
    }
    stop = true;
    renderer.join();
    std::cout << "[B2] retired=" << rounds << " concurrent renders=" << renders.load()
              << " stale callbacks=" << staleCallbacks.load() << std::endl;
    EXPECT_EQ(rounds, kRetirementRounds);
    EXPECT_GE(renders.load(), kRetirementRounds);
    EXPECT_EQ(clockUpdates.load(), kRetirementRounds);
    EXPECT_EQ(staleCallbacks.load(), 0U);
    EXPECT_EQ(router.stats().activeTrackCount, 0U);

    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    mymedia::audio_sdl::SdlAudioDevice device{};
    AudioRouter live{};
    ASSERT_TRUE(live.attachDevice(&device).ok());
    const mymedia::base::Status status{live.start()};
    ASSERT_TRUE(status.ok()) << status.message;
    std::this_thread::sleep_for(kDeviceWindow);
    live.stop();
    const AudioRouterStats stats{live.stats()};
    std::cout << "[B2] SDL callbacks=" << stats.callbackCount << " latency_s=" << stats.outputLatencySec << std::endl;
    EXPECT_GT(stats.callbackCount, 0U);
    EXPECT_GT(stats.outputLatencySec, 0.0);
}

#if defined(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)
// SDL's dummy driver uses Sleep for each device period. Windows can ignore
// SDL's timer resolution request after the Qt tests hide the last window.
// Honor that request only while comparing the dummy clock with wall time.
class ScopedAudioTimerResolution
{
public:
    ScopedAudioTimerResolution()
    {
        if (!GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &m_previous, sizeof(m_previous)))
            return;
        PROCESS_POWER_THROTTLING_STATE state{m_previous};
        state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        state.StateMask &= ~static_cast<ULONG>(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION);
        m_changed = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)) != FALSE;
    }

    ~ScopedAudioTimerResolution()
    {
        if (m_changed)
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &m_previous, sizeof(m_previous));
    }

private:
    PROCESS_POWER_THROTTLING_STATE m_previous{PROCESS_POWER_THROTTLING_CURRENT_VERSION, 0U, 0U};
    bool m_changed{};
};
#endif

TEST(AudioRouterTest, OnDemandFocusSwitchDormantToActiveSmoothClockConvergence)
{
#if defined(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)
    const ScopedAudioTimerResolution timerResolution{};
#endif
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    mymedia::audio_sdl::SdlAudioDevice device{};
    EngineRuntime runtime{};
    ASSERT_TRUE(runtime.attachAudioDevice(&device).ok());
    AudioRouter& router{*runtime.audioRouter()};
    router.setMixMode(AudioMixMode::FocusOnly);
    constexpr std::size_t kRoutes{2};
    std::array<stage_b::Session, kRoutes> routes{};
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, routes));
    const stage_b::Session& first{routes.front()};
    const stage_b::Session& second{routes.back()};
    first->setAudioAudible(true);
    second->setAudioAudible(false);
    ASSERT_TRUE(router.start().ok());
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(routes));
    constexpr double kMaximumPresentationGapSec{0.750};
    std::array<double, kRoutes> lastPresented{};
    std::array<double, kRoutes> maxGaps{};
    lastPresented.fill(stage_b::nowSec());
    const auto sample{[&](std::size_t index, double now) {
        const PolledVideoFrame polled{routes[index]->pollDueFrame(now)};
        maxGaps[index] = std::max(maxGaps[index], now - lastPresented[index]);
        if (polled.result == FramePollResult::FrameReady)
            lastPresented[index] = now;
        return polled.masterClockSec;
    }};
    stage_b::playFor(kBeforeSwitch, [&](double now) {
        for (std::size_t index{}; index < routes.size(); ++index)
            sample(index, now);
    });
    const PlaybackSessionStats before{second->stats()};
    EXPECT_EQ(first->stats().audioState, AudioActivationState::Active);
    EXPECT_GT(first->stats().decodedAudioFrames, 0U);
    EXPECT_EQ(before.audioState, AudioActivationState::Dormant);
    EXPECT_EQ(before.decodedAudioFrames, 0U);
    EXPECT_EQ(router.stats().audibleTrackCount, 1U);
    double lastClock{before.masterClockSec};
    double lastTime{stage_b::nowSec()};
    const double switched{lastTime};
    double maxJump{};
    uint64_t warmedFrames{};
    first->setAudioAudible(false);
    second->setAudioAudible(true);
    stage_b::playFor(kAfterSwitch, [&](double now) {
        sample(0U, now);
        const double clock{sample(1U, now)};
        EXPECT_TRUE(std::isfinite(clock));
        maxJump = std::max(maxJump, std::abs(clock - lastClock - (now - lastTime)));
        lastTime = now;
        lastClock = clock;
        if (now - switched <= std::chrono::duration<double>{kConvergence}.count())
            warmedFrames = second->stats().decodedAudioFrames;
    });
    const PlaybackSessionStats after{second->stats()};
    EXPECT_EQ(after.streamEpoch, before.streamEpoch);
    for (std::size_t index{}; index < routes.size(); ++index)
    {
        std::cout << "[Focus] pane=" << index << " maxGapSec=" << maxGaps[index] << std::endl;
        EXPECT_LT(maxGaps[index], kMaximumPresentationGapSec) << "pane=" << index;
    }
    const AudioRouterStats stats{router.stats()};
    std::cout << "[B2] focus clock=" << before.masterClockSec << " -> " << after.masterClockSec
              << " maxJump_s=" << maxJump << " audioFrames=" << warmedFrames << " -> " << after.decodedAudioFrames
              << " audible=" << stats.audibleTrackCount << " callbacks=" << stats.callbackCount << std::endl;
    EXPECT_EQ(first->stats().audioState, AudioActivationState::Dormant);
    EXPECT_EQ(after.audioState, AudioActivationState::Active);
    EXPECT_GT(after.decodedAudioFrames, warmedFrames);
    EXPECT_GT(after.presentedVideoFrames, before.presentedVideoFrames);
    EXPECT_EQ(stats.audibleTrackCount, 1U);
    EXPECT_GT(stats.callbackCount, 0U);
    EXPECT_LE(maxJump, kMaxClockStepSec);
    EXPECT_NEAR(lastClock - before.masterClockSec, lastTime - switched, kMaxClockStepSec + stats.outputLatencySec);
    for (const stage_b::Session& route : routes)
        EXPECT_TRUE(route->status().ok()) << route->status().message;
}

constexpr std::size_t kLimiterBlockFrames{64};
constexpr int16_t kBelowKneeAmplitude{20000};
constexpr int16_t kOverRangeMinAmplitude{29000};
constexpr double kLimiterToleranceLsb{1.0};
constexpr double kLimiterKneeAmplitude{0.90 * static_cast<double>(kFullScale)};
constexpr std::array<std::size_t, 2> kOverRangeTrackCounts{2U, 4U};
constexpr std::array<int16_t, 9> kKneeSweepLevels{28000, 29489, 29490, 29491, 29500, 30000, 31000, 32000, 32767};
constexpr std::array<float, 10> kOverRangeGainSweep{1.05F, 1.10F, 1.20F, 1.40F, 1.60F, 2.00F, 2.50F, 3.00F, 3.50F, 4.00F};
constexpr float kGainFor46339{static_cast<float>(46339.0 / static_cast<double>(kFullScale))};
constexpr auto kStarvedWindow{200ms};

struct LimiterOutput
{
    std::vector<int16_t> samples{};
    std::vector<double> preLimited{};
    AudioRouterStats stats{};
};

std::size_t countRailFrames(const std::vector<int16_t>& samples)
{
    std::size_t rails{};
    for (std::size_t frame{}; frame < samples.size() / kChannels; ++frame)
    {
        const int left{std::abs(static_cast<int>(samples[frame * kChannels]))};
        const int right{std::abs(static_cast<int>(samples[frame * kChannels + 1U]))};
        if (left >= kFullScale || right >= kFullScale)
            ++rails;
    }
    return rails;
}

LimiterOutput renderConstantMix(std::size_t trackCount, int16_t level, float gain = 1.0F)
{
    LimiterOutput result{};
    AudioRouter router{};
    router.setMixMode(AudioMixMode::MixAll);
    AudioPcmChunk chunk{};
    chunk.frameCount = kLimiterBlockFrames;
    chunk.streamEpoch = kInitialEpoch;
    chunk.startMediaPtsSec = kStartPts;
    chunk.endMediaPtsSec = kStartPts + static_cast<double>(kLimiterBlockFrames) / kDefaultAudioSampleRate;
    for (std::size_t frame{}; frame < kLimiterBlockFrames; ++frame)
        std::fill_n(chunk.samples.data() + frame * kChannels, kChannels, level);
    for (std::size_t track{}; track < trackCount; ++track)
    {
        const AudioTrackId id{router.registerTrack()};
        EXPECT_NE(id, kInvalidAudioTrackId);
        if (id == kInvalidAudioTrackId)
            break;
        EXPECT_TRUE(router.tryPushChunk(id, chunk));
        router.setTrackGain(id, gain);
    }
    result.samples.assign(kLimiterBlockFrames * kChannels, 0);
    result.preLimited.assign(kLimiterBlockFrames * kChannels,
        static_cast<double>(level) * static_cast<double>(gain) * std::sqrt(static_cast<double>(trackCount)));
    router.renderBlockForTest(result.samples.data(), kLimiterBlockFrames, kLatencySec);
    result.stats = router.stats();
    return result;
}

LimiterOutput renderFullScaleSineMix(std::size_t trackCount, bool inverted = false)
{
    LimiterOutput result{};
    AudioRouter router{};
    router.setMixMode(AudioMixMode::MixAll);
    AudioPcmChunk chunk{};
    chunk.frameCount = kFadeFrames;
    chunk.streamEpoch = kInitialEpoch;
    chunk.startMediaPtsSec = kStartPts;
    chunk.endMediaPtsSec = kStartPts + static_cast<double>(kFadeFrames) / kDefaultAudioSampleRate;
    std::array<int16_t, kFadeFrames> source{};
    for (std::size_t frame{}; frame < kFadeFrames; ++frame)
    {
        const double phase{2.0 * kPi * kFrequencyHz * static_cast<double>(frame) / kDefaultAudioSampleRate};
        const double value{std::sin(phase) * static_cast<double>(kFullScale) * (inverted ? -1.0 : 1.0)};
        const int16_t sample{static_cast<int16_t>(std::lround(value))};
        source[frame] = sample;
        std::fill_n(chunk.samples.data() + frame * kChannels, kChannels, sample);
    }
    for (std::size_t track{}; track < trackCount; ++track)
    {
        const AudioTrackId id{router.registerTrack()};
        EXPECT_NE(id, kInvalidAudioTrackId);
        if (id == kInvalidAudioTrackId)
            break;
        EXPECT_TRUE(router.tryPushChunk(id, chunk));
    }
    result.samples.assign(kFadeFrames * kChannels, 0);
    result.preLimited.resize(kFadeFrames * kChannels, 0.0);
    const double headroom{1.0 / std::sqrt(static_cast<double>(trackCount))};
    for (std::size_t frame{}; frame < kFadeFrames; ++frame)
    {
        const double pre{static_cast<double>(source[frame]) * static_cast<double>(trackCount) * headroom};
        for (std::size_t channel{}; channel < kChannels; ++channel)
            result.preLimited[frame * kChannels + channel] = pre;
    }
    router.renderBlockForTest(result.samples.data(), kFadeFrames, kLatencySec);
    result.stats = router.stats();
    return result;
}

TEST(AudioRouterTest, LimiterIsContinuousMonotonicAndNonCollapsing)
{
    // Below the knee: a single track at 20000 must stay transparent in both polarities.
    const LimiterOutput belowKnee{renderConstantMix(1U, kBelowKneeAmplitude)};
    const LimiterOutput belowKneeNegative{renderConstantMix(1U, static_cast<int16_t>(-kBelowKneeAmplitude))};
    for (std::size_t frame{}; frame < kLimiterBlockFrames; ++frame)
    {
        EXPECT_EQ(belowKnee.samples[frame * kChannels], belowKnee.samples[frame * kChannels + 1U]);
        EXPECT_EQ(belowKneeNegative.samples[frame * kChannels], belowKneeNegative.samples[frame * kChannels + 1U]);
        EXPECT_NEAR(belowKnee.samples[frame * kChannels], kBelowKneeAmplitude, kLimiterToleranceLsb);
        EXPECT_NEAR(belowKneeNegative.samples[frame * kChannels], -kBelowKneeAmplitude, kLimiterToleranceLsb);
    }
    EXPECT_EQ(countRailFrames(belowKnee.samples), 0U);
    EXPECT_EQ(belowKnee.stats.audibleTrackCount, 1U);
    std::cout << "[B2] limiter below-knee tracks=1 input=" << kBelowKneeAmplitude
              << " output=" << belowKnee.samples.front() << " negative=" << belowKneeNegative.samples.front() << std::endl;

    // Slightly over full-scale: 2 and 4 summed full-scale tracks exceed 32767 after 1/sqrt(N) headroom.
    std::array<int, 2> overPositive{};
    std::array<int, 2> overNegative{};
    for (std::size_t i{}; i < kOverRangeTrackCounts.size(); ++i)
    {
        const std::size_t count{kOverRangeTrackCounts[i]};
        const LimiterOutput positive{renderConstantMix(count, kFullScale)};
        const LimiterOutput negative{renderConstantMix(count, static_cast<int16_t>(-kFullScale))};
        ASSERT_GT(positive.preLimited.front(), kLimiterKneeAmplitude);
        ASSERT_LT(positive.preLimited.front(), 100000.0);
        EXPECT_NEAR(negative.preLimited.front(), -positive.preLimited.front(), 0.5);
        for (std::size_t frame{}; frame < kLimiterBlockFrames; ++frame)
        {
            const int16_t up{positive.samples[frame * kChannels]};
            const int16_t down{negative.samples[frame * kChannels]};
            ASSERT_EQ(up, positive.samples[frame * kChannels + 1U]);
            ASSERT_EQ(down, negative.samples[frame * kChannels + 1U]);
            EXPECT_GT(up, 0);
            EXPECT_LT(down, 0);
            EXPECT_GE(static_cast<int>(up), kOverRangeMinAmplitude);
            EXPECT_LE(static_cast<int>(up), kFullScale);
            EXPECT_GE(std::abs(static_cast<int>(down)), kOverRangeMinAmplitude);
            EXPECT_LE(std::abs(static_cast<int>(down)), kFullScale);
            EXPECT_LE(std::abs(static_cast<int>(up) + static_cast<int>(down)), 1);
        }
        overPositive[i] = positive.samples.front();
        overNegative[i] = negative.samples.front();
        const std::size_t rails{countRailFrames(positive.samples) + countRailFrames(negative.samples)};
        EXPECT_EQ(rails, 0U);
        std::cout << "[B2] limiter over-full tracks=" << count << " pre=" << positive.preLimited.front()
                  << "+/- output=" << overPositive[i] << "/" << overNegative[i] << " railFrames=" << rails << std::endl;
    }

    // 16 full-scale sine tracks: transparent below the knee and bounded away from collapse above it.
    const LimiterOutput sine{renderFullScaleSineMix(kTrackCount)};
    const LimiterOutput sineNegative{renderFullScaleSineMix(kTrackCount, true)};
    const std::array<const LimiterOutput*, 2> sineBlocks{&sine, &sineNegative};
    std::array<int, 2> sinePeaks{};
    std::array<int, 2> sineOverRangeMinimums{};
    std::array<std::size_t, 2> sineRailFrames{};
    std::array<std::size_t, 2> sineOverRangeSamples{};
    for (std::size_t block{}; block < sineBlocks.size(); ++block)
    {
        const LimiterOutput& output{*sineBlocks[block]};
        int peak{};
        int minimum{std::numeric_limits<int>::max()};
        std::size_t overRange{};
        for (std::size_t frame{}; frame < kFadeFrames; ++frame)
        {
            const int16_t value{output.samples[frame * kChannels]};
            const double pre{output.preLimited[frame * kChannels]};
            ASSERT_EQ(value, output.samples[frame * kChannels + 1U]);
            if (std::abs(pre) <= kLimiterKneeAmplitude)
            {
                EXPECT_NEAR(value, pre, kLimiterToleranceLsb);
                continue;
            }
            ++overRange;
            const int magnitude{std::abs(static_cast<int>(value))};
            EXPECT_GT(static_cast<double>(value) * pre, 0.0);
            EXPECT_GE(magnitude, kOverRangeMinAmplitude);
            EXPECT_LE(magnitude, kFullScale);
            if (magnitude >= kFullScale)
                ++sineRailFrames[block];
            peak = std::max(peak, magnitude);
            minimum = std::min(minimum, magnitude);
        }
        sinePeaks[block] = peak;
        sineOverRangeMinimums[block] = overRange > 0U ? minimum : 0;
        sineOverRangeSamples[block] = overRange;
        EXPECT_GT(overRange, 0U);
        EXPECT_EQ(sineRailFrames[block], 0U);
        EXPECT_GE(peak, kOverRangeMinAmplitude);
        EXPECT_LE(peak, kFullScale);
    }
    std::cout << "[B2] limiter sine tracks=" << kTrackCount << " peak=" << sinePeaks[0] << "/" << sinePeaks[1]
              << " overMin=" << sineOverRangeMinimums[0] << "/" << sineOverRangeMinimums[1]
              << " overSamples=" << sineOverRangeSamples[0] << "/" << sineOverRangeSamples[1]
              << " railFrames=" << sineRailFrames[0] << "/" << sineRailFrames[1] << " of " << kFadeFrames << std::endl;

    // Increasing input amplitude must never make the limited output decrease.
    EXPECT_GE(overPositive[0], kBelowKneeAmplitude);
    EXPECT_GE(overPositive[1], overPositive[0]);
    EXPECT_GE(sinePeaks[0], overPositive[1]);
    EXPECT_LE(overNegative[0], -kBelowKneeAmplitude);
    EXPECT_LE(overNegative[1], overNegative[0]);
    EXPECT_LE(-sinePeaks[1], overNegative[1]);

    // Continuity through the knee: transparent below it, bounded and non-decreasing above it.
    int previousOutput{};
    int previousInput{};
    bool firstKnee{true};
    for (const int16_t level : kKneeSweepLevels)
    {
        const LimiterOutput block{renderConstantMix(1U, level)};
        const int value{block.samples.front()};
        if (std::abs(static_cast<double>(level)) <= kLimiterKneeAmplitude)
            EXPECT_NEAR(value, level, kLimiterToleranceLsb);
        else
        {
            EXPECT_LE(value, level);
            EXPECT_GE(value, kOverRangeMinAmplitude);
        }
        if (!firstKnee)
        {
            EXPECT_GE(value, previousOutput);
            EXPECT_LE(value - previousOutput, (static_cast<int>(level) - previousInput) + 1);
        }
        previousOutput = value;
        previousInput = level;
        firstKnee = false;
    }

    // Strict monotonicity across the soft knee and the 32767 -> 32768 full-scale boundary:
    // out(29490) <= out(31000) <= out(32767) <= out(32768) <= out(46339) <= 32767.
    const LimiterOutput kneeEdge{renderConstantMix(1U, 29490)};
    const LimiterOutput kneeUpper{renderConstantMix(1U, 31000)};
    const LimiterOutput fullScaleEdge{renderConstantMix(1U, 32767)};
    const LimiterOutput justOverFull{renderConstantMix(kOverRangeTrackCounts[1], 16384)};
    const LimiterOutput over46339{renderConstantMix(1U, kFullScale, kGainFor46339)};
    EXPECT_NEAR(kneeEdge.preLimited.front(), 29490.0, 0.5);
    EXPECT_NEAR(kneeUpper.preLimited.front(), 31000.0, 0.5);
    EXPECT_NEAR(fullScaleEdge.preLimited.front(), 32767.0, 0.5);
    EXPECT_NEAR(justOverFull.preLimited.front(), 32768.0, 0.5);
    EXPECT_NEAR(over46339.preLimited.front(), 46339.0, 1.0);
    const int out29490{kneeEdge.samples.front()};
    const int out31000{kneeUpper.samples.front()};
    const int out32767{fullScaleEdge.samples.front()};
    const int out32768{justOverFull.samples.front()};
    const int out46339{over46339.samples.front()};
    EXPECT_LE(out29490, out31000);
    EXPECT_LE(out31000, out32767);
    EXPECT_LE(out32767, out32768);
    EXPECT_LE(out32768, out46339);
    EXPECT_LE(out46339, kFullScale);
    EXPECT_GE(out32767, kOverRangeMinAmplitude);
    EXPECT_GE(out32768, kOverRangeMinAmplitude);
    EXPECT_GE(out46339, kOverRangeMinAmplitude);
    const std::size_t justOverFullRails{countRailFrames(justOverFull.samples)};
    EXPECT_EQ(justOverFullRails, 0U);
    std::cout << "[B2] limiter monotonic chain out(29490)=" << out29490 << " out(31000)=" << out31000
              << " out(32767)=" << out32767 << " out(32768)=" << out32768
              << " out(46339)=" << out46339 << " <= " << kFullScale << std::endl;

    // Continuity across the over-range gain sweep and the just-over-full-scale steps.
    int previousGainOutput{};
    bool firstGain{true};
    std::size_t overRangeRails{};
    for (const float gain : kOverRangeGainSweep)
    {
        const LimiterOutput block{renderConstantMix(1U, kFullScale, gain)};
        const int value{block.samples.front()};
        ASSERT_GT(block.preLimited.front(), kLimiterKneeAmplitude);
        EXPECT_GE(value, kOverRangeMinAmplitude);
        EXPECT_LE(value, kFullScale);
        if (!firstGain)
            EXPECT_GE(value, previousGainOutput);
        overRangeRails += countRailFrames(block.samples);
        previousGainOutput = value;
        firstGain = false;
    }
    EXPECT_EQ(overRangeRails, 0U);
    int previousStepOutput{};
    bool firstStep{true};
    for (int level{16384}; level <= 16392; ++level)
    {
        const LimiterOutput block{renderConstantMix(kOverRangeTrackCounts[1], static_cast<int16_t>(level))};
        const int value{block.samples.front()};
        EXPECT_GE(value, kOverRangeMinAmplitude);
        EXPECT_LE(value, kFullScale);
        if (!firstStep)
        {
            EXPECT_GE(value, previousStepOutput);
            EXPECT_LE(value - previousStepOutput, 2);
        }
        previousStepOutput = value;
        firstStep = false;
    }
    std::cout << "[B2] limiter continuity knee=" << kKneeSweepLevels[2] << " justOverFull(pre="
              << justOverFull.preLimited.front() << ")=" << justOverFull.samples.front()
              << " gainSweepMinMax=" << renderConstantMix(1U, kFullScale, kOverRangeGainSweep.front()).samples.front()
              << "/" << previousGainOutput << " railFrames=" << justOverFullRails << std::endl;
}

TEST(AudioRouterTest, RealDeviceCallbackCountsUnderrunsWhenStarved)
{
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    mymedia::audio_sdl::SdlAudioDevice device{};
    AudioRouter router{};
    ASSERT_TRUE(router.attachDevice(&device).ok());
    router.setMixMode(AudioMixMode::FocusOnly);
    const AudioTrackId track{router.registerTrack()};
    ASSERT_NE(track, kInvalidAudioTrackId);
    router.setFocusTrack(track);
    router.setTrackMuted(track, false);
    router.setTrackPaused(track, false);
    // No chunks are pushed: the active focus track must be reported as starved by the
    // real device callback path (invokeCallbacks == false).
    const mymedia::base::Status started{router.start()};
    ASSERT_TRUE(started.ok()) << started.message;
    std::this_thread::sleep_for(kStarvedWindow);
    router.stop();
    const AudioRouterStats stats{router.stats()};
    std::cout << "[B2] starved real-device callbacks=" << stats.callbackCount
              << " underruns=" << stats.underrunCount << " window_ms="
              << std::chrono::duration_cast<std::chrono::milliseconds>(kStarvedWindow).count()
              << " active=" << stats.activeTrackCount << " audible=" << stats.audibleTrackCount
              << " latency_s=" << stats.outputLatencySec << std::endl;
    EXPECT_GT(stats.callbackCount, 0U);
    EXPECT_GT(stats.underrunCount, 0U);
    EXPECT_LE(stats.underrunCount, stats.callbackCount);
    EXPECT_EQ(stats.activeTrackCount, 1U);
    EXPECT_EQ(stats.audibleTrackCount, 1U);
}
} // namespace
