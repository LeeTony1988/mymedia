#ifndef MYMEDIA_ENGINE_VIDEO_DECODER_H
#define MYMEDIA_ENGINE_VIDEO_DECODER_H

#include <mymedia/engine/video_frame.h>
#include "codec.h"

namespace mymedia::engine
{
class VideoDecoder
{
public:
    base::Status open(const AVStream* stream, double fps = 0.0, int threadCount = 0);
    void setDecodeTier(DecodeTier tier);
    // Drain receiveFrame() after each packet. A null packet starts end-of-stream draining.
    base::Status sendPacket(const AVPacket* packet);
    // Success with an empty frame means more input is needed. EndOfFile denotes a fully drained decoder.
    base::Status receiveFrame(VideoFrame& out);
    void flush();
    void close();

private:
    Codec m_codec{};
    double m_frameDuration{0};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_DECODER_H
