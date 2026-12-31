#include <gtest/gtest.h>
#include <mymedia/base/bounded_packet_queue.h>
#include <atomic>
#include <thread>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace
{
using mymedia::base::BoundedPacketQueue;
using mymedia::base::PacketQueueLimits;
using mymedia::base::PacketQueueOverflowPolicy;
using mymedia::base::PacketQueueStats;
using mymedia::base::kBytesPerMiB;
using mymedia::base::kMicrosecondsPerSecond;

constexpr std::size_t kDefaultLimitItems{128U};
constexpr std::size_t kLargeLimitBytes{16U * kBytesPerMiB};
constexpr int64_t kLargeLimitDurationUs{3 * kMicrosecondsPerSecond};
constexpr int64_t kQueueDurationTwoSecondsUs{2 * kMicrosecondsPerSecond};
constexpr int64_t kQueueDurationOnePointFiveSecondsUs{1500000};
constexpr int64_t kQueueDurationEightHundredMsUs{800000};
constexpr std::size_t kPacketBytes{100U};
constexpr double kPacketDurationSec{0.25};
constexpr int64_t kPacketDurationUs{250000};
constexpr std::size_t kMiBInBytes{kBytesPerMiB};

struct TestPacket
{
    uint64_t streamEpoch{1U};
    std::size_t byteCharge{0U};
    double durationSec{0.0};
    bool isKeyFrame{false};
    int sequence{0};
};

TestPacket makePacket(uint64_t epoch, std::size_t bytes, double durationSec, bool keyFrame = false, int sequence = 0)
{
    TestPacket packet{};
    packet.streamEpoch = epoch;
    packet.byteCharge = bytes;
    packet.durationSec = durationSec;
    packet.isKeyFrame = keyFrame;
    packet.sequence = sequence;
    return packet;
}

TEST(BoundedPacketQueueTest, UnlimitedDurationSaturatesAndRecoversOnPop)
{
    BoundedPacketQueue<TestPacket> queue{{kDefaultLimitItems, kLargeLimitBytes, 0}};
    ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, std::numeric_limits<double>::infinity())));
    ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, std::numeric_limits<double>::max())));
    ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec)));
    EXPECT_EQ(queue.stats().durationUs, std::numeric_limits<int64_t>::max());
    TestPacket packet{};
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(queue.stats().durationUs, std::numeric_limits<int64_t>::max());
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(queue.stats().durationUs, kPacketDurationUs);
}

