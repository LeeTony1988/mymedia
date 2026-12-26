#ifndef MYMEDIA_ENGINE_PLAYER_H
#define MYMEDIA_ENGINE_PLAYER_H

#include <mymedia/base/status.h>
#include <mymedia/engine/interfaces.h>
#include <mymedia/engine/engine_exports.h>
#include <memory>

namespace mymedia::engine
{
struct PlayerStats
{
    uint64_t decodedVideoFrames{0};
    uint64_t presentedVideoFrames{0};
    uint64_t droppedVideoFrames{0};
    uint64_t decodedAudioFrames{0};
    double masterClockSec{kInvalidPts};
};

class MYMEDIA_ENGINE_API Player
{
public:
    Player();
    ~Player();
    // Outputs are borrowed and must remain alive until stop() returns.
    // Serialize open, start and stop on the owning thread.
    base::Status open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput);
    base::Status start();
    void stop();
    bool isFinished() const;
    const MediaInfo& mediaInfo() const;
    PlayerStats stats() const;
    base::Status status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYER_H
