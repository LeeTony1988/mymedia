#include "demuxer.h"
#include "thread_manager.h"
#include <cmath>
#include <limits>
#include <string_view>

namespace mymedia::engine
{
namespace
{
constexpr int kDefaultStreamIndex{-1};
constexpr double kTimestampLimitUs{-static_cast<double>(std::numeric_limits<int64_t>::min())};
constexpr const char* kLocalFileProtocolWhitelist{"file"};
constexpr const char* kNetworkProtocolWhitelist{"file,http,https,tcp,tls,rtmp,rtmps,rtsp,rtsps,udp,rtp,crypto"};
} // namespace

void Demuxer::close()
{
    m_context.reset();
    m_interruptContext.reset();
    m_info = {};
}

const MediaInfo& Demuxer::mediaInfo() const
{
    return m_info;
}

const AVStream* Demuxer::videoStream() const
{
    return stream(m_info.video.streamIndex);
}

const AVStream* Demuxer::audioStream() const
{
    return stream(m_info.audio.streamIndex);
}

const AVStream* Demuxer::stream(int index) const
{
    if (!m_context || index < 0 || static_cast<unsigned>(index) >= m_context->nb_streams)
        return nullptr;
    return m_context->streams[index];
}

namespace
{
int interruptCallback(void* opaque)
{
    return static_cast<const DemuxerOpenOptions*>(opaque)->cancelled();
}
}

Status Demuxer::open(const std::string& url, const DemuxerOpenOptions& options)
{
    close();
    if (url.empty())
        return Status::Error(ErrorCode::InvalidArgument, "Missing file name");

    AVDictionary* formatOptions{nullptr};
    AVFormatContext* ctx{nullptr};
    if (options.cancelled())
        return Status::Error(ErrorCode::Aborted, "Open cancelled");
    if (options.cancelFlag || options.sourceCancelFlag)
    {
        m_interruptContext = std::make_unique<DemuxerOpenOptions>(options);
        ctx = avformat_alloc_context();
        if (!ctx)
            return Status::Error(ErrorCode::InternalError, "Format context allocation failed");
        ctx->interrupt_callback.callback = interruptCallback;
        ctx->interrupt_callback.opaque = m_interruptContext.get();
    }

    const char* whitelist{options.allowNetworkProtocols ? kNetworkProtocolWhitelist : kLocalFileProtocolWhitelist};
    int ret{av_dict_set(&formatOptions, "protocol_whitelist", whitelist, 0)};
    if (ret >= 0 && options.allowNetworkProtocols && options.rwTimeoutUs > 0)
    {
        const std::string timeout{std::to_string(options.rwTimeoutUs)};
        ret = av_dict_set(&formatOptions, "rw_timeout", timeout.c_str(), 0);
        if (ret >= 0)
            ret = av_dict_set(&formatOptions, "stimeout", timeout.c_str(), 0);
    }
    if (ret >= 0)
    {
        ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, options.cancelFlag, options.sourceCancelFlag};
        ret = avformat_open_input(&ctx, url.c_str(), nullptr, &formatOptions);
    }
    av_dict_free(&formatOptions);
    AVFormatContextPtr context{ctx};
    if (ret < 0)
    {
        if (ret == AVERROR_EXIT || options.cancelled())
            return Status::Error(ErrorCode::Aborted, "Open cancelled");
        return ffError(ErrorCode::OpenFailed, ret);
    }

