#include "playback_session_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::seconds kCorrectionInterval{2};
} // namespace

thread_local std::size_t t_sessionCalls{};
bool EngineRuntimeInternal::inCallback() noexcept
{
    return t_sessionCalls || ThreadManager::isEngineWorkerThread();
}

void PlaybackSession::Impl::stopDecodeLocked() noexcept
{
    if (std::exchange(m_counted, false))
        --m_services->m_activeSessions;
    if (countVisibilityLocked())
        m_budgetBroadcastPending = true;
    m_audio.updateAudioWatchLocked();
    if (const std::shared_ptr<DecodeStrand> strand{std::atomic_load(&m_video.m_strand)})
    {
        strand->setUrgent(false);
        strand->closeAsync();
    }
    if (const std::shared_ptr<DecodeStrand> audio{std::atomic_load(&m_audio.m_audioStrand)})
        audio->closeAsync();
}

void PlaybackSession::Impl::wake(bool control)
{
    bool audio{};
    {
        std::lock_guard lock{m_mutex};
        audio = m_audio.m_audible || m_audio.m_flushAudio || m_audio.m_reconfigureAudio;
    }
    if (audio)
        m_audio.wakeAudio();
    m_video.wakeVideo(control);
}

Status PlaybackSession::Impl::rollbackOpen(Status status, StreamEpoch epoch)
{
    // Complete the opening transition even if a concurrent closer is
    // waiting for the opening Call. Only one owner may run finishClose().
    m_audio.retireOutput();
    fail(status, epoch);
    std::shared_ptr<IPlayerObserver> detached{};
    std::unique_lock lock{m_mutex};
    detached = std::move(m_playerObserver);
    m_events.clear();
    if (!m_closing.exchange(true))
    {
        stopDecodeLocked();
        ++m_closeEpoch;
        m_closeComplete = false;
        m_rollingBack = true;
        m_deferredClose = true;
    }
    m_idle.wait(lock, [this] { return !m_delivering; });
    return status;
}

bool PlaybackSession::Impl::countVisibilityLocked() noexcept
{
    const bool counted{m_visible && !m_closing && m_state == PlayerState::Playing};
    if (std::exchange(m_visiblePlayingCounted, counted) == counted)
        return false;
    if (counted)
        m_services->m_visiblePlayingSessions.fetch_add(1U, std::memory_order_relaxed);
    else
        m_services->m_visiblePlayingSessions.fetch_sub(1U, std::memory_order_relaxed);
    return true;
}

std::size_t PlaybackSession::Impl::visibleRoutes() const noexcept
{
    return std::max<std::size_t>(1U, m_services->m_visiblePlayingSessions.load(std::memory_order_relaxed));
}

int PlaybackSession::Impl::codecThreads() const noexcept
{
    // Concurrent opens precede start(). Include admitted sessions so the
    // first GOP cannot create a private four-thread pool for each route.
    return ResourceMonitor::codecThreadCount(std::max(visibleRoutes(),
        m_services->m_openingVisibleSessions.load(std::memory_order_relaxed)), false);
}

void PlaybackSession::Impl::stateLocked(PlayerState state)
{
    if (m_state == state)
        return;
    m_state = state;
    if (countVisibilityLocked())
        m_budgetBroadcastPending = true;
    if (m_video.wantsHardwareLocked())
        m_video.m_checkFocus = true;
    if (state != PlayerState::Playing)
        m_video.resetTierLocked();
    m_video.updateUrgencyLocked();
    m_audio.updateAudioWatchLocked();
    if (m_playerObserver)
        m_events.push_back({PlayerEventType::StateChanged, state, m_epoch});
}

void PlaybackSession::Impl::completeSeekLocked(double pts)
{
    if (m_seekPendingEpoch != m_epoch)
        return;
    m_seekPendingEpoch = kInvalidEpoch;
    const bool silent{m_silentSeekEpoch == m_epoch};
    m_silentSeekEpoch = kInvalidEpoch;
    if (m_playerObserver && !silent)
        m_events.push_back({PlayerEventType::SeekCompleted, m_state, m_epoch, pts});
}

// Take pending notifications under this session's lock, then release it
// before looking up another session or waking a strand.

void PlaybackSession::Impl::publishChanges(std::unique_lock<std::mutex>& lock)
{
    const bool broadcast{std::exchange(m_budgetBroadcastPending, false)};
    const bool released{std::exchange(m_video.m_hwSlotReleased, false)};
    const bool focus{m_video.m_checkFocus.load(std::memory_order_relaxed) && m_video.wantsHardwareLocked()};
    if (!broadcast && !released && !focus)
        return;
    lock.unlock();
    if (broadcast)
        m_services->scheduleBudgetUpdate();
    if (released)
        m_video.notifyWaitingFocus();
    if (focus)
        m_video.wakeVideo(true);
    lock.lock();
}

void PlaybackSession::Impl::deliverEvents(bool final)
{
    std::unique_lock lock{m_mutex};
    publishChanges(lock);
    if (m_delivering || (m_closing && !final))
        return;
    m_delivering = true;
    // Keep the observer pinned through dispatch and release it after
    // unlocking.
    const std::shared_ptr<IPlayerObserver> observer{m_playerObserver};
    while (!m_events.empty())
    {
        const PlayerEvent event{std::move(m_events.front())};
        m_events.pop_front();
        if (!observer || (event.type == PlayerEventType::SeekCompleted && event.epoch != m_epoch))
            continue;
        lock.unlock();
        ++t_sessionCalls;
        observer->onEvent(event);
        --t_sessionCalls;
        lock.lock();
    }
    m_delivering = false;
    m_idle.notify_all();
    const bool finish{!m_calls && std::exchange(m_deferredClose, false)};
    lock.unlock();
    if (finish)
        finishClose();
}

