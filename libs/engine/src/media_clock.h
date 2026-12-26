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
    void setPts(double ptsSec);
    double getTimeSec() const;
    bool isValid() const;
    void reset();

private:
    using Clock = std::chrono::steady_clock;
    mutable std::mutex m_mutex{};
    double m_pts{kInvalidPts};
    Clock::time_point m_anchor{};
};

struct SyncClockSet
{
    MediaClock m_audioClock{};
    MediaClock m_externalClock{};
    double masterTimeSec() const;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_CLOCK_H
