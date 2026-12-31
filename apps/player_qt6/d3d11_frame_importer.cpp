#include "d3d11_frame_importer.h"
#include <rhi/qrhi.h>
#include <algorithm>
#include <utility>
#if defined(Q_OS_WIN)
#include <rhi/qrhi_platform.h>
#include "d3d11_adapter.h"
#include <d3d11_1.h>
#include "d3d11_diagnostics.h"
#endif
using mymedia::engine::GpuVideoFrame;
using mymedia::engine::NativePixelFormat;
using mymedia::engine::VideoFrame;
#if defined(Q_OS_WIN)
namespace mymedia::engine::d3d11
{
std::atomic<uint64_t>& qtDiagnosticIssues() noexcept
{
    static std::atomic<uint64_t> value{};
    return value;
}

void resetQtDiagnosticIssues() noexcept
{
    qtDiagnosticIssues().store(0U, std::memory_order_relaxed);
}
}
#endif

namespace
{
constexpr uint32_t kMaxConsecutiveSyncFailures{3U};
constexpr uint32_t kMaxPausedSyncTimeoutRetries{5U};
constexpr std::chrono::seconds kContinuousTimeoutRecovery{1};
#if defined(Q_OS_WIN)
using Microsoft::WRL::ComPtr;
constexpr UINT kSingleMip{1U};
constexpr UINT kSingleSample{1U};

constexpr DWORD kMaxReadWaitMs{8U};
constexpr int kSingleSlice{1};
constexpr DWORD kTryReadMs{};
const QRhiD3D11NativeHandles* d3dHandles(QRhi* rhi)
{
    return rhi && rhi->backend() == QRhi::D3D11
        ? static_cast<const QRhiD3D11NativeHandles*>(rhi->nativeHandles()) : nullptr;
}

int32_t deviceRemovedReason(QRhi* rhi)
{
    const QRhiD3D11NativeHandles* handles{d3dHandles(rhi)};
    if (!handles || !handles->dev)
        return 0;
    return static_cast<int32_t>(static_cast<ID3D11Device*>(handles->dev)->GetDeviceRemovedReason());
}

#else
int32_t deviceRemovedReason(QRhi*) { return 0; }
#endif
} // namespace

struct ImportedSurface
{
#if defined(Q_OS_WIN)
    ComPtr<ID3D11Texture2D> m_texture{};
    ComPtr<IDXGIKeyedMutex> m_mutex{};
#endif
    uint64_t m_id{};
};

// A completed snapshot can outlive its delegate and renderer. It owns only
// the single-slice texture and presentation metadata, never a decoder lease.
struct VideoItem::SnapshotSlot
{
    mutable std::mutex m_mutex{};
    VideoFrame m_frame{};
    TextureInfo m_info{};
    std::shared_ptr<ImportedSurface> m_surface{};
};

D3D11FrameImporter::Slot D3D11FrameImporter::makeSlot(const Slot& previous)
{
    auto slot{std::make_shared<VideoItem::SnapshotSlot>()};
    if (previous)
    {
        std::lock_guard lock{previous->m_mutex};
        slot->m_surface = previous->m_surface;
    }
    return slot;
}

VideoItem::PausedFrame VideoItem::completedSnapshot(const std::shared_ptr<SnapshotSlot>& slot)
{
    if (!slot)
        return {};
    std::lock_guard lock{slot->m_mutex};
    if (!slot->m_info.m_nativeTexture)
        return {};
    return {slot->m_frame, slot};
}

void D3D11FrameImporter::clearSource()
{
    m_capture.reset();
    m_source.reset();
}

void D3D11FrameImporter::reset()
{
    clearSource();
    m_cache.clear();
    m_adapterLuid.reset();
    presented();
    m_device = nullptr;
}

void D3D11FrameImporter::initialize(QRhi* device)
{
    if (device != m_device)
        reset();
    m_device = device;
}

void D3D11FrameImporter::swapped()
{
    m_capture.reset();
}

int32_t D3D11FrameImporter::removedReason(QRhi* device) const
{
    return deviceRemovedReason(device);
}

