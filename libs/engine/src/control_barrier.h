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
    std::size_t m_participantCount{};               // 需要报到的工作线程数（音视频都有时为 3，纯视频为 2，纯音频为 1）
    StreamEpoch m_requestedEpoch{kInitialEpoch};    // Leader 发起 Phase 1 时宣告的目标代次号
    StreamEpoch m_releasedEpoch{kInitialEpoch};     // Leader 发起 Phase 2 后已正式放行的代次号
    std::size_t m_ackedCount{kEmptyAckCount};       // 已完成本地清理、向屏障报到的参与者计数
    bool m_aborted{false};                          // 停播/报错中止标记，防止退出时线程永久卡死在屏障里
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_CONTROL_BARRIER_H
