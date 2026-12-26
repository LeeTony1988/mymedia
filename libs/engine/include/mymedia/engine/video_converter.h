#ifndef MYMEDIA_ENGINE_VIDEO_CONVERTER_H
#define MYMEDIA_ENGINE_VIDEO_CONVERTER_H

#include <mymedia/base/status.h>
#include <mymedia/engine/video_frame.h>
#include <mymedia/engine/engine_exports.h>
#include <memory>

namespace mymedia::engine
{

class MYMEDIA_ENGINE_API VideoConverter
{
public:
    VideoConverter();
    ~VideoConverter();
    base::Status convert(const VideoFrame& src, PixelFormat dstFormat, VideoFrame& dst);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_CONVERTER_H