TEST(BoundedPacketQueueTest, Enforces3DLimitsItemsBytesAndDuration)
{
    // Item count dimension.
    {
        PacketQueueLimits limits{};
        limits.maxItems = 4U;
        limits.maxBytes = kLargeLimitBytes;
        limits.maxDurationUs = kLargeLimitDurationUs;
        BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};
        for (int index{0}; index < 4; ++index)
            EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec, false, index)));
        PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 4U);
        EXPECT_EQ(stats.bytes, 4U * kPacketBytes);
        EXPECT_EQ(stats.durationUs, 4 * kPacketDurationUs);
        EXPECT_EQ(stats.peakItems, 4U);
        EXPECT_EQ(stats.peakBytes, 4U * kPacketBytes);
        EXPECT_EQ(stats.peakDurationUs, 4 * kPacketDurationUs);
        EXPECT_EQ(stats.droppedOverflow, 0U);
        EXPECT_EQ(stats.droppedStaleEpoch, 0U);

        EXPECT_FALSE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec, false, 4)));
        stats = queue.stats();
        EXPECT_EQ(stats.items, 4U);
        EXPECT_EQ(stats.bytes, 4U * kPacketBytes);
        EXPECT_EQ(stats.durationUs, 4 * kPacketDurationUs);
        EXPECT_EQ(stats.peakItems, 4U);
        EXPECT_EQ(stats.peakBytes, 4U * kPacketBytes);
        EXPECT_EQ(stats.peakDurationUs, 4 * kPacketDurationUs);
        EXPECT_EQ(stats.droppedOverflow, 1U);
        EXPECT_EQ(stats.droppedStaleEpoch, 0U);
    }

    // Byte dimension, including an exact-fit boundary.
    {
        constexpr std::size_t kByteLimit{1000U};
        PacketQueueLimits limits{};
        limits.maxItems = 100U;
        limits.maxBytes = kByteLimit;
        limits.maxDurationUs = kLargeLimitDurationUs;
        BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};
        EXPECT_TRUE(queue.tryPush(makePacket(1U, 400U, 0.1, false, 0)));
        EXPECT_TRUE(queue.tryPush(makePacket(1U, 400U, 0.1, false, 1)));
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 300U, 0.1, false, 2)));
        EXPECT_TRUE(queue.tryPush(makePacket(1U, 200U, 0.1, false, 3)));
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 1U, 0.1, false, 4)));
        const PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 3U);
        EXPECT_EQ(stats.bytes, kByteLimit);
        EXPECT_EQ(stats.durationUs, 3 * 100000);
        EXPECT_EQ(stats.peakItems, 3U);
        EXPECT_EQ(stats.peakBytes, kByteLimit);
        EXPECT_EQ(stats.peakDurationUs, 3 * 100000);
        EXPECT_EQ(stats.droppedOverflow, 2U);
        EXPECT_EQ(stats.droppedStaleEpoch, 0U);
    }

    // Duration dimension, including an exact-fit boundary.
    {
        constexpr int64_t kDurationLimitUs{1000000};
        PacketQueueLimits limits{};
        limits.maxItems = 100U;
        limits.maxBytes = kLargeLimitBytes;
        limits.maxDurationUs = kDurationLimitUs;
        BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};
        EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.5, false, 0)));
        EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.25, false, 1)));
        EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.25, false, 2)));
        EXPECT_FALSE(queue.tryPush(makePacket(1U, kPacketBytes, 0.25, false, 3)));
        EXPECT_FALSE(queue.tryPush(makePacket(1U, kPacketBytes, 0.01, false, 4)));
        const PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 3U);
        EXPECT_EQ(stats.bytes, 3U * kPacketBytes);
        EXPECT_EQ(stats.durationUs, kDurationLimitUs);
        EXPECT_EQ(stats.peakItems, 3U);
        EXPECT_EQ(stats.peakBytes, 3U * kPacketBytes);
        EXPECT_EQ(stats.peakDurationUs, kDurationLimitUs);
        EXPECT_EQ(stats.droppedOverflow, 2U);
        EXPECT_EQ(stats.droppedStaleEpoch, 0U);
    }
}

