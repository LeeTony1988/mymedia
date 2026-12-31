#include <stdexcept>
#include <gtest/gtest.h>
#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <mymedia/engine/player.h>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace mymedia;
using mymedia::audio_sdl::SdlAudioOutput;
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
constexpr std::chrono::seconds kConcurrentProducerTimeout{1};
constexpr std::chrono::seconds kDrainTimeout{3};
constexpr std::chrono::milliseconds kPlaybackSlice{15};
constexpr std::size_t kConcurrentControlIterations{40};
constexpr std::chrono::milliseconds kConcurrentControlPause{2};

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
    void record(double ptsSec, engine::StreamEpoch epoch)
    {
        std::lock_guard lock{m_mutex};
        m_pts.push_back(ptsSec);
        m_epochs.push_back(epoch);
        m_changed.notify_all();
    }

    bool waitForEpoch(engine::StreamEpoch epoch)
    {
        std::unique_lock lock{m_mutex};
        return m_changed.wait_for(lock, kOperationTimeout, [&] {
            return !m_epochs.empty() && m_epochs.back() == epoch;
        });
    }

    std::vector<engine::StreamEpoch> epochs() const
    {
        std::lock_guard lock{m_mutex};
        return m_epochs;
    }

    std::vector<double> pts() const
    {
        std::lock_guard lock{m_mutex};
        return m_pts;
    }

private:
    mutable std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::vector<double> m_pts{};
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
        m_ownsAudio = true;
    }

    bool m_ownsAudio{};

    void TearDown() override
    {
        if (m_ownsAudio)
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
        EXPECT_EQ(SDL_WasInit(SDL_INIT_AUDIO), 0U);
        SDL_Quit();
    }
};

TEST_F(SdlAudioOutputTest, ThrowingClockAndDrainCallbacksCanCloseAndReopen)
{
    SdlAudioOutput audio{};
    for (const bool clock : {true, false})
    {
        std::promise<void> called{};
        const auto fail{[&] {
            called.set_value();
            throw std::runtime_error{"Audio callback failed"};
        }};
        ASSERT_TRUE(audio.open({}, [&](double, engine::StreamEpoch) { if (clock) fail(); }).ok());
        audio.setDrainCallback([&](engine::StreamEpoch) { if (!clock) fail(); });
        ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
        audio.markEof(engine::kInitialEpoch);
        audio.start();
        EXPECT_EQ(called.get_future().wait_for(kDrainTimeout), std::future_status::ready);
        audio.close();
    }
    ASSERT_TRUE(audio.open({}, {}).ok());
    audio.close();
}

TEST_F(SdlAudioOutputTest, DrainsPartialBuffersAndReportsPlaybackPosition)
{
    std::vector<double> timestamps{};
    timestamps.reserve(3);
    SdlAudioOutput audio{};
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

TEST_F(SdlAudioOutputTest, PlaybackSpeedSingleAndMixedRateCallbacks)
{
    constexpr int kCallbackSamples{kSmallFrameSampleCount};
    constexpr int kHalfCallback{kCallbackSamples / 2};
    constexpr double kPeriodSec{static_cast<double>(kCallbackSamples) / engine::kDefaultAudioSampleRate};
    constexpr double kFastRate{2.0};
    constexpr double kSlowRate{0.5};
    constexpr double kClockToleranceSec{1e-6};
    constexpr std::size_t kExpectedCallbacks{2};
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&](double pts, engine::StreamEpoch epoch) { recorder.record(pts, epoch); }).ok());
    engine::AudioFrame slow{makeAudioFrame(engine::kInitialEpoch, kCallbackSamples, kInitialFramePtsSec)};
    slow.playbackRate = kSlowRate;
    constexpr double kMixedStart{kInitialFramePtsSec + kPeriodSec * kSlowRate};
    engine::AudioFrame normal{makeAudioFrame(engine::kInitialEpoch, kHalfCallback, kMixedStart)};
    engine::AudioFrame fast{makeAudioFrame(engine::kInitialEpoch, kCallbackSamples - kHalfCallback,
        kMixedStart + static_cast<double>(kHalfCallback) / engine::kDefaultAudioSampleRate)};
    fast.playbackRate = kFastRate;
    ASSERT_TRUE(audio.pushFrame(std::move(slow)));
    ASSERT_TRUE(audio.pushFrame(std::move(normal)));
    ASSERT_TRUE(audio.pushFrame(std::move(fast)));
    audio.start();
    std::future<void> drain{std::async(std::launch::async, [&] { audio.setEof(engine::kInitialEpoch); })};
    EXPECT_EQ(drain.wait_for(kDrainTimeout), std::future_status::ready);
    audio.abort();
    drain.get();
    audio.close();
    const std::vector<double> pts{recorder.pts()};
    ASSERT_EQ(pts.size(), kExpectedCallbacks);
    EXPECT_NEAR(pts.front(), kInitialFramePtsSec - kPeriodSec * kSlowRate, kClockToleranceSec);
    // The copied span has two rates. Only the extra device period uses the last rate.
    EXPECT_NEAR(pts.back(), kMixedStart - kPeriodSec * kFastRate, kClockToleranceSec);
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
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok())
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