Status PlaybackSession::Impl::fail(Status status, StreamEpoch epoch)
{
    // Keep the reservation until finishClose actually closes the decoder.
    // An audio failure must never wait for driver teardown.
    if (DecodeScheduler::isWorkerThread() && DecodeScheduler::currentDomain() == DecodeDomain::Audio)
    {
        {
            std::lock_guard lock{m_mutex};
            if (m_closing || m_epoch != epoch || m_state == PlayerState::Error)
                return status;
            m_sourceError = status;
        }
        m_video.wakeVideo(true);
        return status;
    }
    IAudioOutput* output{};
    std::shared_ptr<FFmpegFileSource> file{};
    AudioRouter* router{};
    AudioTrackId trackId{kInvalidAudioTrackId};
    GpuRetirement retire{m_services};
    bool closeVideo{};
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || m_epoch != epoch || m_state == PlayerState::Error)
            return status;
        m_lastStatus = status;
        file = m_fileSource;
        router = m_audio.m_audioRouter;
        trackId = m_audio.m_audioTrackId;
        m_audio.m_clockEnabled = false;
        m_clocks.setPaused(true);
        m_audio.m_pendingAudioFrame.reset();
        m_video.releaseQueuedGpuFramesLocked(false, retire);
        m_video.m_pendingConversion.reset();
        m_video.m_lastPreroll.reset();
        closeVideo = m_video.m_hwSlotHeld || m_counters.hardwareDecode;
        m_video.updateHardwareLocked({});
        m_backpressure = MediaType::Unknown;
        if (file)
            file->setDemandActive(false);
        if (router && trackId != kInvalidAudioTrackId)
        {
            router->setTrackPaused(trackId, true);
            router->advanceMinStreamEpoch(trackId, m_epoch + 1U);
        }
        if (m_playerObserver)
            m_events.push_back({PlayerEventType::Error, PlayerState::Error, epoch, kInvalidPts, status});
        stateLocked(PlayerState::Error);
        output = m_audio.m_audioOutput;
    }
    if (closeVideo)
    {
        std::lock_guard videoLock{m_video.m_videoGate};
        m_video.m_videoDecoder.close();
    }
    if (file)
        file->cancel();
    if (output)
    {
        std::lock_guard outputLock{m_audio.m_outputMutex};
        if (m_audio.outputAttached(output))
            output->abort();
    }
    deliverEvents();
    return status;
}

void PlaybackSession::Impl::resetTracksLocked(GpuRetirement& retire)
{
    m_video.resetLocked(retire);
    m_audio.resetLocked();
    m_pendingVisibleRestore = false;
    m_restoreOnResume = false;
    m_pendingSparseRestore = false;
    m_backpressure = MediaType::Unknown;
    m_eof = false;
    m_sourceError = {};
    m_seekPendingEpoch = kInvalidEpoch;
}

StreamEpoch PlaybackSession::Impl::advanceLocked(double target, SeekMode mode, bool seek, GpuRetirement& retire)
{
    ++m_epoch;
    m_audio.advanceLocked(m_epoch);
    m_silentSeekEpoch = kInvalidEpoch;
    m_video.m_track.m_packets.clearBeforeEpoch(m_epoch);
    resetTracksLocked(retire);
    m_seekTargetSec = target;
    m_video.m_nextVideoPts = target;
    m_seekPrerollTargetSec = mode == SeekMode::Accurate ? target : kInvalidPts;
    m_seekPendingEpoch = seek ? m_epoch : kInvalidEpoch;
    m_video.m_waitingForKeyFrame = true;
    m_video.m_flushVideo = true;
    m_audio.m_flushAudio = true;
    m_clocks.resetForEpoch(m_epoch, target, m_state != PlayerState::Playing);
    return m_epoch;
}

Status PlaybackSession::Impl::openDecoders(const MediaInfo& info, bool audio, bool yieldHardware)
{
    const int threads{codecThreads()};
    if (m_fileSource)
    {
        if (info.hasVideo())
        {
            const Status status{m_video.openVideo(m_fileSource->videoStream(), info.video.fps, threads, yieldHardware)};
            if (!status.ok())
                return status;
        }
        return audio ? m_audio.m_audioDecoder.open(m_fileSource->audioStream(), {}, threads) : Status::Ok();
    }

    if (info.hasVideo())
    {
        const Status status{m_video.openVideo(info.video, info.video.fps, threads, yieldHardware)};
        if (!status.ok())
            return status;
    }
    return audio ? m_audio.m_audioDecoder.open(info.audio, {}, threads) : Status::Ok();
}

bool PlaybackSession::Impl::currentLocked(StreamEpoch epoch) const
{
    return !m_closing && m_epoch == epoch && active(m_state);
}

void PlaybackSession::Impl::finishIfDrained(StreamEpoch epoch)
{
    uint64_t generation{};
    {
        std::lock_guard lock{m_mutex};
        if (!currentLocked(epoch) || m_pendingRateSeek || !m_eof || m_state != PlayerState::Playing
            || !m_video.m_frames.empty() || fileParkedLocked()
            || (m_visible && m_info.hasVideo() && !m_video.m_track.m_drained))
            return;
        generation = m_audio.m_audioGeneration;
    }
    if (!m_audio.drained(epoch, generation))
        return;
    std::lock_guard lock{m_mutex};
    if (currentLocked(epoch) && !m_pendingRateSeek && m_state == PlayerState::Playing && generation == m_audio.m_audioGeneration
        && m_eof && m_video.m_frames.empty() && !fileParkedLocked()
        && (!m_visible || !m_info.hasVideo() || m_video.m_track.m_drained) && (!m_audio.m_audible || m_audio.m_track.m_drained))
    {
        m_audio.m_clockEnabled = false;
        m_clocks.setPaused(true);
        stateLocked(PlayerState::EndOfFile);
    }
}

void PlaybackSession::Impl::prepareVisibleRestoreLocked(double target, GpuRetirement& retire)
{
    if (m_state != PlayerState::Playing || !isValidPts(target))
        return;
    target = std::max(target, m_info.startSec);
    if (m_info.durationSec > 0)
        target = std::min(target, m_info.startSec + m_info.durationSec);
    // Fence old packets immediately. Only the strand submits the seek.
    advanceLocked(target, SeekMode::Accurate, true, retire);
    m_silentSeekEpoch = m_sourceEpoch = m_epoch;
    m_pendingVisibleRestore = true;
    updateFileDemandLocked();
}

