#include <gtest/gtest.h>
#include "resource_governor.h"
#include <chrono>
#include <cstdint>

namespace
{
using namespace std::chrono_literals;
using mymedia::engine::DecodeTier;
using mymedia::engine::DecodeTierPolicy;
using mymedia::engine::HysteresisState;
using mymedia::engine::ResourceGovernor;
using mymedia::engine::ResourceMetrics;
using Clock = std::chrono::steady_clock;

constexpr uint64_t kMiB{1024ULL * 1024ULL};
constexpr uint64_t kSoftBudgetBytes{1800ULL * kMiB};
constexpr uint64_t kHardBudgetBytes{2500ULL * kMiB};
constexpr uint64_t kRecoveryBudgetBytes{1400ULL * kMiB};
constexpr double kEnterWaitMs{25.0};
constexpr double kOverloadedWaitMs{30.0};
constexpr double kRecoveryWaitMs{9.0};
constexpr double kRecoverWaitBoundaryMs{10.0};
constexpr double kEnterLagMs{150.0};
constexpr double kOverloadedLagMs{200.0};
constexpr double kRecoveryLagMs{39.0};
constexpr double kRecoverLagBoundaryMs{40.0};
constexpr std::size_t kOneRoute{1U};
constexpr std::size_t kTwoRoutes{2U};
constexpr std::size_t kThreeRoutes{3U};
constexpr std::size_t kFourRoutes{4U};
constexpr std::size_t kFiveRoutes{5U};
constexpr std::size_t kNineRoutes{9U};
constexpr std::size_t kSixteenRoutes{16U};
constexpr std::size_t kThirtyTwoRoutes{32U};
constexpr std::size_t kSixtyFourRoutes{64U};
constexpr int kHardwareThreads{1};
constexpr int kSoftwareSingleRouteThreads{4};
constexpr int kSoftwareMediumRoutesThreads{2};
constexpr int kSoftwareManyRoutesThreads{1};
constexpr std::size_t kDepthOneRoute{6U};
constexpr std::size_t kDepthFourRoutes{4U};
constexpr std::size_t kDepthNineRoutes{3U};
constexpr std::size_t kDepthSixteenRoutes{3U};
constexpr std::size_t kDepthThirtyTwoRoutes{2U};
constexpr std::size_t kDepthSixtyFourRoutes{2U};

ResourceMetrics metrics(double waitMs = 0.0, double lagMs = 0.0, uint64_t workingSetBytes = 0U, bool visible = true)
{
    ResourceMetrics result{};
    result.swQueueWaitP95Ms = waitMs;
    result.clockLagMs = lagMs;
    result.processWorkingSetBytes = workingSetBytes;
    result.visible = visible;
    return result;
}

ResourceMetrics waitOverload()
{
    return metrics(kOverloadedWaitMs, 0.0, 0U, true);
}

ResourceMetrics lagOverload()
{
    return metrics(0.0, kOverloadedLagMs, 0U, true);
}

ResourceMetrics memoryOverload()
{
    return metrics(0.0, 0.0, kSoftBudgetBytes + 1U, true);
}

ResourceMetrics recoveryMetrics()
{
    return metrics(kRecoveryWaitMs, kRecoveryLagMs, kRecoveryBudgetBytes - 1U, true);
}

Clock::time_point timeAt(std::chrono::milliseconds offset)
{
    return Clock::time_point{std::chrono::seconds{100}} + offset;
}

TEST(ResourceGovernorTest, CodecThreadCountAndFrameRingDepthMatchDesignTable)
{
    const std::size_t routes[] = {kOneRoute, kFourRoutes, kNineRoutes, kSixteenRoutes, kThirtyTwoRoutes, kSixtyFourRoutes};
    for (const std::size_t activeRoutes : routes)
    {
        EXPECT_EQ(ResourceGovernor::codecThreadCount(activeRoutes, true), kHardwareThreads)
            << "activeRoutes=" << activeRoutes;
    }

    EXPECT_EQ(ResourceGovernor::codecThreadCount(kOneRoute, false), kSoftwareSingleRouteThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kTwoRoutes, false), kSoftwareMediumRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kThreeRoutes, false), kSoftwareMediumRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kFourRoutes, false), kSoftwareMediumRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kFiveRoutes, false), kSoftwareManyRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kNineRoutes, false), kSoftwareManyRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kSixteenRoutes, false), kSoftwareManyRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kThirtyTwoRoutes, false), kSoftwareManyRoutesThreads);
    EXPECT_EQ(ResourceGovernor::codecThreadCount(kSixtyFourRoutes, false), kSoftwareManyRoutesThreads);

    EXPECT_EQ(ResourceGovernor::frameRingDepth(kOneRoute), kDepthOneRoute);
    EXPECT_EQ(ResourceGovernor::frameRingDepth(kFourRoutes), kDepthFourRoutes);
    EXPECT_EQ(ResourceGovernor::frameRingDepth(kNineRoutes), kDepthNineRoutes);
    EXPECT_EQ(ResourceGovernor::frameRingDepth(kSixteenRoutes), kDepthSixteenRoutes);
    EXPECT_EQ(ResourceGovernor::frameRingDepth(kThirtyTwoRoutes), kDepthThirtyTwoRoutes);
    EXPECT_EQ(ResourceGovernor::frameRingDepth(kSixtyFourRoutes), kDepthSixtyFourRoutes);
}

