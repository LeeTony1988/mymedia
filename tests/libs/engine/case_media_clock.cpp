#include <gtest/gtest.h>
#include <atomic>
#include <cmath>
#include <future>
#include <limits>
#include <thread>
#include "media_clock.h"

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;

constexpr double kStartPtsSec{10.0};
constexpr std::chrono::milliseconds kRunningInterval{20ms};
constexpr std::chrono::milliseconds kPauseInterval{40ms};
constexpr double kMinProgressSec{0.015};
constexpr double kResumeToleranceSec{0.025};
constexpr StreamEpoch kSeekEpoch{2};
constexpr StreamEpoch kReplayEpoch{3};
constexpr double kSeekPtsSec{5.0};
constexpr double kSeekUpperBoundSec{6.0};
constexpr double kRejectedPtsSec{99.0};
constexpr double kAcceptedPtsSec{12.0};
constexpr double kPausedUpdateSec{50.0};
constexpr double kExternalPtsSec{8.0};
constexpr double kStaleAudioPtsSec{1.0};
constexpr double kAudioPtsSec{8.5};
constexpr std::chrono::milliseconds kSyncPauseInterval{30ms};
constexpr StreamEpoch kLastEpoch{4000};
constexpr double kEpochStrideSec{60.0};
constexpr double kUpdateOffsetSec{30.0};
constexpr double kStaleMarkerSec{-1.0};

constexpr double kHalfRate{0.5};
constexpr double kDoubleRate{2.0};
constexpr double kStepSec{1.0};
constexpr double kLongStepSec{2.0};
constexpr double kTimeOrigin{0.0};
constexpr double kSlopeToleranceSec{1e-6};
// setRate and setPaused include real elapsed time since the last external sample.
constexpr double kAnchorToleranceSec{0.001};

TEST(MediaClockTest, PlaybackSpeedClk01LinearExtrapolation)
{
    constexpr double kRates[]{kHalfRate, kDefaultPlaybackRate, 1.5, kDoubleRate, 3.5};
    for (double rate : kRates)
    {
        SCOPED_TRACE(rate);
        MediaClock clock{};
        clock.setRate(rate);
        clock.setPts(kStartPtsSec);
        const double initial{clock.getTimeSec(kTimeOrigin)};
        EXPECT_NEAR(initial, kStartPtsSec, kAnchorToleranceSec);
        EXPECT_NEAR(clock.getTimeSec(kLongStepSec), initial + kLongStepSec * rate, kSlopeToleranceSec);
    }
}

TEST(MediaClockTest, PlaybackSpeedClk02RunningContinuity)
{
    constexpr double kSwitchPts{11.0};
    constexpr double kSecondPts{13.0};
    constexpr double kFinalPts{14.0};
    MediaClock clock{};
    clock.setPts(kStartPtsSec);
    clock.getTimeSec(kTimeOrigin);
    const double first{clock.getTimeSec(kStepSec)};
    clock.setRate(kDoubleRate);
    const double afterFirst{clock.getTimeSec(kStepSec)};
    EXPECT_NEAR(first, kSwitchPts, kAnchorToleranceSec);
    EXPECT_NEAR(afterFirst, first, kAnchorToleranceSec);
    const double second{clock.getTimeSec(kLongStepSec)};
    clock.setRate(kHalfRate);
    const double afterSecond{clock.getTimeSec(kLongStepSec)};
    EXPECT_NEAR(second, kSecondPts, kAnchorToleranceSec);
    EXPECT_NEAR(afterSecond, second, kAnchorToleranceSec);
    EXPECT_NEAR(clock.getTimeSec(kLongStepSec + kLongStepSec), kFinalPts, kAnchorToleranceSec);
}

