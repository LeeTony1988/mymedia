#ifndef MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H
#define MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H

#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/media_types.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include "ffmpeg_utils.h"

namespace mymedia::engine
{
class HwDeviceContext : public std::enable_shared_from_this<HwDeviceContext>
{
public:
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
    void lockDevice() noexcept;
    void unlockDevice() noexcept;

    AVBufferRefPtr createDevice(void* hostDevice, void* hostContext, Status& status);
    std::shared_ptr<const void> createLease(const AVFrame* frame) noexcept;

private:
    const uint32_t m_maxSessions{};
    std::atomic<uint32_t> m_activeSessions{};
    std::atomic<uint32_t> m_peakActiveSessions{};
    std::atomic<uint64_t> m_rejectedOverCapacity{};
    std::atomic<uint32_t> m_outstandingLeases{};
    mutable std::recursive_mutex m_deviceMutex{};
    AVBufferRefPtr m_standaloneDevice{};
};

using HwDeviceContextPtr = std::shared_ptr<HwDeviceContext>;
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_HW_DEVICE_CONTEXT_H