TEST(ResourceGovernorTest, HysteresisDegradesAndRecoversWithoutOscillation)
{
    ResourceGovernor governor{};
    HysteresisState state{};
    DecodeTier tier{DecodeTier::Full};

    // Overload below the 500 ms window must not degrade.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, waitOverload(), timeAt(0ms));
    EXPECT_EQ(tier, DecodeTier::Full);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, waitOverload(), timeAt(400ms));
    EXPECT_EQ(tier, DecodeTier::Full);

    // Once the overload hold window reaches 500 ms, degrade exactly one level.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, waitOverload(), timeAt(500ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);

    // Only 200 ms later, the next level must not cascade.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, lagOverload(), timeAt(700ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, memoryOverload(), timeAt(1199ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);

    // Sustained overload for another full 500 ms reaches KeyFrameOnly.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, memoryOverload(), timeAt(1200ms));
    EXPECT_EQ(tier, DecodeTier::KeyFrameOnly);

    // Recovery below the 2500 ms cooldown must not promote.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(1200ms));
    EXPECT_EQ(tier, DecodeTier::KeyFrameOnly);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(3200ms));
    EXPECT_EQ(tier, DecodeTier::KeyFrameOnly);

    // 2500 ms of recovery promotes one level, then the next cooldown promotes to Full.
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(3700ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(3700ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(5699ms));
    EXPECT_EQ(tier, DecodeTier::DropNonRef);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(6200ms));
    EXPECT_EQ(tier, DecodeTier::Full);
    tier = governor.update(state, tier, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(9000ms));
    EXPECT_EQ(tier, DecodeTier::Full);

    // Each overload dimension triggers degradation on its own timeline.
    const ResourceMetrics overloadCases[] = {waitOverload(), lagOverload(), memoryOverload()};
    for (const ResourceMetrics& overloaded : overloadCases)
    {
        HysteresisState caseState{};
        DecodeTier caseTier{DecodeTier::Full};
        caseTier = governor.update(caseState, caseTier, DecodeTierPolicy::Auto, overloaded, timeAt(0ms));
        EXPECT_EQ(caseTier, DecodeTier::Full);
        caseTier = governor.update(caseState, caseTier, DecodeTierPolicy::Auto, overloaded, timeAt(400ms));
        EXPECT_EQ(caseTier, DecodeTier::Full);
        caseTier = governor.update(caseState, caseTier, DecodeTierPolicy::Auto, overloaded, timeAt(500ms));
        EXPECT_EQ(caseTier, DecodeTier::DropNonRef);
    }

    // Threshold boundaries are strict: equal-to-enter metrics do not start overload.
    {
        HysteresisState boundaryState{};
        const ResourceMetrics boundaryMetrics{metrics(kEnterWaitMs, kEnterLagMs, kSoftBudgetBytes, true)};
        DecodeTier boundaryTier{DecodeTier::Full};
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, boundaryMetrics, timeAt(0ms));
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, boundaryMetrics, timeAt(2000ms));
        EXPECT_EQ(boundaryTier, DecodeTier::Full);
    }

    // Recovery thresholds are strict too: metrics exactly on the recover boundary do not promote.
    {
        HysteresisState boundaryState{};
        DecodeTier boundaryTier{DecodeTier::Full};
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, waitOverload(), timeAt(0ms));
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, waitOverload(), timeAt(500ms));
        EXPECT_EQ(boundaryTier, DecodeTier::DropNonRef);
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, waitOverload(), timeAt(500ms));
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, waitOverload(), timeAt(1000ms));
        EXPECT_EQ(boundaryTier, DecodeTier::KeyFrameOnly);
        const ResourceMetrics boundaryRecovery{metrics(kRecoverWaitBoundaryMs, kRecoverLagBoundaryMs, kRecoveryBudgetBytes, true)};
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, boundaryRecovery, timeAt(1000ms));
        boundaryTier = governor.update(boundaryState, boundaryTier, DecodeTierPolicy::Auto, boundaryRecovery, timeAt(5000ms));
        EXPECT_EQ(boundaryTier, DecodeTier::KeyFrameOnly);
    }
}

