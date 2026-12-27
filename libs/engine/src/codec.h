#ifndef MYMEDIA_ENGINE_CODEC_H
#define MYMEDIA_ENGINE_CODEC_H

#include "ffmpeg_utils.h"

namespace mymedia::engine
{

struct Codec
{
    AVCodecContextPtr m_context{};
    int m_streamIndex{kInvalidStreamIndex};

    Status open(const AVStream* stream, int threadCount = 0);
    Status send(const AVPacket* packet);
    void flush();
};

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_CODEC_H
