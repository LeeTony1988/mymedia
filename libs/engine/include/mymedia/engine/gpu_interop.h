#ifndef MYMEDIA_ENGINE_GPU_INTEROP_H
#define MYMEDIA_ENGINE_GPU_INTEROP_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/media_types.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

namespace mymedia::engine
{
enum class HwDecodePreference
{
    Disabled,
    Auto,
    PreferD3D11VA
};

enum class HwDecodeState
{
    SwOnly,
    HwActive,
    SwFallbackActive
};

enum class GpuInteropMode
{
    GpuCopy,
    CpuOnly
};

enum class GpuFrameKind { SharedRingSlot, CpuReadback };
enum class SharedPixelFormat { Nv12, P010, Bgra8 };
enum class HwOutputPath { Software, SharedNv12, SharedP010, VideoProcessorBgra8, CpuReadback };

inline constexpr uint32_t kSharedSlotCount{4U};
inline constexpr uint64_t kProducerKey{0U};
inline constexpr uint64_t kConsumerKey{1U};
inline constexpr uint32_t kAcquireTimeoutMs{5000U};

// Keep the descriptor alive while opening/caching NT handles. They are borrowed
// from the descriptor, never CloseHandle them on the consumer device.
class SharedFrameRingHandle
{
public:
    virtual ~SharedFrameRingHandle() = default;
    virtual uint64_t adapterLuid() const noexcept = 0;
    virtual uint64_t ringGeneration() const noexcept = 0;
    virtual SharedPixelFormat pixelFormat() const noexcept = 0;
    virtual int width() const noexcept = 0;
    virtual int height() const noexcept = 0;
    virtual uint32_t slotCount() const noexcept = 0;
    virtual void* sharedHandle(uint32_t index) const noexcept = 0;
    virtual bool active() const noexcept = 0;
};

// One consumer per publication. Keep the lease until the private copy is done.
// OpenSharedResource1 on a D3D11 device with matching adapterLuid, then call
// AcquireSync(kConsumerKey, kAcquireTimeoutMs). ONLY S_OK grants ownership:
// WAIT_TIMEOUT and WAIT_ABANDONED are positive, so FAILED(hr) is insufficient.
// After a successful acquire, copy, ReleaseSync(kProducerKey), then Flush()
// the immediate context before finishConsumption(S_OK) and dropping the lease.
// On failure pass the first non-S_OK HRESULT to finishConsumption, including
// LUID mismatch, non-D3D11 RHI, import and SRV/sampling probe failures (E_FAIL
// if no HRESULT exists). This triggers P010 -> VP BGRA8 -> CPU fallback.
// Only an intentionally skipped, unacquired frame may be dropped silently.
// P010 output is BT.709 limited. Clear the low six bits before conversion.
class SharedTextureSlotLease
{
public:
    virtual ~SharedTextureSlotLease() = default;
    virtual uint32_t slotIndex() const noexcept = 0;
    virtual const SharedFrameRingHandle* ring() const noexcept = 0;
    virtual void finishConsumption(int32_t result) noexcept = 0;
};

struct GpuVideoFrame
{
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::Nv12};
    double ptsSec{kInvalidPts};
    double durationSec{0.0};
    StreamEpoch epoch{kInvalidEpoch};

    GpuFrameKind kind{GpuFrameKind::CpuReadback};
    SharedPixelFormat sharedFormat{SharedPixelFormat::Nv12};
    uint32_t slotIndex{};
    uint64_t ringGeneration{};
    std::shared_ptr<const SharedFrameRingHandle> sharedRing{};
    std::shared_ptr<SharedTextureSlotLease> slotLease{};

    bool valid() const noexcept
    {
        if (width <= 0 || height <= 0)
            return false;
        // A CPU readback is represented by VideoFrame's planes, never a GPU import.
        return kind == GpuFrameKind::SharedRingSlot && sharedRing && sharedRing->active()
            && slotLease && slotLease->ring() == sharedRing.get() && slotLease->slotIndex() == slotIndex
            && slotIndex < sharedRing->slotCount() && sharedRing->sharedHandle(slotIndex)
            && sharedRing->width() == width && sharedRing->height() == height
            && sharedFormat == sharedRing->pixelFormat() && ringGeneration == sharedRing->ringGeneration();
    }
};

struct HwDecodeTelemetry
{
    HwDecodeState state{HwDecodeState::SwOnly};
    HwDecodePreference requestedMode{HwDecodePreference::Auto};
    GpuInteropMode actualMode{GpuInteropMode::CpuOnly};
    std::string fallbackReason{};
    uint64_t hwFramesDecoded{0};
    uint64_t swFramesDecoded{0};
    uint64_t hwFallbackCount{0};
    uint32_t requestedPoolSize{0};
    uint32_t configuredPoolSize{0};
    uint32_t outstandingLeases{0};
    uint32_t peakActiveHwSessions{0};
    uint64_t rejectedOverCapacity{0};
    uint64_t adapterLuid{};
    uint64_t ringGeneration{};
    uint64_t sharedRingFrames{};
    uint64_t vpBlitFrames{};
    uint64_t cpuReadbackFrames{};
    uint64_t keyedMutexTimeouts{};
    uint64_t keyedMutexAbandoned{};
    uint64_t sharedDeviceErrors{};
    HwOutputPath activeOutputPath{HwOutputPath::Software};
};

inline constexpr uint32_t kMaxHwSurfacePoolSize{64U};

inline constexpr uint32_t computeHwSurfacePoolSize(uint32_t dpbRefFrames = 16U,
                                                    uint32_t reorderFrames = 4U,
                                                    uint32_t maxInFlightDisplay = 3U,
                                                    uint32_t margin = 4U) noexcept
{
    const uint64_t sum{static_cast<uint64_t>(dpbRefFrames) + static_cast<uint64_t>(reorderFrames) +
                       static_cast<uint64_t>(maxInFlightDisplay) + static_cast<uint64_t>(margin)};
    return static_cast<uint32_t>(std::min<uint64_t>(kMaxHwSurfacePoolSize, sum));
}
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_GPU_INTEROP_H
