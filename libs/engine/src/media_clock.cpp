#include "media_clock.h"

namespace mymedia::engine
{
void MediaClock::resetForEpoch(StreamEpoch epoch, double initialPtsSec, bool paused)
{
    std::lock_guard lock{m_mutex};
    m_epoch = epoch;
    m_pts = initialPtsSec;
    m_pausedPts = initialPtsSec;
    m_anchor = Clock::now();
    m_paused = paused;
}

void MediaClock::setPts(double ptsSec, StreamEpoch epoch)
{
    std::lock_guard lock{m_mutex};
    if (epoch != m_epoch || m_paused)
        return;
    m_pts = ptsSec;
    m_anchor = Clock::now();
}

void MediaClock::setPaused(bool paused)
{
    std::lock_guard lock{m_mutex};
    if (paused == m_paused)
        return;
    if (paused)
    {
        m_pausedPts = runningTimeSecLocked();
    }
    else
    {
        m_pts = m_pausedPts;
        m_anchor = Clock::now();
    }
    m_paused = paused;
}

double MediaClock::runningTimeSecLocked() const
{
    if (!isValidPts(m_pts))
        return kInvalidPts;
    // TODO(M2+): playback speed scaling
    return m_pts + std::chrono::duration<double>{Clock::now() - m_anchor}.count();
}

double MediaClock::getTimeSec() const
{
    std::lock_guard lock{m_mutex};
    return m_paused ? m_pausedPts : runningTimeSecLocked();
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
    m_pts = kInvalidPts;
    m_pausedPts = kInvalidPts;
    m_anchor = {};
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

double SyncClockSet::masterTimeSec() const
{
    const double audio{m_audioClock.getTimeSec()};
    return isValidPts(audio) ? audio : m_externalClock.getTimeSec();
}
} // namespace mymedia::engine
