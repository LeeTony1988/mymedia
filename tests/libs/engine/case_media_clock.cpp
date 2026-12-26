#include <gtest/gtest.h>
#include <atomic>
#include <cmath>
#include <thread>
#include "media_clock.h"

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;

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
} // namespace