#if defined(Q_OS_WIN)
static bool ensureSnapshotTexture(ID3D11Device* device, const GpuVideoFrame& frame,
    const D3D11FrameImporter::Slot& slot, std::shared_ptr<ImportedSurface>& capture)
{
    if (!device || !slot || frame.codedWidth <= 0 || frame.codedHeight <= 0)
        return false;
    D3D11_TEXTURE2D_DESC desired{};
    desired.Width = static_cast<UINT>(frame.codedWidth);
    desired.Height = static_cast<UINT>(frame.codedHeight);
    desired.MipLevels = kSingleMip;
    desired.ArraySize = kSingleSlice;
    desired.Format = frame.nativeFormat == NativePixelFormat::P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    desired.SampleDesc.Count = kSingleSample;
    desired.Usage = D3D11_USAGE_DEFAULT;
    desired.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // Paused captures reuse the slot texture across seeks while dimensions
    // and format match. Validate and publish the shared reference under the
    // slot lock so a later render pass can never observe a cleared texture.
    {
        std::lock_guard lock{slot->m_mutex};
        if (slot->m_surface)
        {
            D3D11_TEXTURE2D_DESC existing{};
            slot->m_surface->m_texture->GetDesc(&existing);
            ComPtr<ID3D11Device> owner{};
            slot->m_surface->m_texture->GetDevice(owner.GetAddressOf());
            if (owner.Get() == device && existing.Width == desired.Width && existing.Height == desired.Height
                && existing.Format == desired.Format && existing.ArraySize == desired.ArraySize)
            {
                capture = slot->m_surface;
                return true;
            }
        }
    }
    ComPtr<ID3D11Texture2D> texture{};
    if (FAILED(device->CreateTexture2D(&desired, nullptr, texture.GetAddressOf())))
        return false;
    {
        std::lock_guard lock{slot->m_mutex};
        slot->m_surface = std::make_shared<ImportedSurface>();
        slot->m_surface->m_texture = std::move(texture);
        slot->m_info = {};
        capture = slot->m_surface;
    }
    return true;
}
#endif

bool D3D11FrameImporter::prepare(VideoFrame& frame, const Slot& slot, bool paused, TextureInfo& info)
{
    clearSource();
#if defined(Q_OS_WIN)
    const QRhiD3D11NativeHandles* handles{d3dHandles(m_device)};
    if (!handles || !handles->dev || !handles->context)
    {
        qWarning() << "Missing D3D11 native handles";
        return false;
    }
    ID3D11Device* device{static_cast<ID3D11Device*>(handles->dev)};
    const GpuVideoFrame& gpu{frame.gpuFrame};
    if (!gpu.sharedHandle || !gpu.surfaceId)
    {
        std::lock_guard lock{slot->m_mutex};
        if (!slot->m_surface || !slot->m_info.m_nativeTexture)
            return false;
        ComPtr<ID3D11Device> owner{};
        slot->m_surface->m_texture->GetDevice(owner.GetAddressOf());
        if (owner.Get() != device)
            return false;
        info = slot->m_info;
        frame = slot->m_frame;
        return true;
    }
    if (!m_adapterLuid)
    {
        DXGI_ADAPTER_DESC desc{};
        uint64_t luid{};
        if (FAILED(D3D11Adapter::describe(device, desc, luid)))
            return false;
        m_adapterLuid = luid;
        VideoItem::recordImport(&VideoItem::RenderTelemetry::adapterDescribeCalls);
    }
    if (*m_adapterLuid != gpu.adapterLuid)
        return false;

    // QRhi bindings own the native references. Expired bindings prune the cache.
    m_cache.erase(std::remove_if(m_cache.begin(), m_cache.end(),
        [](const auto& surface) { return surface.expired(); }), m_cache.end());
    for (const std::weak_ptr<ImportedSurface>& entry : m_cache)
    {
        if (const std::shared_ptr<ImportedSurface> surface{entry.lock()}; surface && surface->m_id == gpu.surfaceId)
        {
            m_source = surface;
            break;
        }
    }
    if (!m_source)
    {
        auto surface{std::make_shared<ImportedSurface>()};
        ComPtr<ID3D11Device1> importer{};
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&importer)))
            || FAILED(importer->OpenSharedResource1(gpu.sharedHandle, IID_PPV_ARGS(&surface->m_texture)))
            || FAILED(surface->m_texture.As(&surface->m_mutex)))
            return false;
        surface->m_id = gpu.surfaceId;
        m_source = surface;
        m_cache.emplace_back(surface);
    }
    if (paused && !ensureSnapshotTexture(device, gpu, slot, m_capture))
        return false;
    const std::shared_ptr<ImportedSurface>& surface{paused ? m_capture : m_source};
    info = {surface->m_texture.Get(), {gpu.codedWidth, gpu.codedHeight}, surface->m_id, gpu.nativeFormat, surface};
    return true;
