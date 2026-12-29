#ifndef MYMEDIA_ENGINE_AUDIO_DECODER_H
#define MYMEDIA_ENGINE_AUDIO_DECODER_H

#include <mymedia/engine/audio_frame.h>
#include "codec.h"
#include "ffmpeg_utils.h"

namespace mymedia::engine
{
class AudioDecoder
{
public:
    ~AudioDecoder();
    base::Status open(CodecInput input, const AudioSpec& targetSpec = {}, int threadCount = 0);
    // Drain receiveFrame() after each packet. A null packet starts end-of-stream draining.
    base::Status sendPacket(const AVPacket* packet);
    // Success with an empty frame means more input is needed. EndOfFile denotes a fully drained decoder.
    base::Status receiveFrame(AudioFrame& out);
    void setFallbackPts(double pts) noexcept;
    void flush();
    void close();

private:
    void resetConversionState();
    base::Status setup(const AVFrame& frame);
    base::Status resample(const AVFrame* frame, AudioFrame& out);

    Codec m_codec{};
    AudioSpec m_target{};
    SwrContextPtr m_swr{};
    AVChannelLayout m_layout{};
    int m_sampleRate{0};
    int m_format{AV_SAMPLE_FMT_NONE};
    double m_nextPts{kInvalidPts};
    bool m_draining{false};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_AUDIO_DECODER_H