TEST(MediaClockTest, PlaybackSpeedClk03PausedSwitchAndResume)
{
    MediaClock clock{};
    clock.setPts(kStartPtsSec);
    clock.getTimeSec(kTimeOrigin);
    const double before{clock.getTimeSec(kStepSec)};
    clock.setPaused(true);
    const double frozen{clock.getTimeSec()};
    EXPECT_NEAR(frozen, before, kAnchorToleranceSec);
    clock.setRate(kDoubleRate);
    EXPECT_EQ(clock.getTimeSec(kLongStepSec), frozen);
    clock.setRate(kHalfRate);
    constexpr double kResumeTime{kLongStepSec + kStepSec};
    EXPECT_EQ(clock.getTimeSec(kResumeTime), frozen);
    clock.setPaused(false);
    const double resumed{clock.getTimeSec(kResumeTime)};
    EXPECT_NEAR(resumed, frozen, kAnchorToleranceSec);
    EXPECT_NEAR(clock.getTimeSec(kResumeTime + kLongStepSec), resumed + kLongStepSec * kHalfRate, kSlopeToleranceSec);
}

TEST(MediaClockTest, PlaybackSpeedClk04EpochAndValidation)
{
    constexpr double kRetainedRate{1.75};
    constexpr double kInvalidRates[]{0.0, -1.0, 0.05, 16.1, std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::infinity()};
    SyncClockSet clocks{};
    clocks.setRate(kRetainedRate);
    clocks.resetForEpoch(kSeekEpoch, kSeekPtsSec, false);
    EXPECT_EQ(clocks.rate(), kRetainedRate);
    EXPECT_EQ(clocks.m_audioClock.rate(), kRetainedRate);
    MediaClock& clock{clocks.m_externalClock};
    EXPECT_EQ(clock.rate(), kRetainedRate);
    const double initial{clock.getTimeSec(kTimeOrigin)};
    EXPECT_NEAR(initial, kSeekPtsSec, kAnchorToleranceSec);
    EXPECT_NEAR(clock.getTimeSec(kStepSec), initial + kStepSec * kRetainedRate, kSlopeToleranceSec);
    for (double invalid : kInvalidRates)
    {
        clocks.setRate(invalid);
        EXPECT_EQ(clock.rate(), kRetainedRate);
        EXPECT_EQ(clocks.m_audioClock.rate(), kRetainedRate);
    }
    clock.reset();
    EXPECT_EQ(clock.rate(), kDefaultPlaybackRate);
}

TEST(MediaClockTest, ExtrapolatesAndResets)
{
    MediaClock clock{};
    EXPECT_FALSE(clock.isValid());
    EXPECT_FALSE(isValidPts(clock.getTimeSec()));
    const std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    clock.setPts(7.0);
    std::this_thread::sleep_for(25ms);
    const double value{clock.getTimeSec()};
    EXPECT_GE(value, 7.020);
    EXPECT_NEAR(value, 7 + std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 0.02);
    clock.reset();
    EXPECT_FALSE(clock.isValid());
}

TEST(MediaClockTest, SelectsAudioThenFallsBackToExternal)
{
    SyncClockSet clocks{};
    EXPECT_FALSE(isValidPts(clocks.masterTimeSec()));
    clocks.m_externalClock.setPts(2);
    EXPECT_NEAR(clocks.masterTimeSec(), 2, 0.1);
    clocks.m_audioClock.setPts(11);
    EXPECT_NEAR(clocks.masterTimeSec(), 11, 0.1);
    clocks.m_audioClock.reset();
    EXPECT_NEAR(clocks.masterTimeSec(), 2, 0.1);
    EXPECT_EQ(AudioSpec{}.bytesPerSec(), 192000);
}

TEST(MediaClockTest, InvalidPtsClearsValidityAndFallsBackToExternal)
{
    MediaClock clock{};
    clock.setPts(4.0);
    EXPECT_TRUE(clock.isValid());
    EXPECT_TRUE(isValidPts(clock.getTimeSec()));
    clock.setPts(kInvalidPts);
    EXPECT_FALSE(clock.isValid());
    EXPECT_FALSE(isValidPts(clock.getTimeSec()));

    SyncClockSet clocks{};
    clocks.m_externalClock.setPts(1.0);
    clocks.m_audioClock.setPts(3.0);
    EXPECT_NEAR(clocks.masterTimeSec(), 3.0, 0.1);
    clocks.m_audioClock.setPts(kInvalidPts);
    EXPECT_FALSE(clocks.m_audioClock.isValid());
    EXPECT_NEAR(clocks.masterTimeSec(), 1.0, 0.1);
}

