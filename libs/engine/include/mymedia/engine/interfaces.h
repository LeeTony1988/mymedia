#ifndef MYMEDIA_ENGINE_INTERFACES_H
#define MYMEDIA_ENGINE_INTERFACES_H

#include <mymedia/base/status.h>
#include <mymedia/engine/audio_frame.h>
#include <mymedia/engine/video_frame.h>
#include <functional>
#include <utility>
#include <cstddef>
#include <cstdint>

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
    using DrainCallback = std::function<void(StreamEpoch epoch)>;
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
    virtual bool tryPushFrame(AudioFrame frame)
    {
        return pushFrame(std::move(frame));
    }
    virtual void setEof(StreamEpoch epoch) = 0;
    virtual void markEof(StreamEpoch epoch)
    {
        setEof(epoch);
    }
    virtual bool isEofDrained(StreamEpoch epoch) const
    {
        (void)epoch;
        return true;
    }
    virtual void abort() = 0;
    // Legacy M2 outputs implement only blocking pushFrame/setEof and opt into
    // the compatibility dispatcher; native outputs override the non-blocking
    // methods and return false here.
    virtual bool requiresLegacyAudioDispatch() const noexcept
    {
        return true;
    }
    // Kept as a virtual binding point so implementations own the callback
    // storage and the base interface stays free of data members.
    virtual void setDrainCallback(DrainCallback callback)
    {
        (void)callback;
    }
};

class IAudioDevice
{
public:
    using AudioRenderCallback = void (*)(void* userData, int16_t* outputInterleavedS16,
                                          std::size_t frameCount, double outputLatencySec) noexcept;
    virtual ~IAudioDevice() = default;
    virtual base::Status open(const AudioSpec& spec, std::size_t periodFrames,
                              AudioRenderCallback callback, void* userData) = 0;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual void close() = 0;
    virtual double outputLatencySec() const noexcept = 0;
};

class IPlayerObserver
{
public:
    virtual ~IPlayerObserver() = default;
    virtual void onEvent(const PlayerEvent& event) noexcept = 0;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_INTERFACES_H
