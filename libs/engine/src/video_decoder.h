#ifndef MYMEDIA_ENGINE_VIDEO_DECODER_H
#define MYMEDIA_ENGINE_VIDEO_DECODER_H

#include <mymedia/engine/video_frame.h>
#include "hw_device_context.h"
#include "codec.h"

namespace mymedia::engine
{
class VideoDecoder
{
public:
    // The session owns the budget reservation independently of the codec lifetime.
    base::Status open(const AVStream* stream, double fps = 0.0, int threadCount = 0,
                      HwDeviceContextPtr hwDevice = {}, HwDecodePreference preference = HwDecodePreference::Disabled,
                      GpuInteropMode interop = GpuInteropMode::AutoZeroCopy, void* hostDevice = nullptr,
                      void* hostContext = nullptr);
    void setDecodeTier(DecodeTier tier);
    // Drain receiveFrame() after each packet. A null packet starts end-of-stream draining.
    base::Status sendPacket(const AVPacket* packet);
    // Success with an empty frame means more input is needed. EndOfFile denotes a fully drained decoder.
    base::Status receiveFrame(VideoFrame& out);
    void flush();
    void close();
    bool hardwareActive() const noexcept;
    HwDecodeTelemetry telemetry() const;

private:
    static AVPixelFormat getHardwareFormat(AVCodecContext* context, const AVPixelFormat* formats);
    Status configureHardwareFrames(AVCodecContext* context);
    Codec m_codec{};
    HwDeviceContextPtr m_hwDevice{};
    AVBufferRefPtr m_hwFrames{};
    GpuInteropMode m_interop{GpuInteropMode::AutoZeroCopy};
    HwDecodeTelemetry m_telemetry{};
    double m_frameDuration{0};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_VIDEO_DECODER_H
