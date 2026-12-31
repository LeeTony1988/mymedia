#include "video_decoder.h"
#include "resource_monitor.h"
#include <mymedia/base/log.h>
#include <cstdint>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#if defined(_WIN32)
#include <libavutil/hwcontext_d3d11va.h>
#endif
}

#if defined(_WIN32)
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <array>
#include <cstdio>
#include <wrl/client.h>
#endif

namespace mymedia::engine
{
namespace
{
#if defined(_WIN32)
constexpr UINT kSingleSlice{1U};
constexpr UINT kSingleMip{1U};
constexpr UINT kSingleSample{1U};
constexpr DWORD kNoWaitMs{};
constexpr DWORD kMaxWriteWaitMs{8U};
// A lease excludes the producer until all readers have released the slot.
// Use a single key so a dropped, never-opened frame needs no consumer handshake.
constexpr UINT64 kAvailableKey{};
uint64_t allocateSurfaceId() noexcept
{
    static std::atomic<uint64_t> s_nextId{1U};
    return s_nextId.fetch_add(1U, std::memory_order_relaxed);
}

struct SharedSurface
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture{};
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> m_mutex{};
    HANDLE m_handle{};
    std::atomic<bool> m_poisoned{};
    const uint64_t m_id{allocateSurfaceId()};

    ~SharedSurface()
    {
        if (m_handle)
            CloseHandle(m_handle);
    }

    HRESULT create(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = source.Width;
        desc.Height = source.Height;
        desc.Format = source.Format;
        desc.ArraySize = kSingleSlice;
        desc.MipLevels = kSingleMip;
        desc.SampleDesc.Count = kSingleSample;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        HRESULT result{device->CreateTexture2D(&desc, nullptr, &m_texture)};
        Microsoft::WRL::ComPtr<IDXGIResource1> resource{};
        if (SUCCEEDED(result))
            result = m_texture.As(&m_mutex);
        if (SUCCEEDED(result))
            result = m_texture.As(&resource);
        if (SUCCEEDED(result))
            result = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr, &m_handle);
        return result;
    }
};

struct NativeFrameLease
{
    std::shared_ptr<SharedSurface> m_surface{};
    HwDeviceContextPtr m_device{};
    ~NativeFrameLease()
    {
        m_surface.reset();
        if (m_device)
            m_device->releaseFrameLease();
    }
};

enum class SharedPublishOutcome
{
    Published,
    TransientBusy,
    FatalError
};

struct SharedPublishResult
{
    SharedPublishOutcome m_outcome{SharedPublishOutcome::FatalError};
    HRESULT m_hr{E_FAIL};
    bool m_timedOut{false};
};

#endif
} // namespace

