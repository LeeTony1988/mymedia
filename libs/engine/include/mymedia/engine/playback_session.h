#ifndef MYMEDIA_ENGINE_PLAYBACK_SESSION_H
#define MYMEDIA_ENGINE_PLAYBACK_SESSION_H

#include <mymedia/base/status.h>
#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/interfaces.h>
#include <mymedia/engine/media_source.h>
#include <mymedia/engine/media_types.h>
#include <mymedia/engine/video_frame.h>
#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/audio_router.h>
#include <cstdint>
#include <memory>
#include <string>

namespace mymedia::engine
{
struct EngineRuntimeStats;
struct EngineRuntimeInternal;
enum class MemoryPressureLevel;

struct PlaybackSessionStats
{
    uint64_t decodedVideoFrames{0};
    uint64_t presentedVideoFrames{0};
    uint64_t droppedVideoFrames{0};
    uint64_t decodedAudioFrames{0};
    uint64_t droppedStalePackets{0};
    uint64_t droppedOverflowPackets{0};
    StreamEpoch streamEpoch{kInvalidEpoch};
    DecodeTier decodeTier{DecodeTier::Full};
    AudioActivationState audioState{AudioActivationState::Dormant};
    bool hardwareDecode{false};
    bool visible{true};
    std::size_t queuedPacketItems{0};
    std::size_t queuedPacketBytes{0};
    int64_t queuedDurationUs{0};
    double masterClockSec{kInvalidPts};
    uint64_t cycleDecodedVideoFrames{};
    uint64_t cyclePresentedVideoFrames{};
    uint64_t cycleDroppedVideoFrames{};
    uint64_t cycleDecodedAudioFrames{};
    uint64_t clockCorrections{};
    double clockCorrectionSec{};
    double ringEmptyMs{};
    double clockLagMs{};
    double playbackRate{kDefaultPlaybackRate};
    uint64_t audioGeneration{};
};

struct PolledVideoFrame
{
    FramePollResult result{FramePollResult::NoChange};
    VideoFrame frame{};
    GpuVideoFrame gpuFrame{};
    uint64_t droppedInPoll{0};
    double masterClockSec{kInvalidPts};

    bool hasGpuFrame() const noexcept
    {
        return gpuFrame.valid();
    }
};

class MYMEDIA_ENGINE_API PlaybackSession : public std::enable_shared_from_this<PlaybackSession>
{
    class FactoryKey
    {
        friend class EngineRuntime;
        explicit FactoryKey() = default;
    };

public:
    PlaybackSession(FactoryKey, std::shared_ptr<EngineRuntimeInternal> runtime);
    ~PlaybackSession();
    PlaybackSession(const PlaybackSession&) = delete;
    PlaybackSession& operator=(const PlaybackSession&) = delete;

    base::Status open(const std::string& url, IAudioOutput* audioOutput = nullptr,
                      std::shared_ptr<IPlayerObserver> observer = {});
    base::Status openWithSource(std::shared_ptr<IMediaSource> source, IAudioOutput* audioOutput = nullptr,
                                std::shared_ptr<IPlayerObserver> observer = {});
    base::Status start();
    base::Status pause();
    base::Status resume();
    base::Status replay();
    base::Status setPlaybackRate(double rate);
    double playbackRate() const noexcept;
    base::Status seek(double targetSec, SeekMode mode = SeekMode::Accurate);
    // Reentrant and worker callbacks request asynchronous close. Keep borrowed
    // outputs alive until Stopped or a subsequent non-worker close returns.
    void close() noexcept;
    // Request close without waiting for in-flight callbacks or decoder teardown.
    void closeAsync() noexcept;
    void setVisible(bool visible) noexcept;
    void setPriority(DecodePriority priority) noexcept;
    void setDecodeTierPolicy(DecodeTierPolicy policy) noexcept;
    void setHwDecodePreference(HwDecodePreference preference) noexcept;
    void setAudioAudible(bool audible) noexcept;
    AudioTrackId audioTrackId() const noexcept;
    base::Status switchStreamProfile(StreamProfile profile);
    PolledVideoFrame pollDueFrame(double steadyNowSec);
    PlayerState state() const noexcept;
    bool isFinished() const noexcept;
    MediaInfo mediaInfo() const;
    PlaybackSessionStats stats() const;
    HwDecodeTelemetry hwDecodeTelemetry() const;
    base::Status status() const;

private:
    friend class SessionVideo;
    friend class SessionAudio;
    friend class Player;
    friend class EngineRuntime;
    void notifyDeviceLost() noexcept;
    friend struct EngineRuntimeInternal;
    void reclaimMemory(MemoryPressureLevel pressure);
    void closeImpl(bool detachPlayer, bool requestOnly = false) noexcept;
    void addRuntimeStats(EngineRuntimeStats& result) const;
    bool prepareOpen(uint64_t& observedCloseEpoch);
    base::Status openSource(std::shared_ptr<IMediaSource> source, const std::string* url,
                            IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer,
                            bool requireOutputs, bool hasVideoSink);
    base::Status openForPlayer(const std::string& url, bool hasVideoSink, IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer);
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYBACK_SESSION_H