TEST(BoundedPacketQueueTest, DynamicTierBudgetTableMatchesDesignDoc)
{
    const auto verifyTier{[](std::size_t activeSessions, PacketQueueLimits expected) {
        const PacketQueueLimits limits{mymedia::base::packetQueueLimitsForActiveSessions(activeSessions)};
        EXPECT_EQ(limits.maxItems, expected.maxItems) << "activeSessions=" << activeSessions;
        EXPECT_EQ(limits.maxBytes, expected.maxBytes) << "activeSessions=" << activeSessions;
        EXPECT_EQ(limits.maxDurationUs, expected.maxDurationUs) << "activeSessions=" << activeSessions;
    }};

    constexpr PacketQueueLimits kSmall{kDefaultLimitItems, kLargeLimitBytes, kLargeLimitDurationUs};
    constexpr PacketQueueLimits kMedium{96U, 8U * kMiBInBytes, kQueueDurationTwoSecondsUs};
    constexpr PacketQueueLimits kLarge{48U, 4U * kMiBInBytes, kQueueDurationOnePointFiveSecondsUs};
    constexpr PacketQueueLimits kStress{24U, kMiBInBytes, kQueueDurationEightHundredMsUs};
    for (const std::size_t routes : {1U, 4U})
        verifyTier(routes, kSmall);
    for (const std::size_t routes : {5U, 8U})
        verifyTier(routes, kMedium);
    for (const std::size_t routes : {9U, 16U})
        verifyTier(routes, kLarge);
    for (const std::size_t routes : {17U, 32U, 64U})
        verifyTier(routes, kStress);

    // Tightening maxItems at runtime trims existing packets immediately and rejects new pushes.
    {
        PacketQueueLimits initial{};
        initial.maxItems = 10U;
        initial.maxBytes = 1000000U;
        initial.maxDurationUs = 10 * kMicrosecondsPerSecond;
        BoundedPacketQueue<TestPacket> queue{initial, PacketQueueOverflowPolicy::RejectWhenFull};
        for (int index{0}; index < 8; ++index)
            EXPECT_TRUE(queue.tryPush(makePacket(1U, 100000U, 0.5, false, index)));

        PacketQueueLimits tightened{initial};
        tightened.maxItems = 4U;
        queue.setLimits(tightened);
        const PacketQueueLimits stored{queue.limits()};
        EXPECT_EQ(stored.maxItems, 4U);
        PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 4U);
        EXPECT_EQ(stats.bytes, 400000U);
        EXPECT_EQ(stats.durationUs, kQueueDurationTwoSecondsUs);
        EXPECT_EQ(stats.droppedOverflow, 4U);
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 100000U, 0.5, false, 8)));
        stats = queue.stats();
        EXPECT_EQ(stats.items, 4U);
        EXPECT_EQ(stats.droppedOverflow, 5U);
    }

    // Tightening maxBytes at runtime takes effect immediately.
    {
        PacketQueueLimits initial{};
        initial.maxItems = 10U;
        initial.maxBytes = 1000000U;
        initial.maxDurationUs = 10 * kMicrosecondsPerSecond;
        BoundedPacketQueue<TestPacket> queue{initial, PacketQueueOverflowPolicy::RejectWhenFull};
        for (int index{0}; index < 6; ++index)
            EXPECT_TRUE(queue.tryPush(makePacket(1U, 100000U, 0.5, false, index)));

        PacketQueueLimits tightened{initial};
        tightened.maxBytes = 250000U;
        queue.setLimits(tightened);
        PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 2U);
        EXPECT_EQ(stats.bytes, 200000U);
        EXPECT_EQ(stats.durationUs, 1000000);
        EXPECT_EQ(stats.droppedOverflow, 4U);
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 100000U, 0.5, false, 6)));
        EXPECT_EQ(queue.stats().droppedOverflow, 5U);
    }

    // Tightening maxDurationUs at runtime takes effect immediately.
    {
        PacketQueueLimits initial{};
        initial.maxItems = 10U;
        initial.maxBytes = 1000000U;
        initial.maxDurationUs = 10 * kMicrosecondsPerSecond;
        BoundedPacketQueue<TestPacket> queue{initial, PacketQueueOverflowPolicy::RejectWhenFull};
        for (int index{0}; index < 6; ++index)
            EXPECT_TRUE(queue.tryPush(makePacket(1U, 100000U, 0.5, false, index)));

        PacketQueueLimits tightened{initial};
        tightened.maxDurationUs = 1000000;
        queue.setLimits(tightened);
        PacketQueueStats stats{queue.stats()};
        EXPECT_EQ(stats.items, 2U);
        EXPECT_EQ(stats.bytes, 200000U);
        EXPECT_EQ(stats.durationUs, 1000000);
        EXPECT_EQ(stats.droppedOverflow, 4U);
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 100000U, 0.25, false, 6)));
        stats = queue.stats();
        EXPECT_EQ(stats.items, 2U);
        EXPECT_EQ(stats.droppedOverflow, 5U);
    }

    // Applying the 64-route tier budget to a queue created with the 1-route limits trims immediately.
    {
        PacketQueueLimits limits{mymedia::base::packetQueueLimitsForActiveSessions(1U)};
        BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};
        for (int index{0}; index < 40; ++index)
            EXPECT_TRUE(queue.tryPush(makePacket(1U, 1000U, 0.01, false, index)));
        queue.setLimits(mymedia::base::packetQueueLimitsForActiveSessions(64U));
        const PacketQueueStats stats{queue.stats()};
        EXPECT_LE(stats.items, 24U);
        EXPECT_EQ(stats.items, 24U);
        EXPECT_EQ(stats.droppedOverflow, 16U);
        EXPECT_EQ(stats.peakItems, 40U);
        EXPECT_FALSE(queue.tryPush(makePacket(1U, 1000U, 0.01, false, 40)));
    }
}

