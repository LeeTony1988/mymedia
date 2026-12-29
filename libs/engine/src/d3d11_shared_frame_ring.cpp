#include "d3d11_shared_frame_ring.h"
#include <utility>

#if defined(_WIN32)
#include <d3d11_1.h>
#include <wrl/client.h>
#endif

namespace mymedia::engine
{
namespace
{
#if defined(_WIN32)
using Microsoft::WRL::ComPtr;
constexpr DWORD kProducerProbeMs{0U};
constexpr DWORD kProducerFinalWaitMs{12U};
constexpr uint32_t kMaxConsecutiveTimeoutRounds{3U};
constexpr UINT kSinglePlane{1U};
constexpr UINT kBt709Matrix{1U};
constexpr UINT kChromaAlignment{2U};
constexpr UINT kNominalFrameRate{60U};
std::atomic<uint64_t> g_generation{};

struct CloseNtHandle
{
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};

struct SyncStats
{
    std::atomic<uint64_t> m_activeGeneration{};
    std::atomic<uint64_t> m_timeouts{};
    std::atomic<uint64_t> m_abandoned{};
    std::atomic<uint64_t> m_errors{};
};

struct Slot
{
    ComPtr<ID3D11Texture2D> m_texture{};
    ComPtr<IDXGIKeyedMutex> m_mutex{};
    ComPtr<ID3D11VideoProcessorOutputView> m_output{};
    std::unique_ptr<void, CloseNtHandle> m_handle{};
    std::atomic<bool> m_busy{};
    std::atomic<uint64_t> m_nextKey{kProducerKey};
};

class Descriptor final : public SharedFrameRingHandle
{
public:
    uint64_t adapterLuid() const noexcept override { return m_luid; }
    uint64_t ringGeneration() const noexcept override { return m_generation; }
    SharedPixelFormat pixelFormat() const noexcept override { return m_format; }
    int width() const noexcept override { return m_width; }
    int height() const noexcept override { return m_height; }
    uint32_t slotCount() const noexcept override { return kSharedSlotCount; }
    bool active() const noexcept override
    {
        return m_active.load() && m_stats->m_activeGeneration.load() == m_generation;
    }
    void* sharedHandle(uint32_t index) const noexcept override
    {
        return index < slotCount() ? m_slots[index].m_handle.get() : nullptr;
    }

    void failed(HRESULT result) noexcept
    {
        // WAIT_TIMEOUT and WAIT_ABANDONED are positive, not FAILED(hr).
        if (result == WAIT_TIMEOUT)
            ++m_stats->m_timeouts;
        else if (result == WAIT_ABANDONED)
            ++m_stats->m_abandoned;
        else
        {
            ++m_stats->m_errors;
            m_unsupported = true;
        }
        m_active = false;
    }

