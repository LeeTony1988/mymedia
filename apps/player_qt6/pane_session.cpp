#include "multi_pane_controller.h"
#include "vsync_scheduler.h"
#include <QFileInfo>
#include <QQuickWindow>
#include <cmath>

namespace
{
using mymedia::engine::kInvalidAudioTrackId;
constexpr int kLoopPlaylist{1};
constexpr int kLoopSingle{2};
constexpr int kNoPane{-1};
constexpr int kForceHw{1};
constexpr int kForceSw{2};
constexpr int kForceFull{1};
constexpr int kForceKeyframes{2};
constexpr int kForcePaused{3};
constexpr double kNeutralGain{1.0};
constexpr double kGainBoostMultiplier{2.0};
} // namespace

struct PaneSession::PaneObserver final : mymedia::engine::IPlayerObserver
{
    std::weak_ptr<QObject> m_queue{};
    QPointer<MultiPaneController> m_owner{};
    int m_index{};
    uint64_t m_generation{};
    void onEvent(const mymedia::engine::PlayerEvent& event) noexcept override
    {
        try
        {
            if (const std::shared_ptr<QObject> target{m_queue.lock()})
                QMetaObject::invokeMethod(target.get(), [owner = m_owner, index = m_index, generation = m_generation, event] {
                    if (owner)
                        owner->queuePaneEvent(index, generation, event);
                }, Qt::QueuedConnection);
        }
        catch (...)
        {
        }
    }
};

double PaneSession::effectiveGain(double gain, bool boosted) noexcept
{
    return gain * (boosted ? kGainBoostMultiplier : kNeutralGain);
}

bool PaneSession::networkUrl(const QString& path)
{
    return path.contains("://") && !QUrl{path}.isLocalFile();
}

mymedia::engine::HwDecodePreference PaneSession::engineHwPreference(int value)
{
    switch (value)
    {
    case kForceHw:
        return mymedia::engine::HwDecodePreference::PreferD3D11VA;
    case kForceSw:
        return mymedia::engine::HwDecodePreference::Disabled;
    default:
        return mymedia::engine::HwDecodePreference::Auto;
    }
}

mymedia::engine::DecodeTierPolicy PaneSession::engineTierPolicy(int value)
{
    switch (value)
    {
    case kForceFull:
        return mymedia::engine::DecodeTierPolicy::LockFull;
    case kForceKeyframes:
        return mymedia::engine::DecodeTierPolicy::LockKeyFrameOnly;
    case kForcePaused:
        return mymedia::engine::DecodeTierPolicy::LockSuspended;
    default:
        return mymedia::engine::DecodeTierPolicy::Auto;
    }
}

