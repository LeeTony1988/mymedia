#ifndef MYMEDIA_ENGINE_CODEC_H
#define MYMEDIA_ENGINE_CODEC_H

#include "ffmpeg_utils.h"
#include <mymedia/engine/media_packet.h>

namespace mymedia::engine
{

// File sources retain their native stream. Push sources supply elementary
// stream parameters with timestamps expressed in microseconds.
struct CodecInput
{
    CodecInput(const AVStream* stream) : m_stream{stream} {}
    CodecInput(const VideoStreamInfo& info) : m_video{&info} {}
    CodecInput(const AudioStreamInfo& info) : m_audio{&info} {}

    const AVStream* m_stream{};
    const VideoStreamInfo* m_video{};
    const AudioStreamInfo* m_audio{};

    Status fillParameters(AVCodecParameters& parameters, const AVCodec*& decoder) const;
};

Status copyPacket(const MediaPacket& packet, int streamIndex, AVPacketPtr& native);

struct Codec
{
    AVCodecContextPtr m_context{};
    int m_streamIndex{kInvalidStreamIndex};

    Status open(CodecInput input, int threadCount = 0, AVBufferRef* hwDevice = nullptr,
                AVPixelFormat (*getFormat)(AVCodecContext*, const AVPixelFormat*) = nullptr, void* opaque = nullptr);
    Status send(const AVPacket* packet);
    void flush();
};

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_CODEC_H