TEST(ResourceGovernorTest, PerSessionHysteresisIsolationAndPolicyLocks)
{
    ResourceGovernor governor{};
    HysteresisState stateA{};
    HysteresisState stateB{};
    DecodeTier tierA{DecodeTier::Full};
    DecodeTier tierB{DecodeTier::Full};

    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, waitOverload(), timeAt(0ms));
    EXPECT_EQ(tierA, DecodeTier::Full);
    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, waitOverload(), timeAt(250ms));
    EXPECT_EQ(tierA, DecodeTier::Full);
    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, waitOverload(), timeAt(250ms));
    EXPECT_EQ(tierB, DecodeTier::Full);

    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, waitOverload(), timeAt(500ms));
    EXPECT_EQ(tierA, DecodeTier::DropNonRef);
    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, waitOverload(), timeAt(500ms));
    EXPECT_EQ(tierB, DecodeTier::Full);

    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(750ms));
    EXPECT_EQ(tierA, DecodeTier::DropNonRef);
    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, waitOverload(), timeAt(750ms));
    EXPECT_EQ(tierB, DecodeTier::DropNonRef);

    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(2000ms));
    EXPECT_EQ(tierA, DecodeTier::DropNonRef);
    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(2000ms));
    EXPECT_EQ(tierB, DecodeTier::DropNonRef);

    tierA = governor.update(stateA, tierA, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(3250ms));
    EXPECT_EQ(tierA, DecodeTier::Full);
    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(3250ms));
    EXPECT_EQ(tierB, DecodeTier::DropNonRef);

    tierB = governor.update(stateB, tierB, DecodeTierPolicy::Auto, recoveryMetrics(), timeAt(4500ms));
    EXPECT_EQ(tierB, DecodeTier::Full);

    // Explicit policy locks dominate overload and hysteresis.
    {
        HysteresisState lockState{};
        EXPECT_EQ(governor.update(lockState, DecodeTier::KeyFrameOnly, DecodeTierPolicy::LockFull, waitOverload(), timeAt(0ms)), DecodeTier::Full);
        EXPECT_EQ(governor.update(lockState, DecodeTier::KeyFrameOnly, DecodeTierPolicy::LockFull, waitOverload(), timeAt(5000ms)), DecodeTier::Full);
        EXPECT_EQ(governor.update(lockState, DecodeTier::Full, DecodeTierPolicy::LockNonRef, waitOverload(), timeAt(0ms)), DecodeTier::DropNonRef);
        EXPECT_EQ(governor.update(lockState, DecodeTier::Full, DecodeTierPolicy::LockNonRef, waitOverload(), timeAt(5000ms)), DecodeTier::DropNonRef);
        EXPECT_EQ(governor.update(lockState, DecodeTier::Full, DecodeTierPolicy::LockKeyFrameOnly, waitOverload(), timeAt(0ms)), DecodeTier::KeyFrameOnly);
        EXPECT_EQ(governor.update(lockState, DecodeTier::Full, DecodeTierPolicy::LockKeyFrameOnly, waitOverload(), timeAt(5000ms)), DecodeTier::KeyFrameOnly);
    }

    // Hidden panes suspend immediately, even with overload metrics.
    {
        HysteresisState hiddenState{};
        DecodeTier hiddenTier{DecodeTier::Full};
        hiddenTier = governor.update(hiddenState, hiddenTier, DecodeTierPolicy::Auto, metrics(0.0, 0.0, 0U, false), timeAt(0ms));
        EXPECT_EQ(hiddenTier, DecodeTier::Suspended);
        hiddenTier = governor.update(hiddenState, hiddenTier, DecodeTierPolicy::Auto, metrics(kOverloadedWaitMs, kOverloadedLagMs, kSoftBudgetBytes + 1U, false), timeAt(10ms));
        EXPECT_EQ(hiddenTier, DecodeTier::Suspended);
    }

    // Hard memory limit uses a strict greater-than comparison.
    EXPECT_TRUE(governor.hardMemoryLimitExceeded(metrics(0.0, 0.0, kHardBudgetBytes + 1U, true)));
    EXPECT_FALSE(governor.hardMemoryLimitExceeded(metrics(0.0, 0.0, kHardBudgetBytes, true)));
    EXPECT_FALSE(governor.hardMemoryLimitExceeded(metrics(0.0, 0.0, kHardBudgetBytes - 1U, true)));
    EXPECT_FALSE(governor.hardMemoryLimitExceeded(metrics(0.0, 0.0, 0U, true)));
}

