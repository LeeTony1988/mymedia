#include "resource_monitor.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif

namespace mymedia::engine
{
namespace
{
constexpr uint64_t kPercentScale{100U};
constexpr uint64_t kCriticalVramPercent{95U};
constexpr uint64_t kModerateVramPercent{80U};
constexpr std::size_t kCriticalDivisor{2U};
constexpr int kSingleThread{1};
constexpr int kSingleRouteThreads{4};
constexpr int kMultiRouteThreads{2};
constexpr std::size_t kMediumRingDepth{4U};
constexpr std::size_t kLargeRingDepth{3U};
constexpr std::size_t kStressRingDepth{2U};
constexpr double kRescueLagMs{200.0};
constexpr double kRecoveryLagMs{40.0};
constexpr std::chrono::milliseconds kSustainedLag{1000};

bool atLeastPercent(uint64_t usage, uint64_t budget, uint64_t percent) noexcept
{
    // Compare with ceil(budget * percent / 100) without overflowing uint64_t.
    const uint64_t remainder{(budget % kPercentScale) * percent};
    return budget && usage >= (budget / kPercentScale) * percent + (remainder + kPercentScale - 1U) / kPercentScale;
}

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
constexpr double kFileTimeTicksPerSecond{10000000.0};
constexpr UINT kLocalNode{0U};

uint64_t fileTimeTicks(FILETIME time) noexcept
{
    ULARGE_INTEGER ticks{};
    ticks.HighPart = time.dwHighDateTime;
    ticks.LowPart = time.dwLowDateTime;
    return ticks.QuadPart;
}

void sampleVideoMemory(std::optional<uint64_t> target, SystemResourceSample& result) noexcept
{
    ComPtr<IDXGIFactory1> factory{};
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))))
        return;
    for (UINT index{};; ++index)
    {
        ComPtr<IDXGIAdapter1> adapter{};
        if (FAILED(factory->EnumAdapters1(index, adapter.GetAddressOf())))
            return;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;
        uint64_t luid{};
        static_assert(sizeof(luid) == sizeof(desc.AdapterLuid));
        std::memcpy(&luid, &desc.AdapterLuid, sizeof(luid));
        if (target && *target != luid)
            continue;
        ComPtr<IDXGIAdapter3> adapter3{};
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(adapter3.GetAddressOf())))
            && SUCCEEDED(adapter3->QueryVideoMemoryInfo(kLocalNode, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        {
            result.vramUsageBytes = info.CurrentUsage;
            result.vramBudgetBytes = info.Budget;
            return;
        }
        if (target)
            return;
    }
}
#endif
} // namespace

ResourceMonitor::ResourceMonitor(uint64_t softMemoryBudgetBytes, uint64_t hardMemoryBudgetBytes) noexcept
    : m_softMemoryBudgetBytes{hardMemoryBudgetBytes ? std::min(softMemoryBudgetBytes, hardMemoryBudgetBytes) : softMemoryBudgetBytes},
      m_hardMemoryBudgetBytes{hardMemoryBudgetBytes}
{
}

SystemResourceSample ResourceMonitor::snapshot() const noexcept
{
    std::lock_guard lock{m_snapshotMutex};
    return m_cached;
}

