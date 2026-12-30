#include "host_d3d11.h"
#include <QQuickWindow>
#include <QQuickGraphicsConfiguration>
#include <mymedia/engine/d3d11_diagnostics.h>
#include <QByteArray>
#include <cstdio>

#if defined(Q_OS_WIN)
#include "d3d11_adapter.h"
#include <d3d10.h>
#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <iterator>
#endif

namespace
{
#if defined(Q_OS_WIN)
constexpr UINT kBaseDeviceFlags{D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT};
constexpr char kDebugEnvironmentVariable[]{"MYMEDIA_D3D11_DEBUG"};

bool d3d11DebugRequested() noexcept
{
    return qgetenv(kDebugEnvironmentVariable) == QByteArrayLiteral("1");
}
#endif
} // namespace

struct HostD3D11Device::Impl
{
#if defined(Q_OS_WIN)
    Microsoft::WRL::ComPtr<ID3D11Device> m_device{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context{};
    Microsoft::WRL::ComPtr<ID3D11InfoQueue> m_infoQueue{};
    bool m_debugLayerEnabled{};
#endif
    QString m_adapterName{};
    uint64_t m_adapterLuid{};
    std::uint64_t m_generation{};
};

HostD3D11Device::HostD3D11Device() : m_impl{std::make_unique<Impl>()}
{
}

HostD3D11Device::~HostD3D11Device() = default;

bool HostD3D11Device::initialize()
{
    return isValid() || rebuild();
}

bool HostD3D11Device::rebuild()
{
#if defined(Q_OS_WIN)
    shutdown();
    constexpr D3D_FEATURE_LEVEL kLevels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    DXGI_ADAPTER_DESC desc{};
    const bool debugRequested{d3d11DebugRequested()};
    UINT deviceFlags{kBaseDeviceFlags};
    HRESULT createResult{E_FAIL};
    if (debugRequested)
    {
        deviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
        createResult = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags,
            kLevels, std::size(kLevels), D3D11_SDK_VERSION, m_impl->m_device.GetAddressOf(),
            nullptr, m_impl->m_context.GetAddressOf());
        if (FAILED(createResult))
        {
            std::fprintf(stderr, "[D3D11_DEBUG] debug layer creation failed hr=0x%08lx; retrying without D3D11_CREATE_DEVICE_DEBUG\n",
                static_cast<unsigned long>(createResult));
            m_impl->m_device.Reset();
            m_impl->m_context.Reset();
            deviceFlags = kBaseDeviceFlags;
            createResult = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags,
                kLevels, std::size(kLevels), D3D11_SDK_VERSION, m_impl->m_device.GetAddressOf(),
                nullptr, m_impl->m_context.GetAddressOf());
        }
    }
    else
    {
        createResult = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags,
            kLevels, std::size(kLevels), D3D11_SDK_VERSION, m_impl->m_device.GetAddressOf(),
            nullptr, m_impl->m_context.GetAddressOf());
    }
    if (FAILED(createResult)
        || D3D11Adapter::describe(m_impl->m_device.Get(), desc, m_impl->m_adapterLuid) != S_OK)
    {
        shutdown();
        return false;
    }
    m_impl->m_debugLayerEnabled = false;
    if (debugRequested)
    {
        const HRESULT queueResult{m_impl->m_device.As(&m_impl->m_infoQueue)};
        if (SUCCEEDED(queueResult))
        {
            m_impl->m_debugLayerEnabled = true;
            std::fprintf(stderr, "[D3D11_DEBUG] enabled=1 info_queue=available module=d3d11_3SDKLayers.dll\n");
            dumpDebugMessages("device-created");
        }
        else
        {
            std::fprintf(stderr, "[D3D11_DEBUG] debug device created but ID3D11InfoQueue unavailable hr=0x%08lx\n",
                static_cast<unsigned long>(queueResult));
        }
    }
    Microsoft::WRL::ComPtr<ID3D10Multithread> multithread{};
    if (m_impl->m_device.As(&multithread) != S_OK)
    {
        shutdown();
        return false;
    }
    multithread->SetMultithreadProtected(TRUE);
    m_impl->m_adapterName = QString::fromWCharArray(desc.Description);
    ++m_impl->m_generation;
    return true;
#else
    return false;
#endif
}

void HostD3D11Device::shutdown() noexcept
{
#if defined(Q_OS_WIN)
    dumpDebugMessages("shutdown");
    m_impl->m_context.Reset();
    m_impl->m_device.Reset();
    m_impl->m_infoQueue.Reset();
    m_impl->m_debugLayerEnabled = false;
#endif
    m_impl->m_adapterName.clear();
    m_impl->m_adapterLuid = 0U;
}

bool HostD3D11Device::isValid() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->m_device && m_impl->m_context;
#else
    return false;
#endif
}

std::int32_t HostD3D11Device::deviceRemovedReason() const noexcept
{
#if defined(Q_OS_WIN)
    dumpDebugMessages("device-removed-check");
    return m_impl->m_device ? m_impl->m_device->GetDeviceRemovedReason() : S_OK;
#else
    return 0;
#endif
}

void HostD3D11Device::dumpDebugMessages(const char* point) const noexcept
{
#if defined(Q_OS_WIN)
    if (!m_impl->m_infoQueue || !m_impl->m_debugLayerEnabled)
        return;
    mymedia::engine::d3d11::dumpDiagnostics(m_impl->m_infoQueue.Get(), point);
#else
    (void)point;
#endif
}

std::uint64_t HostD3D11Device::generation() const noexcept
{
    return m_impl->m_generation;
}

uint64_t HostD3D11Device::adapterLuid() const noexcept
{
    return m_impl->m_adapterLuid;
}

void* HostD3D11Device::nativeDevice() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->m_device.Get();
#else
    return nullptr;
#endif
}

void* HostD3D11Device::nativeContext() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->m_context.Get();
#else
    return nullptr;
#endif
}

QString HostD3D11Device::adapterName() const
{
    return m_impl->m_adapterName;
}

bool HostD3D11Device::configureWindow(QQuickWindow* window)
{
#if defined(Q_OS_WIN)
    dumpDebugMessages("configure-window");
    if (!window || !isValid() || deviceRemovedReason() != S_OK
        || QQuickWindow::graphicsApi() != QSGRendererInterface::Direct3D11)
        return false;
    // Qt owns the render device and its immediate context. The host only probes the adapter.
    if (d3d11DebugRequested() && !window->isSceneGraphInitialized())
    {
        QQuickGraphicsConfiguration config{window->graphicsConfiguration()};
        config.setDebugLayer(true);
        window->setGraphicsConfiguration(config);
    }
    return true;
#else
    (void)window;
    return false;
#endif
}
