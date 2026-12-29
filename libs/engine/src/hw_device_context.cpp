#include "hw_device_context.h"
#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

extern "C" {
#include <libavutil/hwcontext.h>
}

#if defined(_WIN32)
#include <d3d11.h>
#include <d3d10.h>
#include <wrl/client.h>
#include <cstring>
#include <libavutil/hwcontext_d3d11va.h>
#endif

namespace mymedia::engine
{
namespace
{
inline constexpr uint32_t kMinimumHardwareSessions{1U};
inline constexpr std::size_t kMaxLockSamples{100000U};

struct LockTimingStore
{
    // A disabled callback never touches the function-local store, even at exit.
    inline static std::atomic<bool> m_enabled{false};
    std::mutex m_mutex{};
    HwDeviceContext::LockTelemetry m_telemetry{};
};

LockTimingStore& lockTimingStore()
{
    static LockTimingStore store{};
    return store;
}

constexpr std::size_t kP95Percentile{95U};
constexpr std::size_t kPercentScale{100U};

template<std::size_t Size>
double percentile(std::array<double, Size> values, std::size_t count)
{
    const std::size_t index{count * kP95Percentile / kPercentScale};
    std::nth_element(values.begin(), values.begin() + index, values.begin() + count);
    return values[index];
}

void appendLockSample(std::vector<std::int64_t>& samples, std::int64_t value)
{
    if (samples.size() < kMaxLockSamples)
        samples.push_back(value);
}

#if defined(_WIN32)
using Microsoft::WRL::ComPtr;

uint64_t encodeLuid(const LUID& luid) noexcept
{
    uint64_t result{};
    static_assert(sizeof(result) == sizeof(luid));
    std::memcpy(&result, &luid, sizeof(result));
    return result;
}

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

HwDeviceContext::~HwDeviceContext()
{
    releaseDevice();
}

void HwDeviceContext::releaseDevice() noexcept
{
#if defined(_WIN32)
    std::lock_guard lock{m_deviceMutex};
    m_standaloneDevice.reset();
    m_cachedTarget.reset();
    m_deviceLuid = 0U;
    m_externalDevice = false;
    if (m_hostContext)
        static_cast<ID3D11DeviceContext*>(m_hostContext)->Release();
    if (m_hostDevice)
        static_cast<ID3D11Device*>(m_hostDevice)->Release();
    m_hostContext = nullptr;
    m_hostDevice = nullptr;
#endif
}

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
    const auto begin{std::chrono::steady_clock::now()};
    m_deviceMutex.lock();
    if (m_depth++)
        return;
    m_acquired = std::chrono::steady_clock::now();
    m_waitSamples.record(begin, m_acquired);
    if (LockTimingStore::m_enabled.load(std::memory_order_acquire))
    {
        LockTimingStore& store{lockTimingStore()};
        std::lock_guard lock{store.m_mutex};
        if (LockTimingStore::m_enabled.load(std::memory_order_relaxed))
            appendLockSample(store.m_telemetry.waitUs,
                std::chrono::duration_cast<std::chrono::microseconds>(m_acquired - begin).count());
    }
}

void HwDeviceContext::unlockDevice() noexcept
{
    if (--m_depth == 0U)
    {
        const auto held{std::chrono::steady_clock::now() - m_acquired};
        m_holdSamples[m_sampleCount % kTimingWindow] = std::chrono::duration<double, std::milli>(held).count();
        if (++m_sampleCount % kTimingStride == 0U)
        {
            const std::size_t count{std::min(m_sampleCount, kTimingWindow)};
            m_holdP95.store(percentile(m_holdSamples, count), std::memory_order_relaxed);
        }
        if (LockTimingStore::m_enabled.load(std::memory_order_acquire))
        {
            LockTimingStore& store{lockTimingStore()};
            std::lock_guard lock{store.m_mutex};
            if (LockTimingStore::m_enabled.load(std::memory_order_relaxed))
                appendLockSample(store.m_telemetry.holdUs, std::chrono::duration_cast<std::chrono::microseconds>(held).count());
        }
    }
    m_deviceMutex.unlock();
}

double HwDeviceContext::lockWaitP95Ms() const noexcept
{
    return m_waitSamples.p95Ms();
}
double HwDeviceContext::lockHoldP95Ms() const noexcept { return m_holdP95.load(std::memory_order_relaxed); }

void HwDeviceContext::recordReadback(std::chrono::steady_clock::duration elapsed)
{
    if (!LockTimingStore::m_enabled.load(std::memory_order_acquire))
        return;
    LockTimingStore& store{lockTimingStore()};
    std::lock_guard lock{store.m_mutex};
    if (LockTimingStore::m_enabled.load(std::memory_order_relaxed))
        appendLockSample(store.m_telemetry.readbackUs, std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
}

void HwDeviceContext::resetLockTelemetry(bool enable)
{
    LockTimingStore& store{lockTimingStore()};
    std::lock_guard lock{store.m_mutex};
    LockTimingStore::m_enabled.store(false, std::memory_order_release);
    store.m_telemetry = {};
    if (enable)
    {
        // The FFmpeg callbacks are noexcept and must never grow these vectors.
        store.m_telemetry.waitUs.reserve(kMaxLockSamples);
        store.m_telemetry.holdUs.reserve(kMaxLockSamples);
        store.m_telemetry.readbackUs.reserve(kMaxLockSamples);
        LockTimingStore::m_enabled.store(true, std::memory_order_release);
    }
}

HwDeviceContext::LockTelemetry HwDeviceContext::lockTelemetry()
{
    LockTimingStore& store{lockTimingStore()};
    std::lock_guard lock{store.m_mutex};
    return store.m_telemetry;
}

std::optional<uint64_t> HwDeviceContext::adapterLuid(void* device) noexcept
{
#if defined(_WIN32)
    ComPtr<IDXGIDevice> dxgi{};
    ComPtr<IDXGIAdapter> adapter{};
    DXGI_ADAPTER_DESC desc{};
    if (device && SUCCEEDED(static_cast<ID3D11Device*>(device)->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf())))
        && SUCCEEDED(dxgi->GetAdapter(adapter.GetAddressOf())) && SUCCEEDED(adapter->GetDesc(&desc)))
        return encodeLuid(desc.AdapterLuid);
#else
    (void)device;
#endif
    return {};
}