void PlaybackSession::Impl::dispatchVisibleRestore()
{
    StreamEpoch epoch{};
    double target{};
    std::shared_ptr<FFmpegFileSource> file{};
    bool flushOutput{};
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || !std::exchange(m_pendingVisibleRestore, false))
            return;
        epoch = m_epoch;
        target = m_seekTargetSec;
        file = m_fileSource;
        flushOutput = m_audio.m_audioOutput != nullptr;
        updateFileDemandLocked();
    }
    // Demux discards older epochs when a user seek overtakes this restore.
    if (flushOutput)
        m_audio.flushOutputCurrentEpoch();
    if (!file)
        return;
    if (!m_services->m_demuxGroup.enqueueSeek(file, target, SeekMode::Accurate, epoch))
    {
        std::unique_lock lock{m_mutex};
        if (!currentLocked(epoch))
            return;
        resumeAfterFailedRestoreLocked(file->currentEpoch());
        if (updateFileDemandLocked())
        {
            lock.unlock();
            m_services->m_demuxGroup.wake(file);
        }
    }
    m_audio.wakeAudio();
}

void PlaybackSession::Impl::restoreSparsePlayback()
{
    double target{};
    StreamEpoch epoch{};
    {
        std::lock_guard lock{m_mutex};
        if (m_closing || m_state != PlayerState::Playing || !std::exchange(m_pendingSparseRestore, false))
            return;
        target = m_clocks.masterTimeSec();
        epoch = m_epoch;
    }
    seek(target, SeekMode::Accurate, false, true, epoch);
}

void PlaybackSession::Impl::resumeAfterFailedRestoreLocked(StreamEpoch sourceEpoch)
{
    m_sourceEpoch = sourceEpoch;
    m_seekPendingEpoch = kInvalidEpoch;
    m_silentSeekEpoch = kInvalidEpoch;
    m_seekPrerollTargetSec = kInvalidPts;
}

Status PlaybackSession::Impl::seek(double target, SeekMode mode, bool replay, bool silent, StreamEpoch restoreEpoch)
{
    StreamEpoch epoch{};
    bool paused{};
    bool failed{false};
    StreamEpoch previousSourceEpoch{};
    Status failure{};
    std::shared_ptr<IMediaSource> source{};
    std::shared_ptr<FFmpegFileSource> file{};
    IAudioOutput* output{};
    GpuRetirement retire{m_services};
    {
        std::lock_guard controlLock{m_controlMutex};
        {
            std::lock_guard lock{m_mutex};
            // The control lock serializes the rate change with this seek. Clear the
            // fence before any early return, under the same lock as advanceLocked.
            m_pendingRateSeek = false;
            if (restoreEpoch != kInvalidEpoch && (m_epoch != restoreEpoch || !m_visible || m_audio.m_audible
                || m_counters.decodeTier == DecodeTier::Suspended || m_counters.decodeTier == DecodeTier::KeyFrameOnly))
                return Status::Ok();
            if (!m_closing && m_source && m_live)
                return Status::Error(ErrorCode::NotSupported, "Live source is not seekable");
            if (m_closing || !m_source || !std::isfinite(target) || (!active(m_state) && m_state != PlayerState::EndOfFile))
                return Status::Error(ErrorCode::InvalidArgument, "Invalid seek request");
            if (!m_seekable)
                return Status::Error(ErrorCode::NotSupported, "Source is not seekable");
            target = std::max(target, m_info.startSec);
            if (m_info.durationSec > 0)
                target = std::min(target, m_info.startSec + m_info.durationSec);
            const bool fromEnd{m_state == PlayerState::EndOfFile};
            if (replay && !fromEnd)
                return m_replayEpoch == m_epoch ? Status::Ok()
                    : Status::Error(ErrorCode::InvalidArgument, "Replay requires end of file");
            paused = m_state == PlayerState::Paused || (fromEnd && !replay);
            epoch = advanceLocked(target, mode, true, retire);
            if (replay)
            {
                m_replayEpoch = epoch;
                m_cycleStart = m_counters;
                m_video.m_cycleCorrectionSec = 0.0;
                m_video.m_nextCorrection = Clock::now() + kCorrectionInterval;
            }
            if (silent)
            {
                m_silentSeekEpoch = epoch;
                // Audio routing may resync during pause. No video consumer
                // is waiting for a landing frame for this internal seek.
                if (paused)
                    m_seekPendingEpoch = kInvalidEpoch;
            }
            if (fromEnd)
            {
                stateLocked(paused ? PlayerState::Paused : PlayerState::Playing);
                m_clocks.setPaused(paused);
            }
            m_audio.m_clockEnabled = !paused && m_audio.m_audible;
            previousSourceEpoch = std::exchange(m_sourceEpoch, epoch);
            file = m_fileSource;
            updateFileDemandLocked();
            source = m_source;
            output = m_audio.m_audioOutput;
        }
        if (output)
            m_audio.flushOutputCurrentEpoch(paused);
        if (file)
        {
            if (!m_services->m_demuxGroup.enqueueSeek(file, target, mode, epoch))
            {
                failed = true;
                failure = Status::Error(ErrorCode::Aborted, "Demux pool stopped");
            }
        }
        else
        {
            const Status status{source->requestSeek(target, mode, epoch)};
            if (!status.ok())
            {
                failed = true;
                failure = status;
            }
        }
    }
    {
        std::lock_guard lock{m_mutex};
        if (m_epoch == epoch && !failed)
            completeParkedSeekLocked();
        else if (m_epoch == epoch && failed && silent)
            resumeAfterFailedRestoreLocked(previousSourceEpoch);
    }
    deliverEvents();
    if (failed)
        return silent ? failure : fail(failure, epoch);
    wake(true);
    return Status::Ok();
}

void PlaybackSession::Impl::finishOrDeferClose() noexcept
{
    {
        std::lock_guard lock{m_mutex};
        if (m_calls || m_delivering)
        {
            // The last Call or observer exit claims this under the same lock.
            m_deferredClose = true;
            return;
        }
    }
    finishClose();
}

PlaybackSession::PlaybackSession(FactoryKey, std::shared_ptr<EngineRuntimeInternal> runtime)
    : m_impl{std::make_shared<Impl>(std::move(runtime))}
{
}

