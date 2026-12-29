#include "video_decoder.h"
#include "resource_monitor.h"
#include <cstdint>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#if defined(_WIN32)
#include <libavutil/hwcontext_d3d11va.h>
#endif
}

#if defined(_WIN32)
#include <d3d11.h>
#endif

namespace mymedia::engine
{
namespace
{
constexpr uint32_t kDpbLimit{16U};
constexpr uint32_t kDefaultReorder{4U};
constexpr uint32_t kCopyInFlight{1U};
constexpr uint32_t kSingleStreamMargin{5U};
constexpr uint32_t kMultipleStreamMargin{3U};
constexpr uint32_t kMinimumBReorder{2U};
}

void VideoDecoder::flush()
{
    HwDeviceContext::DeviceLock lock{hardwareActive() ? m_hwDevice.get() : nullptr};
    m_ring.reset();
    m_codec.flush();
}

void VideoDecoder::close()
{
    {
        HwDeviceContext::DeviceLock lock{hardwareActive() ? m_hwDevice.get() : nullptr};
        m_ring.reset();
        m_codec = {};
        m_hwFrames.reset();
    }
    m_hwDevice.reset();
    m_frameDuration = 0;
    m_telemetry.state = HwDecodeState::SwOnly;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
}

Status VideoDecoder::open(CodecInput input, double fps, int threadCount, HwDeviceContextPtr hwDevice,
                          HwDecodePreference preference, GpuInteropMode interop, std::optional<uint64_t> adapterLuid, bool enableSharedP010)
{
    close();
    const AVStream* stream{input.m_stream};
    if (input.m_audio || (stream && stream->codecpar && stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO))
        return Status::Error(ErrorCode::InvalidArgument, "Expected a video stream");
    m_frameDuration = fps > 0 ? 1 / fps : 0;
    m_interop = interop;
    m_enableSharedP010 = enableSharedP010;
    m_telemetry = {};
    m_telemetry.requestedMode = preference;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
    if (preference != HwDecodePreference::Disabled && hwDevice)
    {
        m_hwDevice = hwDevice;
        HwDeviceContext::DeviceLock lock{hwDevice.get()};
        Status deviceStatus{};
        AVBufferRefPtr device{m_hwDevice->createDevice(adapterLuid, deviceStatus)};
        if (device)
        {
            const int hwThreads{ResourceMonitor::codecThreadCount(m_hwDevice->activeHwSessions(), true)};
            const Status status{m_codec.open(input, hwThreads, device.get(), &VideoDecoder::getHardwareFormat, this)};
            // FFmpeg selects the hardware pixel format lazily on the first
            // packet.  Requiring hw_frames_ctx here makes every decoder fall
            // back before get_format has a chance to initialize its pool.
            if (status.ok() && !m_hwDevice)
                return status;
            if (status.ok())
            {
                m_telemetry.state = HwDecodeState::HwActive;
                m_telemetry.actualMode = interop;
                m_telemetry.adapterLuid = m_hwDevice->deviceLuid();
                m_telemetry.peakActiveHwSessions = m_hwDevice->peakActiveHwSessions();
                return Status::Ok();
            }
            m_telemetry.fallbackReason = status.message;
        }
        else
            m_telemetry.fallbackReason = deviceStatus.message;
        m_codec = {};
        m_hwFrames.reset();
        m_telemetry.hwFallbackCount = 1U;
        m_telemetry.state = HwDecodeState::SwFallbackActive;
        m_hwDevice.reset();
    }
    else if (preference != HwDecodePreference::Disabled)
    {
        m_telemetry.state = HwDecodeState::SwFallbackActive;
        m_telemetry.fallbackReason = "Hardware decode session capacity exceeded";
        // The session uses this decoder-local rejection to decide whether an
        // IDR can retry. Device-wide rejection counts are for reporting only.
        ++m_telemetry.rejectedOverCapacity;
        m_telemetry.hwFallbackCount = 1U;
    }
    const Status status{m_codec.open(input, threadCount)};
    if (preference == HwDecodePreference::Disabled)
        m_telemetry.state = HwDecodeState::SwOnly;
    return status;
}

Status VideoDecoder::reopenSoftware(CodecInput input, int threadCount)
{
    // Only replace the codec. The prior fallback reason, capacity eligibility
    // and decoded frame counters belong to the stream, not its thread budget.
    if (hardwareActive())
        return Status::Error(ErrorCode::InvalidArgument, "Expected a software decoder");
    return m_codec.open(input, threadCount);
}

int VideoDecoder::threadCount() const noexcept
{
    return m_codec.m_context ? m_codec.m_context->thread_count : 0;
}

AVPixelFormat VideoDecoder::getHardwareFormat(AVCodecContext* context, const AVPixelFormat* formats)
{
    VideoDecoder* decoder{static_cast<VideoDecoder*>(context->opaque)};
    for (const AVPixelFormat* format{formats}; format && *format != AV_PIX_FMT_NONE; ++format)
    {
        if (*format == AV_PIX_FMT_D3D11)
        {
            if (decoder && decoder->m_hwDevice && decoder->configureHardwareFrames(context).ok())
                return *format;
            break;
        }
    }
    // FFmpeg can reject a hardware format lazily when it sees the first IDR.
    for (const AVPixelFormat* format{formats}; format && *format != AV_PIX_FMT_NONE; ++format)
    {
        const AVPixFmtDescriptor* descriptor{av_pix_fmt_desc_get(*format)};
        if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL))
        {
            if (decoder && decoder->m_hwDevice)
            {
                decoder->m_ring.reset();
                av_buffer_unref(&context->hw_frames_ctx);
                av_buffer_unref(&context->hw_device_ctx);
                decoder->m_hwFrames.reset();
                decoder->m_hwDevice.reset();
                decoder->m_telemetry.state = HwDecodeState::SwFallbackActive;
                decoder->m_telemetry.actualMode = GpuInteropMode::CpuOnly;
                decoder->m_telemetry.activeOutputPath = HwOutputPath::Software;
                decoder->m_telemetry.configuredPoolSize = 0U;
                decoder->m_telemetry.fallbackReason = "D3D11VA pixel format unavailable";
                ++decoder->m_telemetry.hwFallbackCount;
            }
            return *format;
        }
    }
    return AV_PIX_FMT_NONE;
}