    {
        ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, options.cancelFlag, options.sourceCancelFlag};
        ret = avformat_find_stream_info(ctx, nullptr);
    }
    if (ret < 0)
    {
        if (ret == AVERROR_EXIT || options.cancelled())
            return Status::Error(ErrorCode::Aborted, "Open cancelled");
        return ffError(ErrorCode::OpenFailed, ret);
    }

    MediaInfo info{};
    if (ctx->start_time != AV_NOPTS_VALUE)
        info.startSec = ctx->start_time / double(AV_TIME_BASE);
    if (ctx->duration != AV_NOPTS_VALUE)
    {
        double durationSec{ctx->duration / double(AV_TIME_BASE)};
        // Matroska 的 Segment Duration 从 0 起点计时，非零正起点且无单流时长覆盖时需扣除起点偏移
        if (ctx->iformat && ctx->iformat->name
            && std::string_view{ctx->iformat->name}.find("matroska") != std::string_view::npos
            && info.startSec > 0.0 && durationSec > info.startSec)
        {
            bool hasStreamDuration{};
            for (unsigned index{}; index < ctx->nb_streams; ++index)
            {
                if (ctx->streams[index] && ctx->streams[index]->duration != AV_NOPTS_VALUE
                    && ctx->streams[index]->duration > 0)
                {
                    hasStreamDuration = true;
                    break;
                }
            }
            if (!hasStreamDuration)
                durationSec -= info.startSec;
        }
        info.durationSec = durationSec;
    }

    const int video{av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, kDefaultStreamIndex, kDefaultStreamIndex, nullptr, 0)};
    const int audio{av_find_best_stream(ctx, AVMEDIA_TYPE_AUDIO, kDefaultStreamIndex, video >= 0 ? video : kDefaultStreamIndex, nullptr, 0)};
    if (video >= 0)
    {
        AVStream* stream{ctx->streams[video]};
        const AVCodecParameters* p{stream->codecpar};
        const AVRational fps{av_guess_frame_rate(ctx, stream, nullptr)};
        info.video = {video, p->width, p->height, fps.den ? av_q2d(fps) : 0, avcodec_get_name(p->codec_id)};
        if (p->extradata && p->extradata_size > 0)
            info.video.extradata.assign(p->extradata, p->extradata + p->extradata_size);
    }
    if (audio >= 0)
    {
        const AVCodecParameters* p{ctx->streams[audio]->codecpar};
        info.audio = {audio, p->sample_rate, p->ch_layout.nb_channels, avcodec_get_name(p->codec_id)};
        if (p->extradata && p->extradata_size > 0)
            info.audio.extradata.assign(p->extradata, p->extradata + p->extradata_size);
    }
    if (!info.hasVideo() && !info.hasAudio())
        return Status::Error(ErrorCode::StreamNotFound, "No audio or video stream");

    m_context = std::move(context);
    m_info = std::move(info);

    return Status::Ok();
}

bool Demuxer::seekable() const noexcept
{
    return m_context && m_context->pb && (m_context->pb->seekable & AVIO_SEEKABLE_NORMAL);
}

Status Demuxer::seek(double targetSec)
{
    if (!m_context)
        return Status::Error(ErrorCode::InvalidArgument, "File is not open");
    if (!std::isfinite(targetSec))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid seek target");

    const double microseconds{targetSec * AV_TIME_BASE};
    if (std::abs(microseconds) >= kTimestampLimitUs)
        return Status::Error(ErrorCode::InvalidArgument, "Seek target out of range");

    const int64_t targetUs{static_cast<int64_t>(microseconds)};
    int ret{av_seek_frame(m_context.get(), kDefaultStreamIndex, targetUs, AVSEEK_FLAG_BACKWARD)};
    if (ret < 0)
    {
        const AVStream* primary{m_info.hasVideo() ? videoStream() : audioStream()};
        if (primary)
        {
            const int64_t streamTs{av_rescale_q(targetUs, AV_TIME_BASE_Q, primary->time_base)};
            ret = av_seek_frame(m_context.get(), primary->index, streamTs, AVSEEK_FLAG_BACKWARD);
        }
    }
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);
    return Status::Ok();
}

Status Demuxer::readPacket(DemuxPacket& packet)
{
    packet = {};
    if (!m_context)
        return Status::Error(ErrorCode::InvalidArgument, "File is not open");

    AVPacketPtr native{makePacket()};
    if (!native)
        return Status::Error(ErrorCode::InternalError, "Packet allocation failed");

    for (;;)
    {
        // 解封装
        if (m_interruptContext && m_interruptContext->cancelled())
            return Status::Error(ErrorCode::Aborted, "Read cancelled");
        const int ret{av_read_frame(m_context.get(), native.get())};
        if (ret == AVERROR_EXIT || (m_interruptContext && m_interruptContext->cancelled()))
            return Status::Error(ErrorCode::Aborted, "Read cancelled");
        if (ret < 0)
            return ffError(ret == AVERROR_EOF ? ErrorCode::EndOfFile : ErrorCode::DecodeFailed, ret);

        const int index{native->stream_index};
        if (index == m_info.video.streamIndex)
            packet.type = MediaType::Video;
        else if (index == m_info.audio.streamIndex)
            packet.type = MediaType::Audio;
        else
        {
            av_packet_unref(native.get());
            continue;
        }

        packet.raw = std::move(native);
        return Status::Ok();
    }
}
} // namespace mymedia::engine