PlaybackSession::~PlaybackSession()
{
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_asyncCloseRequested || m_impl->m_closeComplete)
            return;
    }
    close();
}

Status PlaybackSession::open(const std::string& url, IAudioOutput* audioOutput,
                             std::shared_ptr<IPlayerObserver> observer)
{
    return openSource({}, &url, audioOutput, observer, false, false);
}

Status PlaybackSession::openForPlayer(const std::string& url, bool hasVideoSink, IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer)
{
    return openSource({}, &url, audioOutput, observer, true, hasVideoSink);
}

bool PlaybackSession::prepareOpen(uint64_t& observedCloseEpoch)
{
    if (!m_impl || !m_impl->m_services)
        return false;
    {
        std::lock_guard lock{m_impl->m_mutex};
        observedCloseEpoch = m_impl->m_closeEpoch;
        if (!m_impl->m_closing && m_impl->m_state == PlayerState::Idle && !m_impl->m_source)
            return true;
    }
    close();
    std::lock_guard lock{m_impl->m_mutex};
    observedCloseEpoch = m_impl->m_closeEpoch;
    return m_impl->m_closeComplete;
}

Status PlaybackSession::openWithSource(std::shared_ptr<IMediaSource> source, IAudioOutput* audioOutput,
                                       std::shared_ptr<IPlayerObserver> observer)
{
    if (!source)
        return Status::Error(ErrorCode::InvalidArgument, "Missing media source");
    return openSource(std::move(source), nullptr, audioOutput, observer, false, false);
}

