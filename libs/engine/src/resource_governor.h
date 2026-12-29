#ifndef MYMEDIA_ENGINE_RESOURCE_GOVERNOR_H
#define MYMEDIA_ENGINE_RESOURCE_GOVERNOR_H

#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/media_types.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace mymedia::engine
{
struct ResourceMetrics
{
    double swQueueWaitP95Ms{0.0};
    double clockLagMs{0.0};
    uint64_t processWorkingSetBytes{0};
    bool visible{true};
    bool highPriority{false};
    double hwQueueWaitP95Ms{};
    double hwLockWaitP95Ms{};
    double audioUnderrunRate{};
    double ringEmptyMs{};
};

struct HysteresisState
{
    std::chrono::steady_clock::time_point overloadSince{};
    std::chrono::steady_clock::time_point recoverySince{};
    bool memoryOnlyOverload{false};
    bool pendingMemoryOnly{false};
};

class ResourceGovernor
{
public:
    static constexpr uint64_t kSoftMemoryBudgetBytes{1800ULL * 1024ULL * 1024ULL};
    static constexpr uint64_t kHardMemoryBudgetBytes{2500ULL * 1024ULL * 1024ULL};
    static constexpr uint64_t kRecoveryMemoryBudgetBytes{1400ULL * 1024ULL * 1024ULL};

    explicit ResourceGovernor(uint64_t softMemoryBudgetBytes = kSoftMemoryBudgetBytes, uint64_t hardMemoryBudgetBytes = kHardMemoryBudgetBytes);

    static int codecThreadCount(std::size_t activeRoutes, bool hardwareDecode) noexcept;
    static base::PacketQueueLimits packetQueueLimits(std::size_t activeRoutes) noexcept;
    static base::PacketQueueLimits hardMemoryPacketQueueLimits(base::PacketQueueLimits limits) noexcept;
    static std::size_t frameRingDepth(std::size_t activeRoutes) noexcept;
    static uint64_t processWorkingSetBytes() noexcept;

    DecodeTier update(DecodeTier current, DecodeTierPolicy policy, const ResourceMetrics& metrics, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    DecodeTier update(HysteresisState& state, DecodeTier current, DecodeTierPolicy policy, const ResourceMetrics& metrics, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void setSessionTier(uint64_t sessionId, DecodeTier tier);
    void removeSession(uint64_t sessionId);
    bool hardMemoryLimitExceeded(const ResourceMetrics& metrics) const noexcept;
    uint64_t degradedSessionCount() const noexcept;

private:
    mutable std::mutex m_mutex{};
    uint64_t m_softMemoryBudgetBytes{kSoftMemoryBudgetBytes};
    uint64_t m_hardMemoryBudgetBytes{kHardMemoryBudgetBytes};
    uint64_t m_recoveryMemoryBudgetBytes{kRecoveryMemoryBudgetBytes};
    HysteresisState m_hysteresis{};
    uint64_t m_degradedSessions{0};
    std::unordered_map<uint64_t, DecodeTier> m_sessionTiers{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_RESOURCE_GOVERNOR_H