TEST_F(SdlAudioOutputTest, OpenedDeviceStaysPausedUntilStartAndReopenResetsCleanly)
{
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok())
        << SDL_GetError();
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));

    std::this_thread::sleep_for(kPauseObservation);
    EXPECT_EQ(audio.playedBytes(), 0u);
    EXPECT_TRUE(recorder.epochs().empty());

    audio.start();
    std::future<void> firstDrain{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status firstDrainStatus{firstDrain.wait_for(kDrainTimeout)};
    if (firstDrainStatus != std::future_status::ready)
        audio.abort();
    firstDrain.get();
    ASSERT_EQ(firstDrainStatus, std::future_status::ready);
    EXPECT_GT(audio.playedBytes(), 0u);
    const std::size_t callbacksAfterFirstDrain{recorder.epochs().size()};
    EXPECT_GT(callbacksAfterFirstDrain, 0u);

    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok())
        << SDL_GetError();
    EXPECT_EQ(audio.playedBytes(), 0u);
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kFreshFramePtsSec)));
    audio.start();
    std::future<void> secondDrain{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status secondDrainStatus{secondDrain.wait_for(kDrainTimeout)};
    if (secondDrainStatus != std::future_status::ready)
        audio.abort();
    secondDrain.get();
    ASSERT_EQ(secondDrainStatus, std::future_status::ready);
    EXPECT_GT(audio.playedBytes(), 0u);
    EXPECT_GT(recorder.epochs().size(), callbacksAfterFirstDrain);
    audio.close();
}

TEST_F(SdlAudioOutputTest, FlushClearsPcmUnblocksBlockedPushAndAcceptsNewEpoch)
{
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok())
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

    // Exercise flush interruption during active playback. Paused EOF is
    // nonblocking and retains PCM for a later resume.
    for (std::size_t index{1}; index < kExpectedAudioSlotCount; ++index)
        ASSERT_TRUE(audio.tryPushFrame(makeAudioFrame(kSecondEpoch, kLargeFrameSampleCount, kPausedFramePtsSec)));
    audio.start();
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

TEST_F(SdlAudioOutputTest, MarkEofWakesBlockedPushOnFullPausedQueue)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    const engine::AudioFrame frame{makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)};
    for (std::size_t i{}; i < kExpectedAudioSlotCount; ++i)
        ASSERT_TRUE(audio.tryPushFrame(frame));
    std::future<bool> blocked{std::async(std::launch::async, [&] { return audio.pushFrame(frame); })};
    EXPECT_EQ(blocked.wait_for(kBlockedObservation), std::future_status::timeout);
    audio.markEof(engine::kInitialEpoch);
    const std::future_status status{blocked.wait_for(kOperationTimeout)};
    if (status != std::future_status::ready)
        audio.abort();
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_FALSE(blocked.get());
    EXPECT_EQ(audio.playedBytes(), 0U);
}

TEST_F(SdlAudioOutputTest, StaleFlushNeverRewindsEpochAndReopenResetsIt)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    audio.flush(kThirdEpoch);
    audio.flush(kSecondEpoch);
    EXPECT_FALSE(audio.tryPushFrame(makeAudioFrame(kSecondEpoch, kSmallFrameSampleCount, kPausedFramePtsSec)));
    EXPECT_TRUE(audio.tryPushFrame(makeAudioFrame(kThirdEpoch, kSmallFrameSampleCount, kFreshFramePtsSec)));
    ASSERT_TRUE(audio.open({}, {}).ok());
    EXPECT_TRUE(audio.tryPushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
}

