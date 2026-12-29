#include "shared_frame_consumer.h"
#if defined(Q_OS_WIN)
#include "d3d11_adapter.h"
#include <rhi/qrhi_platform.h>

namespace
{
using mymedia::engine::SharedPixelFormat;
const QRhiD3D11NativeHandles* nativeDevice(QRhi* rhi)
{
    if (!rhi || rhi->backend() != QRhi::D3D11)
        return nullptr;
    const auto* handles{static_cast<const QRhiD3D11NativeHandles*>(rhi->nativeHandles())};
    return handles && handles->dev && handles->context ? handles : nullptr;
}

DXGI_FORMAT nativeFormat(SharedPixelFormat format)
{
    switch (format)
    {
    case SharedPixelFormat::P010: return DXGI_FORMAT_P010;
    case SharedPixelFormat::Bgra8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case SharedPixelFormat::Nv12: return DXGI_FORMAT_NV12;
    }
    return DXGI_FORMAT_UNKNOWN;
}
} // namespace

int32_t PrivateVideoTexture::create(QRhi* rhi, const mymedia::engine::GpuVideoFrame& frame)
{
    const QRhiD3D11NativeHandles* handles{nativeDevice(rhi)};
    if (!handles)
        return E_NOINTERFACE;
    const DXGI_FORMAT format{nativeFormat(frame.sharedFormat)};
    if (frame.width <= 0 || frame.height <= 0 || format == DXGI_FORMAT_UNKNOWN)
        return E_INVALIDARG;
    m_device = static_cast<ID3D11Device*>(handles->dev);
    m_size = {frame.width, frame.height};
    m_format = frame.sharedFormat;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(frame.width);
    desc.Height = static_cast<UINT>(frame.height);
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    return m_device->CreateTexture2D(&desc, nullptr, m_texture.GetAddressOf());
}

bool PrivateVideoTexture::compatible(QRhi* rhi) const
{
    const QRhiD3D11NativeHandles* handles{nativeDevice(rhi)};
    return handles && m_texture && handles->dev == m_device.Get();
}

bool PrivateVideoTexture::importPlane(QRhiTexture* plane) const
{
    return m_texture && plane && plane->createFrom({reinterpret_cast<quintptr>(m_texture.Get()), 0});
}

int32_t SharedFrameConsumer::open(QRhi* rhi, const mymedia::engine::GpuVideoFrame& frame)
{
    const QRhiD3D11NativeHandles* handles{nativeDevice(rhi)};
    if (!handles || !frame.sharedRing || frame.slotIndex >= m_slots.size())
        return E_INVALIDARG;
    if (m_device != handles->dev || m_ring != frame.sharedRing || m_generation != frame.ringGeneration)
    {
        reset();
        ID3D11Device* device{static_cast<ID3D11Device*>(handles->dev)};
        DXGI_ADAPTER_DESC desc{};
        uint64_t luid{};
        HRESULT result{D3D11Adapter::describe(device, desc, luid)};
        if (result != S_OK)
            return result;
        if (luid != frame.sharedRing->adapterLuid())
            return DXGI_ERROR_UNSUPPORTED;
        result = device->QueryInterface(IID_PPV_ARGS(m_device1.GetAddressOf()));
        if (result != S_OK)
            return result;
        m_device = device;
        m_context = static_cast<ID3D11DeviceContext*>(handles->context);
        m_ring = frame.sharedRing;
        m_generation = frame.ringGeneration;
    }
    Slot& slot{m_slots[frame.slotIndex]};
    if (slot.m_mutex)
        return S_OK;
    Slot opened{};
    HRESULT result{m_device1->OpenSharedResource1(m_ring->sharedHandle(frame.slotIndex),
                                                 IID_PPV_ARGS(opened.m_texture.GetAddressOf()))};
    if (result != S_OK)
        return result;
    D3D11_TEXTURE2D_DESC desc{};
    opened.m_texture->GetDesc(&desc);
    if (desc.Format != nativeFormat(frame.sharedFormat) || desc.Width != static_cast<UINT>(frame.width)
        || desc.Height != static_cast<UINT>(frame.height))
        return E_INVALIDARG;
    result = opened.m_texture.As(&opened.m_mutex);
    if (result == S_OK)
        slot = std::move(opened);
    return result;
}

// Called exclusively inside the render thread's ExternalContent section.
int32_t SharedFrameConsumer::copy(uint32_t index, const PrivateVideoTexture& target)
{
    using namespace mymedia::engine;
    if (index >= m_slots.size() || !m_context || !m_device || !target.m_texture)
        return E_FAIL;
    Slot& slot{m_slots[index]};
    if (!slot.m_mutex || !slot.m_texture)
        return E_FAIL;
    const HRESULT acquired{slot.m_mutex->AcquireSync(kConsumerKey, kAcquireTimeoutMs)};
    if (acquired != S_OK)
        return acquired;
    m_context->CopySubresourceRegion(target.m_texture.Get(), 0, 0, 0, 0, slot.m_texture.Get(), 0, nullptr);
    const HRESULT released{slot.m_mutex->ReleaseSync(kProducerKey)};
    m_context->Flush();
    return released == S_OK ? m_device->GetDeviceRemovedReason() : released;
}

void SharedFrameConsumer::discardInactive()
{
    if (m_ring && !m_ring->active())
        reset();
}

void SharedFrameConsumer::reset()
{
    m_slots = {};
    m_ring.reset();
    m_device1.Reset();
    m_device = nullptr;
    m_context = nullptr;
    m_generation = {};
}
#else
int32_t PrivateVideoTexture::create(QRhi*, const mymedia::engine::GpuVideoFrame&) { return SharedFrameConsumer::kFailure; }
bool PrivateVideoTexture::compatible(QRhi*) const { return false; }
bool PrivateVideoTexture::importPlane(QRhiTexture*) const { return false; }
int32_t SharedFrameConsumer::open(QRhi*, const mymedia::engine::GpuVideoFrame&) { return kFailure; }
int32_t SharedFrameConsumer::copy(uint32_t, const PrivateVideoTexture&) { return kFailure; }
void SharedFrameConsumer::discardInactive() {}
void SharedFrameConsumer::reset() {}
#endif
