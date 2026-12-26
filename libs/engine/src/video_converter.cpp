#include <mymedia/engine/video_converter.h>
#include "ffmpeg_utils.h"
extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

namespace mymedia::engine
{
namespace
{
constexpr int kFrameBufferAlignment{32};

AVPixelFormat native(PixelFormat format, int other)
{
    switch (format)
    {
    case PixelFormat::Yuv420p:
        return AV_PIX_FMT_YUV420P;
    case PixelFormat::Nv12:
        return AV_PIX_FMT_NV12;
    case PixelFormat::Rgb24:
        return AV_PIX_FMT_RGB24;
    case PixelFormat::Bgra32:
        return AV_PIX_FMT_BGRA;
    case PixelFormat::Other:
        return static_cast<AVPixelFormat>(other);
    default:
        return AV_PIX_FMT_NONE;
    }
}
} // namespace

struct VideoConverter::Impl
{
    SwsContextPtr m_context{};
};

VideoConverter::VideoConverter()
    : m_impl{std::make_unique<Impl>()}
{
}

VideoConverter::~VideoConverter() = default;

Status VideoConverter::convert(const VideoFrame& src, PixelFormat dstFormat, VideoFrame& dst)
{
    const AVPixelFormat from{native(src.format, src.nativeFormat)};
    const AVPixelFormat to{native(dstFormat, dst.nativeFormat)};

    if (!src.valid() || !av_pix_fmt_desc_get(from) || !av_pix_fmt_desc_get(to) || !sws_isSupportedInput(from) || !sws_isSupportedOutput(to))
        return Status::Error(ErrorCode::NotSupported, "Unsupported pixel format");

    if ((av_pix_fmt_desc_get(from)->flags & AV_PIX_FMT_FLAG_PAL) && !src.data[1])
        return Status::Error(ErrorCode::InvalidArgument, "Missing palette");

    const int planes{av_pix_fmt_count_planes(from)};
    for (int i{0}; i < planes; ++i)
    {
        const int minimum{av_image_get_linesize(from, src.width, i)};
        if (!src.data[i] || minimum < 0 || std::abs(static_cast<int64_t>(src.linesize[i])) < minimum)
            return Status::Error(ErrorCode::InvalidArgument, "Missing or invalid video plane");
    }
    if (from == to)
    {
        dst = src;
        return Status::Ok();
    }

    // The cache may reuse the context or free it before returning a replacement.
    m_impl->m_context.reset(sws_getCachedContext(m_impl->m_context.release(),
        src.width,
        src.height,
        from,
        src.width,
        src.height,
        to,
        SWS_BILINEAR,
        nullptr,
        nullptr,
        nullptr));
    if (!m_impl->m_context)
        return Status::Error(ErrorCode::InternalError, "Could not initialize video conversion");

    AVFramePtr frame{makeFrame()};
    if (!frame)
        return Status::Error(ErrorCode::InternalError, "Frame allocation failed");
    frame->width = src.width;
    frame->height = src.height;
    frame->format = to;

    int ret{av_frame_get_buffer(frame.get(), kFrameBufferAlignment)};
    if (ret < 0)
        return ffError(ErrorCode::InternalError, ret);

    ret = sws_scale(m_impl->m_context.get(), src.data.data(), src.linesize.data(), 0, src.height, frame->data, frame->linesize);
    if (ret != src.height)
        return Status::Error(ErrorCode::DecodeFailed, "Incomplete video conversion");

    // Save the epoch before replacing dst in case src and dst alias.
    const StreamEpoch sourceEpoch{src.epoch};
    dst = wrapVideo(frame, src.ptsSec, src.durationSec);
    dst.epoch = sourceEpoch;

    return Status::Ok();
}
} // namespace mymedia::engine
