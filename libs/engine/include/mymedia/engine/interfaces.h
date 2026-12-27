#ifndef MYMEDIA_ENGINE_INTERFACES_H
#define MYMEDIA_ENGINE_INTERFACES_H

#include <mymedia/base/status.h>
#include <mymedia/engine/audio_frame.h>
#include <mymedia/engine/video_frame.h>
#include <functional>

namespace mymedia::engine
{
class IVideoSink
{
public:
    virtual ~IVideoSink() = default;
    virtual void onVideoFrame(VideoFrame frame) = 0;
};

class IAudioOutput
{
public:
    using ClockUpdateCallback = std::function<void(double audioPtsSec, StreamEpoch epoch)>;
    virtual ~IAudioOutput() = default;
    virtual base::Status open(const AudioSpec& spec, ClockUpdateCallback onClockUpdate) = 0;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual void close() = 0;
    virtual void setPaused(bool paused) = 0;
    virtual void setVolume(float volume) = 0;
    virtual void setMuted(bool muted) = 0;
    virtual void flush(StreamEpoch newEpoch) = 0;
    virtual bool pushFrame(AudioFrame frame) = 0;
    virtual void setEof(StreamEpoch epoch) = 0;
    virtual void abort() = 0;
};

class IPlayerObserver
{
public:
    virtual ~IPlayerObserver() = default;
    virtual void onEvent(const PlayerEvent& event) noexcept = 0;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_INTERFACES_H