constexpr std::chrono::milliseconds kOverloadWindow{500ms};
constexpr std::chrono::milliseconds kMemoryCooldown{3000ms};
constexpr std::chrono::milliseconds kComputeCooldown{2500ms};
constexpr std::chrono::milliseconds kDeadZoneDuration{100ms};
constexpr double kDeadZoneWaitMs{15.0};
constexpr double kDeadZoneLagMs{80.0};

TEST(ResourceGovernorTest, DeviceWaitHonorsStrictEntryAndRecoveryBoundaries)
{
    ResourceGovernor governor{};
    HysteresisState state{};
    DecodeTier tier{DecodeTier::Full};
    const auto observe{[&](double wait, std::chrono::milliseconds time) {
        ResourceMetrics sample{};
        sample.hwLockWaitP95Ms = wait;
        tier = governor.update(state, tier, DecodeTierPolicy::Auto, sample, timeAt(time));
        return tier;
    }};
    EXPECT_EQ(observe(kEnterWaitMs, 0ms), DecodeTier::Full);
    EXPECT_EQ(observe(kEnterWaitMs, kOverloadWindow), DecodeTier::Full);
    EXPECT_EQ(observe(kOverloadedWaitMs, kOverloadWindow), DecodeTier::Full);
    const auto degraded{kOverloadWindow + kOverloadWindow};
    EXPECT_EQ(observe(kOverloadedWaitMs, degraded), DecodeTier::DropNonRef);
    EXPECT_EQ(observe(kRecoverWaitBoundaryMs, degraded), DecodeTier::DropNonRef);
    const auto recovery{degraded + kComputeCooldown};
    EXPECT_EQ(observe(kRecoverWaitBoundaryMs, recovery), DecodeTier::DropNonRef);
    EXPECT_EQ(observe(kRecoveryWaitMs, recovery), DecodeTier::DropNonRef);
    EXPECT_EQ(observe(kRecoveryWaitMs, recovery + kComputeCooldown), DecodeTier::Full);
}