Status PlaybackSession::openSource(std::shared_ptr<IMediaSource> source, const std::string* url,
                                   IAudioOutput* audioOutput, const std::shared_ptr<IPlayerObserver>& observer,
                                   bool requireOutputs, bool hasVideoSink)
{
    GpuRetirement retire{m_impl->m_services};
    Impl::Opening opening{*m_impl};
    uint64_t observedCloseEpoch{};
    if (!opening.m_acquired || !prepareOpen(observedCloseEpoch))
        return Status::Error(ErrorCode::Aborted, "Concurrent session transition");
    Impl::Call call{m_impl, true, observedCloseEpoch};
    if (!call)
        return Status::Error(ErrorCode::Aborted, "Session or runtime closing");
    if (url)
    {
        auto file{std::make_shared<FFmpegFileSource>()};
        DemuxerOpenOptions options{};
        options.cancelFlag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard lock{m_impl->m_mutex};
            if (m_impl->m_closing)
                return Status::Error(ErrorCode::Aborted, "Session closing");
            m_impl->m_openCancel = options.cancelFlag;
        }
        Status status{m_impl->m_services->m_demuxGroup.open(file, *url, options)};
        {
            std::lock_guard lock{m_impl->m_mutex};
            m_impl->m_openCancel.reset();
            if (m_impl->m_closing)
                return Status::Error(ErrorCode::Aborted, "Session closing");
        }
        if (status.ok() && requireOutputs)
        {
            const MediaInfo info{file->mediaInfo()};
            if ((info.hasVideo() && !hasVideoSink) || (info.hasAudio() && !audioOutput))
                status = Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");
        }
        if (!status.ok())
        {
            {
                std::lock_guard lock{m_impl->m_mutex};
                m_impl->m_epoch = kInvalidEpoch;
                m_impl->m_info = {};
                m_impl->m_counters = {};
                m_impl->m_cycleStart = {};
                m_impl->m_clocks.resetForEpoch(kInvalidEpoch);
                m_impl->m_playerObserver = observer;
            }
            return m_impl->rollbackOpen(status, kInvalidEpoch);
        }
        source = std::move(file);
    }
    const SourceCapabilities capabilities{source->capabilities()};
    const std::shared_ptr<FFmpegFileSource> scheduled{std::dynamic_pointer_cast<FFmpegFileSource>(source)};
    if (capabilities.deliveryMode == SourceDeliveryMode::PullBatch && !scheduled)
        return m_impl->rollbackOpen(Status::Error(ErrorCode::NotSupported, "Unsupported pull source"), kInvalidEpoch);
    const MediaInfo info{source->mediaInfo()};
    if (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync)
        audioOutput = nullptr;
    const std::weak_ptr<Impl> weak{m_impl};
    const auto run{[weak](bool audio) {
        if (const std::shared_ptr<Impl> impl{weak.lock()})
        {
            try
            {
                impl->m_services->scheduleResourceSample();
                if (audio)
                    impl->m_audio.runQuantum();
                else
                    impl->m_video.runQuantum();
            }
            catch (const std::exception& error)
            {
                StreamEpoch epoch{};
                {
                    std::lock_guard lock{impl->m_mutex};
                    epoch = impl->m_epoch;
                }
                impl->fail(Status::Error(ErrorCode::InternalError, error.what()), epoch);
            }
        }
    }};
    auto strand{std::make_shared<DecodeStrand>([run] { run(false); })};
    std::shared_ptr<DecodeStrand> audioStrand{};
    if (info.hasAudio() || capabilities.deliveryMode == SourceDeliveryMode::PushAsync)
        audioStrand = std::make_shared<DecodeStrand>([run] { run(true); });
    {
        std::scoped_lock lock{m_impl->m_services->m_mutex, m_impl->m_mutex};
        if (m_impl->m_services->m_shuttingDown || m_impl->m_closing || m_impl->m_source)
            return Status::Error(ErrorCode::Aborted, "Concurrent session transition");
        m_impl->m_video.m_legacyVideoSink = requireOutputs && hasVideoSink;
        if (!std::exchange(m_impl->m_counted, true))
            ++m_impl->m_services->m_activeSessions;
        m_impl->m_source = source;
        m_impl->m_fileSource = scheduled;
        m_impl->m_info = info;
        m_impl->m_playerObserver = observer;
        m_impl->m_audio.m_audioRouter = (audioOutput || (!info.hasAudio() && capabilities.deliveryMode != SourceDeliveryMode::PushAsync))
            ? nullptr
            : m_impl->m_services->m_audioRouter.get();
        m_impl->m_audio.m_audioRequested = audioOutput != nullptr;
        m_impl->m_audio.m_audible = info.hasAudio() && m_impl->m_audio.m_audioRequested;
        m_impl->m_configReceived = false;
        m_impl->m_video.m_failedDeviceGeneration.reset();
        m_impl->m_live = capabilities.isLive;
        if (m_impl->m_live)
            m_impl->m_playbackRate = kDefaultPlaybackRate;
        m_impl->m_clocks.setRate(m_impl->m_playbackRate);
        m_impl->m_audio.m_reconfigureAudioTempo = true;
        m_impl->m_seekable = capabilities.seekable && !capabilities.isLive;
        m_impl->m_lastStatus = {};
        m_impl->m_epoch = kInitialEpoch;
        m_impl->m_sourceEpoch = kInitialEpoch;
        m_impl->m_liveAnchor = kInvalidPts;
        m_impl->m_configEpoch = 0;
        m_impl->m_counters = {};
        m_impl->m_cycleStart = {};
        m_impl->m_video.m_cycleCorrectionSec = 0.0;
        m_impl->m_video.m_nextCorrection = Clock::now() + kCorrectionInterval;
        m_impl->m_replayEpoch = kInvalidEpoch;
        m_impl->m_silentSeekEpoch = kInvalidEpoch;
        m_impl->m_backpressure = MediaType::Unknown;
        m_impl->m_audio.m_legacyBusy = false;
        m_impl->m_video.m_nextVideoPts = info.startSec;
        m_impl->m_seekTargetSec = info.startSec;
        m_impl->m_seekPrerollTargetSec = kInvalidPts;
        m_impl->m_clocks.resetForEpoch(kInitialEpoch, info.startSec, true);
        m_impl->m_video.m_waitingForKeyFrame = capabilities.isLive && info.hasVideo();
        m_impl->m_video.m_flushVideo = false;
        m_impl->m_audio.m_flushAudio = false;
        m_impl->m_audio.m_reconfigureAudio = false;
        m_impl->m_video.m_reconfigureVideo = false;
        m_impl->m_audio.m_legacyResult.reset();
        m_impl->resetTracksLocked(retire);
        m_impl->m_budgetRoutes = m_impl->visibleRoutes();
        m_impl->m_budgetPressure = m_impl->m_services->m_resourceMonitor.cachedMemoryPressure();
        const base::PacketQueueLimits limits{m_impl->queueLimitsLocked()};
        const base::PacketQueueOverflowPolicy policy{capabilities.isLive ? base::PacketQueueOverflowPolicy::DropToNextKeyFrame : base::PacketQueueOverflowPolicy::RejectWhenFull};
        m_impl->m_video.m_track.m_packets.reset(limits, policy);
        m_impl->m_audio.m_track.m_packets.reset(limits, policy);
        m_impl->m_video.m_frameCapacity = ResourceMonitor::frameRingDepth(m_impl->m_budgetRoutes);
        strand->setPriority(m_impl->m_video.m_priority.load());
        std::atomic_store(&m_impl->m_video.m_strand, strand);
        std::atomic_store(&m_impl->m_audio.m_audioStrand, audioStrand);
    }

    Status status{};
    {
        std::lock_guard videoLock{m_impl->m_video.m_videoGate};
        status = m_impl->openDecoders(info, info.hasAudio() && audioOutput);
    }
    if (!status.ok())
    {
        return m_impl->rollbackOpen(status, kInitialEpoch);
    }
    if (audioOutput)
    {
        {
            std::lock_guard lock{m_impl->m_mutex};
            m_impl->m_audio.m_audioOutput = audioOutput;
        }
        status = audioOutput->open(AudioSpec{}, [weak](double pts, StreamEpoch epoch) {
            const std::shared_ptr<Impl> impl{weak.lock()};
            if (!impl || impl->m_closing || !impl->m_audio.m_clockEnabled)
                return;
            impl->m_clocks.m_audioClock.setPts(pts, epoch);
            ++impl->m_audio.m_outputTicks;
            impl->m_audio.wakeAudio();
        });
        if (!status.ok())
        {
            return m_impl->rollbackOpen(status, kInitialEpoch);
        }
        if (m_impl->m_closing)
            return m_impl->rollbackOpen(Status::Error(ErrorCode::Aborted, "Session closing"), kInitialEpoch);
        audioOutput->setDrainCallback([weak](StreamEpoch epoch) {
            if (const std::shared_ptr<Impl> impl{weak.lock()}; impl && !impl->m_closing && impl->m_clocks.m_audioClock.epoch() == epoch)
                impl->m_audio.wakeAudio();
        });
    }
    if (!m_impl->m_closing)
        status = source->attachSink(m_impl.get(), kInitialEpoch);
    bool aborted{};
    StreamEpoch attachedEpoch{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        attachedEpoch = m_impl->m_epoch;
        aborted = m_impl->m_closing || m_impl->m_source != source;
        if (!aborted && status.ok())
        {
            status = m_impl->m_lastStatus;
            if (status.ok())
                m_impl->stateLocked(PlayerState::Opened);
        }
    }
    if (aborted)
        status = Status::Error(ErrorCode::Aborted, "Session closing");
    if (!status.ok())
    {
        return m_impl->rollbackOpen(status, attachedEpoch);
    }
    m_impl->deliverEvents();
    return Status::Ok();
}

Status PlaybackSession::start()
{
    Impl::Call call{m_impl};
    if (!m_impl->m_services)
        return Status::Error(ErrorCode::InvalidArgument, "Session unavailable");
    IAudioOutput* output{};
    std::shared_ptr<FFmpegFileSource> file{};
    {
        std::scoped_lock lock{m_impl->m_services->m_mutex, m_impl->m_mutex};
        if (m_impl->m_services->m_shuttingDown)
            return Status::Error(ErrorCode::Aborted, "Runtime stopped");
        if (!call || m_impl->m_closing || m_impl->m_state != PlayerState::Opened)
            return Status::Error(ErrorCode::InvalidArgument, "Player must be opened before start");
        output = m_impl->m_audio.m_audioOutput;
        file = m_impl->m_fileSource;
        m_impl->m_clocks.resetForEpoch(m_impl->m_epoch,
            isValidPts(m_impl->m_liveAnchor) ? m_impl->m_liveAnchor : m_impl->m_info.startSec,
            false);
        m_impl->m_audio.m_clockEnabled = m_impl->m_audio.m_audible;
    }
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_audio.m_outputMutex};
        if (m_impl->m_audio.outputAttached(output))
            output->start();
    }
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::Aborted, "Session closing");
        m_impl->stateLocked(PlayerState::Playing);
        m_impl->updateFileDemandLocked();
    }
    m_impl->deliverEvents();
    if (file && !m_impl->m_closing)
        m_impl->m_services->m_demuxGroup.addSource(file, file->currentEpoch());
    m_impl->restoreSparsePlayback();
    m_impl->wake();
    return Status::Ok();
}