void HwDeviceContext::configureHostDevice(void* device, void* context, uint64_t adapterLuidValue) noexcept
{
#if defined(_WIN32)
    if (!device || !context)
        return;
    std::lock_guard lock{m_deviceMutex};
    releaseDevice();
    m_externalDevice = true;
    m_hostDevice = device;
    m_hostContext = context;
    static_cast<ID3D11Device*>(m_hostDevice)->AddRef();
    static_cast<ID3D11DeviceContext*>(m_hostContext)->AddRef();
    m_deviceLuid = adapterLuid(device).value_or(adapterLuidValue);
    m_cachedTarget = m_deviceLuid;
    m_deviceRemoved = false;
    ComPtr<ID3D10Multithread> multithread{};
    if (SUCCEEDED(static_cast<ID3D11Device*>(m_hostDevice)->QueryInterface(IID_PPV_ARGS(multithread.GetAddressOf()))))
        multithread->SetMultithreadProtected(TRUE);
#else
    (void)device;
    (void)context;
    (void)adapterLuidValue;
#endif
}

bool HwDeviceContext::hasHostDevice() const noexcept
{
#if defined(_WIN32)
    std::lock_guard lock{m_deviceMutex};
    return m_externalDevice && m_hostDevice && m_hostContext;
#else
    return false;
#endif
}

