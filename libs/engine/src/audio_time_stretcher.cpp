#include "audio_time_stretcher.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace mymedia::engine
{
namespace
{
constexpr double kAtempoStageMin{0.5};
constexpr double kAtempoStageMax{2.0};
constexpr double kPtsDiscontinuityThresholdSec{0.25};
constexpr int kMaxAudioChannels{64};
constexpr std::size_t kLayoutBufferSize{256};
constexpr int kFilterThreadCount{1};

bool sameSpec(const AudioSpec& left, const AudioSpec& right)
{
    return left.sampleRate == right.sampleRate && left.channels == right.channels && left.format == right.format;
}
} // namespace

AudioTimeStretcher::~AudioTimeStretcher() = default;

Status AudioTimeStretcher::configure(const AudioSpec& spec, double rate)
{
    if (!isValidPlaybackRate(rate) || spec.format != SampleFormat::S16 || spec.sampleRate <= 0
        || spec.channels <= 0 || spec.channels > kMaxAudioChannels)
        return Status::Error(ErrorCode::InvalidArgument, "Invalid audio format or playback rate");
    const bool bypass{isNormalPlaybackRate(rate)};
    if (m_configured && sameSpec(m_spec, spec) && m_bypass == bypass && std::abs(m_rate - rate) <= kPlaybackRateEpsilon)
        return Status::Ok();

    reset();
    m_spec = spec;
    m_bypass = bypass;
    m_rate = bypass ? kDefaultPlaybackRate : rate;
    const Status status{m_bypass ? Status::Ok() : buildGraph()};
    m_configured = status.ok();
    return status;
}

double AudioTimeStretcher::rate() const noexcept
{
    return m_rate;
}

bool AudioTimeStretcher::isBypassed() const noexcept
{
    return m_bypass;
}

Status AudioTimeStretcher::buildGraph()
{
    AVFilterGraphPtr graph{avfilter_graph_alloc()};
    if (!graph)
        return Status::Error(ErrorCode::InternalError, "Audio filter graph allocation failed");
    graph->nb_threads = kFilterThreadCount;
    AVChannelLayout layout{};
    av_channel_layout_default(&layout, m_spec.channels);
    char description[kLayoutBufferSize]{};
    int ret{av_channel_layout_describe(&layout, description, sizeof(description))};
    av_channel_layout_uninit(&layout);
    if (ret < 0)
        return ffError(ErrorCode::InternalError, ret);

    const std::string sampleRate{std::to_string(m_spec.sampleRate)};
    const std::string input{"time_base=1/" + sampleRate + ":sample_rate=" + sampleRate
        + ":sample_fmt=s16:channel_layout=" + description};
    const std::string output{"sample_fmts=s16:sample_rates=" + sampleRate + ":channel_layouts=" + description};
    AVFilterContext* previous{};
    const auto append = [&](const char* filter, const std::string& name, const char* options, double tempo = 0.0) {
        const AVFilter* type{avfilter_get_by_name(filter)};
        if (!type)
            return AVERROR_FILTER_NOT_FOUND;
        AVFilterContext* context{avfilter_graph_alloc_filter(graph.get(), type, name.c_str())};
        if (!context)
            return AVERROR(ENOMEM);
        int result{};
        if (tempo > 0.0)
            result = av_opt_set_double(context, "tempo", tempo, AV_OPT_SEARCH_CHILDREN);
        if (result >= 0)
            result = avfilter_init_str(context, options);
        if (result >= 0 && previous)
            result = avfilter_link(previous, 0, context, 0);
        previous = context;
        return result;
    };
    ret = append("abuffer", "input", input.c_str());
    AVFilterContext* const source{previous};
    double remaining{m_rate};
    unsigned stage{};
    while (ret >= 0)
    {
        const double tempo{std::clamp(remaining, kAtempoStageMin, kAtempoStageMax)};
        ret = append("atempo", "atempo_" + std::to_string(stage++), nullptr, tempo);
        if (tempo == remaining)
            break;
        remaining /= tempo;
    }
    if (ret >= 0)
        ret = append("aformat", "format", output.c_str());
    if (ret >= 0)
        ret = append("abuffersink", "output", nullptr);
    if (ret >= 0)
        ret = avfilter_graph_config(graph.get(), nullptr);
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);
    m_source = source;
    m_sink = previous;
    m_graph = std::move(graph);
    return Status::Ok();
}