Status VideoDecoder::configureHardwareFrames(AVCodecContext* context)
{
#if defined(_WIN32)
    HwDeviceContext::DeviceLock lock{m_hwDevice.get()};
    AVBufferRef* frames{};
    const int parameters{avcodec_get_hw_frames_parameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11, &frames)};
    if (parameters < 0 || !frames)
        return ffError(ErrorCode::OpenFailed, parameters);
    AVHWFramesContext* framesContext{reinterpret_cast<AVHWFramesContext*>(frames->data)};
    if (framesContext->hwctx)
        static_cast<AVD3D11VAFramesContext*>(framesContext->hwctx)->BindFlags = D3D11_BIND_DECODER;
    const uint32_t reorder{context->has_b_frames > 0
        ? std::clamp(static_cast<uint32_t>(context->has_b_frames), kMinimumBReorder, kDefaultReorder) : 0U};
    const uint32_t margin{m_hwDevice->activeHwSessions() > 1U ? kMultipleStreamMargin : kSingleStreamMargin};
    m_telemetry.requestedPoolSize = computeHwSurfacePoolSize(kDpbLimit, reorder, kCopyInFlight, margin);
    framesContext->initial_pool_size = std::max(static_cast<int>(m_telemetry.requestedPoolSize),
                                                framesContext->initial_pool_size);
    const int result{av_hwframe_ctx_init(frames)};
    if (result < 0)
    {
        av_buffer_unref(&frames);
        return ffError(ErrorCode::OpenFailed, result);
    }
    m_telemetry.configuredPoolSize = static_cast<uint32_t>(framesContext->initial_pool_size);
    m_hwFrames = AVBufferRefPtr{frames};
    av_buffer_unref(&context->hw_frames_ctx);
    context->hw_frames_ctx = av_buffer_ref(frames);
    return context->hw_frames_ctx ? Status::Ok() : Status::Error(ErrorCode::InternalError, "Hardware frames reference failed");
#else
    (void)context;
    return Status::Error(ErrorCode::OpenFailed, "D3D11VA is unavailable on this platform");
#endif
}

