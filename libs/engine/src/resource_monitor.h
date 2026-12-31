#ifndef MYMEDIA_ENGINE_RESOURCE_MONITOR_H
#define MYMEDIA_ENGINE_RESOURCE_MONITOR_H

#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/media_types.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>

namespace mymedia::engine
{
struct SystemResourceSample
{
    uint64_t processWorkingSetBytes{};
    uint64_t vramUsageBytes{};
    uint64_t vramBudgetBytes{};
    double processCpuPercent{};
    MemoryPressureLevel memoryPressure{MemoryPressureLevel::None};
};

class ResourceMonitor
{
public:
    explicit ResourceMonitor(uint64_t softMemoryBudgetBytes = EngineRuntimeConfig{}.softMemoryBudgetBytes,
                             uint64_t hardMemoryBudgetBytes = EngineRuntimeConfig{}.hardMemoryBudgetBytes) noexcept;

    static constexpr std::chrono::milliseconds kSystemSampleInterval{500};
    SystemResourceSample snapshot() const noexcept;
    SystemResourceSample sampleSystem(std::optional<uint64_t> adapterLuid = {}, bool forceRefresh = false) noexcept;
    MemoryPressureLevel evaluateMemoryPressure(std::optional<uint64_t> adapterLuid = {}, bool forceRefresh = false) noexcept;
    MemoryPressureLevel evaluateMemoryPressure(uint64_t ram, uint64_t vramUsage, uint64_t vramBudget) const noexcept;
    MemoryPressureLevel cachedMemoryPressure() const noexcept;

    static int codecThreadCount(std::size_t visibleRoutes, bool hardwareDecode) noexcept;
    static base::PacketQueueLimits packetQueueLimits(std::size_t visibleRoutes) noexcept;
    static base::PacketQueueLimits criticalPacketQueueLimits(base::PacketQueueLimits limits) noexcept;
    static constexpr std::size_t kMaxFrameRingDepth{6U};
    static std::size_t frameRingDepth(std::size_t visibleRoutes) noexcept;

private:
    using Clock = std::chrono::steady_clock;
    const uint64_t m_softMemoryBudgetBytes;
    const uint64_t m_hardMemoryBudgetBytes;
    std::atomic<MemoryPressureLevel> m_pressure{MemoryPressureLevel::None};
    // Admission and control jobs sample the OS. Playback reads m_pressure.
    std::mutex m_sampleMutex{};
    mutable std::mutex m_snapshotMutex{};
    SystemResourceSample m_cached{};
    std::optional<uint64_t> m_adapterLuid{};
    Clock::time_point m_nextSystemSample{};
    Clock::time_point m_previousCpuTime{};
    std::optional<uint64_t> m_previousCpuTicks{};
};

class LocalLagRescue
{
public:
    DecodeTier update(double clockLagMs, std::chrono::steady_clock::time_point now) noexcept;

private:
    std::optional<std::chrono::steady_clock::time_point> m_since{};
    DecodeTier m_tier{DecodeTier::Full};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_RESOURCE_MONITOR_H
