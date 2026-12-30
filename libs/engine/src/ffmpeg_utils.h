#ifndef MYMEDIA_ENGINE_FFMPEG_UTILS_H
#define MYMEDIA_ENGINE_FFMPEG_UTILS_H

#include <mymedia/base/status.h>
#include <mymedia/engine/video_frame.h>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace mymedia::engine
{
using base::ErrorCode;
using base::Status;

struct AVFilterGraphDeleter
{
    void operator()(AVFilterGraph* graph) const noexcept
    {
        avfilter_graph_free(&graph);
    }
};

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

struct AVBufferRefDeleter
{
    void operator()(AVBufferRef* buffer) const noexcept
    {
        av_buffer_unref(&buffer);
    }
};

using AVFilterGraphPtr = std::unique_ptr<AVFilterGraph, AVFilterGraphDeleter>;
using AVFormatContextPtr = std::unique_ptr<AVFormatContext, AVFormatContextDeleter>;
using AVCodecContextPtr = std::unique_ptr<AVCodecContext, AVCodecContextDeleter>;
using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;
using AVFramePtr = std::shared_ptr<AVFrame>;
using SwrContextPtr = std::unique_ptr<SwrContext, SwrContextDeleter>;
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;
using AVBufferRefPtr = std::unique_ptr<AVBufferRef, AVBufferRefDeleter>;

struct DemuxPacket
{
    MediaType type{MediaType::Unknown};
    AVPacketPtr raw{};
    StreamEpoch epoch{kInitialEpoch};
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

inline void copyVideoColorMetadata(const AVFramePtr& frame, VideoFrame& out)
{
    switch (frame->colorspace)
    {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        out.colorSpace = ColorSpace::Bt601;
        break;
    case AVCOL_SPC_BT709:
        out.colorSpace = ColorSpace::Bt709;
        break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        out.colorSpace = ColorSpace::Bt2020;
        break;
    default:
        break;
    }
    if (frame->color_range == AVCOL_RANGE_JPEG)
        out.colorRange = ColorRange::Full;
    else if (frame->color_range == AVCOL_RANGE_MPEG)
        out.colorRange = ColorRange::Limited;
}

inline VideoFrame wrapVideo(const AVFramePtr& frame, double pts, double duration)
{
    VideoFrame out{};
    out.width = frame->width;
    out.height = frame->height;
    copyVideoColorMetadata(frame, out);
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

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_FFMPEG_UTILS_H
