#include "video_decoder.h"

namespace mymedia::engine
{
void VideoDecoder::flush()
{
    m_codec.flush();
}

void VideoDecoder::close()
{
    m_codec = {};
    m_frameDuration = 0;
}

Status VideoDecoder::open(const AVStream* stream, double fps)
{
    close();
    if (stream && stream->codecpar && stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
        return Status::Error(ErrorCode::InvalidArgument, "Expected a video stream");
    m_frameDuration = fps > 0 ? 1 / fps : 0;
    return m_codec.open(stream);
}

Status VideoDecoder::sendPacket(const AVPacket* packet)
{
    return m_codec.send(packet);
}

Status VideoDecoder::receiveFrame(VideoFrame& out)
{
    out = {};
    AVCodecContext* ctx{m_codec.m_context.get()};
    if (!ctx)
        return Status::Error(ErrorCode::InvalidArgument, "Decoder is not open");
    AVFramePtr frame{makeFrame()};
    if (!frame)
        return Status::Error(ErrorCode::InternalError, "Frame allocation failed");
    const int ret{avcodec_receive_frame(ctx, frame.get())};
    if (ret == AVERROR(EAGAIN))
        return Status::Ok();
    if (ret < 0)
        return ffError(ret == AVERROR_EOF ? ErrorCode::EndOfFile : ErrorCode::DecodeFailed, ret);
    const double duration{frame->duration > 0 ? seconds(frame->duration, ctx->pkt_timebase) : m_frameDuration};
    out = wrapVideo(frame, seconds(frame->best_effort_timestamp, ctx->pkt_timebase), duration);
    return Status::Ok();
}
} // namespace mymedia::engine