bool PaneSession::open(const QString& local)
{
    const int index{m_object->paneIndex()};
    const uint64_t nextGeneration{m_sessionGeneration + 1U};
    m_owner->closePane(index);
    if (m_sessionGeneration != nextGeneration || m_owner->m_shutdown)
        return false;
    m_path = local;
    const uint64_t requestId{++m_openRequestId};
    auto cancelFlag{std::make_shared<std::atomic<bool>>(false)};
    m_cancelFlag = cancelFlag;
    const std::string url{local.toStdString()};
    if (networkUrl(local))
    {
        if (m_owner->m_recentUrls.isEmpty() || m_owner->m_recentUrls.first() != local)
        {
            m_owner->m_recentUrls.removeAll(local);
            m_owner->m_recentUrls.prepend(local);
            while (m_owner->m_recentUrls.size() > MultiPaneController::kRecentUrlsMaxCount)
                m_owner->m_recentUrls.removeLast();
            emit m_owner->recentUrlsChanged();
        }
    }
    else
        m_owner->m_playlistModel->addFile(local);
    if (index == m_owner->m_focusPane)
        m_owner->m_playlistModel->setCurrentIndex(m_owner->m_playlistModel->indexOfPath(local));
    std::shared_ptr<mymedia::engine::SourceManager> sourceManager{m_owner->m_ffmpegSourceManager};
#if MYMEDIA_HAS_PROTOCOL
    if (m_owner->m_streamBackend == PlayerKeys::kProtocol && m_owner->m_protocolSourceManager)
        sourceManager = m_owner->m_protocolSourceManager;
#endif
    if (requestId != m_openRequestId)
        return false;
    PaneObject::Snapshot snapshot{m_object->snapshot()};
    snapshot.opening = true;
    snapshot.stateName = PlayerKeys::kOpening;
    snapshot.hasError = false;
    snapshot.errorMessage.clear();
    m_object->applySnapshot(snapshot);
    if (requestId != m_openRequestId)
        return false;
    m_observer = std::make_shared<PaneObserver>();
    m_observer->m_queue = m_owner->m_openTarget;
    m_observer->m_owner = m_owner;
    m_observer->m_index = index;
    m_observer->m_generation = ++m_sessionGeneration;
    const mymedia::engine::DecodePriority priority{index == m_owner->m_focusPane
        ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal};
    const bool accepted{m_owner->m_runtime->submitAsyncOpen(cancelFlag,
        [queue = std::weak_ptr<QObject>{m_owner->m_openTarget}, owner = QPointer<MultiPaneController>{m_owner},
         runtime = std::weak_ptr<mymedia::engine::EngineRuntime>{m_owner->m_runtime}, observer = m_observer,
         priority, hw = engineHwPreference(m_owner->m_recovery.softwareOnly() ? kForceSw : m_hwPreference),
         tier = engineTierPolicy(m_decodeTierPolicy), visible = m_visible && !m_owner->m_windowSuspended && !m_owner->m_recovery.pending(),
         index, requestId, url, sourceManager, cancelFlag] {
            std::shared_ptr<mymedia::engine::IMediaSource> source{};
            mymedia::base::Status status{sourceManager->acquireSource(url, source, {}, cancelFlag)};
            const std::shared_ptr<mymedia::engine::EngineRuntime> engine{runtime.lock()};
            if (!engine || cancelFlag->load(std::memory_order_acquire))
                return;
            std::shared_ptr<mymedia::engine::PlaybackSession> session{};
            mymedia::engine::SourceCapabilities capabilities{};
            if (status.ok() && source)
            {
                capabilities = source->capabilities();
                session = engine->createSession();
                if (session)
                {
                    session->setPriority(priority);
                    session->setHwDecodePreference(hw);
                    session->setDecodeTierPolicy(tier);
                    session->setVisible(visible);
                    status = session->openWithSource(std::move(source), nullptr, observer);
                }
                else
                {
                    source->cancel();
                    status = mymedia::base::Status::Error(mymedia::base::ErrorCode::Aborted, "Session allocation failed");
                }
            }
            const std::shared_ptr<QObject> target{queue.lock()};
            if (!target || cancelFlag->load(std::memory_order_acquire))
            {
                if (session)
                    session->closeAsync();
                return;
            }
            const bool posted{QMetaObject::invokeMethod(target.get(),
                [owner, index, requestId, status, session, capabilities]() mutable {
                    if (owner)
                        owner->finishAsyncOpen(index, requestId, status, std::move(session), capabilities);
                    else if (session)
                        session->closeAsync();
                }, Qt::QueuedConnection)};
            if (!posted)
            {
                if (session)
                    session->closeAsync();
                cancelFlag->store(true, std::memory_order_release);
                qWarning() << "Cannot post source open result for pane" << index;
            }
        }, [queue = std::weak_ptr<QObject>{m_owner->m_openTarget}, owner = QPointer<MultiPaneController>{m_owner}, index, requestId] {
            if (const std::shared_ptr<QObject> target{queue.lock()})
                QMetaObject::invokeMethod(target.get(), [owner, index, requestId] {
                    if (owner)
                        owner->finishAsyncOpen(index, requestId, mymedia::base::Status::Error(
                            mymedia::base::ErrorCode::ResourceExhausted, "Demux open queue timed out"), {});
                }, Qt::QueuedConnection);
        })};
    if (!accepted)
    {
        m_owner->finishAsyncOpen(index, requestId, mymedia::base::Status::Error(
            mymedia::base::ErrorCode::Aborted, "Source open rejected"), {});
        return false;
    }
    return true;
}

