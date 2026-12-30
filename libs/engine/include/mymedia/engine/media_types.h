#ifndef MYMEDIA_ENGINE_MEDIA_TYPES_H
#define MYMEDIA_ENGINE_MEDIA_TYPES_H

#include <mymedia/base/status.h>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace mymedia::engine
{
using StreamEpoch = uint64_t;
inline constexpr StreamEpoch kInvalidEpoch{0};
inline constexpr StreamEpoch kInitialEpoch{1};

inline constexpr double kInvalidPts{std::numeric_limits<double>::quiet_NaN()};
inline constexpr int kInvalidStreamIndex{-1};
inline constexpr int kDefaultAudioSampleRate{48000};
inline constexpr int kDefaultAudioChannels{2};
inline constexpr int kS16BytesPerSample{2};
// §5.4.1: a frame front lagging beyond this threshold is skipped when newer
// frames are available, while the last remaining frame is still presented.
inline constexpr double kVideoDropLateThresholdSec{0.25};

inline constexpr double kDefaultPlaybackRate{1.0};
inline constexpr double kMinPlaybackRate{0.1};
inline constexpr double kMaxPlaybackRate{16.0};
inline constexpr double kPlaybackRateEpsilon{1e-4};

inline bool isValidPlaybackRate(double rate) noexcept
{
    return std::isfinite(rate) && rate >= kMinPlaybackRate && rate <= kMaxPlaybackRate;
}

inline bool isNormalPlaybackRate(double rate) noexcept
{
    return std::abs(rate - kDefaultPlaybackRate) <= kPlaybackRateEpsilon;
}

inline bool isValidPts(double pts)
{
    return std::isfinite(pts);
}

enum class MediaType
{
    Unknown,
    Video,
    Audio
};

enum class DecodePriority
{
    High,
    Normal,
    Low
};

enum class DecodeTier
{
    Full,
    DropNonRef,
    KeyFrameOnly,
    Suspended
};

enum class DecodeTierPolicy
{
    Auto,
    LockFull,
    LockNonRef,
    LockKeyFrameOnly,
    LockSuspended
};

enum class AudioActivationState
{
    Dormant,
    WarmingUp,
    Active,
    Draining
};

enum class FramePollResult
{
    NoChange,
    FrameReady,
    EndOfStream
};

enum class PlayerState
{
    Idle,
    Opened,
    Playing,
    Paused,
    EndOfFile,
    Stopped,
    Error
};

enum class SeekMode
{
    Accurate,
    KeyFrame
};

enum class PlayerEventType
{
    StateChanged,
    Error,
    SeekCompleted
};

struct PlayerEvent
{
    PlayerEventType type{PlayerEventType::StateChanged};
    PlayerState state{PlayerState::Idle};
    StreamEpoch epoch{kInvalidEpoch};
    double positionSec{kInvalidPts};
    base::Status error{};
};

enum class PixelFormat
{
    Unknown,
    Yuv420p,
    Nv12,
    Rgb24,
    Bgra32,
    Other
};

enum class SampleFormat
{
    Unknown,
    S16
};

struct AudioSpec
{
    int sampleRate{kDefaultAudioSampleRate};
    int channels{kDefaultAudioChannels};
    SampleFormat format{SampleFormat::S16};

    int bytesPerSample() const
    {
        return format == SampleFormat::S16 ? kS16BytesPerSample : 0;
    }

    int bytesPerSec() const
    {
        return sampleRate * channels * bytesPerSample();
    }
};

struct VideoStreamInfo
{
    int streamIndex{kInvalidStreamIndex};
    int width{0};
    int height{0};
    double fps{0};
    std::string codec{}; // 编码器名
    std::vector<uint8_t> extradata{};
};

struct AudioStreamInfo
{
    int streamIndex{kInvalidStreamIndex};
    int sampleRate{0};
    int channels{0};
    std::string codec{}; // 编码器名
    std::vector<uint8_t> extradata{};
};

struct MediaInfo
{
    VideoStreamInfo video{};
    AudioStreamInfo audio{};
    double durationSec{0};
    double startSec{0};

    // Container timing and nominal frame rate can vary without changing the decoder setup.
    bool sameStreamConfiguration(const MediaInfo& other) const noexcept
    {
        return video.streamIndex == other.video.streamIndex && video.codec == other.video.codec
            && video.width == other.video.width && video.height == other.video.height
            && video.extradata == other.video.extradata && audio.streamIndex == other.audio.streamIndex
            && audio.codec == other.audio.codec && audio.sampleRate == other.audio.sampleRate
            && audio.channels == other.audio.channels && audio.extradata == other.audio.extradata;
    }

    bool hasVideo() const
    {
        return video.streamIndex >= 0;
    }

    bool hasAudio() const
    {
        return audio.streamIndex >= 0;
    }
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_TYPES_H
