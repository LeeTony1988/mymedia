#ifndef MYMEDIA_PLAYER_QT6_SHARED_FRAME_CONSUMER_H
#define MYMEDIA_PLAYER_QT6_SHARED_FRAME_CONSUMER_H

#include <mymedia/engine/gpu_interop.h>
#include <rhi/qrhi.h>
#include <array>
#if defined(Q_OS_WIN)
#include <d3d11_1.h>
#include <wrl/client.h>
#endif

// The only GPU resource retained by a paused delegate. No shared handle or lease.
class PrivateVideoTexture
{
public:
    int32_t create(QRhi* rhi, const mymedia::engine::GpuVideoFrame& frame);
    bool compatible(QRhi* rhi) const;
    bool importPlane(QRhiTexture* plane) const;
    QSize size() const { return m_size; }
    mymedia::engine::SharedPixelFormat format() const { return m_format; }

private:
    friend class SharedFrameConsumer;
    QSize m_size{};
    mymedia::engine::SharedPixelFormat m_format{};
#if defined(Q_OS_WIN)
    Microsoft::WRL::ComPtr<ID3D11Device> m_device{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture{};
#endif
};

class SharedFrameConsumer
{
public:
    static constexpr int32_t kSuccess{};
#if defined(Q_OS_WIN)
    static constexpr int32_t kFailure{E_FAIL};
#else
    static constexpr int32_t kFailure{-1};
#endif
    int32_t open(QRhi* rhi, const mymedia::engine::GpuVideoFrame& frame);
    int32_t copy(uint32_t index, const PrivateVideoTexture& target);
    void discardInactive();
    void reset();

private:
#if defined(Q_OS_WIN)
    struct Slot
    {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture{};
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> m_mutex{};
    };
    std::shared_ptr<const mymedia::engine::SharedFrameRingHandle> m_ring{};
    uint64_t m_generation{};
    ID3D11Device* m_device{};
    ID3D11DeviceContext* m_context{};
    Microsoft::WRL::ComPtr<ID3D11Device1> m_device1{};
    std::array<Slot, mymedia::engine::kSharedSlotCount> m_slots{};
#endif
};

#endif