#if defined(_WIN32)
class SharedOutputPool
{
public:
    SharedPublishResult publish(const HwDeviceContextPtr& owner, ID3D11Texture2D* dpb, UINT slice,
        const D3D11_TEXTURE2D_DESC& desc, GpuVideoFrame& gpu)
    {
        if (m_format != desc.Format || m_width != desc.Width || m_height != desc.Height)
        {
            HwDeviceContext::DeviceLock lock{owner.get()};
            m_slots = {};
            m_format = desc.Format;
            m_width = desc.Width;
            m_height = desc.Height;
        }
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Device> device{};
        if (!dpb)
            return {SharedPublishOutcome::FatalError, E_POINTER, false};
        dpb->GetDevice(&device);
        if (!device)
            return {SharedPublishOutcome::FatalError, E_POINTER, false};
        ComPtr<ID3D11DeviceContext> context{};
        device->GetImmediateContext(&context);
        if (!context)
            return {SharedPublishOutcome::FatalError, E_POINTER, false};
        std::shared_ptr<SharedSurface>* pending{};
        for (std::shared_ptr<SharedSurface>& slot : m_slots)
        {
            if (!slot)
            {
                auto surface{std::make_shared<SharedSurface>()};
                HRESULT created{};
                {
                    HwDeviceContext::DeviceLock lock{owner.get()};
                    created = surface->create(device.Get(), desc);
                }
                if (FAILED(created))
                    return {SharedPublishOutcome::FatalError, created, false};
                slot = std::move(surface);
            }
            if (slot.use_count() != 1)
                continue;
            if (slot->m_poisoned.load(std::memory_order_acquire))
            {
                HwDeviceContext::DeviceLock lock{owner.get()};
                slot.reset();
                continue;
            }
            const HRESULT acquire{slot->m_mutex->AcquireSync(kAvailableKey, kNoWaitMs)};
            if (acquire == WAIT_TIMEOUT)
            {
                if (!pending)
                    pending = &slot;
                continue;
            }
            if (acquire == WAIT_ABANDONED || FAILED(acquire))
            {
                slot.reset();
                return {SharedPublishOutcome::FatalError, acquire, false};
            }
            return copy(owner, context.Get(), slot, dpb, slice, gpu);
        }
        if (!pending)
            return {SharedPublishOutcome::TransientBusy, DXGI_ERROR_WAS_STILL_DRAWING, false};
        const HRESULT acquire{(*pending)->m_mutex->AcquireSync(kAvailableKey, kMaxWriteWaitMs)};
        if (acquire == WAIT_TIMEOUT)
            return {SharedPublishOutcome::TransientBusy, acquire, true};
        if (acquire == WAIT_ABANDONED || FAILED(acquire))
        {
            pending->reset();
            return {SharedPublishOutcome::FatalError, acquire, false};
        }
        return copy(owner, context.Get(), *pending, dpb, slice, gpu);
    }

private:
    static SharedPublishResult copy(const HwDeviceContextPtr& owner, ID3D11DeviceContext* context,
        std::shared_ptr<SharedSurface>& slot, ID3D11Texture2D* dpb, UINT slice, GpuVideoFrame& gpu)
    {
        HRESULT result{};
        {
            HwDeviceContext::DeviceLock lock{owner.get()};
            context->CopySubresourceRegion(slot->m_texture.Get(), 0, 0, 0, 0, dpb, slice, nullptr);
            result = slot->m_mutex->ReleaseSync(kAvailableKey);
        }
        if (FAILED(result))
        {
            slot.reset();
            return {SharedPublishOutcome::FatalError, result, false};
        }
        auto lease{std::make_shared<NativeFrameLease>()};
        lease->m_device = owner;
        lease->m_surface = slot;
        owner->retainFrameLease();
        gpu.nativeTexture = slot->m_texture.Get();
        gpu.sharedHandle = slot->m_handle;
        gpu.surfaceId = slot->m_id;
        gpu.mutexKey = kAvailableKey;
        gpu.poisonFlag = std::shared_ptr<std::atomic<bool>>{lease, &slot->m_poisoned};
        gpu.frameLease = std::move(lease);
        return {SharedPublishOutcome::Published, S_OK, false};
    }

    UINT m_width{};
    UINT m_height{};
    DXGI_FORMAT m_format{DXGI_FORMAT_UNKNOWN};
    std::array<std::shared_ptr<SharedSurface>, kSharedOutputPoolSize> m_slots{};
};
#endif

void VideoDecoder::flush()
{
    const HwDeviceContextPtr device{m_hwDevice};
    HwDeviceContext::DeviceLock lock{device.get()};
    m_codec.flush();
}

