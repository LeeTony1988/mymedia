#include "resource_governor.h"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
#include <algorithm>

namespace mymedia::engine
{
namespace
{
constexpr std::size_t kOneRoute{1U};
constexpr std::size_t kFourRoutes{4U};
constexpr std::size_t kNineRoutes{9U};
constexpr std::size_t kSixteenRoutes{16U};
constexpr std::size_t kThirtyTwoRoutes{32U};
constexpr uint64_t kRecoveryBudgetNumerator{7ULL};
constexpr uint64_t kRecoveryBudgetDenominator{9ULL};
constexpr std::size_t kHardMemoryShrinkDivisor{2U};
constexpr double kEnterQueueWaitMs{25.0};
constexpr double kRecoverQueueWaitMs{10.0};
constexpr double kEnterLockWaitMs{25.0};
constexpr double kRecoverLockWaitMs{10.0};
constexpr double kEnterUnderrunRate{0.10};
constexpr double kRecoverUnderrunRate{0.02};
constexpr double kEnterLagMs{150.0};
constexpr double kRecoverLagMs{40.0};
constexpr std::chrono::milliseconds kEnterWindow{500};
constexpr std::chrono::milliseconds kRecoverWindow{2500};
constexpr std::chrono::milliseconds kRecoverMemoryWindow{3000};
}

ResourceGovernor::ResourceGovernor(uint64_t softMemoryBudgetBytes, uint64_t hardMemoryBudgetBytes)
    : m_softMemoryBudgetBytes{softMemoryBudgetBytes},
      m_hardMemoryBudgetBytes{hardMemoryBudgetBytes},
      m_recoveryMemoryBudgetBytes{softMemoryBudgetBytes == kSoftMemoryBudgetBytes ? kRecoveryMemoryBudgetBytes : (softMemoryBudgetBytes / kRecoveryBudgetDenominator) * kRecoveryBudgetNumerator}
{
}

int ResourceGovernor::codecThreadCount(std::size_t activeRoutes, bool hardwareDecode) noexcept
{
    if (hardwareDecode)
        return 1;
    if (activeRoutes <= kOneRoute)
        return 4;
    if (activeRoutes <= kFourRoutes)
        return 2;
    return 1;
}

base::PacketQueueLimits ResourceGovernor::packetQueueLimits(std::size_t activeRoutes) noexcept
{
    return base::packetQueueLimitsForActiveSessions(activeRoutes);
}

base::PacketQueueLimits ResourceGovernor::hardMemoryPacketQueueLimits(base::PacketQueueLimits limits) noexcept
{
    limits.maxItems = std::max<std::size_t>(limits.maxItems / kHardMemoryShrinkDivisor, 1U);
    limits.maxBytes = std::max<std::size_t>(limits.maxBytes / kHardMemoryShrinkDivisor, 1U);
    limits.maxDurationUs = std::max<int64_t>(limits.maxDurationUs / static_cast<int64_t>(kHardMemoryShrinkDivisor), 0);
    return limits;
}

std::size_t ResourceGovernor::frameRingDepth(std::size_t activeRoutes) noexcept
{
    if (activeRoutes <= kOneRoute)
        return 6U;
    if (activeRoutes <= kFourRoutes)
        return 4U;
    if (activeRoutes <= kSixteenRoutes)
        return 3U;
    return 2U;
}

uint64_t ResourceGovernor::processWorkingSetBytes() noexcept
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0)
        return static_cast<uint64_t>(counters.WorkingSetSize);
#endif
    return 0U;
}

DecodeTier ResourceGovernor::update(DecodeTier current, DecodeTierPolicy policy, const ResourceMetrics& metrics, std::chrono::steady_clock::time_point now)
{
    return update(m_hysteresis, current, policy, metrics, now);
}

