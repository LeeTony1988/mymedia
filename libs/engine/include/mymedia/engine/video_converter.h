#ifndef MYMEDIA_ENGINE_VIDEO_CONVERTER_H
#define MYMEDIA_ENGINE_VIDEO_CONVERTER_H

#include <mymedia/base/status.h>
#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/video_frame.h>
#include <memory>

namespace mymedia::engine
{

class MYMEDIA_ENGINE_API VideoConverter
{
public:
    VideoConverter();
    ~VideoConverter();

    // A converter instance is single-threaded and must not be used concurrently.
    // When dstFormat is PixelFormat::Other, dst.nativeFormat supplies the target AVPixelFormat.
    base::Status convert(const VideoFrame& src, PixelFormat dstFormat, VideoFrame& dst);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_CONVERTER_H
