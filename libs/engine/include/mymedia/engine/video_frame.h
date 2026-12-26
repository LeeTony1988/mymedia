#ifndef MYMEDIA_ENGINE_VIDEO_FRAME_H
#define MYMEDIA_ENGINE_VIDEO_FRAME_H

#include <mymedia/engine/media_types.h>
#include <array>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{

struct VideoFrame
{
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::Unknown};
    int nativeFormat{-1};
    std::array<const uint8_t*, 4> data{};
    std::array<int, 4> linesize{};
    double ptsSec{kInvalidPts};
    double durationSec{0};
    std::shared_ptr<void> owner{};

    bool valid() const
    {
        return width > 0 && height > 0 && format != PixelFormat::Unknown && data[0];
    }
};

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_FRAME_H
