#ifndef MYMEDIA_ENGINE_FFMPEG_UTILS_H
#define MYMEDIA_ENGINE_FFMPEG_UTILS_H

#include <mymedia/base/status.h>
#include <mymedia/engine/video_frame.h>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace mymedia::engine
{
using base::ErrorCode;
using base::Status;

struct AVFormatContextDeleter
{
    void operator()(AVFormatContext* context) const noexcept
    {
        avformat_close_input(&context);
    }
};

struct AVCodecContextDeleter
{
    void operator()(AVCodecContext* context) const noexcept
    {
        avcodec_free_context(&context);
    }
};

struct AVPacketDeleter
{
    void operator()(AVPacket* packet) const noexcept
    {
        av_packet_free(&packet);
    }
};

struct SwrContextDeleter
{
    void operator()(SwrContext* context) const noexcept
    {
        swr_free(&context);
    }
};

struct SwsContextDeleter
{
    void operator()(SwsContext* context) const noexcept
    {
        sws_freeContext(context);
    }
};

using AVFormatContextPtr = std::unique_ptr<AVFormatContext, AVFormatContextDeleter>;
using AVCodecContextPtr = std::unique_ptr<AVCodecContext, AVCodecContextDeleter>;
using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;
using AVFramePtr = std::shared_ptr<AVFrame>;
using SwrContextPtr = std::unique_ptr<SwrContext, SwrContextDeleter>;
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;

struct DemuxPacket
{
    MediaType type{MediaType::Unknown};
    AVPacketPtr raw{};
};

inline Status ffError(ErrorCode code, int err)
{
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(err, message, sizeof(message));
    return Status::Error(code, message);
}

inline double seconds(int64_t ts, AVRational base)
{
    return ts == AV_NOPTS_VALUE ? kInvalidPts : ts * av_q2d(base);
}

inline AVFramePtr makeFrame()
{
    return AVFramePtr{av_frame_alloc(), [](AVFrame* frame) { av_frame_free(&frame); }};
}

inline AVPacketPtr makePacket()
{
    return AVPacketPtr{av_packet_alloc()};
}

inline PixelFormat pixelFormat(AVPixelFormat format)
{
    switch (format)
    {
    case AV_PIX_FMT_NONE:
        return PixelFormat::Unknown;
    case AV_PIX_FMT_YUV420P:
        return PixelFormat::Yuv420p;
    case AV_PIX_FMT_NV12:
        return PixelFormat::Nv12;
    case AV_PIX_FMT_RGB24:
        return PixelFormat::Rgb24;
    case AV_PIX_FMT_BGRA:
        return PixelFormat::Bgra32;
    default:
        return PixelFormat::Other;
    }
}

inline VideoFrame wrapVideo(const AVFramePtr& frame, double pts, double duration)
{
    VideoFrame out{};
    out.width = frame->width;
    out.height = frame->height;
    out.nativeFormat = frame->format;
    out.format = pixelFormat(static_cast<AVPixelFormat>(frame->format));
    for (std::size_t i{0}; i < out.data.size(); ++i)
    {
        out.data[i] = frame->data[i];
        out.linesize[i] = frame->linesize[i];
    }
    out.ptsSec = pts;
    out.durationSec = duration;
    out.owner = frame;
    return out;
}

struct Codec
{
    AVCodecContextPtr m_context{};
    int m_streamIndex{-1};

    Status open(const AVStream* stream)
    {
        m_context.reset();
        m_streamIndex = -1;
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
        ret = avcodec_open2(context.get(), codec, nullptr);
        if (ret < 0)
            return ffError(ErrorCode::OpenFailed, ret);
        m_streamIndex = stream->index;
        m_context = std::move(context);
        return Status::Ok();
    }

    Status send(const AVPacket* packet)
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
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_FFMPEG_UTILS_H
