#ifndef MYMEDIA_ENGINE_MEDIA_CLOCK_H
#define MYMEDIA_ENGINE_MEDIA_CLOCK_H

#include <mymedia/engine/media_types.h>
#include <chrono>
#include <mutex>

namespace mymedia::engine
{
class MediaClock
{
public:
    void resetForEpoch(StreamEpoch epoch, double initialPtsSec = kInvalidPts, bool paused = false);
    void setPts(double ptsSec, StreamEpoch epoch = kInitialEpoch);
    void setPaused(bool paused);
    double getTimeSec() const;
    StreamEpoch epoch() const;
    bool isPaused() const;
    bool isValid() const;
    void reset();

private:
    using Clock = std::chrono::steady_clock;
    double runningTimeSecLocked() const;

    mutable std::mutex m_mutex{};
    StreamEpoch m_epoch{kInitialEpoch};
    double m_pts{kInvalidPts};
    double m_pausedPts{kInvalidPts};
    Clock::time_point m_anchor{};
    bool m_paused{false};
};

struct SyncClockSet
{
    MediaClock m_audioClock{};
    MediaClock m_externalClock{};

    void resetForEpoch(StreamEpoch epoch, double externalPtsSec = kInvalidPts, bool paused = false);
    void setPaused(bool paused);
    double masterTimeSec() const;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_CLOCK_H