bool HwDeviceContext::isDeviceRemoved() const noexcept
{
#if defined(_WIN32)
    std::lock_guard lock{m_deviceMutex};
    if (!m_hostDevice)
        return m_deviceRemoved;
    const HRESULT reason{static_cast<ID3D11Device*>(m_hostDevice)->GetDeviceRemovedReason()};
    if (reason != S_OK)
        m_deviceRemoved = true;
    return m_deviceRemoved;
#else
    return false;
#endif
}

AVBufferRefPtr HwDeviceContext::createDevice(std::optional<uint64_t> target, Status& status)
{
#if defined(_WIN32)
    std::lock_guard lock{m_deviceMutex};
    if (isDeviceRemoved())
    {
        status = Status::Error(ErrorCode::OpenFailed, "D3D11 device was removed");
        return {};
    }
    if (m_hostDevice && target && *target != m_deviceLuid)
    {
        status = Status::Error(ErrorCode::OpenFailed, "D3D11 decoder adapter mismatch");
        return {};
    }
    if (m_standaloneDevice && m_cachedTarget == target)
    {
        AVBufferRefPtr ref{av_buffer_ref(m_standaloneDevice.get())};
        status = ref ? Status::Ok() : Status::Error(ErrorCode::InternalError, "Device reference failed");
        return ref;
    }
    if (!m_hostDevice)
    {
        status = Status::Error(ErrorCode::OpenFailed, "D3D11 adapter LUID unavailable");
        ComPtr<IDXGIFactory1> factory{};
        ComPtr<IDXGIAdapter1> adapter{};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))))
            return {};
        for (UINT index{};; ++index)
        {
            if (FAILED(factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf())))
                return {};
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || (target && encodeLuid(desc.AdapterLuid) != *target))
                continue;
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                break;
            if (target)
            {
                status = Status::Error(ErrorCode::OpenFailed, "Software D3D11 adapter cannot decode video");
                return {};
            }
        }
        constexpr UINT kDeviceFlags{D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT};
        ComPtr<ID3D11Device> device{};
        ComPtr<ID3D11DeviceContext> immediate{};
        if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, kDeviceFlags, nullptr, 0,
                                     D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, immediate.GetAddressOf())))
        {
            status = Status::Error(ErrorCode::OpenFailed, "D3D11 device unavailable");
            return {};
        }
        ComPtr<ID3D10Multithread> multithread{};
        if (FAILED(device.As(&multithread)))
        {
            status = Status::Error(ErrorCode::OpenFailed, "Multithreaded D3D11 device unavailable");
            return {};
        }
        multithread->SetMultithreadProtected(TRUE);
        m_hostDevice = device.Detach();
        m_hostContext = immediate.Detach();
        m_deviceLuid = adapterLuid(m_hostDevice).value_or(0U);
        m_cachedTarget = target;
    }
    AVBufferRefPtr buffer{av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)};
    if (!buffer)
    {
        status = Status::Error(ErrorCode::InternalError, "D3D11VA device allocation failed");
        return {};
    }
    AVHWDeviceContext* hw{reinterpret_cast<AVHWDeviceContext*>(buffer->data)};
    AVD3D11VADeviceContext* d3d{static_cast<AVD3D11VADeviceContext*>(hw->hwctx)};
    d3d->device = static_cast<ID3D11Device*>(m_hostDevice);
    d3d->device->AddRef();
    d3d->device_context = static_cast<ID3D11DeviceContext*>(m_hostContext);
    d3d->device_context->AddRef();
    d3d->lock = &lockDeviceCallback;
    d3d->unlock = &unlockDeviceCallback;
    d3d->lock_ctx = this;
    const int result{av_hwdevice_ctx_init(buffer.get())};
    if (result < 0)
    {
        status = ffError(ErrorCode::OpenFailed, result);
        return {};
    }
    m_standaloneDevice.reset(av_buffer_ref(buffer.get()));
    status = Status::Ok();
    return buffer;
#else
    (void)target;
    status = Status::Error(ErrorCode::OpenFailed, "D3D11VA is unavailable on this platform");
    return {};
#endif
}
} // namespace mymedia::engine