TEST(ResourceGovernorTest, ComputeAndMixedPressureRecoverAtFourP010RouteWorkingSet)
{
    constexpr uint64_t kFourRouteWorkingSet{1435U * kMiB};
    constexpr double kUnderrunRate{0.25};
    ResourceGovernor governor{};
    ResourceMetrics queue{};
    queue.hwQueueWaitP95Ms = kOverloadedWaitMs;
    ResourceMetrics device{};
    device.hwLockWaitP95Ms = kOverloadedWaitMs;
    ResourceMetrics empty{};
    empty.ringEmptyMs = kOverloadedLagMs;
    ResourceMetrics audio{};
    audio.audioUnderrunRate = kUnderrunRate;
    for (ResourceMetrics load : {lagOverload(), queue, device, empty, audio})
    {
        HysteresisState state{};
        DecodeTier tier{DecodeTier::Full};
        const auto sample{[&](std::chrono::milliseconds time, const ResourceMetrics& value) {
            tier = governor.update(state, tier, DecodeTierPolicy::Auto, value, timeAt(time));
            return tier;
        }};
        load.processWorkingSetBytes = kFourRouteWorkingSet;
        const ResourceMetrics idle{metrics(0.0, 0.0, kFourRouteWorkingSet)};
        EXPECT_EQ(sample(0ms, load), DecodeTier::Full);
        ASSERT_EQ(sample(kOverloadWindow, load), DecodeTier::DropNonRef);
        EXPECT_EQ(sample(kOverloadWindow, memoryOverload()), DecodeTier::DropNonRef);
        ASSERT_EQ(sample(kOverloadWindow * 2, memoryOverload()), DecodeTier::KeyFrameOnly);
        EXPECT_FALSE(state.memoryOnlyOverload);
        const auto start{kOverloadWindow * 2};
        sample(start, idle);
        EXPECT_EQ(sample(start + kComputeCooldown, idle), DecodeTier::DropNonRef);
        sample(start + kComputeCooldown, idle);
        EXPECT_EQ(sample(start + kComputeCooldown * 2, idle), DecodeTier::Full);
    }
}

TEST(ResourceGovernorTest, VisibilityRestoresAutoOrLockedTierImmediately)
{
    ResourceGovernor governor{};
    const auto verify = [&](DecodeTierPolicy policy, DecodeTier expected) {
        SCOPED_TRACE(static_cast<int>(policy));
        HysteresisState state{};
        ResourceMetrics sample{waitOverload()};
        DecodeTier tier{governor.update(state, DecodeTier::Full, policy, sample, timeAt(0ms))};
        sample.visible = false;
        tier = governor.update(state, tier, policy, sample, timeAt(kOverloadWindow));
        ASSERT_EQ(tier, DecodeTier::Suspended);
        sample.visible = true;
        tier = governor.update(state, tier, policy, sample, timeAt(kOverloadWindow * 2));
        EXPECT_EQ(tier, expected);
        EXPECT_EQ(governor.update(state, tier, policy, sample, timeAt(kOverloadWindow * 2 + 1ms)), expected);
    };
    verify(DecodeTierPolicy::Auto, DecodeTier::Full);
    verify(DecodeTierPolicy::LockFull, DecodeTier::Full);
    verify(DecodeTierPolicy::LockNonRef, DecodeTier::DropNonRef);
    verify(DecodeTierPolicy::LockKeyFrameOnly, DecodeTier::KeyFrameOnly);
}