TEST(BoundedPacketQueueTest, EpochTruncationDropsStaleWithoutCountingAsOverflow)
{
    PacketQueueLimits limits{};
    limits.maxItems = kDefaultLimitItems;
    limits.maxBytes = kLargeLimitBytes;
    limits.maxDurationUs = kLargeLimitDurationUs;
    BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};

    ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec, false, 0)));
    ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec, false, 1)));
    ASSERT_TRUE(queue.tryPush(makePacket(2U, kPacketBytes, kPacketDurationSec, false, 2)));
    ASSERT_TRUE(queue.tryPush(makePacket(2U, kPacketBytes, kPacketDurationSec, false, 3)));
    PacketQueueStats stats{queue.stats()};
    EXPECT_EQ(stats.items, 4U);
    EXPECT_EQ(stats.peakItems, 4U);
    EXPECT_EQ(stats.droppedStaleEpoch, 0U);
    EXPECT_EQ(stats.droppedOverflow, 0U);

    queue.clearBeforeEpoch(3U);
    EXPECT_EQ(queue.minAcceptedEpoch(), 3U);
    stats = queue.stats();
    EXPECT_EQ(stats.items, 0U);
    EXPECT_EQ(stats.bytes, 0U);
    EXPECT_EQ(stats.durationUs, 0);
    EXPECT_EQ(stats.peakItems, 4U);
    EXPECT_EQ(stats.peakBytes, 4U * kPacketBytes);
    EXPECT_EQ(stats.peakDurationUs, 4 * kPacketDurationUs);
    EXPECT_EQ(stats.droppedStaleEpoch, 4U);
    EXPECT_EQ(stats.droppedOverflow, 0U);

    EXPECT_FALSE(queue.tryPush(makePacket(2U, kPacketBytes, kPacketDurationSec, false, 4)));
    stats = queue.stats();
    EXPECT_EQ(stats.items, 0U);
    EXPECT_EQ(stats.droppedStaleEpoch, 5U);
    EXPECT_EQ(stats.droppedOverflow, 0U);

    EXPECT_TRUE(queue.tryPush(makePacket(3U, kPacketBytes, kPacketDurationSec, true, 5)));
    stats = queue.stats();
    EXPECT_EQ(stats.items, 1U);
    EXPECT_EQ(stats.bytes, kPacketBytes);
    EXPECT_EQ(stats.durationUs, kPacketDurationUs);
    EXPECT_EQ(stats.peakItems, 4U);
    EXPECT_EQ(stats.peakBytes, 4U * kPacketBytes);
    EXPECT_EQ(stats.peakDurationUs, 4 * kPacketDurationUs);
    EXPECT_EQ(stats.droppedStaleEpoch, 5U);
    EXPECT_EQ(stats.droppedOverflow, 0U);

    TestPacket popped{};
    ASSERT_TRUE(queue.tryPop(popped));
    EXPECT_EQ(popped.streamEpoch, 3U);
    EXPECT_EQ(popped.sequence, 5);
    EXPECT_TRUE(queue.empty());
}

TEST(BoundedPacketQueueTest, ConcurrentLimitChangesKeepWatermarkSnapshotsConsistent)
{
    constexpr std::size_t kIterations{20000};
    constexpr uint64_t kEpoch{1};
    constexpr PacketQueueLimits kSingleItem{1, kLargeLimitBytes, kLargeLimitDurationUs};
    constexpr PacketQueueLimits kSinglePayload{kDefaultLimitItems, kPacketBytes, kLargeLimitDurationUs};
    BoundedPacketQueue<TestPacket> queue{kSingleItem};
    ASSERT_TRUE(queue.tryPush(makePacket(kEpoch, kPacketBytes, kPacketDurationSec)));
    std::atomic<bool> start{false};
    std::thread writer{[&] {
        while (!start.load())
            std::this_thread::yield();
        for (std::size_t i{}; i < kIterations; ++i)
        {
            queue.setLimits(kSingleItem);
            queue.setLimitsPreservingQueued(kSinglePayload);
        }
    }};
    start = true;
    for (std::size_t i{}; i < kIterations; ++i)
    {
        EXPECT_TRUE(queue.isAtHighWatermark());
        EXPECT_FALSE(queue.isBelowLowWatermark());
    }
    writer.join();
}