void PaneSession::acceptOpen(uint64_t requestId, const mymedia::base::Status& status,
                             std::shared_ptr<mymedia::engine::PlaybackSession> session,
                             const mymedia::engine::SourceCapabilities& capabilities)
{
    const int index{m_object->paneIndex()};
    if (m_owner->m_shutdown || requestId != m_openRequestId || !m_cancelFlag
        || m_cancelFlag->load(std::memory_order_acquire))
    {
        if (session)
            session->closeAsync();
        return;
    }
    m_cancelFlag.reset();
    const auto fail{[this, index](const std::string& message) {
        const uint64_t nextGeneration{m_sessionGeneration + 1U};
        m_owner->releasePane(index, true);
        if (m_sessionGeneration != nextGeneration)
            return;
        m_object->setError(m_owner->displayUrl(QString::fromStdString(message)));
        if (index == m_owner->m_focusPane && m_owner->m_autoExit)
            emit m_owner->autoExitRequested();
    }};
    if (!status.ok() || !session)
    {
        if (session)
            session->closeAsync();
        return fail(status.message);
    }
    {
        std::lock_guard lock{m_owner->m_sessionMutex};
        m_session = std::move(session);
    }
    const std::shared_ptr<mymedia::engine::PlaybackSession> committedSession{m_session};
    const uint64_t committedGeneration{m_sessionGeneration};
    const auto current{[&] {
        return m_session == committedSession && m_sessionGeneration == committedGeneration;
    }};
    m_owner->bindGraphicsSignals(index);
    m_capabilities = capabilities;
    if (capabilities.isLive)
    {
        m_playbackRate = mymedia::engine::kDefaultPlaybackRate;
        m_object->setPlaybackRate(m_playbackRate);
        if (!current())
            return;
    }
    else
    {
        const mymedia::base::Status configured{m_session->setPlaybackRate(m_playbackRate)};
        if (!configured.ok())
            return fail(configured.message);
    }
    // Reconcile controls that may have changed while the worker was opening.
    m_session->setVisible(m_visible && !m_owner->m_windowSuspended && !m_owner->m_recovery.pending());
    m_session->setPriority(index == m_owner->m_focusPane ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal);
    m_session->setHwDecodePreference(engineHwPreference(m_owner->m_recovery.softwareOnly() ? kForceSw : m_hwPreference));
    m_session->setDecodeTierPolicy(engineTierPolicy(m_decodeTierPolicy));
    // Route audio before starting the demux group, including muted audio-only clocks.
    refreshMedia();
    if (!current())
        return;
    m_owner->syncAudioTracks();
    if (!current())
        return;
    const mymedia::base::Status started{committedSession->start()};
    if (!started.ok())
        return fail(started.message);
    m_sampleClock.start();
    m_rendered = m_item ? m_item->renderedFrames() : 0;
    PaneObject::Snapshot snapshot{m_object->snapshot()};
    snapshot.opening = false;
    snapshot.stateName = PlayerKeys::kPlaying;
    m_object->applySnapshot(snapshot);
    if (!current())
        return;
    m_owner->m_scheduler->registerPane(index, [this](double now) { tick(now); });
    m_owner->updateScheduling(index);
    if (m_desiredPaused)
        m_owner->setPanePaused(index, true);
    emit m_owner->metricsChanged();
}

void PaneSession::close(bool stopped, bool batch)
{
    const int index{m_object->paneIndex()};
    m_owner->m_scheduler->unregisterPane(index);
    if (m_cancelFlag)
        m_cancelFlag->store(true, std::memory_order_release);
    m_cancelFlag.reset();
    ++m_openRequestId;
    ++m_sessionGeneration;
    m_audioGeneration = 0;
    m_streamEpoch = mymedia::engine::kInvalidEpoch;
    m_expectedEpoch = mymedia::engine::kInvalidEpoch;
    if (m_owner->m_dragPane == index)
        m_owner->m_dragPane = kNoPane;
    std::shared_ptr<mymedia::engine::PlaybackSession> oldSession{};
    {
        std::lock_guard lock{m_owner->m_sessionMutex};
        oldSession = std::exchange(m_session, {});
    }
    if (oldSession)
    {
        oldSession->closeAsync();
        m_audioTrack = kInvalidAudioTrackId;
    }
    m_observer.reset();
    m_pausedFrame = {};
    clearPendingCapture();
    m_waitForLanding = false;
    m_paused = false;
    m_desiredPaused = false;
    m_info = {};
    m_capabilities = {};
    m_decoded = 0;
    m_decodeFps = m_renderFps = 0.0;
    if (!stopped)
        m_path.clear();
    const uint64_t generation{m_sessionGeneration};
    m_object->resetPlayback(stopped);
    if (m_sessionGeneration != generation)
        return;
    if (m_item)
    {
        m_item->setPausedSnapshot(false);
        if (m_item && m_sessionGeneration == generation)
            m_item->clear();
    }
    if (!batch)
    {
        m_owner->syncAudioTracks();
        emit m_owner->metricsChanged();
    }
    if (index == m_owner->m_focusPane)
        emit m_owner->focusedPaneChanged();
}

