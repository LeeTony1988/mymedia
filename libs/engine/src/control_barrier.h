#ifndef MYMEDIA_ENGINE_CONTROL_BARRIER_H
#define MYMEDIA_ENGINE_CONTROL_BARRIER_H

#include <mymedia/engine/media_types.h>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace mymedia::engine
{
class ControlBarrier
{
public:
    // Reset between sessions, after all previous waiters have exited.
    void reset(std::size_t participantCount, StreamEpoch initialEpoch = kInitialEpoch);

    // A single leader completes both phases before requesting the next epoch.
    bool beginPhase1(StreamEpoch targetEpoch);
    void releasePhase2(StreamEpoch targetEpoch);

    StreamEpoch requestedEpoch() const;
    StreamEpoch releasedEpoch() const;
    bool isAborted() const;

    // Each participant acknowledges once per requested epoch after local cleanup.
    bool ackAndWait(StreamEpoch targetEpoch);
    void abort();

private:
    static constexpr std::size_t kEmptyAckCount{0};

    mutable std::mutex m_mutex{};
    std::condition_variable m_cv{};
    std::size_t m_participantCount{};
    StreamEpoch m_requestedEpoch{kInitialEpoch};
    StreamEpoch m_releasedEpoch{kInitialEpoch};
    std::size_t m_ackedCount{kEmptyAckCount};
    bool m_aborted{false};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_CONTROL_BARRIER_H