TEST_F(SdlAudioOutputTest, ReentrantEofAndConcurrentCloseWaitForNotifier)
{
    std::promise<void> entered{}, release{};
    std::atomic<bool> first{true};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&](double, engine::StreamEpoch epoch) {
        if (!first.exchange(false))
            return;
        audio.setEof(epoch);
        entered.set_value();
        release.get_future().wait_for(kDrainTimeout);
        audio.close();
    }).ok());
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kLargeFrameSampleCount, kInitialFramePtsSec)));
    audio.start();
    const std::future_status reached{entered.get_future().wait_for(kOperationTimeout)};
    if (reached != std::future_status::ready)
        audio.abort();
    ASSERT_EQ(reached, std::future_status::ready);
    std::future<void> closer{std::async(std::launch::async, [&] { audio.close(); })};
    std::future<void> waiter{std::async(std::launch::async, [&] { audio.close(); })};
    EXPECT_EQ(closer.wait_for(kBlockedObservation), std::future_status::timeout);
    EXPECT_EQ(waiter.wait_for(kBlockedObservation), std::future_status::timeout);
    EXPECT_FALSE(audio.open({}, {}).ok());
    release.set_value();
    EXPECT_EQ(closer.wait_for(kDrainTimeout), std::future_status::ready);
    EXPECT_EQ(waiter.wait_for(kDrainTimeout), std::future_status::ready);
}

TEST_F(SdlAudioOutputTest, ReopenRejectsBlockedPushWithReusedInitialEpoch)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    const engine::AudioFrame frame{makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)};
    for (std::size_t i{}; i < kExpectedAudioSlotCount; ++i)
        ASSERT_TRUE(audio.tryPushFrame(frame));
    std::future<bool> blocked{std::async(std::launch::async, [&] { return audio.pushFrame(frame); })};
    EXPECT_EQ(blocked.wait_for(kBlockedObservation), std::future_status::timeout);
    ASSERT_TRUE(audio.open({}, {}).ok());
    const std::future_status status{blocked.wait_for(kOperationTimeout)};
    if (status != std::future_status::ready)
        audio.abort();
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_FALSE(blocked.get());
    for (std::size_t i{}; i < kExpectedAudioSlotCount; ++i)
        EXPECT_TRUE(audio.tryPushFrame(frame));
}

TEST_F(SdlAudioOutputTest, StopInterruptsEofAndPausedEofPreservesFramesForResume)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    for (std::size_t i{}; i < kExpectedAudioSlotCount; ++i)
        ASSERT_TRUE(audio.tryPushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
    audio.start();
    const auto eof{[&] { audio.setEof(engine::kInitialEpoch); }};
    std::future<void> active{std::async(std::launch::async, eof)};
    EXPECT_EQ(active.wait_for(kBlockedObservation), std::future_status::timeout);
    audio.stop();
    const auto expectReady{[&](std::future<void> result) {
        const std::future_status status{result.wait_for(kDrainTimeout)};
        if (status != std::future_status::ready)
            audio.abort();
        EXPECT_EQ(status, std::future_status::ready);
        result.get();
    }};
    expectReady(std::move(active));
    expectReady(std::async(std::launch::async, eof));
    EXPECT_FALSE(audio.isEofDrained(engine::kInitialEpoch));
    audio.start();
    expectReady(std::async(std::launch::async, eof));
    EXPECT_EQ(audio.playedBytes(), kExpectedAudioSlotCount * kSmallFrameByteCount);
}

TEST_F(SdlAudioOutputTest, OpenOwnsExactlyOneAudioSubsystemReference)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    m_ownsAudio = false;
    EXPECT_NE(SDL_WasInit(SDL_INIT_AUDIO), 0U);
    audio.close();
    EXPECT_EQ(SDL_WasInit(SDL_INIT_AUDIO), 0U);
    ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
    ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
    audio.close();
    EXPECT_EQ(SDL_WasInit(SDL_INIT_AUDIO), 0U);

    ASSERT_EQ(SDL_InitSubSystem(SDL_INIT_AUDIO), 0);
    ASSERT_TRUE(audio.open({}, {}).ok());
    SdlAudioOutput other{};
    // The dummy driver exposes only one default device.
    EXPECT_EQ(other.open({}, {}).code, base::ErrorCode::OpenFailed);
    other.close();
    audio.close();
    EXPECT_NE(SDL_WasInit(SDL_INIT_AUDIO), 0U);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    EXPECT_EQ(SDL_WasInit(SDL_INIT_AUDIO), 0U);
}

