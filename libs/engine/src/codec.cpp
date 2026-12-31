#include "codec.h"
#include "resource_monitor.h"
#include <cstring>
#include <limits>

namespace mymedia::engine
{
namespace
{
constexpr int kMaxFrameRateDenominator{100000};
struct ParametersDeleter
{
    void operator()(AVCodecParameters* parameters) const noexcept
    {
        avcodec_parameters_free(&parameters);
    }
};
} // namespace

// Only the local source owns native packets. Other sources supply byte views
// with no guarantee of decoder padding, and timestamps in seconds.
Status copyPacket(const MediaPacket& packet, int streamIndex, AVPacketPtr& native)
{
    if (!packet.data || !packet.size || packet.size > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid packet payload");
    native = makePacket();
    if (!native)
        return Status::Error(ErrorCode::InternalError, "Packet allocation failed");
    const int result{av_new_packet(native.get(), static_cast<int>(packet.size))};
    if (result < 0)
        return ffError(ErrorCode::InternalError, result);
    std::memcpy(native->data, packet.data, packet.size);
    native->stream_index = streamIndex;
    native->pts = isValidPts(packet.ptsSec) ? std::llround(packet.ptsSec * AV_TIME_BASE) : AV_NOPTS_VALUE;
    native->dts = isValidPts(packet.dtsSec) ? std::llround(packet.dtsSec * AV_TIME_BASE) : AV_NOPTS_VALUE;
    native->duration = packet.durationSec > 0 ? std::llround(packet.durationSec * AV_TIME_BASE) : 0;
    if (packet.isKeyFrame)
        native->flags |= AV_PKT_FLAG_KEY;
    return Status::Ok();
}

Status CodecInput::fillParameters(AVCodecParameters& parameters, const AVCodec*& decoder) const
{
    if (!m_video && !m_audio)
        return Status::Error(ErrorCode::StreamNotFound, "Stream unavailable");
    const std::string& name{m_video ? m_video->codec : m_audio->codec};
    decoder = avcodec_find_decoder_by_name(name.c_str());
    if (!decoder || decoder->type != (m_video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO))
        return Status::Error(ErrorCode::CodecNotFound, "Unknown or incompatible elementary stream codec");
    parameters.codec_type = decoder->type;
    parameters.codec_id = decoder->id;
    if (m_video)
    {
        parameters.width = m_video->width;
        parameters.height = m_video->height;
        if (m_video->fps > 0 && std::isfinite(m_video->fps))
            parameters.framerate = av_d2q(m_video->fps, kMaxFrameRateDenominator);
    }
    else
    {
        parameters.sample_rate = m_audio->sampleRate;
        if (m_audio->channels > 0)
            av_channel_layout_default(&parameters.ch_layout, m_audio->channels);
    }
    const std::vector<uint8_t>& extra{m_video ? m_video->extradata : m_audio->extradata};
    if (!extra.empty())
    {
        if (extra.size() > std::numeric_limits<int>::max() - AV_INPUT_BUFFER_PADDING_SIZE)
            return Status::Error(ErrorCode::InvalidArgument, "Codec configuration too large");
        parameters.extradata = static_cast<uint8_t*>(av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!parameters.extradata)
            return Status::Error(ErrorCode::ResourceExhausted, "Codec configuration allocation failed");
        std::memcpy(parameters.extradata, extra.data(), extra.size());
        parameters.extradata_size = static_cast<int>(extra.size());
    }
    return Status::Ok();
}

Status Codec::open(CodecInput input, int threadCount, AVBufferRef* hwDevice,
                   AVPixelFormat (*getFormat)(AVCodecContext*, const AVPixelFormat*), void* opaque)
{
    m_context.reset();
    m_streamIndex = kInvalidStreamIndex;
    const AVStream* stream{input.m_stream};
    const AVCodec* codec{};
    std::unique_ptr<AVCodecParameters, ParametersDeleter> parameters{};
    if (stream)
    {
        if (!stream->codecpar)
            return Status::Error(ErrorCode::StreamNotFound, "Stream unavailable");
        codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec)
            return Status::Error(ErrorCode::CodecNotFound, "Decoder unavailable");
    }
    else
    {
        parameters.reset(avcodec_parameters_alloc());
        if (!parameters)
            return Status::Error(ErrorCode::ResourceExhausted, "Codec parameter allocation failed");
        const Status status{input.fillParameters(*parameters, codec)};
        if (!status.ok())
            return status;
    }
    AVCodecContextPtr context{avcodec_alloc_context3(codec)};
    if (!context)
        return Status::Error(ErrorCode::InternalError, "Codec allocation failed");
    int ret{avcodec_parameters_to_context(context.get(), stream ? stream->codecpar : parameters.get())};
    if (ret < 0)
        return ffError(ErrorCode::OpenFailed, ret);
    context->pkt_timebase = stream ? stream->time_base : AV_TIME_BASE_Q;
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
    context->thread_count = threadCount > 0 ? threadCount : ResourceMonitor::codecThreadCount(1U, false);
    ret = avcodec_open2(context.get(), codec, nullptr);
    if (ret < 0)
        return ffError(ErrorCode::OpenFailed, ret);
    m_streamIndex = stream ? stream->index : (input.m_video ? input.m_video->streamIndex : input.m_audio->streamIndex);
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
    if (ret == AVERROR(EAGAIN))
        return Status::Error(ErrorCode::ResourceExhausted, "Decoder input queue is full");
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