void VideoDecoder::setDecodeTier(DecodeTier tier)
{
    if (!m_codec.m_context)
        return;
    switch (tier)
    {
    case DecodeTier::Full: m_codec.m_context->skip_frame = AVDISCARD_DEFAULT; break;
    case DecodeTier::DropNonRef: m_codec.m_context->skip_frame = AVDISCARD_NONREF; break;
    case DecodeTier::KeyFrameOnly: m_codec.m_context->skip_frame = AVDISCARD_NONKEY; break;
    case DecodeTier::Suspended: m_codec.m_context->skip_frame = AVDISCARD_ALL; break;
    }
}

Status VideoDecoder::sendPacket(const AVPacket* packet)
{
    const HwDeviceContextPtr device{hardwareActive() ? m_hwDevice : nullptr};
    HwDeviceContext::DeviceLock lock{device.get()};
    return m_codec.send(packet);
}

Status VideoDecoder::decodePacket(const AVPacket* packet, VideoFrame& out)
{
    Status status{};
    {
        // get_format can drop the decoder's device reference inside either call.
        const HwDeviceContextPtr device{hardwareActive() ? m_hwDevice : nullptr};
        HwDeviceContext::DeviceLock lock{device.get()};
        status = m_codec.send(packet);
        if (!status.ok())
            return status;
        status = receiveNative(out);
    }
    return status;
}

Status VideoDecoder::receiveNative(VideoFrame& out)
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
    if (frame->format == AV_PIX_FMT_D3D11)
    {
        if (m_interop == GpuInteropMode::GpuCopy
            && m_ring.publish(m_hwDevice, *frame, m_enableSharedP010, out.gpuFrame, m_telemetry))
        {
            out.width = frame->width;
            out.height = frame->height;
            out.ptsSec = seconds(frame->best_effort_timestamp, ctx->pkt_timebase);
            out.durationSec = duration;
            out.format = out.gpuFrame.format;
            out.nativeFormat = frame->format;
            out.gpuFrame.ptsSec = out.ptsSec;
            out.gpuFrame.durationSec = duration;
            ++m_telemetry.hwFramesDecoded;
            return Status::Ok();
        }
        m_telemetry.actualMode = GpuInteropMode::CpuOnly;
        m_telemetry.activeOutputPath = HwOutputPath::CpuReadback;
        AVFramePtr software{makeFrame()};
        if (!software)
            return Status::Error(ErrorCode::InternalError, "Software frame allocation failed");
        const std::chrono::steady_clock::time_point begin{std::chrono::steady_clock::now()};
        const int transfer{av_hwframe_transfer_data(software.get(), frame.get(), 0)};
        HwDeviceContext::recordReadback(std::chrono::steady_clock::now() - begin);
        if (transfer < 0)
            return ffError(ErrorCode::DecodeFailed, transfer);
        software->pts = frame->pts;
        software->width = frame->width;
        software->height = frame->height;
        ++m_telemetry.cpuReadbackFrames;
        out = wrapVideo(software, seconds(frame->best_effort_timestamp, ctx->pkt_timebase), duration);
    }
    else
        out = wrapVideo(frame, seconds(frame->best_effort_timestamp, ctx->pkt_timebase), duration);
    if (m_telemetry.state == HwDecodeState::HwActive)
        ++m_telemetry.hwFramesDecoded;
    else
        ++m_telemetry.swFramesDecoded;
    return Status::Ok();
}

Status VideoDecoder::receiveFrame(VideoFrame& out)
{
    Status status{};
    {
        const HwDeviceContextPtr device{hardwareActive() ? m_hwDevice : nullptr};
        HwDeviceContext::DeviceLock lock{device.get()};
        status = receiveNative(out);
    }
    return status;
}

bool VideoDecoder::hardwareActive() const noexcept
{
    return m_telemetry.state == HwDecodeState::HwActive;
}

HwDecodeTelemetry VideoDecoder::telemetry() const
{
    HwDecodeTelemetry result{m_telemetry};
    m_ring.sample(result);
    if (m_hwDevice)
    {
        result.outstandingLeases = m_hwDevice->outstandingLeases();
        result.peakActiveHwSessions = m_hwDevice->peakActiveHwSessions();
    }
    return result;
}
} // namespace mymedia::engine
