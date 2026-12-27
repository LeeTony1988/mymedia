#ifndef MYMEDIA_ENGINE_VIDEO_FRAME_H
#define MYMEDIA_ENGINE_VIDEO_FRAME_H

#include <mymedia/engine/media_types.h>
#include <mymedia/engine/gpu_interop.h>
#include <array>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{

inline constexpr std::size_t kMaxVideoPlanes{4};
inline constexpr int kInvalidNativeFormat{-1};

struct VideoFrame
{
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::Unknown};
    int nativeFormat{kInvalidNativeFormat};
    std::array<const uint8_t*, kMaxVideoPlanes> data{};
    std::array<int, kMaxVideoPlanes> linesize{};
    double ptsSec{kInvalidPts};
    double durationSec{0};
    StreamEpoch epoch{kInitialEpoch};
    std::shared_ptr<void> owner{};
    GpuVideoFrame gpuFrame{};

    bool valid() const
    {
        return gpuFrame.valid() || (width > 0 && height > 0 && format != PixelFormat::Unknown && data[0]);
    }
};

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_FRAME_H