TEST(BoundedPacketQueueTest, RealtimeDiscontinuitiesRequireKeyButConsumptionPreservesGop)
{
    constexpr uint64_t kEpoch{1};
    constexpr uint64_t kNextEpoch{kEpoch + 1};
    constexpr PacketQueueOverflowPolicy kPolicy{PacketQueueOverflowPolicy::DropToNextKeyFrame};
    BoundedPacketQueue<TestPacket> queue{{}, kPolicy};
    const TestPacket delta{makePacket(kEpoch, kPacketBytes, kPacketDurationSec)};
    const TestPacket key{makePacket(kEpoch, kPacketBytes, kPacketDurationSec, true)};
    EXPECT_FALSE(queue.tryPush(delta));
    ASSERT_TRUE(queue.tryPush(key));
    TestPacket popped{};
    ASSERT_TRUE(queue.tryPop(popped));
    EXPECT_TRUE(queue.tryPush(delta));
    queue.clear();
    EXPECT_FALSE(queue.tryPush(delta));
    ASSERT_TRUE(queue.tryPush(key));
    queue.reset({}, kPolicy);
    EXPECT_FALSE(queue.tryPush(delta));
    ASSERT_TRUE(queue.tryPush(key));
    ASSERT_TRUE(queue.tryPush(delta, kNextEpoch));
    queue.clearBeforeEpoch(kNextEpoch);
    EXPECT_TRUE(queue.empty());
    EXPECT_FALSE(queue.tryPush(delta, kNextEpoch));
    EXPECT_TRUE(queue.tryPush(key, kNextEpoch));
    EXPECT_TRUE(queue.tryPush(delta, kNextEpoch));
}

TEST(BoundedPacketQueueTest, RealtimeDropToNextKeyFramePreservesKeyframeBoundary)
{
    PacketQueueLimits limits{};
    limits.maxItems = 4U;
    limits.maxBytes = kLargeLimitBytes;
    limits.maxDurationUs = kLargeLimitDurationUs;
    BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::DropToNextKeyFrame};

    // GOP 1: [K1, N1, N2], then K2 fills the fourth slot.
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, true, 0)));
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 1)));
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 2)));
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, true, 3)));
    PacketQueueStats stats{queue.stats()};
    EXPECT_EQ(stats.items, 4U);
    EXPECT_EQ(stats.droppedOverflow, 0U);

    // A fifth packet discards the complete old GOP so the front stays on keyframe K2.
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 4)));
    stats = queue.stats();
    EXPECT_EQ(stats.items, 2U);
    EXPECT_EQ(stats.bytes, 2U * kPacketBytes);
    EXPECT_EQ(stats.durationUs, 2 * 100000);
    EXPECT_EQ(stats.peakItems, 4U);
    EXPECT_EQ(stats.peakBytes, 4U * kPacketBytes);
    EXPECT_EQ(stats.peakDurationUs, 4 * 100000);
    EXPECT_EQ(stats.droppedOverflow, 3U);
    EXPECT_EQ(stats.droppedStaleEpoch, 0U);

    // Fill the remaining GOP until K3, then overflow once more.
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 5)));
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, true, 6)));
    EXPECT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 7)));
    stats = queue.stats();
    EXPECT_EQ(stats.items, 2U);
    EXPECT_EQ(stats.droppedOverflow, 6U);
    EXPECT_EQ(stats.peakItems, 4U);
    EXPECT_EQ(queue.size(), 2U);

    TestPacket first{};
    ASSERT_TRUE(queue.tryPop(first));
    EXPECT_TRUE(first.isKeyFrame);
    EXPECT_EQ(first.sequence, 6);
    TestPacket second{};
    ASSERT_TRUE(queue.tryPop(second));
    EXPECT_FALSE(second.isKeyFrame);
    EXPECT_EQ(second.sequence, 7);
    EXPECT_TRUE(queue.empty());

    // Incoming keyframes also keep the head at a keyframe boundary.
    PacketQueueLimits smallLimits{};
    smallLimits.maxItems = 3U;
    smallLimits.maxBytes = kLargeLimitBytes;
    smallLimits.maxDurationUs = kLargeLimitDurationUs;
    BoundedPacketQueue<TestPacket> keyQueue{smallLimits, PacketQueueOverflowPolicy::DropToNextKeyFrame};
    EXPECT_TRUE(keyQueue.tryPush(makePacket(1U, kPacketBytes, 0.1, true, 10)));
    EXPECT_TRUE(keyQueue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 11)));
    EXPECT_TRUE(keyQueue.tryPush(makePacket(1U, kPacketBytes, 0.1, false, 12)));
    EXPECT_TRUE(keyQueue.tryPush(makePacket(1U, kPacketBytes, 0.1, true, 13)));
    EXPECT_EQ(keyQueue.stats().items, 1U);
    EXPECT_GT(keyQueue.stats().droppedOverflow, 0U);
    TestPacket keyHead{};
    ASSERT_TRUE(keyQueue.tryPop(keyHead));
    EXPECT_TRUE(keyHead.isKeyFrame);
    EXPECT_EQ(keyHead.sequence, 13);
}

