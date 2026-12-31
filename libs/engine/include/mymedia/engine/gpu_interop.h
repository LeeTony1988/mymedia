#ifndef MYMEDIA_ENGINE_GPU_INTEROP_H
#define MYMEDIA_ENGINE_GPU_INTEROP_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/media_types.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>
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
    ZeroCopyD3D11,
    CpuOnly
};

enum class GpuFrameKind
{
    NativeD3D11Texture,
    CpuReadback
};

enum class NativePixelFormat
{
    Nv12,
    P010
};

enum class HwOutputPath
{
    Software,
    ZeroCopyNv12,
    ZeroCopyP010,
    CpuReadback
};

// Lazily cover the playback ring, presentation, and slots awaiting Control retirement.
inline constexpr std::size_t kSharedOutputPoolSize{12U};

struct GpuVideoFrame
{
    int width{0};
    int height{0};
    int codedWidth{0};
    int codedHeight{0};
    uint32_t arraySlice{0};
    uint32_t arraySize{0};
    PixelFormat format{PixelFormat::Nv12};
    NativePixelFormat nativeFormat{NativePixelFormat::Nv12};
    uint64_t adapterLuid{0};
    // Producer pointer and NT handle are borrowed for the lifetime of frameLease.
    void* nativeTexture{nullptr};
    void* sharedHandle{};
    uint64_t surfaceId{};
    uint64_t mutexKey{};
    std::shared_ptr<const void> frameLease{};
    // Aliases the lease without keeping a retired surface alive.
    std::weak_ptr<std::atomic<bool>> poisonFlag{};
    double ptsSec{kInvalidPts};
    double durationSec{0.0};
    StreamEpoch epoch{kInvalidEpoch};
    GpuFrameKind kind{GpuFrameKind::CpuReadback};

    bool valid() const noexcept
    {
        return kind == GpuFrameKind::NativeD3D11Texture && nativeTexture != nullptr && frameLease
            && sharedHandle && surfaceId != 0U
            && width > 0 && height > 0 && codedWidth >= width && codedHeight >= height && arraySize > 0
            && arraySlice < arraySize;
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
    uint64_t zeroCopyFrames{0};
    uint32_t requestedPoolSize{0};
    uint32_t configuredPoolSize{0};
    uint32_t outstandingLeases{0};
    uint32_t peakActiveHwSessions{0};
    uint64_t rejectedOverCapacity{0};
    uint64_t adapterLuid{0};
    uint64_t cpuReadbackFrames{0};
    uint64_t deviceRemovedErrors{0};
    uint64_t debugLayerIssues{};
    uint32_t sharedOutputPoolSize{0U};
    uint64_t sharedPoolExhaustedDrops{0U};
    uint64_t sharedMutexTimeouts{0U};
    HwOutputPath activeOutputPath{HwOutputPath::Software};
};

inline constexpr uint32_t kMaxHwSurfacePoolSize{64U};
inline constexpr uint32_t kMinDecodeDpbPoolSize{8U};
inline constexpr uint32_t kDecodeDpbSafetyMargin{4U};
inline constexpr uint32_t kDefaultDpbRefFrames{16U};
inline constexpr uint32_t kDefaultReorderFrames{4U};
inline constexpr uint32_t kDefaultDisplayInFlight{2U};
inline constexpr uint32_t kDefaultDeferredRelease{2U};
inline constexpr uint32_t kDefaultSurfaceMargin{2U};

inline constexpr uint32_t computeCopyOutDpbPoolSize(uint32_t codecMinSurfaces) noexcept
{
    const uint64_t sum{static_cast<uint64_t>(codecMinSurfaces) + kDecodeDpbSafetyMargin};
    const uint32_t requested{static_cast<uint32_t>(std::min<uint64_t>(sum, kMaxHwSurfacePoolSize))};
    return std::clamp(requested, kMinDecodeDpbPoolSize, kMaxHwSurfacePoolSize);
}

inline constexpr uint32_t computeHwSurfacePoolSize(uint32_t dpbRefFrames = kDefaultDpbRefFrames,
                                                    uint32_t reorderFrames = kDefaultReorderFrames,
                                                    uint32_t displayInFlight = kDefaultDisplayInFlight,
                                                    uint32_t deferredRelease = kDefaultDeferredRelease,
                                                    uint32_t margin = kDefaultSurfaceMargin) noexcept
{
    const uint64_t sum{static_cast<uint64_t>(dpbRefFrames) + static_cast<uint64_t>(reorderFrames)
        + static_cast<uint64_t>(displayInFlight) + static_cast<uint64_t>(deferredRelease)
        + static_cast<uint64_t>(margin)};
    return static_cast<uint32_t>(std::min<uint64_t>(kMaxHwSurfacePoolSize, sum));
}
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_GPU_INTEROP_H
