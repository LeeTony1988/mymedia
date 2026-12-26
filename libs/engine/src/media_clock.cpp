#include "media_clock.h"

namespace mymedia::engine
{
void MediaClock::setPts(double ptsSec)
{
    std::lock_guard lock{m_mutex};
    m_pts = ptsSec;
    m_anchor = Clock::now();
}

double MediaClock::getTimeSec() const
{
    std::lock_guard lock{m_mutex};
    if (!isValidPts(m_pts))
        return kInvalidPts;
    return m_pts + std::chrono::duration<double>(Clock::now() - m_anchor).count();
}

bool MediaClock::isValid() const
{
    std::lock_guard lock{m_mutex};
    return isValidPts(m_pts);
}

void MediaClock::reset()
{
    setPts(kInvalidPts);
}

double SyncClockSet::masterTimeSec() const
{
    const double audio{m_audioClock.getTimeSec()};
    return isValidPts(audio) ? audio : m_externalClock.getTimeSec();
}
} // namespace mymedia::engine