TEST(ResourceGovernorTest, DeadZoneRestartsBothContinuousHoldWindows)
{
    constexpr std::chrono::milliseconds kBurst{300ms};
    constexpr std::chrono::milliseconds kSecondBurst{kBurst + kDeadZoneDuration};
    constexpr std::chrono::milliseconds kRecoveryStart{kSecondBurst + kOverloadWindow};
    constexpr std::chrono::milliseconds kPartialRecovery{1500ms};
    constexpr std::chrono::milliseconds kRetry{kRecoveryStart + kPartialRecovery + kDeadZoneDuration};
    ResourceGovernor governor{};
    HysteresisState state{};
    DecodeTier tier{DecodeTier::Full};
    const ResourceMetrics deadZone{metrics(kDeadZoneWaitMs, kDeadZoneLagMs)};
    const auto sample = [&](std::chrono::milliseconds offset, const ResourceMetrics& input) {
        tier = governor.update(state, tier, DecodeTierPolicy::Auto, input, timeAt(offset));
        return tier;
    };
    EXPECT_EQ(sample(0ms, waitOverload()), DecodeTier::Full);
    EXPECT_EQ(sample(kBurst, deadZone), DecodeTier::Full);
    EXPECT_EQ(sample(kSecondBurst, waitOverload()), DecodeTier::Full);
    EXPECT_EQ(sample(kSecondBurst + kBurst, waitOverload()), DecodeTier::Full);
    EXPECT_EQ(sample(kRecoveryStart - 1ms, waitOverload()), DecodeTier::Full);
    ASSERT_EQ(sample(kRecoveryStart, waitOverload()), DecodeTier::DropNonRef);
    EXPECT_EQ(sample(kRecoveryStart, recoveryMetrics()), DecodeTier::DropNonRef);
    EXPECT_EQ(sample(kRecoveryStart + kPartialRecovery, deadZone), DecodeTier::DropNonRef);
    EXPECT_EQ(sample(kRetry, recoveryMetrics()), DecodeTier::DropNonRef);
    EXPECT_EQ(sample(kRetry + kComputeCooldown - 1ms, recoveryMetrics()), DecodeTier::DropNonRef);
    EXPECT_EQ(sample(kRetry + kComputeCooldown, recoveryMetrics()), DecodeTier::Full);
}

TEST(ResourceGovernorTest, MemoryPressureRequiresThreeContinuousSecondsOfRecovery)
{
    constexpr std::chrono::milliseconds kEarlyProbe{2600ms};
    constexpr std::chrono::milliseconds kPartialRecovery{1000ms};
    ResourceGovernor governor{};
    for (const bool interrupted : {false, true})
    {
        SCOPED_TRACE(interrupted ? "memory dead zone" : "direct recovery");
        HysteresisState state{};
        DecodeTier tier{DecodeTier::Full};
        const auto sample = [&](std::chrono::milliseconds offset, const ResourceMetrics& input) {
            tier = governor.update(state, tier, DecodeTierPolicy::Auto, input, timeAt(offset));
            return tier;
        };
        EXPECT_EQ(sample(0ms, memoryOverload()), DecodeTier::Full);
        ASSERT_EQ(sample(kOverloadWindow, memoryOverload()), DecodeTier::DropNonRef);
        std::chrono::milliseconds start{kOverloadWindow};
        if (interrupted)
        {
            EXPECT_EQ(sample(start, recoveryMetrics()), DecodeTier::DropNonRef);
            EXPECT_EQ(sample(start + kPartialRecovery, metrics(0.0, 0.0, kRecoveryBudgetBytes)), DecodeTier::DropNonRef);
            start += kPartialRecovery + kDeadZoneDuration;
        }
        EXPECT_EQ(sample(start, recoveryMetrics()), DecodeTier::DropNonRef);
        EXPECT_EQ(sample(start + kEarlyProbe, recoveryMetrics()), DecodeTier::DropNonRef);
        EXPECT_EQ(sample(start + kMemoryCooldown - 1ms, recoveryMetrics()), DecodeTier::DropNonRef);
        EXPECT_EQ(sample(start + kMemoryCooldown, recoveryMetrics()), DecodeTier::Full);
    }
}

