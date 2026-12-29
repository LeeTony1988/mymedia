#include "audio_decoder.h"

namespace mymedia::engine
{
namespace
{
constexpr int kMaxAudioChannels{64};
} // namespace

AudioDecoder::~AudioDecoder()
{
    close();
}

void AudioDecoder::setFallbackPts(double pts) noexcept
{
    if (!isValidPts(m_nextPts) && isValidPts(pts))
        m_nextPts = pts;
}

void AudioDecoder::flush()
{
    m_codec.flush();
    resetConversionState();
}

void AudioDecoder::close()
{
    m_codec = {};
    resetConversionState();
}

void AudioDecoder::resetConversionState()
{
    m_swr.reset();
    av_channel_layout_uninit(&m_layout);
    m_sampleRate = 0;
    m_format = AV_SAMPLE_FMT_NONE;
    m_nextPts = kInvalidPts;
    m_draining = false;
}

Status AudioDecoder::open(CodecInput input, const AudioSpec& targetSpec, int threadCount)
{
    close();
    const AVStream* stream{input.m_stream};
    if (input.m_video || (stream && stream->codecpar && stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO))
        return Status::Error(ErrorCode::InvalidArgument, "Expected an audio stream");
    if (targetSpec.format != SampleFormat::S16 || targetSpec.sampleRate <= 0 || targetSpec.channels <= 0 || targetSpec.channels > kMaxAudioChannels)
        return Status::Error(ErrorCode::InvalidArgument, "Invalid target PCM format");
    m_target = targetSpec;
    return m_codec.open(input, threadCount);
}

Status AudioDecoder::setup(const AVFrame& frame)
{
    if (m_swr)
    {
        if (frame.sample_rate != m_sampleRate || frame.format != m_format || av_channel_layout_compare(&frame.ch_layout, &m_layout) != 0)
            return Status::Error(ErrorCode::NotSupported, "Audio format changed during playback");
        return Status::Ok();
    }

    // 创建重采样器
    m_sampleRate = frame.sample_rate;
    m_format = frame.format;
    av_channel_layout_uninit(&m_layout);
    int ret{av_channel_layout_copy(&m_layout, &frame.ch_layout)};
    if (ret < 0)
        return ffError(ErrorCode::InternalError, ret);

    AVChannelLayout output{};
    av_channel_layout_default(&output, m_target.channels);
    SwrContext* context{nullptr};
    ret = swr_alloc_set_opts2(&context, &output, AV_SAMPLE_FMT_S16, m_target.sampleRate, &m_layout, static_cast<AVSampleFormat>(m_format), m_sampleRate, 0, nullptr);
    SwrContextPtr swr{context};
    av_channel_layout_uninit(&output);
    if (ret >= 0)
        ret = swr_init(swr.get());
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);

    m_swr = std::move(swr);
    return Status::Ok();
}

Status AudioDecoder::resample(const AVFrame* frame, AudioFrame& out)
{
    if (frame)
    {
        // 检查是否需要创建重采样器
        const Status status{setup(*frame)};
        if (!status.ok())
            return status;

        const double pts{seconds(frame->best_effort_timestamp, m_codec.m_context->pkt_timebase)};
        if (isValidPts(pts))
            m_nextPts = pts - swr_get_delay(m_swr.get(), m_sampleRate) / double(m_sampleRate);
    }
    if (!m_swr)
        return ffError(ErrorCode::EndOfFile, AVERROR_EOF);

    const int samples{frame ? frame->nb_samples : 0};
    const int capacity{swr_get_out_samples(m_swr.get(), samples)};
    if (capacity < 0)
        return ffError(ErrorCode::DecodeFailed, capacity);

    const std::size_t stride{static_cast<std::size_t>(m_target.channels) * m_target.bytesPerSample()};
    out.pcmData.resize(capacity * stride);
    uint8_t* data{out.pcmData.data()};

    // 重采样
    const int count{swr_convert(m_swr.get(), &data, capacity, frame ? frame->extended_data : nullptr, samples)};
    if (count < 0)
        return ffError(ErrorCode::DecodeFailed, count);
    out.pcmData.resize(count * stride);
    if (!frame && !count)
        return ffError(ErrorCode::EndOfFile, AVERROR_EOF);

    out.spec = m_target;
    out.sampleCount = count;
    if (!isValidPts(m_nextPts))
        m_nextPts = 0.0;
    out.ptsSec = m_nextPts;
    m_nextPts += count / double(m_target.sampleRate);
    return Status::Ok();
}

Status AudioDecoder::sendPacket(const AVPacket* packet)
{
    return m_codec.send(packet);
}

Status AudioDecoder::receiveFrame(AudioFrame& out)
{
    out = {};
    AVCodecContext* ctx{m_codec.m_context.get()};
    if (!ctx)
        return Status::Error(ErrorCode::InvalidArgument, "Decoder is not open");
    while (!m_draining)
    {
        AVFramePtr frame{makeFrame()};
        if (!frame)
            return Status::Error(ErrorCode::InternalError, "Frame allocation failed");

        const int ret{avcodec_receive_frame(ctx, frame.get())};
        if (ret == AVERROR(EAGAIN))
            return Status::Ok();
        if (ret == AVERROR_EOF)
        {
            m_draining = true;
            break;
        }
        if (ret < 0)
            return ffError(ErrorCode::DecodeFailed, ret);
        const Status status{resample(frame.get(), out)};
        if (!status.ok() || out.sampleCount > 0)
            return status;
    }
    return resample(nullptr, out);
}
} // namespace mymedia::engine