TEST(BoundedPacketQueueTest, RealtimeOverflowWaitsForKeyFrameEvenAfterDrain)
{
    constexpr std::size_t kGopCapacity{2U};
    constexpr uint64_t kEpoch{1U};
    const PacketQueueLimits limits{kGopCapacity, kLargeLimitBytes, kLargeLimitDurationUs};
    BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::DropToNextKeyFrame};
    const auto push = [&](int sequence, bool key = false) {
        return queue.tryPush(makePacket(kEpoch, kPacketBytes, kPacketDurationSec, key, sequence));
    };

    ASSERT_TRUE(push(0, true));
    ASSERT_TRUE(push(1));
    EXPECT_FALSE(push(2));
    EXPECT_EQ(queue.stats().droppedOverflow, 1U);
    TestPacket packet{};
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(packet.sequence, 0);
    EXPECT_FALSE(queue.isAtHighWatermark());
    EXPECT_FALSE(push(3));
    EXPECT_EQ(queue.stats().droppedOverflow, 2U);
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(packet.sequence, 1);
    ASSERT_TRUE(queue.empty());
    EXPECT_FALSE(push(4));
    EXPECT_EQ(queue.stats().droppedOverflow, 3U);
    ASSERT_TRUE(push(5, true));
    ASSERT_TRUE(push(6));
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_TRUE(packet.isKeyFrame);
    EXPECT_EQ(packet.sequence, 5);
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(packet.sequence, 6);
    EXPECT_EQ(queue.stats().droppedOverflow, 3U);
    EXPECT_TRUE(queue.empty());
}

TEST(BoundedPacketQueueTest, LocalOversizedPacketOccupiesQueueAloneAndDrainRestoresDemand)
{
    constexpr std::size_t kOversizedBytes{kMiBInBytes + 1U};
    const PacketQueueLimits limits{kDefaultLimitItems, kMiBInBytes, kLargeLimitDurationUs};
    BoundedPacketQueue<TestPacket> queue{limits, PacketQueueOverflowPolicy::RejectWhenFull};
    const TestPacket key{makePacket(1U, kOversizedBytes, kPacketDurationSec, true)};
    const TestPacket next{makePacket(1U, kPacketBytes, kPacketDurationSec)};
    ASSERT_TRUE(queue.tryPush(key));
    EXPECT_TRUE(queue.isAtHighWatermark());
    EXPECT_FALSE(queue.isBelowLowWatermark());
    EXPECT_FALSE(queue.tryPush(next));
    EXPECT_FALSE(queue.tryPush(key));
    EXPECT_EQ(queue.stats().items, 1U);
    EXPECT_EQ(queue.stats().bytes, kOversizedBytes);
    TestPacket packet{};
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(packet.byteCharge, kOversizedBytes);
    EXPECT_TRUE(packet.isKeyFrame);
    EXPECT_TRUE(queue.isBelowLowWatermark());
    ASSERT_TRUE(queue.tryPush(next));
    EXPECT_FALSE(queue.tryPush(key));
    EXPECT_EQ(queue.stats().bytes, kPacketBytes);
    EXPECT_EQ(queue.stats().peakItems, 1U);
}