TEST_F(SdlAudioOutputTest, ConcurrentDrainReplacementAndSlowCallbacksRunOffAudioThread)
{
    std::promise<std::thread::id> firstClock{};
    std::future<std::thread::id> clockId{firstClock.get_future()};
    std::promise<void> release{};
    std::future<void> resume{release.get_future()};
    std::promise<std::thread::id> drained{};
    std::future<std::thread::id> drainId{drained.get_future()};
    bool first{true};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&](double, engine::StreamEpoch) {
        if (std::exchange(first, false))
        {
            firstClock.set_value(std::this_thread::get_id());
            resume.wait_for(kDrainTimeout);
        }
    }).ok());
    const auto callback{[&](engine::StreamEpoch) { drained.set_value(std::this_thread::get_id()); }};
    audio.setDrainCallback(callback);
    for (std::size_t i{}; i < kExpectedAudioSlotCount; ++i)
        ASSERT_TRUE(audio.tryPushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
    audio.markEof(engine::kInitialEpoch);
    audio.start();
    ASSERT_EQ(clockId.wait_for(kOperationTimeout), std::future_status::ready);
    const uint64_t before{audio.playedBytes()};
    const auto deadline{std::chrono::steady_clock::now() + kOperationTimeout};
    while (audio.playedBytes() == before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kConcurrentControlPause);
    // SDL continues consuming while the clock callback is deliberately blocked.
    EXPECT_GT(audio.playedBytes(), before);
    release.set_value();
    std::atomic<bool> stop{};
    std::thread setter{[&] {
        while (!stop.load())
        {
            audio.setDrainCallback(callback);
            std::this_thread::yield();
        }
    }};
    const std::future_status status{drainId.wait_for(kDrainTimeout)};
    stop = true;
    setter.join();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(clockId.get(), drainId.get());
    audio.close();
}

TEST_F(SdlAudioOutputTest, DrainCallbackCanCloseItsOwnDevice)
{
    std::promise<void> closed{};
    std::future<void> done{closed.get_future()};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok());
    audio.setDrainCallback([&](engine::StreamEpoch) {
        audio.close();
        closed.set_value();
    });
    ASSERT_TRUE(audio.tryPushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
    audio.markEof(engine::kInitialEpoch);
    audio.start();
    ASSERT_EQ(done.wait_for(kDrainTimeout), std::future_status::ready);
    ASSERT_TRUE(audio.open({}, {}).ok());
}

TEST_F(SdlAudioOutputTest, RapidFlushDuringActivePlaybackReportsValidEpochsWithoutDeadlock)
{
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok())
        << SDL_GetError();
    audio.start();
    for (std::size_t index{0}; index < kRapidFlushEpochCount; ++index)
    {
        const engine::StreamEpoch epoch{engine::kInitialEpoch + static_cast<engine::StreamEpoch>(index)};
        ASSERT_TRUE(audio.pushFrame(makeAudioFrame(epoch, kSmallFrameSampleCount, static_cast<double>(index))));
        if (epoch == kRapidFlushLastEpoch)
        {
            ASSERT_TRUE(recorder.waitForEpoch(epoch));
        }
        else
            std::this_thread::sleep_for(kPlaybackSlice);
        audio.flush(epoch + kEpochIncrement);
    }
    audio.close();

    const std::vector<engine::StreamEpoch> epochs{recorder.epochs()};
    ASSERT_FALSE(epochs.empty());
    for (const engine::StreamEpoch epoch : epochs)
    {
        EXPECT_GE(epoch, engine::kInitialEpoch);
        EXPECT_LE(epoch, kRapidFlushLastEpoch);
        EXPECT_NE(epoch, engine::kInvalidEpoch);
    }
}

