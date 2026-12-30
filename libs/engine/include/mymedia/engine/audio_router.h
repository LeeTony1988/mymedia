#ifndef MYMEDIA_ENGINE_AUDIO_ROUTER_H
#define MYMEDIA_ENGINE_AUDIO_ROUTER_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/interfaces.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
using AudioTrackId = uint32_t;
inline constexpr AudioTrackId kInvalidAudioTrackId{0};
inline constexpr std::size_t kMaxAudioRouterTracks{16};
inline constexpr std::size_t kMaxPcmChunkFrames{2048};

enum class AudioMixMode
{
    FocusOnly,
    MixAll
};

struct AudioPcmChunk
{
    std::array<int16_t, kMaxPcmChunkFrames * kDefaultAudioChannels> samples{};
    std::size_t frameCount{0};
    double startMediaPtsSec{kInvalidPts};
    double endMediaPtsSec{kInvalidPts};
    StreamEpoch streamEpoch{kInvalidEpoch};
    bool fadeIn{false};
    uint64_t audioGeneration{0};
};

struct AudioRouterStats
{
    std::size_t activeTrackCount{0};
    std::size_t audibleTrackCount{0};
    uint64_t callbackCount{0};
    uint64_t underrunCount{0};
    double callbackDurationP50Us{0.0};
    double callbackDurationP95Us{0.0};
    double callbackDurationP99Us{0.0};
    double callbackDurationMaxUs{0.0};
    double outputLatencySec{0.0};
};

struct AudioClockSnapshot
{
    double ptsSec{kInvalidPts};
    StreamEpoch streamEpoch{kInvalidEpoch};
    bool valid{false};
    uint64_t sequence{0};
};

class MYMEDIA_ENGINE_API AudioRouter
{
public:
    AudioRouter();
    ~AudioRouter();
    AudioRouter(const AudioRouter&) = delete;
    AudioRouter& operator=(const AudioRouter&) = delete;

    base::Status attachDevice(IAudioDevice* device);
    void detachDevice() noexcept;
    base::Status start();
    void stop() noexcept;
    AudioTrackId registerTrack(IAudioOutput::ClockUpdateCallback onClockUpdate = {});
    AudioTrackId registerTrack(IAudioOutput::ClockUpdateCallback onClockUpdate, bool initiallyPaused);
    void unregisterTrack(AudioTrackId id) noexcept;
    // Stop mixing immediately. The next registration can reuse an idle slot.
    void retireTrackAsync(AudioTrackId id) noexcept;
    bool tryPushChunk(AudioTrackId id, const AudioPcmChunk& chunk) noexcept;
    void advanceMinStreamEpoch(AudioTrackId id, StreamEpoch minEpoch) noexcept;
    void advanceMinAudioGeneration(AudioTrackId id, uint64_t minGeneration) noexcept;
    void setTrackPaused(AudioTrackId id, bool paused) noexcept;
    void setTrackGain(AudioTrackId id, float gain) noexcept;
    void setTrackMuted(AudioTrackId id, bool muted) noexcept;
    void setTrackSolo(AudioTrackId id, bool solo) noexcept;
    void setFocusTrack(AudioTrackId id) noexcept;
    void setMixMode(AudioMixMode mode) noexcept;
    void markTrackEof(AudioTrackId id, StreamEpoch epoch) noexcept;
    bool isTrackEofDrained(AudioTrackId id, StreamEpoch epoch) const noexcept;
    AudioClockSnapshot readTrackClockSnapshot(AudioTrackId id) const noexcept;
    uint64_t consumptionSequence(AudioTrackId id) const noexcept;
    std::size_t queuedChunks(AudioTrackId id) const noexcept;
    AudioRouterStats stats() const;
    void renderBlockForTest(int16_t* outputInterleavedS16, std::size_t frameCount,
                            double outputLatencySec) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_AUDIO_ROUTER_H
