#ifndef MYMEDIA_ENGINE_D3D11_SHARED_FRAME_RING_H
#define MYMEDIA_ENGINE_D3D11_SHARED_FRAME_RING_H

#include "hw_device_context.h"

namespace mymedia::engine
{
// Producer methods are serialized by DeviceLock. Consumers only retain the
// immutable descriptor and individual leases, never FFmpeg decoder surfaces.
class D3D11SharedFrameRing
{
public:
    D3D11SharedFrameRing();
    ~D3D11SharedFrameRing();
    // Epoch fence may run concurrently with publication, without driver work.
    void invalidate() noexcept;
    void reset() noexcept;
    bool publish(const HwDeviceContextPtr& owner, const AVFrame& source, bool enableP010,
                 GpuVideoFrame& out, HwDecodeTelemetry& telemetry);
    void sample(HwDecodeTelemetry& telemetry) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_D3D11_SHARED_FRAME_RING_H