TEST_F(SdlAudioOutputTest, ConcurrentSetPausedFlushAndCloseDoesNotDeadlock)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
    audio.start();

    std::atomic<bool> stopProducer{false};
    std::atomic<engine::StreamEpoch> currentEpoch{engine::kInitialEpoch};
    std::promise<void> producerFinishedPromise{};
    std::future<void> producerFinished{producerFinishedPromise.get_future()};
    std::thread producer{[&audio, &currentEpoch, &producerFinishedPromise, &stopProducer] {
        std::size_t frameIndex{0};
        while (!stopProducer.load())
        {
            const engine::StreamEpoch epoch{currentEpoch.load()};
            const double ptsSec{static_cast<double>(frameIndex)};
            audio.pushFrame(makeAudioFrame(epoch, kSmallFrameSampleCount, ptsSec));
            ++frameIndex;
        }
        producerFinishedPromise.set_value();
    }};

    for (std::size_t index{0}; index < kConcurrentControlIterations; ++index)
    {
        audio.setPaused(index % 2 == 0);
        const engine::StreamEpoch nextEpoch{engine::kInitialEpoch + static_cast<engine::StreamEpoch>(index + 1)};
        currentEpoch.store(nextEpoch);
        audio.flush(nextEpoch);
        std::this_thread::sleep_for(kConcurrentControlPause);
    }
    audio.close();
    stopProducer.store(true);
    const std::future_status producerStatus{producerFinished.wait_for(kConcurrentProducerTimeout)};
    if (producerStatus != std::future_status::ready)
        audio.abort();
    producer.join();

    EXPECT_EQ(producerStatus, std::future_status::ready);
    audio.close();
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
TEST_F(SdlAudioOutputTest, MutedPlaybackConsumesFramesAndAdvancesClock)
{
    ClockUpdateRecorder recorder{};
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, [&recorder](double ptsSec, engine::StreamEpoch epoch) { recorder.record(ptsSec, epoch); }).ok()) << SDL_GetError();
    audio.setMuted(true);
    ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kLargeFrameSampleCount, kInitialFramePtsSec)));
    audio.start();
    std::future<void> eof{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
    const std::future_status status{eof.wait_for(kDrainTimeout)};
    if (status != std::future_status::ready)
        audio.abort();
    eof.get();
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_EQ(audio.playedBytes(), kLargeFrameByteCount);
    const std::vector<engine::StreamEpoch> epochs{recorder.epochs()};
    const std::vector<double> pts{recorder.pts()};
    ASSERT_GT(epochs.size(), 1U);
    ASSERT_EQ(epochs.size(), pts.size());
    for (std::size_t index{0}; index < epochs.size(); ++index)
    {
        EXPECT_EQ(epochs[index], engine::kInitialEpoch);
        EXPECT_TRUE(std::isfinite(pts[index]));
        if (index > 0)
            EXPECT_GT(pts[index], pts[index - 1]);
    }
    audio.close();
}

TEST_F(SdlAudioOutputTest, ClampsVolumeBoundariesAndDrainsNormally)
{
    for (const float volume : {-0.5F, 0.0F, 0.5F, 1.0F, 2.0F})
    {
        SdlAudioOutput audio{};
        ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
        audio.setVolume(volume);
        ASSERT_TRUE(audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, kInitialFramePtsSec)));
        audio.start();
        std::future<void> eof{std::async(std::launch::async, [&audio] { audio.setEof(engine::kInitialEpoch); })};
        const std::future_status status{eof.wait_for(kDrainTimeout)};
        if (status != std::future_status::ready)
            audio.abort();
        eof.get();
        EXPECT_EQ(status, std::future_status::ready);
        EXPECT_EQ(audio.playedBytes(), kSmallFrameByteCount);
        audio.close();
    }
}

TEST_F(SdlAudioOutputTest, ConcurrentVolumeAndMuteChangesDoNotDeadlock)
{
    SdlAudioOutput audio{};
    ASSERT_TRUE(audio.open({}, {}).ok()) << SDL_GetError();
    audio.start();
    std::atomic<bool> stop{false};
    std::thread producer{[&audio, &stop] {
        std::size_t index{0};
        while (!stop.load(std::memory_order_relaxed))
        {
            audio.pushFrame(makeAudioFrame(engine::kInitialEpoch, kSmallFrameSampleCount, static_cast<double>(index)));
            ++index;
        }
    }};
    for (std::size_t index{0}; index < kConcurrentControlIterations; ++index)
    {
        audio.setVolume(static_cast<float>(index % 7) / 6.0F);
        audio.setMuted(index % 2 == 0);
        std::this_thread::sleep_for(kConcurrentControlPause);
    }
    stop.store(true, std::memory_order_relaxed);
    audio.close();
    producer.join();
    EXPECT_GT(audio.playedBytes(), 0u);
}
} // namespace
