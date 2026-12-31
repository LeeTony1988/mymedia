#ifndef MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H
#define MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H

#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/media_types.h>
#include <atomic>
#include <array>
#include <chrono>
#include <optional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include "ffmpeg_utils.h"
#include "wait_samples.h"

namespace mymedia::engine
{
class HwDeviceContext
{
public:
    class DeviceLock
    {
    public:
        explicit DeviceLock(HwDeviceContext* owner) noexcept : m_owner{owner}
        {
            if (m_owner)
            {
                m_owner->lockDevice();
                m_acquiredDepth = m_owner->m_depth;
            }
        }
        ~DeviceLock()
        {
            if (!m_owner)
                return;
            // Some FFmpeg versions leave their recursive callback locked if
            // staging allocation fails. Unwind only acquisitions nested inside
            // this scope. Never read depth after releasing our own lock.
            while (m_owner->m_depth > m_acquiredDepth)
                m_owner->unlockDevice();
            m_owner->unlockDevice();
        }

    private:
        HwDeviceContext* const m_owner;
        std::size_t m_acquiredDepth{};
        DeviceLock(const DeviceLock&) = delete;
        DeviceLock& operator=(const DeviceLock&) = delete;
    };

    struct LockTelemetry
    {
        std::vector<std::int64_t> waitUs{};
        std::vector<std::int64_t> holdUs{};
        std::vector<std::int64_t> readbackUs{};
    };

    explicit HwDeviceContext(uint32_t maxSessions) noexcept;
    ~HwDeviceContext();
    HwDeviceContext(const HwDeviceContext&) = delete;
    HwDeviceContext& operator=(const HwDeviceContext&) = delete;

    bool tryAcquireHwSlot() noexcept;
    bool hasAvailableSlot() const noexcept;
    void releaseHwSlot() noexcept;
    uint32_t activeHwSessions() const noexcept;
    uint32_t peakActiveHwSessions() const noexcept;
    uint64_t rejectedOverCapacity() const noexcept;
    uint32_t outstandingLeases() const noexcept;
    uint64_t debugLayerIssues() const noexcept { return m_debugLayerIssues.load(std::memory_order_relaxed); }
    int32_t deviceRemovedReason() const noexcept;
    // GUI health probes must not queue behind driver submissions. A busy
    // device reports its latched failure until the next successful probe.
    int32_t pollDeviceRemovedReason() const noexcept;
    void setDeviceRemovedReasonForTest(int32_t reason) noexcept;
    std::size_t lockDepth() const noexcept
    {
        std::lock_guard lock{m_deviceMutex};
        return m_depth;
    }
    uint64_t deviceLuid() const noexcept
    {
        std::lock_guard lock{m_deviceMutex};
        return m_deviceLuid;
    }
    void lockDevice() noexcept;
    void unlockDevice() noexcept;
    static MYMEDIA_ENGINE_API void resetLockTelemetry(bool enable = true);
    static MYMEDIA_ENGINE_API LockTelemetry lockTelemetry();
    static void recordReadback(std::chrono::steady_clock::duration elapsed);

    static std::optional<uint64_t> adapterLuid(void* device) noexcept;
    void configureHostDevice(void* device, void* context, uint64_t adapterLuid) noexcept;
    void invalidateHostDevice() noexcept;
    uint64_t generation() const noexcept { return m_generation.load(); }
    void releaseDevice() noexcept;
    bool hasHostDevice() const noexcept;
    bool isDeviceRemoved() const noexcept;
    double lockWaitP95Ms() const noexcept;
    double lockHoldP95Ms() const noexcept;
    void retainFrameLease() noexcept { ++m_outstandingLeases; }
    void releaseFrameLease() noexcept { --m_outstandingLeases; }
    AVBufferRefPtr createDevice(std::optional<uint64_t> target, Status& status);

private:
    const uint32_t m_maxSessions{};
    std::atomic<uint32_t> m_activeSessions{};
    std::atomic<uint32_t> m_peakActiveSessions{};
    std::atomic<uint64_t> m_rejectedOverCapacity{};
    std::atomic<uint32_t> m_outstandingLeases{};
    std::atomic<uint64_t> m_generation{};
    mutable std::recursive_mutex m_deviceMutex{};
    static constexpr std::size_t kTimingWindow{128U};
    static constexpr std::size_t kTimingStride{16U};
    WaitSamples m_waitSamples{};
    std::array<double, kTimingWindow> m_holdSamples{};
    std::atomic<double> m_holdP95{};
    std::chrono::steady_clock::time_point m_acquired{};
    std::size_t m_sampleCount{};
    std::size_t m_depth{};
    uint64_t m_deviceLuid{};
    std::optional<uint64_t> m_cachedTarget{};
    AVBufferRefPtr m_standaloneDevice{};
    struct D3D11State;
    std::unique_ptr<D3D11State> m_d3d{};
    mutable std::atomic<uint64_t> m_debugLayerIssues{};
    bool m_hostConfigured{false};
    void dumpDiagnostics() const noexcept;
    mutable std::atomic<int32_t> m_removedReason{};
};

using HwDeviceContextPtr = std::shared_ptr<HwDeviceContext>;
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H