SystemResourceSample ResourceMonitor::sampleSystem(std::optional<uint64_t> adapterLuid, bool forceRefresh) noexcept
{
    std::lock_guard lock{m_sampleMutex};
    const Clock::time_point now{Clock::now()};
    if (!forceRefresh && now < m_nextSystemSample && adapterLuid == m_adapterLuid)
        return m_cached;

    SystemResourceSample sample{};
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS memory{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
        sample.processWorkingSetBytes = memory.WorkingSetSize;

    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    {
        const uint64_t ticks{fileTimeTicks(kernel) + fileTimeTicks(user)};
        if (m_previousCpuTicks && ticks >= *m_previousCpuTicks && now > m_previousCpuTime)
        {
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const double seconds{std::chrono::duration<double>{now - m_previousCpuTime}.count()};
            const double capacity{seconds * kFileTimeTicksPerSecond * std::max<DWORD>(1U, info.dwNumberOfProcessors)};
            sample.processCpuPercent = std::min<double>(kPercentScale,
                static_cast<double>(ticks - *m_previousCpuTicks) * kPercentScale / capacity);
        }
        m_previousCpuTicks = ticks;
        m_previousCpuTime = now;
    }
    sampleVideoMemory(adapterLuid, sample);
#endif
    sample.memoryPressure = evaluateMemoryPressure(sample.processWorkingSetBytes, sample.vramUsageBytes, sample.vramBudgetBytes);
    m_pressure.store(sample.memoryPressure, std::memory_order_relaxed);
    // Keep readers independent of the duration of DXGI and process queries.
    {
        std::lock_guard publish{m_snapshotMutex};
        m_cached = sample;
    }
    m_adapterLuid = adapterLuid;
    m_nextSystemSample = now + kSystemSampleInterval;
    return sample;
}

MemoryPressureLevel ResourceMonitor::evaluateMemoryPressure(std::optional<uint64_t> adapterLuid, bool forceRefresh) noexcept
{
    return sampleSystem(adapterLuid, forceRefresh).memoryPressure;
}

MemoryPressureLevel ResourceMonitor::evaluateMemoryPressure(uint64_t ram, uint64_t vramUsage, uint64_t vramBudget) const noexcept
{
    if ((m_hardMemoryBudgetBytes && ram > m_hardMemoryBudgetBytes) || atLeastPercent(vramUsage, vramBudget, kCriticalVramPercent))
        return MemoryPressureLevel::Critical;
    if ((m_softMemoryBudgetBytes && ram > m_softMemoryBudgetBytes) || atLeastPercent(vramUsage, vramBudget, kModerateVramPercent))
        return MemoryPressureLevel::Moderate;
    return MemoryPressureLevel::None;
}

MemoryPressureLevel ResourceMonitor::cachedMemoryPressure() const noexcept
{
    return m_pressure.load(std::memory_order_relaxed);
}

int ResourceMonitor::codecThreadCount(std::size_t visibleRoutes, bool hardwareDecode) noexcept
{
    if (hardwareDecode || visibleRoutes > base::kEightRoutes)
        return kSingleThread;
    return visibleRoutes <= 1U ? kSingleRouteThreads : kMultiRouteThreads;
}

base::PacketQueueLimits ResourceMonitor::packetQueueLimits(std::size_t visibleRoutes) noexcept
{
    return base::packetQueueLimitsForActiveSessions(visibleRoutes);
}

base::PacketQueueLimits ResourceMonitor::criticalPacketQueueLimits(base::PacketQueueLimits limits) noexcept
{
    limits.maxItems = std::max<std::size_t>(1U, limits.maxItems / kCriticalDivisor);
    limits.maxBytes = std::max<std::size_t>(1U, limits.maxBytes / kCriticalDivisor);
    limits.maxDurationUs = limits.maxDurationUs > 0
        ? std::max<int64_t>(1, limits.maxDurationUs / static_cast<int64_t>(kCriticalDivisor)) : 0;
    return limits;
}

std::size_t ResourceMonitor::frameRingDepth(std::size_t visibleRoutes) noexcept
{
    if (visibleRoutes <= base::kFourRoutes)
        return kMaxFrameRingDepth;
    if (visibleRoutes <= base::kEightRoutes)
        return kMediumRingDepth;
    return visibleRoutes <= base::kSixteenRoutes ? kLargeRingDepth : kStressRingDepth;
}

DecodeTier LocalLagRescue::update(double clockLagMs, std::chrono::steady_clock::time_point now) noexcept
{
    if (!std::isfinite(clockLagMs) || clockLagMs < kRecoveryLagMs)
        m_tier = DecodeTier::Full;
    if (!std::isfinite(clockLagMs) || clockLagMs <= kRescueLagMs)
        m_since.reset();
    else if (!m_since)
        m_since = now;
    else if (now - *m_since >= kSustainedLag)
        m_tier = DecodeTier::DropNonRef;
    return m_tier;
}
} // namespace mymedia::engine