DecodeTier ResourceGovernor::update(HysteresisState& state, DecodeTier current, DecodeTierPolicy policy, const ResourceMetrics& metrics, std::chrono::steady_clock::time_point now)
{
    std::lock_guard lock{m_mutex};
    if (!metrics.visible)
    {
        state.overloadSince = {};
        state.recoverySince = {};
        state.memoryOnlyOverload = false;
        return DecodeTier::Suspended;
    }
    if (policy != DecodeTierPolicy::Auto)
    {
        state.overloadSince = {};
        state.recoverySince = {};
        state.memoryOnlyOverload = false;
        if (policy == DecodeTierPolicy::LockFull)
            return DecodeTier::Full;
        if (policy == DecodeTierPolicy::LockNonRef)
            return DecodeTier::DropNonRef;
        if (policy == DecodeTierPolicy::LockSuspended)
            return DecodeTier::Suspended;
        return DecodeTier::KeyFrameOnly;
    }
    if (current == DecodeTier::Suspended)
    {
        state.overloadSince = {};
        state.recoverySince = {};
        state.memoryOnlyOverload = false;
        return DecodeTier::Full;
    }
    const bool hardExceeded{hardMemoryLimitExceeded(metrics)};
    const double waitMs{std::max(metrics.swQueueWaitP95Ms, metrics.hwQueueWaitP95Ms)};
    const double lagMs{std::max(metrics.clockLagMs, metrics.ringEmptyMs)};
    const bool computeOverloaded{waitMs > kEnterQueueWaitMs || lagMs > kEnterLagMs
        || metrics.hwLockWaitP95Ms > kEnterLockWaitMs || metrics.audioUnderrunRate > kEnterUnderrunRate};
    const bool memoryOverloaded{metrics.processWorkingSetBytes > m_softMemoryBudgetBytes};
    const bool memoryOnlySample{memoryOverloaded && !computeOverloaded};
    const bool overloaded{metrics.highPriority ? hardExceeded : (computeOverloaded || memoryOverloaded)};
    const uint64_t recoveryBudget{state.memoryOnlyOverload ? m_recoveryMemoryBudgetBytes : m_softMemoryBudgetBytes};
    const bool recovered{waitMs < kRecoverQueueWaitMs && lagMs < kRecoverLagMs
        && metrics.hwLockWaitP95Ms < kRecoverLockWaitMs && metrics.audioUnderrunRate < kRecoverUnderrunRate
        && metrics.processWorkingSetBytes < recoveryBudget};
    if (overloaded)
    {
        if (state.overloadSince.time_since_epoch().count() == 0)
        {
            state.overloadSince = now;
            state.pendingMemoryOnly = memoryOnlySample;
        }
        else
        {
            state.pendingMemoryOnly = state.pendingMemoryOnly && memoryOnlySample;
        }
        state.recoverySince = {};
        if (now - state.overloadSince >= kEnterWindow && current != DecodeTier::KeyFrameOnly)
        {
            // A transient overload must not replace the cause of the last
            // actual downgrade, even if it interrupts the recovery window.
            state.memoryOnlyOverload = state.pendingMemoryOnly
                && (current == DecodeTier::Full || state.memoryOnlyOverload);
            state.overloadSince = {};
            return current == DecodeTier::Full ? DecodeTier::DropNonRef : DecodeTier::KeyFrameOnly;
        }
    }
    else if (recovered)
    {
        if (state.recoverySince.time_since_epoch().count() == 0)
            state.recoverySince = now;
        state.overloadSince = {};
        const std::chrono::milliseconds cooldown{state.memoryOnlyOverload ? kRecoverMemoryWindow : kRecoverWindow};
        if (now - state.recoverySince >= cooldown)
        {
            if (current == DecodeTier::KeyFrameOnly)
            {
                state.recoverySince = {};
                return DecodeTier::DropNonRef;
            }
            if (current == DecodeTier::DropNonRef)
            {
                state.recoverySince = {};
                state.memoryOnlyOverload = false;
                return DecodeTier::Full;
            }
        }
    }
    else
    {
        state.overloadSince = {};
        state.recoverySince = {};
    }
    return current;
}

void ResourceGovernor::setSessionTier(uint64_t sessionId, DecodeTier tier)
{
    std::lock_guard lock{m_mutex};
    m_sessionTiers[sessionId] = tier;
    m_degradedSessions = static_cast<uint64_t>(std::count_if(m_sessionTiers.begin(), m_sessionTiers.end(), [](const std::pair<const uint64_t, DecodeTier>& item) {
        return item.second == DecodeTier::DropNonRef || item.second == DecodeTier::KeyFrameOnly;
    }));
}

void ResourceGovernor::removeSession(uint64_t sessionId)
{
    std::lock_guard lock{m_mutex};
    m_sessionTiers.erase(sessionId);
    m_degradedSessions = static_cast<uint64_t>(std::count_if(m_sessionTiers.begin(), m_sessionTiers.end(), [](const std::pair<const uint64_t, DecodeTier>& item) {
        return item.second == DecodeTier::DropNonRef || item.second == DecodeTier::KeyFrameOnly;
    }));
}

bool ResourceGovernor::hardMemoryLimitExceeded(const ResourceMetrics& metrics) const noexcept
{
    return metrics.processWorkingSetBytes > m_hardMemoryBudgetBytes;
}

uint64_t ResourceGovernor::degradedSessionCount() const noexcept
{
    std::lock_guard lock{m_mutex};
    return m_degradedSessions;
}
} // namespace mymedia::engine