TEST(BoundedPacketQueueTest, HardAdmissionRejectsEvenFirstPacketAndKeepsExistingGop)
{
    constexpr std::size_t kHardLimit{mymedia::base::kHardPacketAdmissionBytes};
    BoundedPacketQueue<TestPacket> queue{{}, PacketQueueOverflowPolicy::DropToNextKeyFrame};
    EXPECT_FALSE(queue.tryPush(makePacket(1U, kHardLimit + 1U, kPacketDurationSec, true)));
    ASSERT_TRUE(queue.tryPush(makePacket(1U, kHardLimit, kPacketDurationSec, true)));
    EXPECT_FALSE(queue.tryPush(makePacket(1U, kHardLimit + 1U, kPacketDurationSec, true)));
    EXPECT_EQ(queue.stats().peakBytes, kHardLimit);
    EXPECT_EQ(queue.stats().bytes, kHardLimit);
    EXPECT_EQ(queue.stats().rejectedOversize, 2U);
}

TEST(BoundedPacketQueueTest, LocalWatermarkChangePreservesPendingPacketsInOrder)
{
    constexpr int kQueuedPackets{4};
    constexpr std::size_t kTightItems{2U};
    const PacketQueueLimits tight{kTightItems, kTightItems * kPacketBytes, 2 * kPacketDurationUs};
    BoundedPacketQueue<TestPacket> queue{PacketQueueLimits{}, PacketQueueOverflowPolicy::RejectWhenFull};
    for (int index{0}; index < kQueuedPackets; ++index)
        ASSERT_TRUE(queue.tryPush(makePacket(1U, kPacketBytes, kPacketDurationSec, index == 0, index)));

    // PlaybackSession uses the preserving overload for local files. Plain setLimits trims.
    queue.setLimitsPreservingQueued(tight);
    EXPECT_EQ(queue.limits().maxItems, tight.maxItems);
    EXPECT_EQ(queue.limits().maxBytes, tight.maxBytes);
    EXPECT_EQ(queue.limits().maxDurationUs, tight.maxDurationUs);
    EXPECT_EQ(queue.stats().items, kQueuedPackets);
    EXPECT_EQ(queue.stats().bytes, kQueuedPackets * kPacketBytes);
    EXPECT_EQ(queue.stats().durationUs, kQueuedPackets * kPacketDurationUs);
    EXPECT_EQ(queue.stats().droppedOverflow, 0U);
    EXPECT_TRUE(queue.isAtHighWatermark());
    const TestPacket pending{makePacket(1U, kPacketBytes, kPacketDurationSec, false, kQueuedPackets)};
    EXPECT_FALSE(queue.tryPush(pending));
    TestPacket packet{};
    for (int index{0}; index < kQueuedPackets; ++index)
    {
        ASSERT_TRUE(queue.tryPop(packet));
        EXPECT_EQ(packet.sequence, index);
        if (queue.size() == kTightItems)
            EXPECT_FALSE(queue.tryPush(pending));
        if (index == kQueuedPackets - 2)
        {
            EXPECT_TRUE(queue.isBelowLowWatermark());
            ASSERT_TRUE(queue.tryPush(pending));
        }
    }
    ASSERT_TRUE(queue.tryPop(packet));
    EXPECT_EQ(packet.sequence, kQueuedPackets);
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.stats().droppedOverflow, 2U);
}
} // namespace
