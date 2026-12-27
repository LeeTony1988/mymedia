#ifndef MYMEDIA_ENGINE_PLAYER_CONTROL_H
#define MYMEDIA_ENGINE_PLAYER_CONTROL_H

#include <mymedia/base/status.h>
#include <mymedia/engine/interfaces.h>
#include <mymedia/engine/media_types.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <queue>

namespace mymedia::engine
{
struct SeekRequest
{
    uint64_t m_seq{0};
    double m_targetSec{0.0};
    SeekMode m_mode{SeekMode::Accurate};
};

/**
 * @brief 	某代次对应的执行计划, 下游需根据执行计划中的状态运行
 */
struct EpochPlan
{
    StreamEpoch m_epoch{kInitialEpoch};
    bool m_isSeek{false};
    double m_targetSec{0.0};
    SeekMode m_mode{SeekMode::Accurate};
    bool m_previewPending{false};
};

/**
 * @brief 	由 PlayerControler::requestSetPaused() 处理暂停请求后生成,
 *          而后 pipeline 根据 transition 执行暂停处理
 */
struct PauseTransition
{
    base::Status m_status{};        // 记录本次暂停请求处理状态是否为OK或失败
    bool m_changed{false};          // 是否实际发生了 Playing ↔ Paused 状态切换
    bool m_triggeredReplay{false};  // 记录本次暂停请求是否在 EndOfFile 状态下触发了 replay
    bool m_paused{false};           // 记录本次暂停请求是否真的暂停, true 暂停; false 不暂停
};

struct SeekCommitResult
{
    bool m_committed{false};
    bool m_targetPaused{false};
    PlayerState m_state{PlayerState::Idle};
    EpochPlan m_plan{};
};

class PlayerControl
{
public:
    // Reset after the previous session's workers have exited. Queries may run concurrently.
    void resetForOpen(IPlayerObserver* observer);
    void markOpened(const MediaInfo& info, bool hasVideo, bool hasAudio);
    base::Status beginStart();
    void finishStartNotify();
    void requestStop();
    void finishStop();
    void fail(const base::Status& status);

    base::Status requestSeek(double targetSec, SeekMode mode);
    PauseTransition requestSetPaused(bool paused);
    // Complete a successful seek or triggered replay after interrupting both packet queues.
    void finishSeekPosting();

    // An empty result allows another read unless stop was requested.
    std::optional<SeekRequest> waitOrTakeDemuxSeek(StreamEpoch localEpoch, bool reachedEof);
    bool desiredPaused() const;
    SeekCommitResult tryCommitSeekEpoch(const SeekRequest& request, StreamEpoch newEpoch, bool configuredPaused);

    // Drain after releasing Phase 2 or pausing the clocks at EOF.
    void drainEvents();
    void notifySeekCompleted(StreamEpoch epoch, double positionSec);
    bool markTrackEof(bool isVideo, StreamEpoch epoch);
    bool consumePreviewPending(StreamEpoch epoch);

    // waitForSeek returns true for a seek, false for stop. Presentation waits
    // return false on either interruption, so the caller can leave this epoch.
    bool waitForSeek(StreamEpoch epoch);
    bool waitForPresentation(StreamEpoch epoch);
    bool waitWhilePaused(StreamEpoch epoch);
    bool waitForSlice(StreamEpoch epoch, std::chrono::duration<double> slice);

    bool isStopRequested() const;
    bool isInterrupted(StreamEpoch epoch) const;
    bool isPausedOrEof() const;
    EpochPlan currentPlan() const;
    PlayerState state() const;
    bool isFinished() const;
    StreamEpoch activeEpoch() const;
    MediaInfo mediaInfo() const;
    base::Status status() const;

private:
    bool interruptedLocked(StreamEpoch epoch) const;

    /**
     * @brief 	当前是否有未完成的 seek 操作
     * @return 	true - 有 seek 尚未完成; false - 没有
     */
    bool hasOutstandingSeekLocked() const;
    void postSeekLocked(double targetSec, SeekMode mode);
    void enqueueStateLocked();

    // Only the notification lock spans callbacks. When both are needed, take it first.
    std::mutex m_notifyMutex{};
    IPlayerObserver* m_observer{nullptr};

    mutable std::mutex m_controlMutex{};
    std::condition_variable m_controlCv{};
    std::queue<PlayerEvent> m_eventQueue{};
    PlayerState m_state{PlayerState::Idle};
    base::Status m_error{};
    MediaInfo m_mediaInfo{};
    bool m_hasVideo{false};
    bool m_hasAudio{false};
    bool m_stopRequested{false};
    bool m_startNotified{false};
    bool m_wantPlaying{false};                      // 用户最新的意图, true 表示想播放; false 表示想停止播放
    bool m_paused{false};
    bool m_videoEof{false};
    bool m_audioEof{false};

    StreamEpoch m_activeEpoch{kInvalidEpoch};       // 当前正式生效的代次号
    StreamEpoch m_requestedEpoch{kInitialEpoch};    // Demux 已接手、正在切往的目标代次。表示在途
                                                    // 在 Phase 1 到 Phase 2 提交前， 恒有 m_requestedEpoch > m_activeEpoch
    EpochPlan m_epochPlan{};
    bool m_epochPresentedFirstFrame{false};
    bool m_postingSeek{false};
    uint64_t m_seekSeq{};
    uint64_t m_handledSeekSeq{};
    SeekRequest m_pendingSeek{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYER_CONTROL_H
