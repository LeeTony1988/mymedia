#include "host_d3d11.h"
#include <QQuickWindow>
#include <QQuickGraphicsDevice>

#if defined(Q_OS_WIN)
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi.h>
#endif

struct HostD3D11Device::Impl
{
#if defined(Q_OS_WIN)
    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
#endif
    QString adapterName{};
};

HostD3D11Device::HostD3D11Device()
    : m_impl{std::make_unique<Impl>()}
{
}

HostD3D11Device::~HostD3D11Device()
{
    shutdown();
}

bool HostD3D11Device::initialize()
{
#if defined(Q_OS_WIN)
    shutdown();
    constexpr D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL selected{};
    const HRESULT result{D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                            D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                            levels, 2, D3D11_SDK_VERSION, &m_impl->device, &selected,
                                            &m_impl->context)};
    if (FAILED(result))
        return false;
    ID3D10Multithread* multithread{};
    if (SUCCEEDED(m_impl->device->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&multithread))))
    {
        multithread->SetMultithreadProtected(TRUE);
        multithread->Release();
    }
    IDXGIDevice* dxgiDevice{};
    if (SUCCEEDED(m_impl->device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))))
    {
        IDXGIAdapter* adapter{};
        if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter)))
        {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc)))
                m_impl->adapterName = QString::fromWCharArray(desc.Description);
            adapter->Release();
        }
        dxgiDevice->Release();
    }
    return true;
#else
    return false;
#endif
}

void HostD3D11Device::shutdown() noexcept
{
#if defined(Q_OS_WIN)
    if (m_impl->context)
        m_impl->context->Release();
    if (m_impl->device)
        m_impl->device->Release();
    m_impl->context = nullptr;
    m_impl->device = nullptr;
#endif
    m_impl->adapterName.clear();
}

bool HostD3D11Device::isValid() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->device != nullptr && m_impl->context != nullptr;
#else
    return false;
#endif
}

void* HostD3D11Device::device() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->device;
#else
    return nullptr;
#endif
}

void* HostD3D11Device::context() const noexcept
{
#if defined(Q_OS_WIN)
    return m_impl->context;
#else
    return nullptr;
#endif
}

QString HostD3D11Device::adapterName() const
{
    return m_impl->adapterName;
}

bool HostD3D11Device::configureWindow(QQuickWindow* window)
{
#if defined(Q_OS_WIN)
    if (!window || !isValid())
        return false;
    window->setGraphicsDevice(QQuickGraphicsDevice::fromDeviceAndContext(m_impl->device, m_impl->context));
    return true;
#else
    (void)window;
    return false;
#endif
}
