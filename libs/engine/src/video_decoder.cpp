#include "video_decoder.h"
#include "resource_governor.h"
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
void VideoDecoder::flush()
{
    m_codec.flush();
}

void VideoDecoder::close()
{
    m_codec = {};
    m_hwFrames.reset();
    m_hwDevice.reset();
    m_frameDuration = 0;
    m_telemetry.state = HwDecodeState::SwOnly;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
}

Status VideoDecoder::open(CodecInput input, double fps, int threadCount, HwDeviceContextPtr hwDevice,
                          HwDecodePreference preference, GpuInteropMode interop, void* hostDevice, void* hostContext)
{
    close();
    const AVStream* stream{input.m_stream};
    if (input.m_audio || (stream && stream->codecpar && stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO))
        return Status::Error(ErrorCode::InvalidArgument, "Expected a video stream");
    m_frameDuration = fps > 0 ? 1 / fps : 0;
    m_interop = interop;
    m_telemetry = {};
    m_telemetry.requestedMode = preference;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
    if (preference != HwDecodePreference::Disabled && hwDevice)
    {
        m_hwDevice = std::move(hwDevice);
        Status deviceStatus{};
        AVBufferRefPtr device{m_hwDevice->createDevice(hostDevice, hostContext, deviceStatus)};
        // A host swapchain device may have been removed while the player was
        // suspended. Retry on an independent multithreaded D3D11 device so
        // decode budget accounting and IDR recovery remain available.
        if (!device && hostDevice)
            device = m_hwDevice->createDevice(nullptr, nullptr, deviceStatus);
        if (device)
        {
            const int hwThreads{ResourceGovernor::codecThreadCount(m_hwDevice->activeHwSessions(), true)};
            const Status status{m_codec.open(input, hwThreads, device.get(), &VideoDecoder::getHardwareFormat, this)};
            // FFmpeg selects the hardware pixel format lazily on the first
            // packet.  Requiring hw_frames_ctx here makes every decoder fall
            // back before get_format has a chance to initialize its pool.
            if (status.ok())
            {
                m_telemetry.state = HwDecodeState::HwActive;
                m_telemetry.actualMode = interop;
                m_telemetry.requestedPoolSize = computeHwSurfacePoolSize();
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
        m_telemetry.rejectedOverCapacity = m_hwDevice->rejectedOverCapacity();
        m_hwDevice.reset();
    }
    else if (preference != HwDecodePreference::Disabled)
    {
        m_telemetry.state = HwDecodeState::SwFallbackActive;
        m_telemetry.fallbackReason = "Hardware decode session capacity exceeded";
        m_telemetry.hwFallbackCount = 1U;
    }
    const Status status{m_codec.open(input, threadCount)};
    if (preference == HwDecodePreference::Disabled)
        m_telemetry.state = HwDecodeState::SwOnly;
    return status;
}

AVPixelFormat VideoDecoder::getHardwareFormat(AVCodecContext* context, const AVPixelFormat* formats)
{
    VideoDecoder* decoder{static_cast<VideoDecoder*>(context->opaque)};
    for (const AVPixelFormat* format{formats}; format && *format != AV_PIX_FMT_NONE; ++format)
    {
        if (*format == AV_PIX_FMT_D3D11)
        {
            if (decoder && decoder->configureHardwareFrames(context).ok())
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
            if (decoder)
            {
                decoder->m_telemetry.state = HwDecodeState::SwFallbackActive;
                decoder->m_telemetry.actualMode = GpuInteropMode::CpuOnly;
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
    if (m_hwFrames)
        return Status::Ok();
    AVBufferRef* frames{};
    const int parameters{avcodec_get_hw_frames_parameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11, &frames)};
    if (parameters < 0 || !frames)
        return ffError(ErrorCode::OpenFailed, parameters);
    AVHWFramesContext* framesContext{reinterpret_cast<AVHWFramesContext*>(frames->data)};
    if (framesContext->hwctx)
        static_cast<AVD3D11VAFramesContext*>(framesContext->hwctx)->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    framesContext->initial_pool_size = std::min(static_cast<int>(kMaxHwSurfacePoolSize),
        std::max(static_cast<int>(computeHwSurfacePoolSize()), framesContext->initial_pool_size));
    const int result{av_hwframe_ctx_init(frames)};
    if (result < 0)
    {
        av_buffer_unref(&frames);
        return ffError(ErrorCode::OpenFailed, result);
    }
    m_telemetry.configuredPoolSize = static_cast<uint32_t>(framesContext->initial_pool_size);
    m_hwFrames = AVBufferRefPtr{frames};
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
    const AVHWFramesContext* surfaces{frame->hw_frames_ctx
        ? reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data) : nullptr};
    if (frame->format == AV_PIX_FMT_D3D11 && surfaces && surfaces->sw_format == AV_PIX_FMT_NV12
        && m_hwDevice && m_interop == GpuInteropMode::AutoZeroCopy)
    {
        out.width = frame->width;
        out.height = frame->height;
        out.ptsSec = seconds(frame->best_effort_timestamp, ctx->pkt_timebase);
        out.durationSec = duration;
        out.format = PixelFormat::Nv12;
        out.nativeFormat = frame->format;
        out.gpuFrame.textureHandle = frame->data[0];
        out.gpuFrame.subresourceIndex = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frame->data[1]));
        out.gpuFrame.width = frame->width;
        out.gpuFrame.height = frame->height;
        out.gpuFrame.format = PixelFormat::Nv12;
        out.gpuFrame.ptsSec = out.ptsSec;
        out.gpuFrame.durationSec = duration;
        out.gpuFrame.lease = m_hwDevice->createLease(frame.get());
        if (!out.gpuFrame.lease)
            return Status::Error(ErrorCode::InternalError, "Hardware frame lease allocation failed");
        ++m_telemetry.hwFramesDecoded;
        return Status::Ok();
    }
    if (frame->format == AV_PIX_FMT_D3D11)
    {
        m_telemetry.actualMode = GpuInteropMode::CpuOnly;
        AVFramePtr software{makeFrame()};
        if (!software)
            return Status::Error(ErrorCode::InternalError, "Software frame allocation failed");
        const int transfer{av_hwframe_transfer_data(software.get(), frame.get(), 0)};
        if (transfer < 0)
            return ffError(ErrorCode::DecodeFailed, transfer);
        software->pts = frame->pts;
        out = wrapVideo(software, seconds(frame->best_effort_timestamp, ctx->pkt_timebase), duration);
        ++m_telemetry.hwFramesDecoded;
        return Status::Ok();
    }
    out = wrapVideo(frame, seconds(frame->best_effort_timestamp, ctx->pkt_timebase), duration);
    if (m_telemetry.state == HwDecodeState::HwActive)
        ++m_telemetry.hwFramesDecoded;
    else
        ++m_telemetry.swFramesDecoded;
    return Status::Ok();
}

bool VideoDecoder::hardwareActive() const noexcept
{
    return m_telemetry.state == HwDecodeState::HwActive;
}

HwDecodeTelemetry VideoDecoder::telemetry() const
{
    HwDecodeTelemetry result{m_telemetry};
    if (m_hwDevice)
    {
        result.outstandingLeases = m_hwDevice->outstandingLeases();
        result.peakActiveHwSessions = m_hwDevice->peakActiveHwSessions();
        result.rejectedOverCapacity = m_hwDevice->rejectedOverCapacity();
    }
    return result;
}
} // namespace mymedia::engine