void PaneSession::setPaused(bool paused)
{
    const int index{m_object->paneIndex()};
    if (!m_session && !m_object->opening())
        return;
    m_desiredPaused = paused;
    if (m_object->opening() || !m_session)
        return;
    if (m_paused == paused)
        return;
    const mymedia::base::Status result{paused ? m_session->pause() : m_session->resume()};
    if (!result.ok())
        return;
    m_paused = paused;
    clearPendingCapture();
    m_waitForLanding = false;
    if (m_item)
        m_item->setPausedSnapshot(paused);
    m_pausedFrame = paused && m_item ? m_item->pausedFrame() : VideoItem::PausedFrame{};
    if (paused && m_visible && !m_owner->m_windowSuspended && m_item && !m_item->hasFrame()
        && m_info.hasVideo() && m_object->seekable())
    {
        // Pause may win the race with the first poll, including during async open.
        seek(m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
    }
    m_object->setState(paused ? PlayerKeys::kPaused : PlayerKeys::kPlaying);
    m_owner->updateScheduling(index);
    if (index == m_owner->m_focusPane)
        emit m_owner->focusedPaneChanged();
}

void PaneSession::tick(double steadyNowSec)
{
    const int index{m_object->paneIndex()};
    if (m_owner->m_recovery.pending() || m_owner->m_windowSuspended || !m_visible || !m_item || !m_session
        || (m_paused && !m_waitForLanding))
        return;
    mymedia::engine::PolledVideoFrame frame{m_session->pollDueFrame(steadyNowSec)};
    if (frame.result == mymedia::engine::FramePollResult::EndOfStream)
        m_owner->m_scheduler->setPaneVisible(index, false);
    if (frame.result != mymedia::engine::FramePollResult::FrameReady)
        return;
    frame.gpuFrame = {};
    const quint64 epoch{frame.frame.epoch};
    if (epoch < std::max(m_streamEpoch, m_expectedEpoch))
    {
        if (frame.frame.gpuFrame.frameLease)
            m_owner->m_runtime->retireVideoBuffer(std::const_pointer_cast<void>(std::move(frame.frame.gpuFrame.frameLease)));
        return;
    }
    m_item->onVideoFrame(std::move(frame.frame));
    // A windowless sink has no render callback. A completed CPU snapshot is
    // its final output, while a pending GPU publication cannot confirm a seek.
    if (m_waitForLanding && m_item && !m_item->window())
        confirmLanding(epoch);
}

void PaneSession::confirmLanding(quint64 epoch)
{
    const int index{m_object->paneIndex()};
    if (!m_waitForLanding || epoch != m_expectedEpoch || !m_item)
        return;
    VideoItem::PausedFrame snapshot{m_item->pausedFrame()};
    if (snapshot.frame.epoch != epoch || (!snapshot.slot && !snapshot.frame.valid()))
        return;
    m_pausedFrame = std::move(snapshot);
    m_waitForLanding = false;
    clearPendingCapture();
    m_owner->updateScheduling(index);
}

void PaneSession::clearPendingCapture()
{
    if (m_pendingCapture.publication.gpuFrame.frameLease)
    {
        std::shared_ptr<const void> lease{std::move(m_pendingCapture.publication.gpuFrame.frameLease)};
        m_owner->m_runtime->retireVideoBuffer(std::const_pointer_cast<void>(lease));
    }
    m_pendingCapture = {};
}

void PaneSession::savePausedFrame()
{
    if (!m_paused || m_waitForLanding || !m_item || !m_item->hasFrame())
        return;
    m_pausedFrame = m_item->pausedFrame();
    if (!m_pausedFrame.slot && !m_pausedFrame.frame.valid())
    {
        clearPendingCapture();
        m_pendingCapture = m_item->takePendingCapture();
    }
}

void PaneSession::restorePausedFrame()
{
    if (m_owner->m_windowSuspended || !m_visible || !m_item || m_item->hasFrame() || m_waitForLanding)
        return;
    if (m_pendingCapture.slot)
    {
        m_pausedFrame = VideoItem::completedSnapshot(m_pendingCapture.slot);
        if (m_pausedFrame.slot)
            clearPendingCapture();
        else
            m_item->resumeCapture(m_pendingCapture);
    }
    m_item->restorePausedFrame(m_pausedFrame);
}

void PaneSession::setActive(bool active)
{
    if (m_owner->m_recovery.pending())
        return;
    if (!active && m_paused)
    {
        savePausedFrame();
        // A hidden delegate cannot complete a pending GPU publication.
        clearPendingCapture();
        m_waitForLanding = false;
    }
    if (m_session)
        m_session->setVisible(active);
    if (m_item)
        m_item->setPaneActive(active);
    if (active && m_paused && m_item)
    {
        restorePausedFrame();
        if (m_item && !m_item->hasFrame() && m_info.hasVideo() && m_object->seekable())
            seek(m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
    }
    m_owner->updateScheduling(m_object->paneIndex());
}

bool PaneSession::refreshMedia()
{
    const std::shared_ptr<mymedia::engine::PlaybackSession> session{m_session};
    const uint64_t generation{m_sessionGeneration};
    if (!session)
        return false;
    const mymedia::engine::MediaInfo info{session->mediaInfo()};
    if (!m_owner->m_audioAvailable && info.hasAudio() && !info.hasVideo())
    {
        const int index{m_object->paneIndex()};
        m_owner->releasePane(index, true);
        if (m_sessionGeneration == generation + 1U)
        {
            m_object->setError(MultiPaneController::tr("No audio device available"));
            if (m_owner->m_autoExit && index == m_owner->m_focusPane)
                emit m_owner->autoExitRequested();
        }
        return false;
    }
    if (m_object->hasMedia() && m_info.sameStreamConfiguration(info)
        && m_info.durationSec == info.durationSec)
        return false;
    m_info = info;
    const bool network{networkUrl(m_path)};
    const QString display{network ? m_owner->displayUrl(m_path) : m_path};
    const QString title{network ? display.section('?', 0, 0).section('#', 0, 0) : QFileInfo{display}.fileName()};
    const bool live{m_capabilities.isLive};
    PaneObject::Snapshot snapshot{m_object->snapshot()};
    snapshot.hasMedia = true;
    snapshot.hasVideo = info.hasVideo();
    snapshot.hasAudio = info.hasAudio();
    snapshot.isLive = live;
    snapshot.seekable = m_capabilities.seekable && !live;
    snapshot.title = title;
    snapshot.displaySource = display;
    snapshot.durationSec = info.durationSec;
    m_object->applySnapshot(snapshot);
    if (m_session != session || m_sessionGeneration != generation)
        return false;
    m_owner->updateScheduling(m_object->paneIndex());
    return true;
}

void PaneSession::seek(double seconds, mymedia::engine::SeekMode mode)
{
    const uint64_t generation{m_sessionGeneration};
    const double target{seconds + m_info.startSec};
    if (!m_session || !m_session->seek(target, mode).ok())
        return;
    m_expectedEpoch = m_session->stats().streamEpoch;
    const bool pausedAtEnd{!m_paused && m_session->state() == mymedia::engine::PlayerState::Paused};
    if (pausedAtEnd)
    {
        m_paused = true;
        m_desiredPaused = true;
        if (m_item)
            m_item->setPausedSnapshot(true);
        if (m_sessionGeneration != generation)
            return;
    }
    m_waitForLanding = m_paused && m_info.hasVideo() && m_visible && !m_owner->m_windowSuspended;
    if (m_paused)
    {
        m_pausedFrame = {};
        clearPendingCapture();
        if (m_item)
            m_item->preparePausedSeekFrame();
    }
    if (generation != m_sessionGeneration)
        return;
    PaneObject::Snapshot snapshot{m_object->snapshot()};
    if (pausedAtEnd)
        snapshot.stateName = PlayerKeys::kPaused;
    snapshot.positionSec = std::max(0.0, seconds);
    m_object->applySnapshot(snapshot);
    if (generation == m_sessionGeneration)
        m_owner->updateScheduling(m_object->paneIndex());
}

bool PaneSession::acceptStats(const mymedia::engine::PlaybackSessionStats& stats)
{
    if (stats.streamEpoch < std::max(m_expectedEpoch, m_streamEpoch)
        || (stats.streamEpoch == m_streamEpoch && stats.audioGeneration < m_audioGeneration))
        return false;
    m_streamEpoch = stats.streamEpoch;
    m_audioGeneration = stats.audioGeneration;
    return true;
}

void PaneSession::applyEvent(uint64_t generation, const mymedia::engine::PlayerEvent& event)
{
    const int index{m_object->paneIndex()};
    if (generation != m_sessionGeneration)
        return;
    using namespace mymedia::engine;
    if (!m_session && event.type != PlayerEventType::Error)
        return;
    if (event.epoch != kInvalidEpoch && event.epoch < std::max(m_expectedEpoch, m_streamEpoch))
        return;
    if (event.type == PlayerEventType::Error)
    {
        const bool expectedError{m_expectedEpoch != kInvalidEpoch && event.epoch == m_expectedEpoch};
        if (m_session && event.epoch != kInvalidEpoch
            && event.epoch != m_session->stats().streamEpoch && !expectedError)
            return;
        m_owner->releasePane(index, true);
        if (m_sessionGeneration != generation + 1U)
            return;
        m_object->setError(m_owner->displayUrl(QString::fromStdString(event.error.message)));
        if (index == m_owner->m_focusPane && m_owner->m_autoExit)
            emit m_owner->autoExitRequested();
        return;
    }
    const std::shared_ptr<PlaybackSession> session{m_session};
    if (refreshMedia())
        m_owner->syncAudioTracks();
    if (!session || session != m_session || generation != m_sessionGeneration)
        return;
    if (isValidPts(event.positionSec) && m_owner->m_dragPane != index && event.epoch == m_session->stats().streamEpoch)
        m_object->setPosition(std::max(0.0, event.positionSec - m_info.startSec));
    if (session != m_session || generation != m_sessionGeneration
        || event.type != PlayerEventType::StateChanged || event.state != session->state())
        return;
    switch (event.state)
    {
    case PlayerState::Playing:
        m_object->setState(PlayerKeys::kPlaying);
        m_owner->updateScheduling(index);
        break;
    case PlayerState::Paused:
        m_paused = true;
        m_desiredPaused = true;
        m_object->setState(PlayerKeys::kPaused);
        m_owner->updateScheduling(index);
        break;
    case PlayerState::Stopped:
        m_paused = false;
        m_object->setState(PlayerKeys::kStopped);
        m_owner->updateScheduling(index);
        break;
    case PlayerState::EndOfFile:
    {
        if (event.epoch != m_session->stats().streamEpoch)
            return;
        m_expectedEpoch = kInvalidEpoch;
        m_owner->m_scheduler->setPaneVisible(index, false);
        m_object->setState(PlayerKeys::kEndOfFile);
        if (generation != m_sessionGeneration || !m_session || m_paused
            || m_session->state() != PlayerState::EndOfFile || m_owner->m_dragPane == index)
            return;
        const int current{m_owner->m_playlistModel->currentIndex()};
        const int count{m_owner->m_playlistModel->count()};
        if (m_owner->m_loopMode == kLoopSingle)
        {
            const mymedia::base::Status status{m_session->replay()};
            if (!status.ok())
            {
                m_owner->releasePane(index, true);
                if (m_sessionGeneration != generation + 1U)
                    return;
                m_object->setError(m_owner->displayUrl(QString::fromStdString(status.message)));
                return;
            }
            m_expectedEpoch = m_session->stats().streamEpoch;
            m_owner->updateScheduling(index);
        }
        else if (index == m_owner->m_focusPane && count > 0 && (m_owner->m_loopMode == kLoopPlaylist || (current >= 0 && current + 1 < count)))
            m_owner->playNext();
        else if (m_owner->m_autoExit && index == m_owner->m_focusPane)
            emit m_owner->autoExitRequested();
        break;
    }
    default: break;
    }
}
