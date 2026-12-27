#include "codec.h"
#include "resource_governor.h"

namespace mymedia::engine
{
Status Codec::open(const AVStream* stream, int threadCount, AVBufferRef* hwDevice,
                   AVPixelFormat (*getFormat)(AVCodecContext*, const AVPixelFormat*), void* opaque)
{
    m_context.reset();
    m_streamIndex = kInvalidStreamIndex;
    if (!stream || !stream->codecpar)
        return Status::Error(ErrorCode::StreamNotFound, "Stream unavailable");
    const AVCodec* codec{avcodec_find_decoder(stream->codecpar->codec_id)};
    if (!codec)
        return Status::Error(ErrorCode::CodecNotFound, "Decoder unavailable");
    AVCodecContextPtr context{avcodec_alloc_context3(codec)};
    if (!context)
        return Status::Error(ErrorCode::InternalError, "Codec allocation failed");
    int ret{avcodec_parameters_to_context(context.get(), stream->codecpar)};
    if (ret < 0)
        return ffError(ErrorCode::OpenFailed, ret);
    context->pkt_timebase = stream->time_base;
    if (hwDevice)
    {
        context->hw_device_ctx = av_buffer_ref(hwDevice);
        if (!context->hw_device_ctx)
            return Status::Error(ErrorCode::InternalError, "Hardware device reference failed");
    }
    if (getFormat)
    {
        context->get_format = getFormat;
        context->opaque = opaque;
    }
    context->thread_count = threadCount > 0 ? threadCount : ResourceGovernor::codecThreadCount(1U, false);
    ret = avcodec_open2(context.get(), codec, nullptr);
    if (ret < 0)
        return ffError(ErrorCode::OpenFailed, ret);
    m_streamIndex = stream->index;
    m_context = std::move(context);
    return Status::Ok();
}

Status Codec::send(const AVPacket* packet)
{
    if (!m_context || (packet && packet->stream_index != m_streamIndex))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid decoder or packet");
    const int ret{avcodec_send_packet(m_context.get(), packet)};
    if (ret == AVERROR_EOF)
        return ffError(ErrorCode::EndOfFile, ret);
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);
    return Status::Ok();
}

void Codec::flush()
{
    if (m_context)
        avcodec_flush_buffers(m_context.get());
}
} // namespace mymedia::engine
