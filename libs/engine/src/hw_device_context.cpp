#include "hw_device_context.h"
#include <algorithm>
#include <utility>

extern "C" {
#include <libavutil/hwcontext.h>
}

#if defined(_WIN32)
#include <d3d11.h>
#include <d3d10.h>
#include <libavutil/hwcontext_d3d11va.h>
#endif

namespace mymedia::engine
{
namespace
{
inline constexpr uint32_t kMinimumHardwareSessions{1U};

#if defined(_WIN32)
void lockDeviceCallback(void* context)
{
    static_cast<HwDeviceContext*>(context)->lockDevice();
}

void unlockDeviceCallback(void* context)
{
    static_cast<HwDeviceContext*>(context)->unlockDevice();
}
#endif
} // namespace

HwDeviceContext::HwDeviceContext(uint32_t maxSessions) noexcept
    : m_maxSessions{std::max(maxSessions, kMinimumHardwareSessions)}
{
}

HwDeviceContext::~HwDeviceContext() = default;

bool HwDeviceContext::hasAvailableSlot() const noexcept
{
    return activeHwSessions() < m_maxSessions;
}

bool HwDeviceContext::tryAcquireHwSlot() noexcept
{
    uint32_t active{m_activeSessions.load(std::memory_order_relaxed)};
    while (active < m_maxSessions)
    {
        if (m_activeSessions.compare_exchange_weak(active, active + 1U, std::memory_order_acq_rel,
                                                    std::memory_order_relaxed))
        {
            uint32_t peak{m_peakActiveSessions.load(std::memory_order_relaxed)};
            while (peak < active + 1U && !m_peakActiveSessions.compare_exchange_weak(
                       peak, active + 1U, std::memory_order_release, std::memory_order_relaxed))
            {
            }
            return true;
        }
    }
    m_rejectedOverCapacity.fetch_add(1U, std::memory_order_relaxed);
    return false;
}

void HwDeviceContext::releaseHwSlot() noexcept
{
    uint32_t active{m_activeSessions.load(std::memory_order_relaxed)};
    while (active != 0U && !m_activeSessions.compare_exchange_weak(active, active - 1U, std::memory_order_release,
                                                                    std::memory_order_relaxed))
    {
    }
    if (active == 1U)
    {
        std::lock_guard lock{m_deviceMutex};
        if (activeHwSessions() == 0U)
            m_standaloneDevice.reset();
    }
}

uint32_t HwDeviceContext::activeHwSessions() const noexcept
{
    return m_activeSessions.load(std::memory_order_acquire);
}

uint32_t HwDeviceContext::peakActiveHwSessions() const noexcept
{
    return m_peakActiveSessions.load(std::memory_order_acquire);
}

uint64_t HwDeviceContext::rejectedOverCapacity() const noexcept
{
    return m_rejectedOverCapacity.load(std::memory_order_acquire);
}

uint32_t HwDeviceContext::outstandingLeases() const noexcept
{
    return m_outstandingLeases.load(std::memory_order_acquire);
}

void HwDeviceContext::lockDevice() noexcept
{
    m_deviceMutex.lock();
}

void HwDeviceContext::unlockDevice() noexcept
{
    m_deviceMutex.unlock();
}

AVBufferRefPtr HwDeviceContext::createDevice(void* hostDevice, void* hostContext, Status& status)
{
    status = Status::Error(ErrorCode::OpenFailed, "D3D11VA is unavailable on this platform");
#if defined(_WIN32)
    std::lock_guard lock{m_deviceMutex};
    if (!hostDevice && m_standaloneDevice)
    {
        AVBufferRefPtr ref{av_buffer_ref(m_standaloneDevice.get())};
        status = ref ? Status::Ok() : Status::Error(ErrorCode::InternalError, "Device reference failed");
        return ref;
    }
    AVBufferRef* buffer{av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)};
    if (!buffer)
    {
        status = Status::Error(ErrorCode::InternalError, "D3D11VA device allocation failed");
        return {};
    }
    AVHWDeviceContext* hwContext{reinterpret_cast<AVHWDeviceContext*>(buffer->data)};
    AVD3D11VADeviceContext* d3dContext{static_cast<AVD3D11VADeviceContext*>(hwContext->hwctx)};
    if (hostDevice)
    {
        d3dContext->device = static_cast<ID3D11Device*>(hostDevice);
        d3dContext->device->AddRef();
        if (hostContext)
        {
            d3dContext->device_context = static_cast<ID3D11DeviceContext*>(hostContext);
            d3dContext->device_context->AddRef();
        }
    }
    else
    {
        constexpr UINT kDeviceFlags{D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT};
        const HRESULT created{D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, kDeviceFlags,
                                               nullptr, 0, D3D11_SDK_VERSION, &d3dContext->device, nullptr,
                                               &d3dContext->device_context)};
        ID3D10Multithread* multithread{};
        if (FAILED(created) || FAILED(d3dContext->device->QueryInterface(IID_PPV_ARGS(&multithread))))
        {
            status = Status::Error(ErrorCode::OpenFailed, "Multithreaded D3D11 device unavailable");
            av_buffer_unref(&buffer);
            return {};
        }
        multithread->SetMultithreadProtected(TRUE);
        multithread->Release();
    }
    d3dContext->lock = &lockDeviceCallback;
    d3dContext->unlock = &unlockDeviceCallback;
    d3dContext->lock_ctx = this;
    const int result{av_hwdevice_ctx_init(buffer)};
    if (result < 0)
    {
        status = ffError(ErrorCode::OpenFailed, result);
        av_buffer_unref(&buffer);
        return {};
    }
    if (!hostDevice)
        m_standaloneDevice.reset(av_buffer_ref(buffer));
    status = Status::Ok();
    return AVBufferRefPtr{buffer};
#else
    (void)hostDevice;
    (void)hostContext;
    return {};
#endif
}

std::shared_ptr<const void> HwDeviceContext::createLease(const AVFrame* frame) noexcept
{
    if (!frame)
        return {};
    AVFrame* clone{av_frame_clone(frame)};
    if (!clone)
        return {};
    m_outstandingLeases.fetch_add(1U, std::memory_order_acq_rel);
    std::shared_ptr<HwDeviceContext> keepAlive{};
    try
    {
        keepAlive = shared_from_this();
    }
    catch (...)
    {
        av_frame_free(&clone);
        m_outstandingLeases.fetch_sub(1U, std::memory_order_acq_rel);
        return {};
    }
    return std::shared_ptr<const void>{clone, [keepAlive](const void* value) noexcept {
        AVFrame* owned{const_cast<AVFrame*>(static_cast<const AVFrame*>(value))};
        av_frame_free(&owned);
        keepAlive->m_outstandingLeases.fetch_sub(1U, std::memory_order_acq_rel);
    }};
}
} // namespace mymedia::engine