Status AudioTimeStretcher::pushFrame(const AudioFrame* frame)
{
    if (!m_configured || (frame && (!frame->valid() || !sameSpec(frame->spec, m_spec))))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid audio frame or configuration");
    if (m_draining)
        return frame ? ffError(ErrorCode::EndOfFile, AVERROR_EOF) : Status::Ok();
    if (!frame)
    {
        if (m_source)
        {
            const int ret{av_buffersrc_add_frame_flags(m_source, nullptr, 0)};
            if (ret < 0)
                return ffError(ErrorCode::DecodeFailed, ret);
        }
        m_draining = true;
        return Status::Ok();
    }
    if (m_bypass)
    {
        m_pending.push_back(*frame);
        m_pending.back().playbackRate = kDefaultPlaybackRate;
        return Status::Ok();
    }

    const double inputDuration{static_cast<double>(m_inSamples) / m_spec.sampleRate};
    if (isValidPts(frame->ptsSec) && isValidPts(m_anchorMediaPtsSec)
        && std::abs(frame->ptsSec - (m_anchorMediaPtsSec + inputDuration)) > kPtsDiscontinuityThresholdSec)
        flush();
    if (!m_graph)
    {
        const Status status{buildGraph()};
        if (!status.ok())
            return status;
    }
    AVFramePtr input{makeFrame()};
    if (!input)
        return Status::Error(ErrorCode::InternalError, "Audio input frame allocation failed");
    input->format = AV_SAMPLE_FMT_S16;
    input->sample_rate = m_spec.sampleRate;
    input->nb_samples = frame->sampleCount;
    input->pts = m_inSamples;
    av_channel_layout_default(&input->ch_layout, m_spec.channels);
    int ret{av_frame_get_buffer(input.get(), 0)};
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);
    std::memcpy(input->data[0], frame->pcmData.data(), frame->pcmData.size());
    ret = av_buffersrc_add_frame_flags(m_source, input.get(), 0);
    if (ret < 0)
        return ffError(ErrorCode::DecodeFailed, ret);
    if (!isValidPts(m_anchorMediaPtsSec) && isValidPts(frame->ptsSec))
        m_anchorMediaPtsSec = frame->ptsSec - static_cast<double>(m_inSamples) / m_spec.sampleRate;
    m_epoch = frame->epoch;
    m_inSamples += frame->sampleCount;
    return Status::Ok();
}

Status AudioTimeStretcher::receiveFrame(AudioFrame& out)
{
    out = {};
    if (!m_configured)
        return Status::Error(ErrorCode::InvalidArgument, "Audio time stretcher is not configured");
    if (m_eofReached)
        return ffError(ErrorCode::EndOfFile, AVERROR_EOF);
    if (!m_pending.empty())
    {
        out = std::move(m_pending.front());
        m_pending.pop_front();
        return Status::Ok();
    }
    if (m_sink)
    {
        AVFramePtr frame{makeFrame()};
        if (!frame)
            return Status::Error(ErrorCode::InternalError, "Audio output frame allocation failed");
        const int ret{av_buffersink_get_frame(m_sink, frame.get())};
        if (ret == AVERROR(EAGAIN))
            return Status::Ok();
        if (ret >= 0)
        {
            out.spec = m_spec;
            out.sampleCount = frame->nb_samples;
            out.playbackRate = m_rate;
            out.epoch = m_epoch;
            out.ptsSec = m_anchorMediaPtsSec + static_cast<double>(m_outSamples) / m_spec.sampleRate * m_rate;
            m_outSamples += out.sampleCount;
            const std::size_t bytes{static_cast<std::size_t>(out.sampleCount) * m_spec.channels * m_spec.bytesPerSample()};
            out.pcmData.assign(frame->data[0], frame->data[0] + bytes);
            return Status::Ok();
        }
        if (ret != AVERROR_EOF)
            return ffError(ErrorCode::DecodeFailed, ret);
    }
    else if (!m_draining)
        return Status::Ok();
    m_eofReached = true;
    return ffError(ErrorCode::EndOfFile, AVERROR_EOF);
}

void AudioTimeStretcher::flush()
{
    // Rebuild lazily on the next input, after any pending rate change.
    m_graph.reset();
    m_source = nullptr;
    m_sink = nullptr;
    m_pending.clear();
    m_draining = false;
    m_eofReached = false;
    m_anchorMediaPtsSec = kInvalidPts;
    m_inSamples = 0;
    m_outSamples = 0;
    m_epoch = kInitialEpoch;
}

void AudioTimeStretcher::reset()
{
    flush();
    m_configured = false;
    m_spec = {};
    m_rate = kDefaultPlaybackRate;
    m_bypass = true;
}
} // namespace mymedia::engine
