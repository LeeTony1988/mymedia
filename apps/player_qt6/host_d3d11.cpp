#include "host_d3d11.h"
#include <QQuickWindow>
#include <QQuickGraphicsDevice>

#if defined(Q_OS_WIN)
#include "d3d11_adapter.h"
#include <d3d10.h>
#include <iterator>
#endif

struct HostD3D11Device::Impl
{
#if defined(Q_OS_WIN)
    Microsoft::WRL::ComPtr<ID3D11Device> m_device{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context{};
#endif
    QString m_adapterName{};
    uint64_t m_adapterLuid{};
};

HostD3D11Device::HostD3D11Device() : m_impl{std::make_unique<Impl>()}
{
}

HostD3D11Device::~HostD3D11Device() = default;

bool HostD3D11Device::initialize()
{
#if defined(Q_OS_WIN)
    shutdown();
    constexpr D3D_FEATURE_LEVEL kLevels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    DXGI_ADAPTER_DESC desc{};
    constexpr UINT kDeviceFlags{D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT};
    if (D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, kDeviceFlags,
                         kLevels, std::size(kLevels), D3D11_SDK_VERSION, m_impl->m_device.GetAddressOf(),
                         nullptr, m_impl->m_context.GetAddressOf()) != S_OK
        || D3D11Adapter::describe(m_impl->m_device.Get(), desc, m_impl->m_adapterLuid) != S_OK)
    {
        shutdown();
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D10Multithread> multithread{};
    if (m_impl->m_device.As(&multithread) != S_OK)
    {
        shutdown();
        return false;
    }
    multithread->SetMultithreadProtected(TRUE);
    m_impl->m_adapterName = QString::fromWCharArray(desc.Description);
    return true;
#else
    return false;
#endif
}

void HostD3D11Device::shutdown() noexcept
{
    *m_impl = {};
}

bool HostD3D11Device::isValid() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->m_device && m_impl->m_context;
#else
    return false;
#endif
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
    if (!window || !isValid() || QQuickWindow::graphicsApi() != QSGRendererInterface::Direct3D11)
        return false;
    window->setGraphicsDevice(QQuickGraphicsDevice::fromDeviceAndContext(m_impl->m_device.Get(), m_impl->m_context.Get()));
    return true;
#else
    (void)window;
    return false;
#endif
}