    uint64_t m_luid{};
    const uint64_t m_generation{++g_generation};
    SharedPixelFormat m_format{};
    int m_width{};
    int m_height{};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_unsupported{};
    std::shared_ptr<SyncStats> m_stats{};
    std::array<Slot, kSharedSlotCount> m_slots{};
};

class Lease final : public SharedTextureSlotLease
{
public:
    Lease(HwDeviceContextPtr owner, std::shared_ptr<Descriptor> ring, uint32_t index)
        : m_owner{std::move(owner)}, m_ring{std::move(ring)}, m_index{index}
    {
    }
    void publish() noexcept
    {
        m_published = true;
        m_ring->m_slots[m_index].m_busy.store(true, std::memory_order_release);
        m_owner->retainSlotLease();
    }
    ~Lease() override
    {
        if (!m_published)
            return;
        // A dropped publication is still keyed to the consumer. Reclaim it
        // on the producer thread, without any driver call on the GUI thread.
        Slot& slot{m_ring->m_slots[m_index]};
        slot.m_nextKey = m_finished.load() ? kProducerKey : kConsumerKey;
        slot.m_busy.store(false, std::memory_order_release);
        m_owner->releaseSlotLease();
    }
    uint32_t slotIndex() const noexcept override { return m_index; }
    const SharedFrameRingHandle* ring() const noexcept override { return m_ring.get(); }
    void finishConsumption(int32_t result) noexcept override
    {
        if (!m_finished.exchange(true) && result != S_OK)
            m_ring->failed(result);
    }

private:
    HwDeviceContextPtr m_owner;
    std::shared_ptr<Descriptor> m_ring;
    uint32_t m_index{};
    bool m_published{};
    std::atomic<bool> m_finished{};
};

DXGI_FORMAT nativeFormat(SharedPixelFormat format)
{
    if (format == SharedPixelFormat::P010)
        return DXGI_FORMAT_P010;
    if (format == SharedPixelFormat::Nv12)
        return DXGI_FORMAT_NV12;
    return DXGI_FORMAT_B8G8R8A8_UNORM;
}

bool supportsPlane(ID3D11Device* device, ID3D11Texture2D* texture, DXGI_FORMAT format)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipLevels = kSinglePlane;
    desc.Format = format;
    ComPtr<ID3D11ShaderResourceView> view{};
    return SUCCEEDED(device->CreateShaderResourceView(texture, &desc, view.GetAddressOf()));
}

struct Processor
{
    ComPtr<ID3D11VideoDevice> m_device{};
    ComPtr<ID3D11VideoContext> m_context{};
    ComPtr<ID3D11VideoProcessorEnumerator> m_enum{};
    ComPtr<ID3D11VideoProcessor> m_processor{};

    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height)
    {
        // Release views of an earlier processor even after partial init.
        m_processor.Reset();
        m_enum.Reset();
        m_context.Reset();
        m_device.Reset();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = desc.OutputWidth = width;
        desc.InputHeight = desc.OutputHeight = height;
        desc.InputFrameRate = desc.OutputFrameRate = {kNominalFrameRate, 1U};
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        UINT input{};
        UINT output{};
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(m_device.GetAddressOf())))
            || FAILED(context->QueryInterface(IID_PPV_ARGS(m_context.GetAddressOf())))
            || FAILED(m_device->CreateVideoProcessorEnumerator(&desc, m_enum.GetAddressOf()))
            || FAILED(m_enum->CheckVideoProcessorFormat(DXGI_FORMAT_P010, &input))
            || !(input & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)
            || FAILED(m_enum->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &output))
            || !(output & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)
            || FAILED(m_device->CreateVideoProcessor(m_enum.Get(), 0, m_processor.GetAddressOf())))
            return false;
        const RECT visible{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{};
        yuv.YCbCr_Matrix = kBt709Matrix;
        yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        m_context->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &yuv);
        m_context->VideoProcessorSetOutputColorSpace(m_processor.Get(), &rgb);
        m_context->VideoProcessorSetStreamFrameFormat(m_processor.Get(), 0, desc.InputFrameFormat);
        m_context->VideoProcessorSetStreamAutoProcessingMode(m_processor.Get(), 0, FALSE);
        m_context->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &visible);
        m_context->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &visible);
        m_context->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &visible);
        return true;
    }

    HRESULT blit(ID3D11Texture2D* source, UINT slice, Slot& slot)
    {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.ArraySlice = slice;
        ComPtr<ID3D11VideoProcessorInputView> input{};
        const HRESULT hr{m_device->CreateVideoProcessorInputView(source, m_enum.Get(), &desc, input.GetAddressOf())};
        if (FAILED(hr))
            return hr;
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input.Get();
        return m_context->VideoProcessorBlt(m_processor.Get(), slot.m_output.Get(), 0, 1, &stream);
    }
};
#endif
} // namespace

struct D3D11SharedFrameRing::Impl
{
#if defined(_WIN32)
    std::shared_ptr<SyncStats> m_stats{std::make_shared<SyncStats>()};
    std::shared_ptr<Descriptor> m_ring{};
    Processor m_processor{};
    uint32_t m_cursor{};
    uint32_t m_timeoutRounds{};
    bool m_disableP010{};
    bool m_disableBgra{};
    bool m_disableNv12{};

