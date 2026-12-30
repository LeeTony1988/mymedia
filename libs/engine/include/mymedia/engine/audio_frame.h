#ifndef MYMEDIA_ENGINE_AUDIO_FRAME_H
#define MYMEDIA_ENGINE_AUDIO_FRAME_H

#include <mymedia/engine/media_types.h>
#include <cstdint>
#include <vector>

namespace mymedia::engine
{
struct AudioFrame
{
    AudioSpec spec{};
    int sampleCount{0};
    double ptsSec{kInvalidPts};
    StreamEpoch epoch{kInitialEpoch};
    std::vector<uint8_t> pcmData{};
    double playbackRate{kDefaultPlaybackRate};

    bool valid() const
    {
        return sampleCount > 0 && spec.channels > 0 && spec.sampleRate > 0 && spec.bytesPerSample() > 0 && pcmData.size() == static_cast<std::size_t>(sampleCount) * spec.channels * spec.bytesPerSample();
    }
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_AUDIO_FRAME_H
