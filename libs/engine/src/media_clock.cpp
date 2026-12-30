#include "media_clock.h"

namespace mymedia::engine
{
double MediaClock::steadyNowSecInternal()
{
    return std::chrono::duration<double>{Clock::now().time_since_epoch()}.count();
}

void MediaClock::resetExternalBaselineLocked()
{
    m_externalAnchored = false;
    m_externalOffsetSec = 0.0;
    m_lastExternalInternalSec = 0.0;
    m_lastExternalRealSec = 0.0;
}

double MediaClock::internalNowSecLocked(double steadyNowSec) const
{
    const double realNowSec{steadyNowSecInternal()};
    if (!m_externalAnchored)
    {
        m_externalOffsetSec = realNowSec - steadyNowSec;
        m_externalAnchored = true;
    }
    const double internalSec{steadyNowSec + m_externalOffsetSec};
    m_lastExternalInternalSec = internalSec;
    m_lastExternalRealSec = realNowSec;
    return internalSec;
}

double MediaClock::currentInternalNowSecLocked() const
{
    if (!m_externalAnchored)
        return steadyNowSecInternal();
    return m_lastExternalInternalSec + (steadyNowSecInternal() - m_lastExternalRealSec);
}

void MediaClock::resetForEpoch(StreamEpoch epoch, double initialPtsSec, bool paused)
{
    std::lock_guard lock{m_mutex};
    m_epoch = epoch;
    m_pts = initialPtsSec;
    m_pausedPts = initialPtsSec;
    m_anchorSec = steadyNowSecInternal();
    resetExternalBaselineLocked();
    m_paused = paused;
}

void MediaClock::setPts(double ptsSec, StreamEpoch epoch)
{
    std::lock_guard lock{m_mutex};
    if (epoch != m_epoch || m_paused)
        return;
    m_pts = ptsSec;
    m_anchorSec = currentInternalNowSecLocked();
}

void MediaClock::setPaused(bool paused)
{
    std::lock_guard lock{m_mutex};
    if (paused == m_paused)
        return;
    if (paused)
    {
        m_pausedPts = runningTimeSecLocked(currentInternalNowSecLocked());
    }
    else
    {
        m_pts = m_pausedPts;
        m_anchorSec = currentInternalNowSecLocked();
    }
    m_paused = paused;
}

void MediaClock::setRate(double rate)
{
    if (!isValidPlaybackRate(rate))
        return;
    std::lock_guard lock{m_mutex};
    if (std::abs(m_rate - rate) <= kPlaybackRateEpsilon)
        return;
    if (!m_paused && isValidPts(m_pts))
    {
        const double nowSec{currentInternalNowSecLocked()};
        m_pts = runningTimeSecLocked(nowSec);
        m_anchorSec = nowSec;
    }
    m_rate = rate;
}

double MediaClock::rate() const
{
    std::lock_guard lock{m_mutex};
    return m_rate;
}

double MediaClock::runningTimeSecLocked(double nowSec) const
{
    if (!isValidPts(m_pts))
        return kInvalidPts;
    return m_pts + (nowSec - m_anchorSec) * m_rate;
}

double MediaClock::getTimeSec() const
{
    std::lock_guard lock{m_mutex};
    return m_paused ? m_pausedPts : runningTimeSecLocked(currentInternalNowSecLocked());
}

double MediaClock::getTimeSec(double steadyNowSec) const
{
    std::lock_guard lock{m_mutex};
    if (!std::isfinite(steadyNowSec))
        return m_paused ? m_pausedPts : runningTimeSecLocked(currentInternalNowSecLocked());
    const double internalSec{internalNowSecLocked(steadyNowSec)};
    return m_paused ? m_pausedPts : runningTimeSecLocked(internalSec);
}

StreamEpoch MediaClock::epoch() const
{
    std::lock_guard lock{m_mutex};
    return m_epoch;
}

bool MediaClock::isPaused() const
{
    std::lock_guard lock{m_mutex};
    return m_paused;
}

bool MediaClock::isValid() const
{
    std::lock_guard lock{m_mutex};
    return m_paused ? isValidPts(m_pausedPts) : isValidPts(m_pts);
}

void MediaClock::reset()
{
    std::lock_guard lock{m_mutex};
    m_rate = kDefaultPlaybackRate;
    m_pts = kInvalidPts;
    m_pausedPts = kInvalidPts;
    m_anchorSec = 0.0;
    resetExternalBaselineLocked();
    m_paused = false;
}

void SyncClockSet::resetForEpoch(StreamEpoch epoch, double externalPtsSec, bool paused)
{
    m_audioClock.resetForEpoch(epoch, kInvalidPts, paused);
    m_externalClock.resetForEpoch(epoch, externalPtsSec, paused);
}

void SyncClockSet::setPaused(bool paused)
{
    m_audioClock.setPaused(paused);
    m_externalClock.setPaused(paused);
}

void SyncClockSet::setRate(double rate)
{
    m_audioClock.setRate(rate);
    m_externalClock.setRate(rate);
}

double SyncClockSet::rate() const
{
    return m_externalClock.rate();
}

double SyncClockSet::masterTimeSec() const
{
    const double audio{m_audioClock.getTimeSec()};
    return isValidPts(audio) ? audio : m_externalClock.getTimeSec();
}

double SyncClockSet::masterTimeSec(double steadyNowSec) const
{
    const double audio{m_audioClock.getTimeSec(steadyNowSec)};
    return isValidPts(audio) ? audio : m_externalClock.getTimeSec(steadyNowSec);
}
} // namespace mymedia::engine