TEST(ResourceGovernorTest, CustomBudgetsProtectHighPriorityUntilHardLimit)
{
    constexpr uint64_t kCustomSoft{90U * kMiB};
    constexpr uint64_t kCustomHard{120U * kMiB};
    ResourceGovernor governor{kCustomSoft, kCustomHard};
    const auto sustained = [&](ResourceMetrics sample, bool focus) {
        HysteresisState state{};
        sample.highPriority = focus;
        const DecodeTier initial{governor.update(state, DecodeTier::Full, DecodeTierPolicy::Auto, sample, timeAt(0ms))};
        EXPECT_EQ(initial, DecodeTier::Full);
        return governor.update(state, initial, DecodeTierPolicy::Auto, sample, timeAt(kOverloadWindow));
    };
    EXPECT_EQ(sustained(metrics(0.0, 0.0, kCustomSoft), false), DecodeTier::Full);
    EXPECT_EQ(sustained(metrics(0.0, 0.0, kCustomSoft + 1U), false), DecodeTier::DropNonRef);
    const ResourceMetrics soft{metrics(kOverloadedWaitMs, kOverloadedLagMs, kCustomHard)};
    EXPECT_FALSE(governor.hardMemoryLimitExceeded(soft));
    EXPECT_EQ(sustained(soft, true), DecodeTier::Full);
    const ResourceMetrics hard{metrics(0.0, 0.0, kCustomHard + 1U)};
    EXPECT_TRUE(governor.hardMemoryLimitExceeded(hard));
    EXPECT_EQ(sustained(hard, true), DecodeTier::DropNonRef);
    EXPECT_EQ(governor.degradedSessionCount(), 0U);
}

TEST(ResourceGovernorTest, DegradedCountTracksCurrentTierAndRemovalBySession)
{
    constexpr uint64_t kSessionA{11U};
    constexpr uint64_t kSessionB{22U};
    ResourceGovernor governor{};
    governor.setSessionTier(kSessionA, DecodeTier::Full);
    EXPECT_EQ(governor.degradedSessionCount(), 0U);
    governor.setSessionTier(kSessionA, DecodeTier::DropNonRef);
    EXPECT_EQ(governor.degradedSessionCount(), 1U);
    governor.setSessionTier(kSessionA, DecodeTier::KeyFrameOnly);
    governor.setSessionTier(kSessionA, DecodeTier::KeyFrameOnly);
    EXPECT_EQ(governor.degradedSessionCount(), 1U);
    governor.setSessionTier(kSessionB, DecodeTier::DropNonRef);
    EXPECT_EQ(governor.degradedSessionCount(), 2U);
    governor.setSessionTier(kSessionA, DecodeTier::Suspended);
    EXPECT_EQ(governor.degradedSessionCount(), 1U);
    governor.setSessionTier(kSessionB, DecodeTier::Full);
    EXPECT_EQ(governor.degradedSessionCount(), 0U);
    governor.setSessionTier(kSessionA, DecodeTier::KeyFrameOnly);
    governor.setSessionTier(kSessionB, DecodeTier::DropNonRef);
    governor.removeSession(kSessionA);
    EXPECT_EQ(governor.degradedSessionCount(), 1U);
    governor.removeSession(kSessionA);
    EXPECT_EQ(governor.degradedSessionCount(), 1U);
    governor.removeSession(kSessionB);
    EXPECT_EQ(governor.degradedSessionCount(), 0U);
}
} // namespace
