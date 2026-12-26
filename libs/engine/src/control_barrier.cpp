#include "control_barrier.h"

namespace mymedia::engine
{
void ControlBarrier::reset(std::size_t participantCount, StreamEpoch initialEpoch)
{
    std::lock_guard lock{m_mutex};
    m_participantCount = participantCount;
    m_requestedEpoch = initialEpoch;
    m_releasedEpoch = initialEpoch;
    m_ackedCount = kEmptyAckCount;
    m_aborted = false;
    m_cv.notify_all();
}

bool ControlBarrier::beginPhase1(StreamEpoch targetEpoch)
{
    std::unique_lock lock{m_mutex};
    if (m_aborted || targetEpoch <= m_requestedEpoch)
    {
        return false;
    }

    m_requestedEpoch = targetEpoch;
    m_ackedCount = kEmptyAckCount;
    m_cv.notify_all();
    m_cv.wait(lock, [this] { return m_aborted || m_ackedCount >= m_participantCount; });
    return !m_aborted;
}

void ControlBarrier::releasePhase2(StreamEpoch targetEpoch)
{
    std::lock_guard lock{m_mutex};
    if (m_aborted || targetEpoch > m_requestedEpoch)
        return;
    if (targetEpoch > m_releasedEpoch)
    {
        m_releasedEpoch = targetEpoch;
    }
    m_cv.notify_all();
}

StreamEpoch ControlBarrier::requestedEpoch() const
{
    std::lock_guard lock{m_mutex};
    return m_requestedEpoch;
}

StreamEpoch ControlBarrier::releasedEpoch() const
{
    std::lock_guard lock{m_mutex};
    return m_releasedEpoch;
}

bool ControlBarrier::isAborted() const
{
    std::lock_guard lock{m_mutex};
    return m_aborted;
}

bool ControlBarrier::ackAndWait(StreamEpoch targetEpoch)
{
    std::unique_lock lock{m_mutex};
    m_cv.wait(lock, [this, targetEpoch] {
        return m_aborted || m_releasedEpoch >= targetEpoch || m_requestedEpoch >= targetEpoch;
    });
    if (m_aborted)
    {
        return false;
    }
    if (m_releasedEpoch >= targetEpoch)
    {
        return true;
    }

    if (m_requestedEpoch == targetEpoch)
    {
        ++m_ackedCount;
        if (m_ackedCount >= m_participantCount)
        {
            m_cv.notify_all();
        }
    }

    m_cv.wait(lock, [this, targetEpoch] { return m_aborted || m_releasedEpoch >= targetEpoch; });
    return !m_aborted;
}

void ControlBarrier::abort()
{
    std::lock_guard lock{m_mutex};
    m_aborted = true;
    m_cv.notify_all();
}
} // namespace mymedia::engine