Status PlaybackSession::pause()
{
    GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    IAudioOutput* output{};
    std::optional<double> previewTarget{};
    SeekMode previewMode{SeekMode::Accurate};
    {
        // Fence the running seek before a decoder can publish its next frame.
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::InvalidArgument, "Session closing");
        if (m_impl->m_state == PlayerState::Paused)
            return Status::Ok();
        if (m_impl->m_state != PlayerState::Playing)
            return Status::Error(ErrorCode::InvalidArgument, "Session is not playing");
        m_impl->m_audio.m_clockEnabled = false;
        m_impl->m_clocks.setPaused(true);
        if (m_impl->m_audio.m_audioRouter && m_impl->m_audio.m_audioTrackId != kInvalidAudioTrackId)
            m_impl->m_audio.m_audioRouter->setTrackPaused(m_impl->m_audio.m_audioTrackId, true);
        m_impl->stateLocked(PlayerState::Paused);
        // Player's CPU video sink has a dedicated preview consumer. Reissue
        // its interrupted request as a paused seek after fencing playback.
        if (m_impl->m_video.m_legacyVideoSink && m_impl->m_seekPendingEpoch == m_impl->m_epoch
            && m_impl->m_silentSeekEpoch != m_impl->m_epoch)
        {
            previewTarget = m_impl->m_seekTargetSec;
            if (!isValidPts(m_impl->m_seekPrerollTargetSec))
                previewMode = SeekMode::KeyFrame;
        }
        else if (m_impl->m_video.m_legacyVideoSink && m_impl->m_video.m_landing
                 && m_impl->m_counters.presentedVideoFrames && !m_impl->m_video.m_frames.empty())
            previewTarget = m_impl->m_video.m_frames.front().ptsSec;
        m_impl->m_seekPendingEpoch = kInvalidEpoch;
        m_impl->m_silentSeekEpoch = kInvalidEpoch;
        if (m_impl->m_counters.presentedVideoFrames > 0U)
            m_impl->m_video.m_landing = false;
        m_impl->m_video.releaseQueuedGpuFramesLocked(true, retire);
        output = m_impl->m_audio.m_audioOutput;
    }
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_audio.m_outputMutex};
        if (m_impl->m_audio.outputAttached(output))
            output->setPaused(true);
    }
    m_impl->deliverEvents();
    if (previewTarget && state() == PlayerState::Paused)
        return m_impl->seek(*previewTarget, previewMode, false);
    return Status::Ok();
}

Status PlaybackSession::replay()
{
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    std::lock_guard controlLock{m_impl->m_controlMutex};
    double start{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        start = m_impl->m_info.startSec;
    }
    return m_impl->seek(start, SeekMode::Accurate, true);
}

Status PlaybackSession::resume()
{
    GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    IAudioOutput* output{};
    double startSec{kInvalidPts};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::InvalidArgument, "Session closing");
        if (m_impl->m_state == PlayerState::Playing)
            return Status::Ok();
        if (m_impl->m_state == PlayerState::EndOfFile)
            startSec = m_impl->m_info.startSec;
        else
        {
            if (m_impl->m_state != PlayerState::Paused)
                return Status::Error(ErrorCode::InvalidArgument, "Session is not paused");
            m_impl->m_clocks.setPaused(false);
            m_impl->m_audio.m_lastAudioSyncSec = kInvalidPts;
            if (m_impl->m_audio.m_audioRouter && m_impl->m_audio.m_audioTrackId != kInvalidAudioTrackId)
                m_impl->m_audio.m_audioRouter->setTrackPaused(m_impl->m_audio.m_audioTrackId, false);
            m_impl->m_audio.m_audioBlockedAt.reset();
            m_impl->m_audio.m_clockEnabled = m_impl->m_audio.m_audible;
            m_impl->stateLocked(PlayerState::Playing);
            if (m_impl->m_restoreOnResume && m_impl->m_visible)
                m_impl->prepareVisibleRestoreLocked(m_impl->m_clocks.masterTimeSec(), retire);
            output = m_impl->m_audio.m_audioOutput;
        }
    }
    if (isValidPts(startSec))
        return m_impl->seek(startSec, SeekMode::Accurate, true);
    if (output)
    {
        std::lock_guard outputLock{m_impl->m_audio.m_outputMutex};
        if (m_impl->m_audio.outputAttached(output))
            output->setPaused(false);
    }
    m_impl->restoreSparsePlayback();
    m_impl->deliverEvents();
    m_impl->wake();
    return Status::Ok();
}

Status PlaybackSession::seek(double targetSec, SeekMode mode)
{
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    return m_impl->seek(targetSec, mode, false);
}

void PlaybackSession::close() noexcept
{
    closeImpl(false);
}