void VideoDecoder::close()
{
    const HwDeviceContextPtr device{std::move(m_hwDevice)};
    {
        HwDeviceContext::DeviceLock lock{device.get()};
        m_codec = {};
        m_hwFrames.reset();
        m_outputs.reset();
    }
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
        HwDeviceContext::DeviceLock lock{hwDevice.get()};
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
        m_outputs.reset();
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

Status VideoDecoder::recoverRemovedDevice(CodecInput input, int threadCount)
{
    requestSoftwareFallback(true);
    return reopenSoftware(input, threadCount);
}

Status VideoDecoder::reopenSoftware(CodecInput input, int threadCount)
{
    // Only replace the codec. The prior fallback reason, capacity eligibility
    // and decoded frame counters belong to the stream, not its thread budget.
    if (hardwareActive())
        return Status::Error(ErrorCode::InvalidArgument, "Expected a software decoder");
    const HwDeviceContextPtr device{std::move(m_hwDevice)};
    {
        HwDeviceContext::DeviceLock lock{device.get()};
        m_codec = {};
        m_hwFrames.reset();
        m_outputs.reset();
    }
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
                decoder->m_hwFrames.reset();
                decoder->m_outputs.reset();
                decoder->m_hwDevice.reset();
                decoder->m_telemetry.state = HwDecodeState::SwFallbackActive;
                decoder->m_telemetry.actualMode = GpuInteropMode::CpuOnly;
                decoder->m_telemetry.activeOutputPath = HwOutputPath::Software;
                decoder->m_telemetry.configuredPoolSize = 0U;
                decoder->m_telemetry.sharedOutputPoolSize = 0U;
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
    if (!context || !context->hw_device_ctx || !m_hwDevice || m_hwDevice->isDeviceRemoved())
        return Status::Error(ErrorCode::OpenFailed, "D3D11 device removed");
    AVBufferRef* frames{};
    const int parameters{avcodec_get_hw_frames_parameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11, &frames)};
    if (parameters < 0 || !frames)
        return ffError(ErrorCode::OpenFailed, parameters);
    AVBufferRefPtr framePool{frames};
    AVHWFramesContext* framesContext{reinterpret_cast<AVHWFramesContext*>(frames->data)};
    m_telemetry.requestedPoolSize = computeHwSurfacePoolSize();
    if (m_interop == GpuInteropMode::ZeroCopyD3D11)
        framesContext->initial_pool_size = static_cast<int>(computeCopyOutDpbPoolSize(
            static_cast<uint32_t>(framesContext->initial_pool_size)));
    else
        framesContext->initial_pool_size = std::max(static_cast<int>(m_telemetry.requestedPoolSize),
                                                    framesContext->initial_pool_size);
    m_telemetry.requestedPoolSize = static_cast<uint32_t>(framesContext->initial_pool_size);
    const AVHWFramesContext* existing{m_hwFrames ? reinterpret_cast<const AVHWFramesContext*>(m_hwFrames->data) : nullptr};
    if (existing && existing->device_ref && existing->device_ref->data == context->hw_device_ctx->data
        && existing->format == framesContext->format && existing->sw_format == framesContext->sw_format
        && existing->width == framesContext->width && existing->height == framesContext->height
        && existing->initial_pool_size >= framesContext->initial_pool_size)
    {
        const int result{av_buffer_replace(&context->hw_frames_ctx, m_hwFrames.get())};
        m_telemetry.configuredPoolSize = static_cast<uint32_t>(existing->initial_pool_size);
        m_telemetry.sharedOutputPoolSize = m_interop == GpuInteropMode::ZeroCopyD3D11
            ? static_cast<uint32_t>(kSharedOutputPoolSize) : 0U;
        return result < 0 ? ffError(ErrorCode::InternalError, result) : Status::Ok();
    }
    if (framesContext->hwctx)
    {
        AVD3D11VAFramesContext* d3dFrames{static_cast<AVD3D11VAFramesContext*>(framesContext->hwctx)};
        d3dFrames->BindFlags = D3D11_BIND_DECODER;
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
    const int result{av_hwframe_ctx_init(frames)};
    if (result < 0)
    {
        return ffError(ErrorCode::OpenFailed, result);
    }
    if (m_interop == GpuInteropMode::ZeroCopyD3D11)
        m_outputs = std::make_shared<SharedOutputPool>();
    m_telemetry.configuredPoolSize = static_cast<uint32_t>(framesContext->initial_pool_size);
    m_telemetry.sharedOutputPoolSize = m_interop == GpuInteropMode::ZeroCopyD3D11
        ? static_cast<uint32_t>(kSharedOutputPoolSize) : 0U;
    m_hwFrames = std::move(framePool);
    const int attached{av_buffer_replace(&context->hw_frames_ctx, frames)};
    return attached < 0 ? ffError(ErrorCode::InternalError, attached) : Status::Ok();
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
    m_telemetry.sharedOutputPoolSize = 0U;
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
    Status status{sendPacket(packet)};
    if (status.code == ErrorCode::ResourceExhausted)
    {
        VideoFrame drained{};
        const Status receiveStatus{receiveNative(drained)};
        if (!receiveStatus.ok())
            return receiveStatus;
        // EAGAIN from send means the input packet was not accepted. Drain one
        // pending frame, then submit that same packet exactly once more.
        status = sendPacket(packet);
        if (!status.ok())
            return status;
        if (drained.valid())
        {
            out = std::move(drained);
            return Status::Ok();
        }
    }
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
    if (!m_hwDevice || !texture || !m_outputs || desc.MipLevels != kSingleMip
        || (desc.Format != DXGI_FORMAT_NV12 && !(p010 && m_enableZeroCopyP010))
        || slice >= desc.ArraySize || frame->width <= 0 || frame->height <= 0
        || static_cast<UINT>(frame->width) > desc.Width || static_cast<UINT>(frame->height) > desc.Height)
        return requestSoftwareFallback(m_hwDevice && m_hwDevice->isDeviceRemoved());

    out.width = frame->width;
    out.height = frame->height;
    out.ptsSec = pts;
    out.durationSec = duration;
    out.format = p010 ? PixelFormat::Other : PixelFormat::Nv12;
    out.nativeFormat = AV_PIX_FMT_D3D11;
    copyVideoColorMetadata(frame, out);
    GpuVideoFrame& gpu{out.gpuFrame};
    gpu.width = out.width;
    gpu.height = out.height;
    gpu.codedWidth = static_cast<int>(desc.Width);
    gpu.codedHeight = static_cast<int>(desc.Height);
    gpu.arraySize = kSingleSlice;
    gpu.format = out.format;
    gpu.nativeFormat = p010 ? NativePixelFormat::P010 : NativePixelFormat::Nv12;
    gpu.adapterLuid = m_hwDevice->deviceLuid();
    const SharedPublishResult result{m_outputs->publish(m_hwDevice, texture, static_cast<UINT>(slice), desc, gpu)};
    frame.reset();
    const bool removed{m_hwDevice->isDeviceRemoved()};
    if (result.m_outcome == SharedPublishOutcome::TransientBusy && !removed)
    {
        out = {};
        ++m_telemetry.sharedPoolExhaustedDrops;
        if (result.m_timedOut)
            ++m_telemetry.sharedMutexTimeouts;
        return {ErrorCode::ResourceExhausted, {}};
    }
    if (result.m_outcome == SharedPublishOutcome::FatalError || removed)
    {
        const int32_t reason{removed ? m_hwDevice->deviceRemovedReason() : static_cast<int32_t>(result.m_hr)};
        MYMEDIA_LOG_WARN("D3D11 shared output failed hr=0x{:08x}", static_cast<uint32_t>(reason));
        out = {};
        return requestSoftwareFallback(removed);
    }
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
    // No picture was produced. The next send checks the device before submission.
    if (ret == AVERROR(EAGAIN))
        return Status::Ok();
    if (device && device->isDeviceRemoved())
    {
        frame.reset();
        return requestSoftwareFallback(true);
    }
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
        result.debugLayerIssues = m_hwDevice->debugLayerIssues();
        result.peakActiveHwSessions = m_hwDevice->peakActiveHwSessions();
    }
    return result;
}
} // namespace mymedia::engine