    void retire() noexcept
    {
        if (m_ring)
            m_ring->m_active = false;
        m_ring.reset();
        m_processor = {};
        m_timeoutRounds = 0;
    }

    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context, const AVFrame& frame, SharedPixelFormat format)
    {
        const std::optional<uint64_t> luid{HwDeviceContext::adapterLuid(device)};
        if (!luid)
            return false;
        auto ring{std::make_shared<Descriptor>()};
        ring->m_luid = *luid;
        ring->m_width = frame.width;
        ring->m_height = frame.height;
        ring->m_format = format;
        ring->m_stats = m_stats;
        const bool blit{format == SharedPixelFormat::Bgra8};
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(frame.width);
        desc.Height = static_cast<UINT>(frame.height);
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = kSinglePlane;
        desc.Format = nativeFormat(format);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        if (blit)
        {
            desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
            if (!m_processor.initialize(device, context, desc.Width, desc.Height))
                return false;
        }
        for (Slot& slot : ring->m_slots)
        {
            ComPtr<IDXGIResource1> resource{};
            HANDLE handle{};
            if (FAILED(device->CreateTexture2D(&desc, nullptr, slot.m_texture.GetAddressOf()))
                || FAILED(slot.m_texture.As(&resource)) || FAILED(slot.m_texture.As(&slot.m_mutex))
                || FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                       nullptr, &handle)))
                return false;
            slot.m_handle.reset(handle);
            if (format == SharedPixelFormat::P010 && &slot == &ring->m_slots.front()
                && (!supportsPlane(device, slot.m_texture.Get(), DXGI_FORMAT_R16_UNORM)
                    || !supportsPlane(device, slot.m_texture.Get(), DXGI_FORMAT_R16G16_UNORM)))
                return false;
            if (blit)
            {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC output{};
                output.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                if (FAILED(m_processor.m_device->CreateVideoProcessorOutputView(slot.m_texture.Get(),
                        m_processor.m_enum.Get(), &output, slot.m_output.GetAddressOf())))
                    return false;
            }
        }
        m_stats->m_activeGeneration = ring->m_generation;
        m_ring = std::move(ring);
        return true;
    }

    bool submit(const HwDeviceContextPtr& owner, ID3D11Device* device, ID3D11DeviceContext* context,
                ID3D11Texture2D* source, UINT slice, GpuVideoFrame& out)
    {
        // DeviceLock serializes producers. Consumers can only free slots.
        std::array<uint32_t, kSharedSlotCount> available{};
        uint32_t count{};
        for (uint32_t offset{}; offset < kSharedSlotCount; ++offset)
        {
            const uint32_t index{(m_cursor + offset) % kSharedSlotCount};
            if (!m_ring->m_slots[index].m_busy.load(std::memory_order_acquire))
                available[count++] = index;
        }
        if (count == 0U)
            return false;
        // Probe every slot, including the last one, before a single bounded wait.
        for (uint32_t attempt{}; attempt <= count; ++attempt)
        {
            const bool retry{attempt == count};
            const uint32_t index{available[retry ? count - 1U : attempt]};
            Slot& slot{m_ring->m_slots[index]};
            const DWORD timeout{retry ? kProducerFinalWaitMs : kProducerProbeMs};
            HRESULT result{slot.m_mutex->AcquireSync(slot.m_nextKey.load(std::memory_order_acquire), timeout)};
            if (result == WAIT_TIMEOUT)
            {
                ++m_stats->m_timeouts;
                continue;
            }
            if (result == S_OK)
            {
                if (m_ring->m_format == SharedPixelFormat::Bgra8)
                    result = m_processor.blit(source, slice, slot);
                else
                {
                    const D3D11_BOX visible{0, 0, 0, static_cast<UINT>(m_ring->m_width),
                                            static_cast<UINT>(m_ring->m_height), 1};
                    context->CopySubresourceRegion(slot.m_texture.Get(), 0, 0, 0, 0, source, slice, &visible);
                }
                const HRESULT released{slot.m_mutex->ReleaseSync(kConsumerKey)};
                if (result == S_OK)
                    result = released == S_OK ? device->GetDeviceRemovedReason() : released;
            }
            if (result != S_OK)
            {
                m_ring->failed(result);
                return false;
            }
            m_timeoutRounds = 0;
            auto lease{std::make_shared<Lease>(owner, m_ring, index)};
            m_cursor = (index + 1U) % kSharedSlotCount;
            lease->publish();
            out.kind = GpuFrameKind::SharedRingSlot;
            out.sharedRing = m_ring;
            out.sharedFormat = m_ring->m_format;
            out.slotLease = std::move(lease);
            out.slotIndex = index;
            out.width = m_ring->m_width;
            out.height = m_ring->m_height;
            out.ringGeneration = m_ring->m_generation;
            out.format = out.sharedFormat == SharedPixelFormat::Bgra8 ? PixelFormat::Bgra32 : PixelFormat::Other;
            return true;
        }
        if (++m_timeoutRounds >= kMaxConsecutiveTimeoutRounds)
            m_ring->m_active = false;
        return false;
    }
#endif
};

D3D11SharedFrameRing::D3D11SharedFrameRing() : m_impl{std::make_unique<Impl>()} {}
D3D11SharedFrameRing::~D3D11SharedFrameRing() { reset(); }

