#include "player_control.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace mymedia::engine
{
using base::ErrorCode;
using base::Status;

void PlayerControl::resetForOpen(IPlayerObserver* observer)
{
    std::lock_guard notifyLock{m_notifyMutex};
    m_observer = observer;

    std::lock_guard lock{m_controlMutex};
    m_eventQueue = {};
    m_state = PlayerState::Idle;
    m_error = {};
    m_mediaInfo = {};
    m_hasVideo = false;
    m_hasAudio = false;
    m_stopRequested = false;
    m_startNotified = false;
    m_wantPlaying = false;
    m_paused = false;
    m_videoEof = false;
    m_audioEof = false;
    m_activeEpoch = kInvalidEpoch;
    m_requestedEpoch = kInitialEpoch;
    m_epochPlan = {};
    m_epochPresentedFirstFrame = false;
    m_postingSeek = false;
    m_seekSeq = 0;
    m_handledSeekSeq = 0;
    m_pendingSeek = {};
}

void PlayerControl::markOpened(const MediaInfo& info, bool hasVideo, bool hasAudio)
{
    {
        std::lock_guard lock{m_controlMutex};
        m_mediaInfo = info;
        m_hasVideo = hasVideo;
        m_hasAudio = hasAudio;
        m_activeEpoch = kInitialEpoch;
        m_requestedEpoch = kInitialEpoch;
        m_state = PlayerState::Opened;
        m_wantPlaying = false;
        m_paused = false;
        enqueueStateLocked();
    }
    drainEvents();
}

Status PlayerControl::beginStart()
{
    std::lock_guard lock{m_controlMutex};
    if (m_state != PlayerState::Opened)
        return Status::Error(ErrorCode::InvalidArgument, "Player must be opened once before start");

    m_activeEpoch = kInitialEpoch;
    m_requestedEpoch = kInitialEpoch;
    m_state = PlayerState::Playing;
    m_wantPlaying = true;
    m_paused = false;
    m_videoEof = !m_hasVideo;
    m_audioEof = !m_hasAudio;
    m_epochPresentedFirstFrame = true;
    m_epochPlan = {kInitialEpoch, false, m_mediaInfo.startSec, SeekMode::Accurate, false};
    m_startNotified = false;
    return Status::Ok();
}

void PlayerControl::finishStartNotify()
{
    {
        std::lock_guard lock{m_controlMutex};
        if (m_stopRequested)
            return;
        enqueueStateLocked();
    }
    drainEvents();

    std::lock_guard lock{m_controlMutex};
    m_startNotified = true;
    m_controlCv.notify_all();
}

void PlayerControl::requestStop()
{
    std::lock_guard lock{m_controlMutex};
    m_stopRequested = true;
    m_controlCv.notify_all();
}

void PlayerControl::finishStop()
{
    {
        std::lock_guard lock{m_controlMutex};
        if (m_state != PlayerState::Idle && m_state != PlayerState::Stopped)
        {
            m_state = PlayerState::Stopped;
            enqueueStateLocked();
        }
    }
    drainEvents();

    std::lock_guard notifyLock{m_notifyMutex};
    m_observer = nullptr;
}

void PlayerControl::fail(const Status& status)
{
    {
        std::lock_guard lock{m_controlMutex};
        if (!m_error.ok())
            return;
        m_error = status;
        m_state = PlayerState::Error;
        m_stopRequested = true;
        m_eventQueue.push({PlayerEventType::Error, m_state, m_activeEpoch, kInvalidPts, m_error});
        enqueueStateLocked();
        m_controlCv.notify_all();
    }
    drainEvents();
}

bool PlayerControl::hasOutstandingSeekLocked() const
{
    // Demux marks the sequence handled at pickup, before Phase 2 changes the active epoch.
    return m_seekSeq != m_handledSeekSeq || m_requestedEpoch > m_activeEpoch;
}

void PlayerControl::postSeekLocked(double targetSec, SeekMode mode)
{
    m_pendingSeek = {++m_seekSeq, targetSec, mode};
    m_postingSeek = true;
    m_controlCv.notify_all();
}

Status PlayerControl::requestSeek(double targetSec, SeekMode mode)
{
    if (!std::isfinite(targetSec))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid seek target");

    std::lock_guard lock{m_controlMutex};
    if (m_state != PlayerState::Playing && m_state != PlayerState::Paused && m_state != PlayerState::EndOfFile)
        return Status::Error(ErrorCode::InvalidArgument, "Player must be started before seeking");

    const double startSec{m_mediaInfo.startSec};
    const double target{m_mediaInfo.durationSec > 0.0
            ? std::clamp(targetSec, startSec, startSec + m_mediaInfo.durationSec)
            : std::max(startSec, targetSec)};
    if (m_state == PlayerState::EndOfFile && !hasOutstandingSeekLocked())
        m_wantPlaying = false;
    postSeekLocked(target, mode);
    return Status::Ok();
}

void PlayerControl::finishSeekPosting()
{
    std::lock_guard lock{m_controlMutex};
    m_postingSeek = false;
    m_controlCv.notify_all();
}

PauseTransition PlayerControl::requestSetPaused(bool paused)
{
    const PlayerState nextState{paused ? PlayerState::Paused : PlayerState::Playing};
    {
        std::lock_guard lock{m_controlMutex};
        if (!paused && m_state == PlayerState::EndOfFile)
        {
            m_wantPlaying = true;

            // 判断此次暂停/恢复操作是否触发 replay 重新播放, 
            // 如果没有在途的 seek 操作，且当前 m_state == eof 播放至结尾, 
            // 按下恢复键重头开始播放
            const bool triggerReplay{!hasOutstandingSeekLocked()};
            if (triggerReplay)
                postSeekLocked(m_mediaInfo.startSec, SeekMode::Accurate);
            else
                m_controlCv.notify_all();

            return {Status::Ok(), false, triggerReplay, false};
        }
        if (m_state == nextState && m_wantPlaying == !paused)
            return {Status::Ok(), false, false, paused};
        if (m_state != PlayerState::Playing && m_state != PlayerState::Paused)
            return {Status::Error(ErrorCode::InvalidArgument, "Player is not playing or paused")};

        m_wantPlaying = !paused;
        m_paused = paused;
        m_state = nextState;
        m_epochPlan.m_previewPending = paused && m_epochPlan.m_isSeek && !m_epochPresentedFirstFrame && m_hasVideo;
        enqueueStateLocked();
        m_controlCv.notify_all();
    }
    drainEvents();
    return {Status::Ok(), true, false, paused};
}

std::optional<SeekRequest> PlayerControl::waitOrTakeDemuxSeek(StreamEpoch localEpoch, bool reachedEof)
{
    std::unique_lock lock{m_controlMutex};
    m_controlCv.wait(lock, [&] {
        return m_stopRequested || (m_startNotified && !m_postingSeek && (!reachedEof || m_seekSeq != m_handledSeekSeq));
    });
    if (m_stopRequested || m_seekSeq == m_handledSeekSeq)
        return std::nullopt;

    m_handledSeekSeq = m_pendingSeek.m_seq;
    m_requestedEpoch = localEpoch + 1;
    return m_pendingSeek;
}

bool PlayerControl::desiredPaused() const
{
    std::lock_guard lock{m_controlMutex};
    return !m_wantPlaying;
}

SeekCommitResult PlayerControl::tryCommitSeekEpoch(const SeekRequest& request, StreamEpoch newEpoch, bool configuredPaused)
{
    std::lock_guard lock{m_controlMutex};
    if (m_stopRequested)
        return {};

    // 这里确保用户最新意图必须一致才提交更改, 否则可能处理提交前
    // 用户改变过状态, 这时候此次提交的状态是旧的, 不允许覆盖
    const bool wantPaused{!m_wantPlaying};
    if (wantPaused != configuredPaused)
        return {false, wantPaused};

    m_activeEpoch = newEpoch;
    m_paused = wantPaused;
    m_videoEof = !m_hasVideo;
    m_audioEof = !m_hasAudio;
    m_epochPresentedFirstFrame = false;
    m_epochPlan = {newEpoch, true, request.m_targetSec, request.m_mode, wantPaused && m_hasVideo};
    const PlayerState nextState{wantPaused ? PlayerState::Paused : PlayerState::Playing};
    if (nextState != m_state)
    {
        m_state = nextState;
        enqueueStateLocked();
    }
    m_controlCv.notify_all();
    return {true, wantPaused, nextState, m_epochPlan};
}

void PlayerControl::enqueueStateLocked()
{
    m_eventQueue.push({PlayerEventType::StateChanged, m_state, m_activeEpoch});
}

void PlayerControl::drainEvents()
{
    std::lock_guard notifyLock{m_notifyMutex};
    for (;;)
    {
        PlayerEvent event{};
        {
            std::lock_guard lock{m_controlMutex};
            if (m_eventQueue.empty())
                return;
            event = std::move(m_eventQueue.front());
            m_eventQueue.pop();
        }
        if (m_observer)
        {
            try
            {
                m_observer->onEvent(event);
            }
            catch (...)
            {
            }
        }
    }
}

void PlayerControl::notifySeekCompleted(StreamEpoch epoch, double positionSec)
{
    {
        std::lock_guard lock{m_controlMutex};
        if (interruptedLocked(epoch))
            return;
        m_epochPresentedFirstFrame = true;
        m_epochPlan.m_previewPending = false;
        m_eventQueue.push({PlayerEventType::SeekCompleted, m_state, epoch, positionSec});
    }
    drainEvents();
}

bool PlayerControl::markTrackEof(bool isVideo, StreamEpoch epoch)
{
    std::unique_lock lock{m_controlMutex};
    if (interruptedLocked(epoch))
        return false;
    (isVideo ? m_videoEof : m_audioEof) = true;
    if (!m_videoEof || !m_audioEof)
        return false;

    // A paused output may buffer the entire audio tail before playback resumes.
    m_controlCv.wait(lock, [&] { return !m_paused || interruptedLocked(epoch); });
    if (interruptedLocked(epoch) || m_state == PlayerState::EndOfFile)
        return false;
    m_state = PlayerState::EndOfFile;
    m_wantPlaying = false;
    enqueueStateLocked();
    return true;
}

bool PlayerControl::consumePreviewPending(StreamEpoch epoch)
{
    std::lock_guard lock{m_controlMutex};
    if (interruptedLocked(epoch) || !m_paused || !m_epochPlan.m_previewPending)
        return false;
    m_epochPlan.m_previewPending = false;
    return true;
}

bool PlayerControl::interruptedLocked(StreamEpoch epoch) const
{
    return m_stopRequested || m_seekSeq != m_handledSeekSeq || m_requestedEpoch > epoch;
}

bool PlayerControl::waitForSeek(StreamEpoch epoch)
{
    std::unique_lock lock{m_controlMutex};
    m_controlCv.wait(lock, [&] { return interruptedLocked(epoch); });
    return !m_stopRequested;
}

bool PlayerControl::waitForPresentation(StreamEpoch epoch)
{
    std::unique_lock lock{m_controlMutex};
    m_controlCv.wait(lock, [&] {
        return interruptedLocked(epoch) || !m_paused || m_epochPlan.m_previewPending;
    });
    return !interruptedLocked(epoch);
}

bool PlayerControl::waitWhilePaused(StreamEpoch epoch)
{
    // A pause can arm a preview between the presenter's preview check and this wait.
    return waitForPresentation(epoch);
}

bool PlayerControl::waitForSlice(StreamEpoch epoch, std::chrono::duration<double> slice)
{
    std::unique_lock lock{m_controlMutex};
    m_controlCv.wait_for(lock, slice, [&] { return m_paused || interruptedLocked(epoch); });
    return !interruptedLocked(epoch);
}

bool PlayerControl::isStopRequested() const
{
    std::lock_guard lock{m_controlMutex};
    return m_stopRequested;
}

bool PlayerControl::isInterrupted(StreamEpoch epoch) const
{
    std::lock_guard lock{m_controlMutex};
    return interruptedLocked(epoch);
}

bool PlayerControl::isPausedOrEof() const
{
    std::lock_guard lock{m_controlMutex};
    return m_paused || m_state == PlayerState::EndOfFile;
}

EpochPlan PlayerControl::currentPlan() const
{
    std::lock_guard lock{m_controlMutex};
    return m_epochPlan;
}

PlayerState PlayerControl::state() const
{
    std::lock_guard lock{m_controlMutex};
    return m_state;
}

bool PlayerControl::isFinished() const
{
    const PlayerState current{state()};
    return current == PlayerState::EndOfFile || current == PlayerState::Stopped || current == PlayerState::Error;
}

StreamEpoch PlayerControl::activeEpoch() const
{
    std::lock_guard lock{m_controlMutex};
    return m_activeEpoch;
}

MediaInfo PlayerControl::mediaInfo() const
{
    std::lock_guard lock{m_controlMutex};
    return m_mediaInfo;
}

Status PlayerControl::status() const
{
    std::lock_guard lock{m_controlMutex};
    return m_error;
}
} // namespace mymedia::engine
