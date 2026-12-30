#ifndef MYMEDIA_PLAYER_QT6_HOST_D3D11_H
#define MYMEDIA_PLAYER_QT6_HOST_D3D11_H

#include <QString>
#include <memory>
#include <cstdint>

class QQuickWindow;

class HostD3D11Device
{
public:
    HostD3D11Device();
    ~HostD3D11Device();
    HostD3D11Device(const HostD3D11Device&) = delete;
    HostD3D11Device& operator=(const HostD3D11Device&) = delete;

    bool initialize();
    void shutdown() noexcept;
    bool rebuild();
    bool isValid() const noexcept;
    std::int32_t deviceRemovedReason() const noexcept;
    void dumpDebugMessages(const char* point) const noexcept;
    std::uint64_t generation() const noexcept;
    uint64_t adapterLuid() const noexcept;
    void* nativeDevice() const noexcept;
    void* nativeContext() const noexcept;
    QString adapterName() const;
    bool configureWindow(QQuickWindow* window);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

#endif // MYMEDIA_PLAYER_QT6_HOST_D3D11_H