void PlaybackSession::closeAsync() noexcept
try
{
    if (!m_impl || !m_impl->m_services)
        return;
    const std::shared_ptr<PlaybackSession> self{weak_from_this().lock()};
    const std::shared_ptr<Impl> impl{m_impl};
    std::shared_ptr<IPlayerObserver> observer{};
    AudioRouter* router{};
    AudioTrackId track{kInvalidAudioTrackId};
    {
        std::unique_lock lock{impl->m_mutex};
        ++impl->m_closeEpoch;
        if (impl->m_closing.exchange(true))
            return;
        if (impl->m_openCancel)
            impl->m_openCancel->store(true, std::memory_order_release);
        observer = std::move(impl->m_playerObserver);
        impl->m_events.clear();
        router = impl->m_audio.m_audioRouter;
        track = std::exchange(impl->m_audio.m_audioTrackId, kInvalidAudioTrackId);
        impl->stopDecodeLocked();
        impl->m_asyncCloseRequested = true;
        impl->m_closeComplete = false;
        impl->m_closeOwner = std::this_thread::get_id();
        impl->publishChanges(lock);
    }
    if (router && track != kInvalidAudioTrackId)
        router->retireTrackAsync(track);
    observer.reset();
    {
        std::lock_guard lock{impl->m_mutex};
        impl->m_closeOwner = {};
    }
    // post() also catches allocation failures. Keep the public session in the
    // runtime registry until teardown finishes, even after the UI drops it.
    if (!impl->m_services->m_closeDispatcher.post(impl.get(), [self, impl] { impl->finishClose(); }))
        impl->finishOrDeferClose();
}
catch (...) {}

void PlaybackSession::closeImpl(bool detachPlayer, bool requestOnly) noexcept
try
{
    if (!m_impl || !m_impl->m_services)
        return;
    const bool worker{requestOnly || detachPlayer || EngineRuntimeInternal::inCallback()};
    std::shared_ptr<IPlayerObserver> detached{};
    {
        std::unique_lock lock{m_impl->m_mutex};
        ++m_impl->m_closeEpoch;
        if (m_impl->m_openCancel)
            m_impl->m_openCancel->store(true, std::memory_order_release);
        if (detachPlayer)
        {
            detached = std::move(m_impl->m_playerObserver);
            m_impl->m_events.clear();
        }
        if (m_impl->m_closing.exchange(true))
        {
            if (requestOnly)
                return;
            if (detachPlayer)
            {
                lock.unlock();
                m_impl->m_audio.retireOutput();
                return;
            }
            if (m_impl->m_closeComplete && m_impl->m_state == PlayerState::Error)
                m_impl->stateLocked(PlayerState::Stopped);
            if (!m_impl->m_calls && !m_impl->m_delivering && std::exchange(m_impl->m_deferredClose, false))
            {
                lock.unlock();
                m_impl->finishClose();
                return;
            }
            const ThreadId self{std::this_thread::get_id()};
            if (m_impl->m_closeOwner == self || worker)
                return;
            if (m_impl->m_closeComplete)
                return;
            const uint64_t targetCompleted{m_impl->m_closeCompletedEpoch + 1U};
            m_impl->m_closeDone.wait(lock, [this, targetCompleted] {
                return m_impl->m_closeCompletedEpoch >= targetCompleted;
            });
            return;
        }
        m_impl->stopDecodeLocked();
        m_impl->m_closeComplete = false;
        m_impl->m_closeOwner = worker ? ThreadId{} : std::this_thread::get_id();
        m_impl->publishChanges(lock);
    }
    const std::shared_ptr<Impl> impl{m_impl};
    if (detachPlayer)
        impl->m_audio.retireOutput();
    // A callback can close itself or a different in-flight session. Waiting
    // on either here can deadlock the whole pool. Pin the implementation
    // until the independent runtime dispatcher has retired the strand.
    if (worker)
    {
        if (impl->m_services->m_closeDispatcher.post(impl.get(), [impl] { impl->finishClose(); }))
            return;
        // A rejected post cannot wait on the very Call/observer that asked
        // for close. Its last exit owns the fallback, outside the session lock.
        impl->finishOrDeferClose();
        return;
    }
    impl->finishClose();
}
catch (...) {}

void PlaybackSession::Impl::finishClose() noexcept
{
    try
    {
        {
            std::shared_ptr<IMediaSource> source{};
            std::shared_ptr<FFmpegFileSource> file{};
            AudioRouter* router{};
            AudioTrackId trackId{kInvalidAudioTrackId};
            {
                std::unique_lock lock{m_mutex};
                m_closeOwner = std::this_thread::get_id();
                // Cancel outside the lock before waiting for an in-flight attach.
                source = m_source;

                lock.unlock();
                if (source)
                    source->cancel();
                lock.lock();
                m_idle.wait(lock, [this] { return !m_calls && !m_delivering; });
                m_audio.m_clockEnabled = false;
                m_clocks.setPaused(true);
                file = m_fileSource;
                router = m_audio.m_audioRouter;
                trackId = m_audio.m_audioTrackId;
            }
            try { m_audio.retireOutput(); } catch (...) {}
            if (source)
            {
                try
                {
                    if (file)
                        m_services->m_demuxGroup.removeSource(file);
                }
                catch (...) {}
                try { source->detachSinkIf(this); } catch (...) {}
            }
            const std::shared_ptr<DecodeStrand> strand{std::atomic_exchange(&m_video.m_strand, std::shared_ptr<DecodeStrand>{})};
            const std::shared_ptr<DecodeStrand> audioStrand{std::atomic_exchange(&m_audio.m_audioStrand, std::shared_ptr<DecodeStrand>{})};
            try { if (strand) strand->close(); } catch (...) {}
            try { if (audioStrand) audioStrand->close(); } catch (...) {}
            try { if (router && trackId != kInvalidAudioTrackId) router->unregisterTrack(trackId); } catch (...) {}
            try { m_video.m_videoDecoder.close(); } catch (...) {}
            try { m_audio.m_audioDecoder.close(); } catch (...) {}
            try { m_audio.m_audioStretcher.reset(); } catch (...) {}
            GpuRetirement retire{m_services};
            try
            {
                std::lock_guard lock{m_mutex};
                m_video.releaseQueuedGpuFramesLocked(false, retire);
                m_video.updateHardwareLocked({});
                m_pendingSparseRestore = false;
                m_pendingVisibleRestore = false;
                m_restoreOnResume = false;
                m_video.m_reopenAfterYield = false;
                m_video.m_yieldTo.reset();
                m_video.m_checkFocus = false;
                m_video.m_legacyVideoSink = false;
                m_audio.m_audioOutput = nullptr;
                m_audio.m_audioRouter = nullptr;
                m_audio.m_audioTrackId = kInvalidAudioTrackId;
                m_fileSource.reset();
                m_source.reset();
                m_video.m_retiredVideo.reset();
                m_video.m_frames.clear();
                m_video.m_pendingConversion.reset();
                m_video.m_lastPreroll.reset();
                m_audio.m_pendingAudioFrame.reset();
                m_video.m_track.m_packets.clear();
                m_audio.m_track.m_packets.clear();
                m_audio.m_audioHistory.clear();
                m_audio.m_audioHistoryBytes = 0;
                m_backpressure = MediaType::Unknown;
                m_counters.audioState = AudioActivationState::Dormant;
                if (!std::exchange(m_rollingBack, false) && m_state != PlayerState::Idle)
                    stateLocked(PlayerState::Stopped);
            }
            catch (...) {}
        }
        deliverEvents(true);
    }
    catch (...)
    {
        // Notification allocation or a backend failure must not strand waiters.
    }
    std::shared_ptr<IPlayerObserver> detached{};
    try
    {
        std::lock_guard lock{m_mutex};
        detached = std::move(m_playerObserver);
        ++m_closeEpoch;
        m_closeOwner = {};
        m_closeComplete = true;
        ++m_closeCompletedEpoch;
    }
    catch (...)
    {
        // A failed native mutex cannot be used to publish session state.
    }
    m_closeDone.notify_all();
}