#else
    return false;
#endif
}

D3D11FrameImporter::ReadResult D3D11FrameImporter::acquire(const GpuVideoFrame& gpu, bool paused, ReadGuard& guard)
{
#if defined(Q_OS_WIN)
    if (m_source && m_source->m_mutex)
    {
        const HRESULT result{m_source->m_mutex->AcquireSync(gpu.mutexKey, paused ? kMaxReadWaitMs : kTryReadMs)};
        if (result == WAIT_TIMEOUT)
        {
            VideoItem::recordImport(&VideoItem::RenderTelemetry::readTimeouts);
            return timeout(paused, Clock::now());
        }
        if (result == S_OK)
        {
            guard.m_held = m_source;
            guard.m_key = gpu.mutexKey;
            return ReadResult::Ready;
        }
    }
#endif
    return ReadResult::Failed;
}

D3D11FrameImporter::ReadResult D3D11FrameImporter::timeout(bool paused, Clock::time_point now)
{
    if (paused)
        return ++m_pausedTimeoutRetries > kMaxPausedSyncTimeoutRetries ? ReadResult::Recover : ReadResult::Retry;
    if (!m_timeoutSince)
        m_timeoutSince = now;
    if (!m_timeoutRecoveryIssued && now - *m_timeoutSince >= kContinuousTimeoutRecovery)
    {
        m_timeoutRecoveryIssued = true;
        return ReadResult::Recover;
    }
    return ReadResult::Skip;
}

void D3D11FrameImporter::presented() noexcept
{
    m_timeoutSince.reset();
    m_timeoutRecoveryIssued = false;
    m_pausedTimeoutRetries = 0U;
    m_consecutiveSyncFailures = 0U;
}

bool D3D11FrameImporter::failed(const GpuVideoFrame& gpu)
{
    VideoItem::recordImport(&VideoItem::RenderTelemetry::syncFailures);
    if (const auto poisoned{gpu.poisonFlag.lock()})
        poisoned->store(true, std::memory_order_release);
    return ++m_consecutiveSyncFailures >= kMaxConsecutiveSyncFailures;
}

bool D3D11FrameImporter::ReadGuard::release() noexcept
{
#if defined(Q_OS_WIN)
    if (const std::shared_ptr<ImportedSurface> held{std::exchange(m_held, {})})
        return held->m_mutex->ReleaseSync(m_key) == S_OK;
#endif
    return true;
}

D3D11FrameImporter::ReadGuard::~ReadGuard()
{
    (void)release();
}

void D3D11FrameImporter::copySnapshot()
{
#if defined(Q_OS_WIN)
    ID3D11DeviceContext* context{static_cast<ID3D11DeviceContext*>(d3dHandles(m_device)->context)};
    context->CopyResource(m_capture->m_texture.Get(), m_source->m_texture.Get());
#endif
}

void D3D11FrameImporter::publishSnapshot(const Slot& slot, const VideoFrame& frame, const TextureInfo& info)
{
    m_source.reset();
    std::lock_guard lock{slot->m_mutex};
    slot->m_frame = frame;
    slot->m_info = info;
}
