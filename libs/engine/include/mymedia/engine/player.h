#ifndef MYMEDIA_ENGINE_PLAYER_H
#define MYMEDIA_ENGINE_PLAYER_H

#include <mymedia/base/status.h>
#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/interfaces.h>
#include <cstdint>
#include <memory>
#include <string>

namespace mymedia::engine
{
class EngineRuntime;

struct PlayerStats
{
    uint64_t decodedVideoFrames{0};
    uint64_t presentedVideoFrames{0};
    uint64_t droppedVideoFrames{0};
    uint64_t decodedAudioFrames{0};
    double masterClockSec{kInvalidPts};
    StreamEpoch epoch{kInvalidEpoch};
    double playbackRate{kDefaultPlaybackRate};
};

class MYMEDIA_ENGINE_API Player
{
public:
    Player();
    explicit Player(std::shared_ptr<EngineRuntime> runtime);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;
    // Serialize control calls on the owner thread except for callback stop().
    // Outputs are borrowed until stop() returns. The observer is shared until
    // disconnection and stays alive through any in-flight callback. Calling
    // stop() from an observer or video sink detaches outputs before returning
    // and completes close asynchronously. Other callers wait for completion.
    base::Status open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput,
                      std::shared_ptr<IPlayerObserver> observer = {});
    base::Status start();
    base::Status pause();
    base::Status resume();
    base::Status setPlaybackRate(double rate);
    double playbackRate() const noexcept;
    base::Status seek(double targetSec, SeekMode mode = SeekMode::Accurate);
    void stop();

    // Queries are thread-safe during control calls, including open() and stop().
    PlayerState state() const;
    bool isFinished() const;
    MediaInfo mediaInfo() const;
    PlayerStats stats() const;
    base::Status status() const;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYER_H
