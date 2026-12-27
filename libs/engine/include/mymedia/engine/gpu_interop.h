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
    AutoZeroCopy,
    GpuCopy,
    CpuOnly
};

struct GpuVideoFrame
{
    void* textureHandle{nullptr};
    uint32_t subresourceIndex{0};
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::Nv12};
    double ptsSec{kInvalidPts};
    double durationSec{0.0};
    StreamEpoch epoch{kInvalidEpoch};
    std::shared_ptr<const void> lease{};

    bool valid() const noexcept
    {
        return textureHandle != nullptr && width > 0 && height > 0 && lease != nullptr;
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
