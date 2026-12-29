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
#include <wrl/client.h>
#endif

namespace mymedia::engine
{
namespace
{
#if defined(_WIN32)
constexpr UINT kSingleSlice{1U};
constexpr UINT kSingleMip{1U};
#endif

struct NativeFrameLease
{
    AVFramePtr m_frame{};
    HwDeviceContextPtr m_device{};
    ~NativeFrameLease()
    {
        m_frame.reset();
        if (m_device)
            m_device->releaseFrameLease();
    }
};
}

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
                          HwDecodePreference preference, GpuInteropMode interop, std::optional<uint64_t> adapterLuid, bool enableZeroCopyP010)
{
    close();
    const AVStream* stream{input.m_stream};
    if (input.m_audio || (stream && stream->codecpar && stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO))
        return Status::Error(ErrorCode::InvalidArgument, "Expected a video stream");
    m_frameDuration = fps > 0 ? 1 / fps : 0;
    m_interop = interop;
    m_enableZeroCopyP010 = enableZeroCopyP010;
    m_telemetry = {};
    m_telemetry.requestedMode = preference;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
    if (preference != HwDecodePreference::Disabled && hwDevice)
    {
        m_hwDevice = hwDevice;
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
    m_codec = {};
    m_hwFrames.reset();
    m_hwDevice.reset();
    m_interop = GpuInteropMode::CpuOnly;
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
    AVBufferRef* frames{};
    const int parameters{avcodec_get_hw_frames_parameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11, &frames)};
    if (parameters < 0 || !frames)
        return ffError(ErrorCode::OpenFailed, parameters);
    AVBufferRefPtr framePool{frames};
    AVHWFramesContext* framesContext{reinterpret_cast<AVHWFramesContext*>(frames->data)};
    if (m_hwDevice->isDeviceRemoved())
        return Status::Error(ErrorCode::OpenFailed, "D3D11 device removed");
    if (framesContext->hwctx)
    {
        AVD3D11VAFramesContext* d3dFrames{static_cast<AVD3D11VAFramesContext*>(framesContext->hwctx)};
        d3dFrames->BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
    }
    const AVPixelFormat softwareFormat{framesContext->sw_format};
    if (softwareFormat == AV_PIX_FMT_P010 && !m_enableZeroCopyP010)
    {
        return Status::Error(ErrorCode::OpenFailed, "P010 zero-copy output is disabled");
    }
    const DXGI_FORMAT dxgiFormat{softwareFormat == AV_PIX_FMT_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12};
    AVHWDeviceContext* deviceContext{reinterpret_cast<AVHWDeviceContext*>(context->hw_device_ctx->data)};
    AVD3D11VADeviceContext* d3dDevice{deviceContext ? static_cast<AVD3D11VADeviceContext*>(deviceContext->hwctx) : nullptr};
    UINT formatSupport{};
    if (!d3dDevice || !d3dDevice->device
        || FAILED(d3dDevice->device->CheckFormatSupport(dxgiFormat, &formatSupport))
        || (formatSupport & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0U)
    {
        return Status::Error(ErrorCode::OpenFailed, "D3D11 decoder texture sampling is unavailable");
    }
    m_telemetry.requestedPoolSize = computeHwSurfacePoolSize();
    framesContext->initial_pool_size = std::max(static_cast<int>(m_telemetry.requestedPoolSize),
                                                framesContext->initial_pool_size);
    const int result{av_hwframe_ctx_init(frames)};
    if (result < 0)
    {
        return ffError(ErrorCode::OpenFailed, result);
    }
    if (m_interop == GpuInteropMode::ZeroCopyD3D11)
    {
        // Decoder arrays may expose only single-slice plane views. Verify
        // the minimum usable view before committing to hardware output.
        const auto* d3dFrames{static_cast<const AVD3D11VAFramesContext*>(framesContext->hwctx)};
        const bool p010{dxgiFormat == DXGI_FORMAT_P010};
        const DXGI_FORMAT formats[]{p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM,
            p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM};
        for (const DXGI_FORMAT format : formats)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = format;
            desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.MipLevels = kSingleMip;
            desc.Texture2DArray.ArraySize = kSingleSlice;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view{};
            if (!d3dFrames || !d3dFrames->texture || FAILED(d3dDevice->device->CreateShaderResourceView(
                    d3dFrames->texture, &desc, view.GetAddressOf())))
            {
                return Status::Error(ErrorCode::OpenFailed, "D3D11 decoder plane view unavailable");
            }
        }
    }
    m_telemetry.configuredPoolSize = static_cast<uint32_t>(framesContext->initial_pool_size);
    m_hwFrames = std::move(framePool);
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

Status VideoDecoder::requestSoftwareFallback(bool deviceRemoved)
{
    if (deviceRemoved)
        ++m_telemetry.deviceRemovedErrors;
    ++m_telemetry.hwFallbackCount;
    m_telemetry.state = HwDecodeState::SwFallbackActive;
    m_telemetry.actualMode = GpuInteropMode::CpuOnly;
    m_telemetry.activeOutputPath = HwOutputPath::Software;
    m_telemetry.configuredPoolSize = 0U;
    m_telemetry.fallbackReason = deviceRemoved ? "D3D11 device removed" : "Invalid D3D11 decoder texture";
    return Status::Error(ErrorCode::HardwareDecodeUnavailable, m_telemetry.fallbackReason);
}

Status VideoDecoder::sendPacket(const AVPacket* packet)
{
    // get_format may release the decoder's device reference during submission.
    const HwDeviceContextPtr device{hardwareActive() ? m_hwDevice : nullptr};
    if (device && device->isDeviceRemoved())
        return requestSoftwareFallback(true);
    Status status{};
    {
        HwDeviceContext::DeviceLock lock{device.get()};
        status = m_codec.send(packet);
    }
    if (!status.ok() && device && device->isDeviceRemoved())
        return requestSoftwareFallback(true);
    return status;
}

Status VideoDecoder::decodePacket(const AVPacket* packet, VideoFrame& out)
{
    const Status status{sendPacket(packet)};
    return status.ok() ? receiveNative(out) : status;
}

Status VideoDecoder::publishNativeFrame(AVFramePtr frame, double pts, double duration, VideoFrame& out)
{
#if defined(_WIN32)
    ID3D11Texture2D* texture{reinterpret_cast<ID3D11Texture2D*>(frame->data[0])};
    const uintptr_t slice{reinterpret_cast<uintptr_t>(frame->data[1])};
    D3D11_TEXTURE2D_DESC desc{};
    if (texture)
        texture->GetDesc(&desc);
    const bool p010{desc.Format == DXGI_FORMAT_P010};
    if (!m_hwDevice || !texture || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
        || (desc.Format != DXGI_FORMAT_NV12 && !(p010 && m_enableZeroCopyP010))
        || slice >= desc.ArraySize || frame->width <= 0 || frame->height <= 0
        || static_cast<UINT>(frame->width) > desc.Width || static_cast<UINT>(frame->height) > desc.Height)
        return requestSoftwareFallback(m_hwDevice && m_hwDevice->isDeviceRemoved());

    auto lease{std::make_shared<NativeFrameLease>()};
    lease->m_frame = std::move(frame);
    lease->m_device = m_hwDevice;
    lease->m_device->retainFrameLease();
    out.width = lease->m_frame->width;
    out.height = lease->m_frame->height;
    out.ptsSec = pts;
    out.durationSec = duration;
    out.format = p010 ? PixelFormat::Other : PixelFormat::Nv12;
    out.nativeFormat = AV_PIX_FMT_D3D11;
    copyVideoColorMetadata(lease->m_frame, out);
    GpuVideoFrame& gpu{out.gpuFrame};
    gpu.width = out.width;
    gpu.height = out.height;
    gpu.codedWidth = static_cast<int>(desc.Width);
    gpu.codedHeight = static_cast<int>(desc.Height);
    gpu.arraySlice = static_cast<uint32_t>(slice);
    gpu.arraySize = desc.ArraySize;
    gpu.format = out.format;
    gpu.nativeFormat = p010 ? NativePixelFormat::P010 : NativePixelFormat::Nv12;
    gpu.adapterLuid = m_hwDevice->deviceLuid();
    gpu.nativeTexture = texture;
    gpu.frameLease = std::move(lease);
    gpu.ptsSec = pts;
    gpu.durationSec = duration;
    gpu.kind = GpuFrameKind::NativeD3D11Texture;
    m_telemetry.actualMode = GpuInteropMode::ZeroCopyD3D11;
    ++m_telemetry.zeroCopyFrames;
    ++m_telemetry.hwFramesDecoded;
    m_telemetry.activeOutputPath = p010 ? HwOutputPath::ZeroCopyP010 : HwOutputPath::ZeroCopyNv12;
    return Status::Ok();
#else
    (void)frame;
    (void)pts;
    (void)duration;
    (void)out;
    return requestSoftwareFallback(false);
#endif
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
    const HwDeviceContextPtr device{hardwareActive() ? m_hwDevice : nullptr};
    int ret{};
    {
        HwDeviceContext::DeviceLock lock{device.get()};
        ret = avcodec_receive_frame(ctx, frame.get());
    }
    if (device && device->isDeviceRemoved())
    {
        frame.reset();
        return requestSoftwareFallback(true);
    }
    if (ret == AVERROR(EAGAIN))
        return Status::Ok();
    if (ret < 0)
        return ffError(ret == AVERROR_EOF ? ErrorCode::EndOfFile : ErrorCode::DecodeFailed, ret);
    const double pts{seconds(frame->best_effort_timestamp, ctx->pkt_timebase)};
    const double duration{frame->duration > 0 ? seconds(frame->duration, ctx->pkt_timebase) : m_frameDuration};
    if (frame->format == AV_PIX_FMT_D3D11)
    {
        if (m_interop == GpuInteropMode::ZeroCopyD3D11)
            return publishNativeFrame(std::move(frame), pts, duration, out);
        if (!device)
            return requestSoftwareFallback(false);
        AVFramePtr software{makeFrame()};
        if (!software)
            return Status::Error(ErrorCode::InternalError, "Software frame allocation failed");

        // FFmpeg synchronizes its own immediate-context and staging access.
        const std::size_t depth{device->lockDepth()};
        const auto begin{std::chrono::steady_clock::now()};
        const int transfer{av_hwframe_transfer_data(software.get(), frame.get(), 0)};
        HwDeviceContext::recordReadback(std::chrono::steady_clock::now() - begin);
        if (transfer < 0)
        {
            // Some FFmpeg versions miss their unlock on staging allocation failure.
            while (device->lockDepth() > depth)
                device->unlockDevice();
            if (device->isDeviceRemoved())
                return requestSoftwareFallback(true);
            return ffError(ErrorCode::DecodeFailed, transfer);
        }
        software->colorspace = frame->colorspace;
        software->color_range = frame->color_range;
        software->pts = frame->pts;
        software->width = frame->width;
        software->height = frame->height;
        m_telemetry.actualMode = GpuInteropMode::CpuOnly;
        m_telemetry.activeOutputPath = HwOutputPath::CpuReadback;
        ++m_telemetry.cpuReadbackFrames;
        out = wrapVideo(software, pts, duration);
    }
    else
        out = wrapVideo(frame, pts, duration);
    if (m_telemetry.state == HwDecodeState::HwActive)
        ++m_telemetry.hwFramesDecoded;
    else
        ++m_telemetry.swFramesDecoded;
    return Status::Ok();
}

Status VideoDecoder::receiveFrame(VideoFrame& out)
{
    return receiveNative(out);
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
    }
    return result;
}
} // namespace mymedia::engine
