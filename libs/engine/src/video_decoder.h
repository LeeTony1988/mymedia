#ifndef MYMEDIA_ENGINE_VIDEO_DECODER_H
#define MYMEDIA_ENGINE_VIDEO_DECODER_H

#include <mymedia/engine/video_frame.h>
#include "codec.h"
#include "hw_device_context.h"
#include <optional>

namespace mymedia::engine
{
class SharedOutputPool;

class VideoDecoder
{
public:
    VideoDecoder() = default;

    ~VideoDecoder() { close(); }

    // The session owns the budget reservation independently of the codec lifetime.
    base::Status open(CodecInput input, double fps = 0.0, int threadCount = 0,
                      HwDeviceContextPtr hwDevice = {}, HwDecodePreference preference = HwDecodePreference::Disabled,
                      GpuInteropMode interop = GpuInteropMode::ZeroCopyD3D11, std::optional<uint64_t> adapterLuid = {},
                      bool enableZeroCopyP010 = true);
    base::Status recoverRemovedDevice(CodecInput input, int threadCount);
    base::Status reopenSoftware(CodecInput input, int threadCount);
    int threadCount() const noexcept;
    void setDecodeTier(DecodeTier tier);
    // Drain receiveFrame() after each packet. A null packet starts end-of-stream draining.
    base::Status sendPacket(const AVPacket* packet);
    base::Status decodePacket(const AVPacket* packet, VideoFrame& out);
    // Success with an empty frame means more input is needed. EndOfFile denotes a fully drained decoder.
    // ResourceExhausted consumes one picture but requires another receive before sending.
    base::Status receiveFrame(VideoFrame& out);
    void flush();
    void close();
    bool hardwareActive() const noexcept;
    HwDecodeTelemetry telemetry() const;

private:
    static AVPixelFormat getHardwareFormat(AVCodecContext* context, const AVPixelFormat* formats);
    Status configureHardwareFrames(AVCodecContext* context);
    Status receiveNative(VideoFrame& out);
    Status publishNativeFrame(AVFramePtr frame, double pts, double duration, VideoFrame& out);
    Status requestSoftwareFallback(bool deviceRemoved);
    Codec m_codec{};
    HwDeviceContextPtr m_hwDevice{};
    AVBufferRefPtr m_hwFrames{};
    std::shared_ptr<SharedOutputPool> m_outputs{};
    GpuInteropMode m_interop{GpuInteropMode::ZeroCopyD3D11};
    bool m_enableZeroCopyP010{true};
    HwDecodeTelemetry m_telemetry{};
    double m_frameDuration{0};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_DECODER_H