TEST(MediaClockTest, ConcurrentSetReadResetRemainsSafe)
{
    MediaClock clock{};
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};

    std::thread writerA{[&clock]() {
        for (int i{0}; i < 4000; ++i)
            clock.setPts(static_cast<double>(i + 1) * 0.001);
    }};
    std::thread writerB{[&clock]() {
        for (int i{0}; i < 4000; ++i)
        {
            if ((i % 2) == 0)
                clock.setPts(kInvalidPts);
            else
                clock.reset();
            if ((i % 13) == 0)
                clock.setPts(static_cast<double>(i) * 0.0005);
        }
    }};
    auto reader{[&clock, &stop, &failed]() {
        while (!stop.load())
        {
            const double time{clock.getTimeSec()};
            if (isValidPts(time))
            {
                if (time < 0.0)
                    failed.store(true);
            }
            else if (!std::isnan(time))
            {
                failed.store(true);
            }
            (void)clock.isValid();
            std::this_thread::yield();
        }
    }};
    std::thread readerA{reader};
    std::thread readerB{reader};

    writerA.join();
    writerB.join();
    stop.store(true);
    readerA.join();
    readerB.join();

    EXPECT_FALSE(failed.load());
    clock.setPts(5.0);
    EXPECT_TRUE(clock.isValid());
    EXPECT_GE(clock.getTimeSec(), 5.0);
}

TEST(MediaClockTest, PauseFreezesTimeAndResumeContinuesWithoutJump)
{
    MediaClock clock{};
    clock.setPts(kStartPtsSec);
    std::this_thread::sleep_for(kRunningInterval);
    clock.setPaused(true);
    const double frozen{clock.getTimeSec()};
    EXPECT_GE(frozen, kStartPtsSec + kMinProgressSec);
    std::this_thread::sleep_for(kPauseInterval);
    EXPECT_EQ(clock.getTimeSec(), frozen);
    EXPECT_TRUE(clock.isPaused());
    EXPECT_TRUE(clock.isValid());
    clock.setPaused(true);
    EXPECT_EQ(clock.getTimeSec(), frozen);

    clock.setPaused(false);
    const double resumed{clock.getTimeSec()};
    EXPECT_FALSE(clock.isPaused());
    EXPECT_GE(resumed, frozen);
    EXPECT_LT(resumed, frozen + kResumeToleranceSec);
    std::this_thread::sleep_for(kRunningInterval);
    EXPECT_GE(clock.getTimeSec(), frozen + kMinProgressSec);
}

TEST(MediaClockTest, EpochFilteringRejectsStaleAndPausedUpdates)
{
    MediaClock clock{};
    clock.resetForEpoch(kSeekEpoch, kSeekPtsSec, false);
    EXPECT_EQ(clock.epoch(), kSeekEpoch);
    EXPECT_FALSE(clock.isPaused());
    EXPECT_GE(clock.getTimeSec(), kSeekPtsSec);
    clock.setPts(kRejectedPtsSec, kInitialEpoch);
    EXPECT_LT(clock.getTimeSec(), kSeekUpperBoundSec);
    clock.setPts(kRejectedPtsSec, kReplayEpoch);
    EXPECT_LT(clock.getTimeSec(), kSeekUpperBoundSec);
    clock.setPts(kAcceptedPtsSec, kSeekEpoch);
    EXPECT_GE(clock.getTimeSec(), kAcceptedPtsSec);

    clock.setPaused(true);
    const double frozen{clock.getTimeSec()};
    clock.setPts(kPausedUpdateSec, kSeekEpoch);
    EXPECT_EQ(clock.getTimeSec(), frozen);
}

