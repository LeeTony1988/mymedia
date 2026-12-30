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
    void setRate(double rate);
    double rate() const;
    double getTimeSec() const;
    double getTimeSec(double steadyNowSec) const;
    StreamEpoch epoch() const;
    bool isPaused() const;
    bool isValid() const;
    void reset();

private:
    using Clock = std::chrono::steady_clock;
    static double steadyNowSecInternal();
    double internalNowSecLocked(double steadyNowSec) const;
    double currentInternalNowSecLocked() const;
    double runningTimeSecLocked(double nowSec) const;
    void resetExternalBaselineLocked();

    mutable std::mutex m_mutex{};
    StreamEpoch m_epoch{kInitialEpoch};
    double m_rate{kDefaultPlaybackRate};
    double m_pts{kInvalidPts};
    double m_pausedPts{kInvalidPts};
    double m_anchorSec{0.0};
    mutable bool m_externalAnchored{false};
    mutable double m_externalOffsetSec{0.0};
    mutable double m_lastExternalInternalSec{0.0};
    mutable double m_lastExternalRealSec{0.0};
    bool m_paused{false};
};

struct SyncClockSet
{
    MediaClock m_audioClock{};
    MediaClock m_externalClock{};

    void resetForEpoch(StreamEpoch epoch, double externalPtsSec = kInvalidPts, bool paused = false);
    void setPaused(bool paused);
    void setRate(double rate);
    double rate() const;
    double masterTimeSec() const;
    double masterTimeSec(double steadyNowSec) const;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_CLOCK_H
