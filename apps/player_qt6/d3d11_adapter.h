#ifndef MYMEDIA_PLAYER_QT6_D3D11_ADAPTER_H
#define MYMEDIA_PLAYER_QT6_D3D11_ADAPTER_H

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>

namespace D3D11Adapter
{
inline HRESULT describe(ID3D11Device* device, DXGI_ADAPTER_DESC& desc, uint64_t& luid) noexcept
{
    if (!device)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi{};
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter{};
    HRESULT result{device->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()))};
    if (result == S_OK)
        result = dxgi->GetAdapter(adapter.GetAddressOf());
    if (result == S_OK)
        result = adapter->GetDesc(&desc);
    if (result == S_OK)
    {
        static_assert(sizeof(luid) == sizeof(desc.AdapterLuid));
        std::memcpy(&luid, &desc.AdapterLuid, sizeof(luid));
    }
    return result;
}
} // namespace D3D11Adapter
#endif