TEST(MediaClockTest, SyncClockSetResetForEpochAndPausedFallback)
{
    SyncClockSet clocks{};
    clocks.m_audioClock.setPts(kStaleAudioPtsSec);
    clocks.resetForEpoch(kReplayEpoch, kExternalPtsSec, true);
    EXPECT_FALSE(clocks.m_audioClock.isValid());
    EXPECT_TRUE(clocks.m_externalClock.isValid());
    EXPECT_TRUE(clocks.m_audioClock.isPaused());
    EXPECT_TRUE(clocks.m_externalClock.isPaused());
    EXPECT_EQ(clocks.masterTimeSec(), kExternalPtsSec);
    std::this_thread::sleep_for(kSyncPauseInterval);
    EXPECT_EQ(clocks.masterTimeSec(), kExternalPtsSec);
    clocks.m_audioClock.setPts(kStaleAudioPtsSec, kSeekEpoch);
    EXPECT_FALSE(clocks.m_audioClock.isValid());
    EXPECT_EQ(clocks.masterTimeSec(), kExternalPtsSec);

    clocks.setPaused(false);
    clocks.m_audioClock.setPts(kStaleAudioPtsSec, kSeekEpoch);
    EXPECT_FALSE(clocks.m_audioClock.isValid());
    clocks.m_audioClock.setPts(kAudioPtsSec, kReplayEpoch);
    EXPECT_TRUE(clocks.m_audioClock.isValid());
    EXPECT_GE(clocks.masterTimeSec(), kAudioPtsSec);
    clocks.setPaused(true);
    const double frozen{clocks.masterTimeSec()};
    EXPECT_GE(frozen, kAudioPtsSec);
    std::this_thread::sleep_for(kSyncPauseInterval);
    EXPECT_EQ(clocks.masterTimeSec(), frozen);
}

TEST(MediaClockTest, ConcurrentEpochSwitchPauseAndReadSafety)
{
    MediaClock clock{};
    clock.resetForEpoch(kInitialEpoch, kInitialEpoch * kEpochStrideSec);
    std::promise<void> ready{};
    const std::shared_future<void> start{ready.get_future().share()};
    std::atomic<bool> failed{false};

    std::thread epochs{[&]() {
        start.wait();
        for (StreamEpoch epoch{kSeekEpoch}; epoch <= kLastEpoch; ++epoch)
        {
            const double pts{epoch * kEpochStrideSec};
            clock.resetForEpoch(epoch, pts);
            clock.setPts(pts + kUpdateOffsetSec, epoch);
        }
    }};
    std::thread pauses{[&]() {
        start.wait();
        for (StreamEpoch i{0}; i < kLastEpoch; ++i)
        {
            clock.setPaused(true);
            clock.setPaused(false);
            clock.setPts(kStaleMarkerSec, clock.epoch() - 1);
        }
    }};
    const auto read{[&]() {
        start.wait();
        double lastTime{0.0};
        StreamEpoch lastEpoch{kInitialEpoch};
        for (StreamEpoch i{0}; i < kLastEpoch; ++i)
        {
            // The epoch can advance between any two calls.
            const StreamEpoch before{clock.epoch()};
            const double time{clock.getTimeSec()};
            const StreamEpoch after{clock.epoch()};
            (void)clock.isPaused();
            if (!clock.isValid() || !std::isfinite(time) || time < lastTime || before < lastEpoch || after < before || after > kLastEpoch || time < before * kEpochStrideSec || time >= (after + 1) * kEpochStrideSec)
                failed.store(true);
            lastTime = time;
            lastEpoch = after;
        }
    }};
    std::thread readerA{read};
    std::thread readerB{read};
    ready.set_value();
    epochs.join();
    pauses.join();
    readerA.join();
    readerB.join();

    EXPECT_FALSE(failed.load());
    EXPECT_EQ(clock.epoch(), kLastEpoch);
    EXPECT_FALSE(clock.isPaused());
    EXPECT_GE(clock.getTimeSec(), kLastEpoch * kEpochStrideSec);
}
} // namespace