void PlaybackSession::setAudioAudible(bool audible) noexcept
{
    m_impl->m_audio.setDemand(audible);
}

PolledVideoFrame PlaybackSession::pollDueFrame(double steadyNowSec)
{
    return m_impl->m_video.pollDue(steadyNowSec);
}

Status PlaybackSession::switchStreamProfile(StreamProfile profile)
{
    GpuRetirement retire{m_impl->m_services};
    Impl::Call call{m_impl};
    if (!call)
        return Status::Error(ErrorCode::InvalidArgument, "Session closing");
    std::lock_guard controlLock{m_impl->m_controlMutex};
    std::shared_ptr<IMediaSource> source{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        source = m_impl->m_source;
    }
    if (!source || m_impl->m_closing)
        return Status::Error(ErrorCode::InvalidArgument, "Session is not open");
    if (!source->capabilities().supportsSubStream)
        return Status::Error(ErrorCode::NotSupported, "Source has no alternate profile");
    StreamEpoch requested{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        requested = m_impl->m_epoch + 1U;
    }
    const Status status{source->switchProfile(profile, requested)};
    if (!status.ok())
        return status;
    IAudioOutput* output{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_closing)
            return Status::Error(ErrorCode::Aborted, "Session closing");
        // A synchronous configuration callback may already have advanced it.
        if (m_impl->m_epoch < requested)
        {
            m_impl->advanceLocked(m_impl->m_clocks.masterTimeSec(), SeekMode::KeyFrame, false, retire);
            output = m_impl->m_audio.m_audioOutput;
        }
        m_impl->m_sourceEpoch = requested;
    }
    if (output)
        m_impl->m_audio.flushOutputCurrentEpoch();
    m_impl->wake(true);
    return status;
}

PlayerState PlaybackSession::state() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_state;
}

bool PlaybackSession::isFinished() const noexcept
{
    const PlayerState current{state()};
    return current == PlayerState::EndOfFile || current == PlayerState::Stopped || current == PlayerState::Error;
}

MediaInfo PlaybackSession::mediaInfo() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_info;
}

void PlaybackSession::addRuntimeStats(EngineRuntimeStats& result) const
{
    std::lock_guard lock{m_impl->m_mutex};
    if (!m_impl->m_counted)
        return;
    ++result.activeSessions;
    if (m_impl->m_visiblePlayingCounted)
        ++result.visibleSessions;
    // A retired decoder still reserves capacity until its strand closes the
    // codec. It is no longer an active hardware route for the UI.
    if (m_impl->m_visible && m_impl->m_counters.hardwareDecode && m_impl->m_video.m_hwSlotHeld)
        ++result.activeHwSessions;
    if (m_impl->m_counters.decodeTier == DecodeTier::DropNonRef || m_impl->m_counters.decodeTier == DecodeTier::KeyFrameOnly)
        ++result.degradedSessionCount;
    result.totalQueuedPacketBytes += m_impl->m_video.m_track.m_packets.stats().bytes + m_impl->m_audio.m_track.m_packets.stats().bytes;
}

PlaybackSessionStats PlaybackSession::stats() const
{
    std::lock_guard lock{m_impl->m_mutex};
    PlaybackSessionStats result{m_impl->m_counters};
    result.cycleDecodedVideoFrames = result.decodedVideoFrames - m_impl->m_cycleStart.decodedVideoFrames;
    result.cyclePresentedVideoFrames = result.presentedVideoFrames - m_impl->m_cycleStart.presentedVideoFrames;
    result.cycleDroppedVideoFrames = result.droppedVideoFrames - m_impl->m_cycleStart.droppedVideoFrames;
    result.cycleDecodedAudioFrames = result.decodedAudioFrames - m_impl->m_cycleStart.decodedAudioFrames;
    result.streamEpoch = m_impl->m_epoch;
    result.audioGeneration = m_impl->m_audio.m_audioGeneration;
    result.visible = m_impl->m_visible;
    result.hardwareDecode = result.hardwareDecode && m_impl->m_visible && !m_impl->m_closing;
    result.masterClockSec = m_impl->m_audio.presentationClockLocked();
    result.playbackRate = m_impl->m_playbackRate;
    const base::PacketQueueStats video{m_impl->m_video.m_track.m_packets.stats()};
    const base::PacketQueueStats audio{m_impl->m_audio.m_track.m_packets.stats()};
    result.queuedPacketItems = video.items + audio.items;
    result.queuedPacketBytes = video.bytes + audio.bytes;
    result.queuedDurationUs = video.durationUs + audio.durationUs;
    result.droppedStalePackets += video.droppedStaleEpoch + audio.droppedStaleEpoch;
    result.droppedOverflowPackets += video.droppedOverflow + audio.droppedOverflow;
    return result;
}

Status PlaybackSession::status() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_lastStatus;
}
} // namespace mymedia::engine