void D3D11SharedFrameRing::invalidate() noexcept
{
#if defined(_WIN32)
    m_impl->m_stats->m_activeGeneration = 0;
#endif
}

void D3D11SharedFrameRing::reset() noexcept
{
#if defined(_WIN32)
    m_impl->retire();
    m_impl->m_disableP010 = m_impl->m_disableBgra = m_impl->m_disableNv12 = false;
#endif
}

void D3D11SharedFrameRing::sample(HwDecodeTelemetry& telemetry) const noexcept
{
#if defined(_WIN32)
    telemetry.keyedMutexTimeouts = m_impl->m_stats->m_timeouts.load();
    telemetry.keyedMutexAbandoned = m_impl->m_stats->m_abandoned.load();
    telemetry.sharedDeviceErrors = m_impl->m_stats->m_errors.load();
#else
    (void)telemetry;
#endif
}

bool D3D11SharedFrameRing::publish(const HwDeviceContextPtr& owner, const AVFrame& frame, bool enableP010,
                                   GpuVideoFrame& out, HwDecodeTelemetry& telemetry)
{
    out = {};
#if defined(_WIN32)
    if (!owner || frame.format != AV_PIX_FMT_D3D11 || !frame.data[0] || frame.width <= 0 || frame.height <= 0
        || frame.width % kChromaAlignment || frame.height % kChromaAlignment)
        return false;
    HwDeviceContext::DeviceLock lock{owner.get()};
    ID3D11Texture2D* source{reinterpret_cast<ID3D11Texture2D*>(frame.data[0])};
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    const UINT slice{static_cast<UINT>(reinterpret_cast<uintptr_t>(frame.data[1]))};
    const bool tenBit{desc.Format == DXGI_FORMAT_P010};
    if ((!tenBit && desc.Format != DXGI_FORMAT_NV12) || slice >= desc.ArraySize || desc.MipLevels != kSinglePlane
        || static_cast<UINT>(frame.width) > desc.Width || static_cast<UINT>(frame.height) > desc.Height)
        return false;
    ComPtr<ID3D11Device> device{};
    ComPtr<ID3D11DeviceContext> context{};
    source->GetDevice(device.GetAddressOf());
    device->GetImmediateContext(context.GetAddressOf());
    Impl& state{*m_impl};
    if (state.m_ring && !state.m_ring->active())
    {
        if (state.m_ring->m_unsupported)
        {
            switch (state.m_ring->m_format)
            {
            case SharedPixelFormat::Nv12: state.m_disableNv12 = true; break;
            case SharedPixelFormat::P010: state.m_disableP010 = true; break;
            case SharedPixelFormat::Bgra8: state.m_disableBgra = true; break;
            }
        }
        state.retire();
    }

    const auto publishFormat{[&](SharedPixelFormat format, bool& disabled, HwOutputPath path) {
        if (disabled)
            return false;
        if (state.m_ring && (state.m_ring->m_format != format || state.m_ring->m_width != frame.width
            || state.m_ring->m_height != frame.height))
            state.retire();
        if (!state.m_ring && !state.initialize(device.Get(), context.Get(), frame, format))
        {
            state.retire();
            disabled = true;
            return false;
        }
        if (!state.submit(owner, device.Get(), context.Get(), source, slice, out))
        {
            if (!state.m_ring->active())
            {
                disabled = state.m_ring->m_unsupported.load();
                state.retire();
            }
            return false;
        }
        telemetry.adapterLuid = state.m_ring->adapterLuid();
        telemetry.ringGeneration = out.ringGeneration;
        telemetry.actualMode = GpuInteropMode::GpuCopy;
        telemetry.activeOutputPath = path;
        ++telemetry.sharedRingFrames;
        if (format == SharedPixelFormat::Bgra8)
            ++telemetry.vpBlitFrames;
        return true;
    }};
    if (!tenBit)
        return publishFormat(SharedPixelFormat::Nv12, state.m_disableNv12, HwOutputPath::SharedNv12);
    if (enableP010 && !state.m_disableP010)
    {
        if (publishFormat(SharedPixelFormat::P010, state.m_disableP010, HwOutputPath::SharedP010))
            return true;
        if (!state.m_disableP010)
            return false;
    }
    return publishFormat(SharedPixelFormat::Bgra8, state.m_disableBgra, HwOutputPath::VideoProcessorBgra8);
#else
    (void)owner;
    (void)frame;
    (void)enableP010;
    (void)telemetry;
    return false;
#endif
}
} // namespace mymedia::engine
