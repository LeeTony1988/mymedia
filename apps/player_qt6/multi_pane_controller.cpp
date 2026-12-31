#include "multi_pane_controller.h"
#include <mymedia/engine/interfaces.h>
#include <mymedia/engine/playback_session.h>
#include <QDebug>
#include <QFileInfo>
#include <QMetaObject>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <chrono>
#include "host_d3d11.h"
#include "i18n_manager.h"
#include "playlist_model.h"
#include "system_fonts.h"
#include "video_item.h"
#include "vsync_scheduler.h"

namespace
{
using mymedia::engine::AudioMixMode;
using mymedia::engine::AudioRouter;
using mymedia::engine::AudioTrackId;
using mymedia::engine::kInvalidAudioTrackId;
constexpr int kFocusOnly{static_cast<int>(AudioMixMode::FocusOnly)};
constexpr int kMixAll{static_cast<int>(AudioMixMode::MixAll)};
constexpr int kLoopPlaylist{1};
constexpr int kLoopSingle{2};
constexpr int kLoopModes{AppConfig::kMaxLoopMode + 1};
constexpr int kNoPane{-1};
constexpr int kForceHw{1};
constexpr int kForceSw{2};
constexpr int kForceFull{1};
constexpr int kForceKeyframes{2};
constexpr int kForcePaused{3};
constexpr double kBytesPerKiB{1024.0};
constexpr double kBytesPerMiB{kBytesPerKiB * kBytesPerKiB};
constexpr int kPercent{100};
constexpr int kDeviceRecoveryCooldownMs{60000};
constexpr int kCentiseconds{100};
constexpr int kSecondsPerMinute{60};
constexpr int kClockDigits{2};
constexpr int kRatePrecision{1};
constexpr int kPlaybackRatePrecision{2};
constexpr double kMillisecondsPerSecond{1000.0};
constexpr double kNeutralGain{1.0};
constexpr double kGainBoostMultiplier{2.0};
constexpr int kDeviceDrainIntervalMs{10};
constexpr int kDeviceDrainChecks{100};

double effectiveGain(double gain, bool boosted) noexcept
{
    return gain * (boosted ? kGainBoostMultiplier : kNeutralGain);
}

bool networkUrl(const QString& path)
{
    return path.contains("://") && !QUrl{path}.isLocalFile();
}

QString mediaPath(const QUrl& url)
{
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

QString tierName(mymedia::engine::DecodeTier tier)
{
    using mymedia::engine::DecodeTier;
    switch (tier)
    {
    case DecodeTier::DropNonRef:
        return PlayerKeys::kDropNonRef;
    case DecodeTier::KeyFrameOnly:
        return PlayerKeys::kKeyFrameOnly;
    case DecodeTier::Suspended:
        return PlayerKeys::kSuspended;
    default:
        return PlayerKeys::kFull;
    }
}

mymedia::engine::HwDecodePreference engineHwPreference(int value)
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

mymedia::engine::DecodeTierPolicy engineTierPolicy(int value)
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
} // namespace

struct MultiPaneController::PaneObserver final : mymedia::engine::IPlayerObserver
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

MultiPaneController::MultiPaneController(HostD3D11Device* host, QObject* parent)
    : MultiPaneController{nullptr, nullptr, host, false, parent}
{
}

MultiPaneController::MultiPaneController(AppConfigStore* store, I18nManager* i18n, HostD3D11Device* host, bool autoExit, QObject* parent)
    : QObject{parent}, m_audioDevice{std::make_unique<mymedia::audio_sdl::SdlAudioDevice>()}, m_scheduler{std::make_unique<VsyncScheduler>(nullptr, this).release()}, m_hostDevice{host}, m_store{store}, m_i18n{i18n}, m_autoExit{autoExit}
{
    const std::shared_ptr<mymedia::engine::IMediaSourceFactory> ffmpegFactory{mymedia::engine::createFfmpegStreamSourceFactory()};
    m_ffmpegSourceManager = std::make_shared<mymedia::engine::SourceManager>(ffmpegFactory);
    m_metricsTimer.setInterval(kMetricsRefreshIntervalMs);
    connect(&m_metricsTimer, &QTimer::timeout, this, &MultiPaneController::refreshMetrics);
    connect(m_scheduler, &VsyncScheduler::windowSuspendedChanged, this, [this](bool suspended) {
        if (m_shutdown || m_deviceRecoveryPending)
            return;
        m_windowSuspended = suspended;
        for (Pane& pane : m_panes)
        {
            if (!pane.m_visible)
                continue;
            setPaneActive(pane, !suspended);
        }
    });
    const AppConfig config{m_store ? m_store->load() : AppConfig{}};
    m_loopMode = config.loopMode;
    m_windowWidth = config.windowSize.width();
    m_windowHeight = config.windowSize.height();
    setFontFamily(config.fontFamily);
    m_playlistModel = std::make_unique<PlaylistModel>(this).release();
    m_playlistModel->setPaths(config.playlist);
    if (m_i18n)
    {
        const QString language{config.language.isEmpty() ? I18nManager::detectSystemLanguage() : config.language};
        if (!m_i18n->setLanguage(language))
            qWarning() << "Translation unavailable for" << language;
        connect(m_i18n, &I18nManager::languageChanged, this, &MultiPaneController::refreshOsd);
    }
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[index]};
        pane.m_object = std::make_unique<PaneObject>(index, this).release();
        pane.m_gain = config.volume;
        pane.m_muted = config.muted;
        pane.m_object->setGain(config.volume);
        pane.m_object->setMuted(config.muted);
        const auto notify{[this, index] {
            if (index == m_focusPane)
                emit focusedPaneChanged();
        }};
        connect(pane.m_object, &PaneObject::stateChanged, this, notify);
        connect(pane.m_object, &PaneObject::positionChanged, this, notify);
        connect(pane.m_object, &PaneObject::audioChanged, this, notify);
        connect(pane.m_object, &PaneObject::playbackRateChanged, this, notify);
        connect(pane.m_object, &PaneObject::policyChanged, this, notify);
        connect(pane.m_object, &PaneObject::mediaChanged, this, notify);
    }
    m_metricsTimer.start();
    mymedia::engine::EngineRuntimeConfig runtimeConfig{};
    runtimeConfig.maxStreams = std::max(mymedia::engine::kDefaultStreamCount, static_cast<std::size_t>(m_layoutCount));
    runtimeConfig.enableZeroCopy = host && host->isValid()
        && QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11;
    m_runtime = std::make_shared<mymedia::engine::EngineRuntime>(runtimeConfig);
    if (runtimeConfig.enableZeroCopy)
        m_runtime->configureHostD3D11Device(host->nativeDevice(), host->nativeContext(), host->adapterLuid());
    else
        m_hostDevice = nullptr;
#if MYMEDIA_HAS_PROTOCOL
    auto protocolPool{std::make_shared<mymedia::protocol::IoContextPool>(mymedia::protocol::kDefaultIoContextThreads, m_runtime)};
    const mymedia::base::Status poolStatus{protocolPool->start()};
    if (poolStatus.ok())
    {
        m_protocolSourceManager = std::make_shared<mymedia::engine::SourceManager>(
            std::make_shared<mymedia::protocol::ProtocolSourceFactory>(protocolPool, mymedia::protocol::ReconnectPolicy{}, ffmpegFactory));
        m_protocolAvailable = true;
    }
    else
    {
        m_streamBackend = PlayerKeys::kFfmpeg;
        qWarning() << "Cannot start protocol I/O:" << QString::fromStdString(poolStatus.message);
    }
#endif
    mymedia::base::Status status{m_runtime->attachAudioDevice(m_audioDevice.get())};
    if (status.ok())
        status = m_runtime->audioRouter()->start();
    if (!status.ok())
        qWarning() << "Cannot start multi-pane audio:" << QString::fromStdString(status.message);
    applyVisibility();
}

MultiPaneController::~MultiPaneController()
{
    shutdown();
}

int MultiPaneController::layoutCount() const noexcept
{
    return m_layoutCount;
}
int MultiPaneController::focusPane() const noexcept
{
    return m_focusPane;
}
int MultiPaneController::zoomedPane() const noexcept
{
    return m_zoomedPane;
}
int MultiPaneController::audioMixMode() const noexcept
{
    return m_audioMixMode;
}

void MultiPaneController::setLayoutCount(int count)
{
    if (count != 1 && count != 4 && count != 9 && count != 16 && count != 32 && count != kMaxMultiPanes)
        return;
    if (m_layoutCount == count)
        return;
    m_layoutCount = count;
    m_runtime->configureMaxStreams(std::max(mymedia::engine::kDefaultStreamCount, static_cast<std::size_t>(count)));
    m_zoomedPane = -1;
    if (m_focusPane < 0 || m_focusPane >= count)
        changeFocus(0);
    applyVisibility();
    emit layoutCountChanged();
    emit zoomedPaneChanged();
}

void MultiPaneController::setFocusPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes || (m_zoomedPane < 0 && index >= m_layoutCount) || m_focusPane == index)
        return;
    changeFocus(index);
    syncAudioTracks();
}

void MultiPaneController::changeFocus(int index)
{
    const int previous{m_focusPane};
    m_dragPane = kNoPane;
    m_focusPane = index;
    m_playlistModel->setCurrentIndex(m_playlistModel->indexOfPath(currentPath()));
    if (previous >= 0 && m_panes[previous].m_session)
        m_panes[previous].m_session->setPriority(mymedia::engine::DecodePriority::Normal);
    if (m_panes[index].m_session)
        m_panes[index].m_session->setPriority(mymedia::engine::DecodePriority::High);
    emit focusPaneChanged();
    emit focusedPaneChanged();
}

void MultiPaneController::toggleZoomPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    if (m_focusPane != index && (m_zoomedPane >= 0 || index < m_layoutCount))
        changeFocus(index);
    m_zoomedPane = m_zoomedPane == index ? -1 : index;
    applyVisibility();
    emit zoomedPaneChanged();
}

bool MultiPaneController::openPane(int index, const QString& path)
{
    const QString input{path.trimmed()};
    if (!pane(index) || input.isEmpty() || m_shutdown)
        return false;
    const QString local{QUrl{input}.isLocalFile() ? QUrl{input}.toLocalFile() : input};
    if (local.isEmpty())
        return false;
    closePane(index);
    Pane& pane{m_panes[index]};
    pane.m_path = local;
    const uint64_t requestId{++pane.m_openRequestId};
    auto cancelFlag{std::make_shared<std::atomic<bool>>(false)};
    pane.m_cancelFlag = cancelFlag;
    const std::string url{local.toStdString()};
    if (networkUrl(local))
    {
        if (m_recentUrls.isEmpty() || m_recentUrls.first() != local)
        {
            m_recentUrls.removeAll(local);
            m_recentUrls.prepend(local);
            while (m_recentUrls.size() > kRecentUrlsMaxCount)
                m_recentUrls.removeLast();
            emit recentUrlsChanged();
        }
    }
    else
        m_playlistModel->addFile(local);
    if (index == m_focusPane)
        m_playlistModel->setCurrentIndex(m_playlistModel->indexOfPath(local));
    std::shared_ptr<mymedia::engine::SourceManager> sourceManager{m_ffmpegSourceManager};
#if MYMEDIA_HAS_PROTOCOL
    if (m_streamBackend == PlayerKeys::kProtocol && m_protocolSourceManager)
        sourceManager = m_protocolSourceManager;
#endif
    pane.m_object->setOpening(true);
    pane.m_object->clearError();
    pane.m_object->setState(PlayerKeys::kOpening);
    pane.m_observer = std::make_shared<PaneObserver>();
    pane.m_observer->m_queue = m_openTarget;
    pane.m_observer->m_owner = this;
    pane.m_observer->m_index = index;
    pane.m_observer->m_generation = ++pane.m_sessionGeneration;
    const mymedia::engine::DecodePriority priority{index == m_focusPane
        ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal};
    const bool accepted{m_runtime->submitAsyncOpen(cancelFlag,
        [queue = std::weak_ptr<QObject>{m_openTarget}, owner = QPointer<MultiPaneController>{this},
         runtime = std::weak_ptr<mymedia::engine::EngineRuntime>{m_runtime}, observer = pane.m_observer,
         priority, hw = engineHwPreference(m_forceSoftware ? kForceSw : pane.m_hwPreference),
         tier = engineTierPolicy(pane.m_decodeTierPolicy), visible = pane.m_visible && !m_windowSuspended && !m_deviceRecoveryPending,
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
        })};
    if (!accepted)
    {
        finishAsyncOpen(index, requestId, mymedia::base::Status::Error(
            mymedia::base::ErrorCode::Aborted, "Source open rejected"), {});
        return false;
    }
    return true;
}

void MultiPaneController::finishAsyncOpen(int index, uint64_t requestId, const mymedia::base::Status& status,
                                           std::shared_ptr<mymedia::engine::PlaybackSession> session,
                                           const mymedia::engine::SourceCapabilities& capabilities)
{
    if (m_shutdown || !pane(index) || requestId != m_panes[index].m_openRequestId || !m_panes[index].m_cancelFlag
        || m_panes[index].m_cancelFlag->load(std::memory_order_acquire))
    {
        if (session)
            session->closeAsync();
        return;
    }
    Pane& pane{m_panes[index]};
    pane.m_cancelFlag.reset();
    const auto fail{[this, index, &pane](const std::string& message) {
        releasePane(index, true);
        pane.m_object->setError(displayUrl(QString::fromStdString(message)));
        if (index == m_focusPane && m_autoExit)
            emit autoExitRequested();
    }};
    if (!status.ok() || !session)
    {
        if (session)
            session->closeAsync();
        return fail(status.message);
    }
    {
        std::lock_guard lock{m_sessionMutex};
        pane.m_session = std::move(session);
    }
    bindGraphicsSignals(index);
    pane.m_capabilities = capabilities;
    if (capabilities.isLive)
    {
        pane.m_playbackRate = mymedia::engine::kDefaultPlaybackRate;
        pane.m_object->setPlaybackRate(pane.m_playbackRate);
    }
    else
    {
        const mymedia::base::Status configured{pane.m_session->setPlaybackRate(pane.m_playbackRate)};
        if (!configured.ok())
            return fail(configured.message);
    }
    // Reconcile controls that may have changed while the worker was opening.
    pane.m_session->setVisible(pane.m_visible && !m_windowSuspended && !m_deviceRecoveryPending);
    pane.m_session->setPriority(index == m_focusPane ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal);
    pane.m_session->setHwDecodePreference(engineHwPreference(m_forceSoftware ? kForceSw : pane.m_hwPreference));
    pane.m_session->setDecodeTierPolicy(engineTierPolicy(pane.m_decodeTierPolicy));
    // Route audio before starting the demux group, including muted audio-only clocks.
    refreshMedia(pane);
    syncAudioTracks();
    const mymedia::base::Status started{pane.m_session->start()};
    if (!started.ok())
        return fail(started.message);
    pane.m_sampleClock.start();
    pane.m_rendered = pane.m_item ? pane.m_item->renderedFrames() : 0;
    pane.m_object->setOpening(false);
    pane.m_object->setState(PlayerKeys::kPlaying);
    m_scheduler->registerPane(index, [this, index](double now) { tickPane(index, now); });
    updateScheduling(index);
    if (pane.m_desiredPaused)
        setPanePaused(index, true);
    emit metricsChanged();
}

void MultiPaneController::closePane(int index)
{
    releasePane(index, false);
}

void MultiPaneController::releasePane(int index, bool stopped, bool batch)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    m_scheduler->unregisterPane(index);
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (pane.m_cancelFlag)
        pane.m_cancelFlag->store(true, std::memory_order_release);
    pane.m_cancelFlag.reset();
    ++pane.m_openRequestId;
    ++pane.m_sessionGeneration;
    pane.m_expectedEpoch = mymedia::engine::kInvalidEpoch;
    if (m_dragPane == index)
        m_dragPane = kNoPane;
    std::shared_ptr<mymedia::engine::PlaybackSession> oldSession{};
    {
        std::lock_guard lock{m_sessionMutex};
        oldSession = std::exchange(pane.m_session, {});
    }
    if (oldSession)
    {
        oldSession->closeAsync();
        pane.m_audioTrack = kInvalidAudioTrackId;
    }
    pane.m_observer.reset();
    pane.m_pausedFrame = {};
    clearPendingCapture(pane);
    pane.m_waitForLanding = false;
    pane.m_paused = false;
    pane.m_desiredPaused = false;
    pane.m_info = {};
    pane.m_capabilities = {};
    pane.m_decoded = 0;
    pane.m_decodeFps = pane.m_renderFps = 0.0;
    if (!stopped)
        pane.m_path.clear();
    pane.m_object->clearError();
    pane.m_object->setOpening(false);
    pane.m_object->setState(stopped ? PlayerKeys::kStopped : PlayerKeys::kIdle);
    pane.m_object->setMetrics(false, tierName(mymedia::engine::DecodeTier::Full));
    pane.m_object->setMedia(false, false, false, false, false, {}, {}, 0.0);
    pane.m_object->setPosition(0.0);
    if (pane.m_item)
    {
        pane.m_item->setPausedSnapshot(false);
        pane.m_item->clear();
    }
    if (!batch)
    {
        syncAudioTracks();
        emit metricsChanged();
    }
    if (index == m_focusPane)
        emit focusedPaneChanged();
}

void MultiPaneController::setPanePaused(int index, bool paused)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!pane.m_session && !pane.m_object->opening())
        return;
    pane.m_desiredPaused = paused;
    if (pane.m_object->opening() || !pane.m_session)
        return;
    if (pane.m_paused == paused)
        return;
    const mymedia::base::Status result{paused ? pane.m_session->pause() : pane.m_session->resume()};
    if (!result.ok())
        return;
    pane.m_paused = paused;
    clearPendingCapture(pane);
    pane.m_waitForLanding = false;
    if (pane.m_item)
        pane.m_item->setPausedSnapshot(paused);
    pane.m_pausedFrame = paused && pane.m_item ? pane.m_item->pausedFrame() : VideoItem::PausedFrame{};
    if (paused && pane.m_visible && !m_windowSuspended && pane.m_item && !pane.m_item->hasFrame()
        && pane.m_info.hasVideo() && pane.m_object->seekable())
    {
        // Pause may win the race with the first poll, including during async open.
        seekPane(pane, pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
    }
    pane.m_object->setState(paused ? PlayerKeys::kPaused : PlayerKeys::kPlaying);
    updateScheduling(index);
    if (index == m_focusPane)
        emit focusedPaneChanged();
}

void MultiPaneController::bindGraphicsSignals(int index)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    VideoItem* item{pane.m_item};
    if (!item)
        return;
    disconnect(pane.m_deviceLostConnection);
    disconnect(pane.m_importFailureConnection);
    const quint64 generation{m_hostDevice ? m_hostDevice->generation() : 0U};
    pane.m_deviceLostConnection = connect(item, &VideoItem::graphicsDeviceLost, this,
        [this, index, item, generation](qint32 reason) {
            if (m_panes[index].m_item == item && m_hostDevice && generation == m_hostDevice->generation())
                checkGraphicsDevice(reason);
        });
    const uint64_t sessionGeneration{pane.m_sessionGeneration};
    pane.m_importFailureConnection = connect(item, &VideoItem::sharedImportFailed, this,
        [this, index, item, sessionGeneration, generation](quint64 epoch) {
            Pane& failed{m_panes[static_cast<std::size_t>(index)]};
            if (m_shutdown || m_deviceRecoveryPending || (m_hostDevice && generation != m_hostDevice->generation())
                || failed.m_item != item || failed.m_sessionGeneration != sessionGeneration
                || !failed.m_session || failed.m_session->stats().streamEpoch != epoch)
                return;
            failed.m_session->setHwDecodePreference(mymedia::engine::HwDecodePreference::Disabled);
            if (failed.m_object->seekable())
                seekPane(failed, failed.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        });
}

void MultiPaneController::attachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    const bool replacedItem{pane.m_item && pane.m_item != item};
    if (pane.m_item && pane.m_item != item)
    {
        savePausedFrame(pane);
        pane.m_item->setPaneActive(false);
        pane.m_item->clear();
    }
    disconnect(pane.m_detachConnection);
    disconnect(pane.m_framePresentedConnection);
    disconnect(pane.m_deviceLostConnection);
    disconnect(pane.m_importFailureConnection);
    pane.m_item = item;
    if (item)
    {
        pane.m_detachConnection = connect(item, &VideoItem::aboutToDetach, this, [this, index, item] {
            detachPaneVideoItem(index, item, true);
        });
        pane.m_framePresentedConnection = connect(item, &VideoItem::framePresented, this,
            [this, index](quint64 epoch) { confirmPausedLanding(index, epoch); });
        bindGraphicsSignals(index);
        pane.m_rendered = item->renderedFrames();
        item->setFrameRecycler([runtime = std::weak_ptr<mymedia::engine::EngineRuntime>{m_runtime}](std::shared_ptr<void> buffer) {
            if (const std::shared_ptr<mymedia::engine::EngineRuntime> engine{runtime.lock()})
                engine->retireVideoBuffer(std::move(buffer));
        });
        item->setPaneActive(pane.m_visible && !m_windowSuspended && !m_deviceRecoveryPending);
        item->setPausedSnapshot(pane.m_paused);
        if (pane.m_paused && pane.m_waitForLanding)
        {
            item->preparePausedSeekFrame();
            if (replacedItem && pane.m_object->seekable())
                seekPane(pane, pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        }
        else if (pane.m_paused && pane.m_visible && !m_windowSuspended)
        {
            restorePausedFrame(pane);
            if (!item->hasFrame() && pane.m_info.hasVideo() && pane.m_object->seekable())
                seekPane(pane, pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        }
    }
    updateScheduling(index);
}

void MultiPaneController::detachPaneVideoItem(int index, VideoItem* item, bool destroying)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!item || pane.m_item == item)
    {
        if (!destroying)
        {
            savePausedFrame(pane);
            if (pane.m_item)
            {
                pane.m_item->setPaneActive(false);
                pane.m_item->clear();
            }
        }
        disconnect(pane.m_detachConnection);
        disconnect(pane.m_framePresentedConnection);
        disconnect(pane.m_deviceLostConnection);
        disconnect(pane.m_importFailureConnection);
        pane.m_framePresentedConnection = {};
        pane.m_item = nullptr;
        m_scheduler->setPaneVisible(index, false);
    }
}

void MultiPaneController::setAudioMixMode(int mode)
{
    if ((mode != kFocusOnly && mode != kMixAll) || m_audioMixMode == mode)
        return;
    m_audioMixMode = mode;
    m_runtime->audioRouter()->setMixMode(static_cast<AudioMixMode>(mode));
    syncAudioTracks();
    emit audioMixModeChanged();
}

MultiPaneController::AudioTargets MultiPaneController::audioTargets() const
{
    AudioTargets wanted{};
    std::size_t remaining{mymedia::engine::kMaxAudioRouterTracks};
    const auto select{[&](int index) {
        const Pane& pane{m_panes[index]};
        if (remaining && !wanted[index] && pane.m_visible && pane.m_session
            && (pane.m_info.hasAudio() || (pane.m_capabilities.deliveryMode == mymedia::engine::SourceDeliveryMode::PushAsync && !pane.m_info.hasVideo())))
        {
            wanted[index] = true;
            --remaining;
        }
    }};
    if (m_focusPane >= 0)
        select(m_focusPane);
    if (m_audioMixMode == kMixAll)
    {
        for (int index{}; index < kMaxMultiPanes && remaining; ++index)
            select(index);
    }
    return wanted;
}

void MultiPaneController::syncAudioTracks()
{
    if (m_shutdown)
        return;
    AudioRouter& router{*m_runtime->audioRouter()};
    const AudioTargets wanted{audioTargets()};

    // Retire old owners before requesting any of the bounded router slots.
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[index]};
        if (!pane.m_session)
            continue;
        // Only push sources can replace tracks on a configuration callback.
        if (pane.m_capabilities.deliveryMode == mymedia::engine::SourceDeliveryMode::PushAsync)
            pane.m_audioTrack = pane.m_session->audioTrackId();
        if (!wanted[index] && (pane.m_audioTrack != kInvalidAudioTrackId || pane.m_capabilities.isLive))
        {
            pane.m_session->setAudioAudible(false);
            pane.m_audioTrack = pane.m_session->audioTrackId();
        }
    }
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        if (!wanted[index])
            continue;
        Pane& pane{m_panes[index]};
        if (pane.m_audioTrack == kInvalidAudioTrackId)
        {
            pane.m_session->setAudioAudible(true);
            pane.m_audioTrack = pane.m_session->audioTrackId();
        }
        if (pane.m_audioTrack != kInvalidAudioTrackId)
        {
            router.setTrackMuted(pane.m_audioTrack, pane.m_muted);
            router.setTrackGain(pane.m_audioTrack, static_cast<float>(effectiveGain(pane.m_gain, pane.m_gainBoost)));
            router.setTrackSolo(pane.m_audioTrack, pane.m_solo);
        }
    }
    const AudioTrackId focus{m_focusPane >= 0 ? m_panes[m_focusPane].m_audioTrack : kInvalidAudioTrackId};
    router.setFocusTrack(focus);
}

void MultiPaneController::setPaneMuted(int index, bool muted)
{
    if (index >= 0 && index < kMaxMultiPanes)
    {
        m_panes[index].m_muted = muted;
        m_panes[index].m_object->setMuted(muted);
        syncAudioTracks();
    }
}

void MultiPaneController::setPaneSolo(int index, bool solo)
{
    if (index >= 0 && index < kMaxMultiPanes)
    {
        m_panes[index].m_solo = solo;
        m_panes[index].m_object->setSolo(solo);
        syncAudioTracks();
    }
}

void MultiPaneController::setPaneGain(int index, double gain)
{
    if (index >= 0 && index < kMaxMultiPanes && std::isfinite(gain))
    {
        Pane& pane{m_panes[index]};
        pane.m_gain = std::clamp(gain, minimumGain(), maximumGain());
        pane.m_object->setGain(pane.m_gain);
        if (pane.m_audioTrack != kInvalidAudioTrackId)
            m_runtime->audioRouter()->setTrackGain(pane.m_audioTrack,
                static_cast<float>(effectiveGain(pane.m_gain, pane.m_gainBoost)));
        if (index == m_focusPane)
            refreshOsd();
    }
}

void MultiPaneController::setPaneGainBoost(int index, bool enabled)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (pane.m_gainBoost == enabled)
        return;
    pane.m_gainBoost = enabled;
    pane.m_object->setGainBoost(enabled);
    if (pane.m_audioTrack != kInvalidAudioTrackId)
        m_runtime->audioRouter()->setTrackGain(pane.m_audioTrack,
            static_cast<float>(effectiveGain(pane.m_gain, enabled)));
    if (index == m_focusPane)
        refreshOsd();
}

void MultiPaneController::updateScheduling(int index)
{
    const Pane& pane{m_panes[index]};
    m_scheduler->setPaneVisible(index, !m_deviceRecoveryPending && pane.m_session && pane.m_visible && !m_windowSuspended && pane.m_item
        && (!pane.m_paused || pane.m_waitForLanding)
        && pane.m_info.hasVideo() && pane.m_decodeTierPolicy != kForcePaused
        && (pane.m_object->playing() || pane.m_waitForLanding));
}

void MultiPaneController::tickPane(int index, double steadyNowSec)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (m_deviceRecoveryPending || m_windowSuspended || !pane.m_visible || !pane.m_item || !pane.m_session
        || (pane.m_paused && !pane.m_waitForLanding))
        return;
    mymedia::engine::PolledVideoFrame frame{pane.m_session->pollDueFrame(steadyNowSec)};
    if (frame.result == mymedia::engine::FramePollResult::EndOfStream)
        m_scheduler->setPaneVisible(index, false);
    if (frame.result != mymedia::engine::FramePollResult::FrameReady)
        return;
    frame.gpuFrame = {};
    const quint64 epoch{frame.frame.epoch};
    if (pane.m_expectedEpoch != mymedia::engine::kInvalidEpoch && epoch < pane.m_expectedEpoch)
    {
        if (frame.frame.gpuFrame.frameLease)
            m_runtime->retireVideoBuffer(std::const_pointer_cast<void>(std::move(frame.frame.gpuFrame.frameLease)));
        return;
    }
    pane.m_item->onVideoFrame(std::move(frame.frame));
    // A windowless sink has no render callback. A completed CPU snapshot is
    // its final output, while a pending GPU publication cannot confirm a seek.
    if (pane.m_waitForLanding && pane.m_item && !pane.m_item->window())
        confirmPausedLanding(index, epoch);
}

void MultiPaneController::confirmPausedLanding(int index, quint64 epoch)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!pane.m_waitForLanding || epoch != pane.m_expectedEpoch || !pane.m_item)
        return;
    VideoItem::PausedFrame snapshot{pane.m_item->pausedFrame()};
    if (snapshot.frame.epoch != epoch || (!snapshot.slot && !snapshot.frame.valid()))
        return;
    pane.m_pausedFrame = std::move(snapshot);
    pane.m_waitForLanding = false;
    clearPendingCapture(pane);
    updateScheduling(index);
}

void MultiPaneController::clearPendingCapture(Pane& pane)
{
    if (pane.m_pendingCapture.publication.gpuFrame.frameLease)
    {
        std::shared_ptr<const void> lease{std::move(pane.m_pendingCapture.publication.gpuFrame.frameLease)};
        m_runtime->retireVideoBuffer(std::const_pointer_cast<void>(lease));
    }
    pane.m_pendingCapture = {};
}

void MultiPaneController::savePausedFrame(Pane& pane)
{
    if (!pane.m_paused || pane.m_waitForLanding || !pane.m_item || !pane.m_item->hasFrame())
        return;
    pane.m_pausedFrame = pane.m_item->pausedFrame();
    if (!pane.m_pausedFrame.slot && !pane.m_pausedFrame.frame.valid())
    {
        clearPendingCapture(pane);
        pane.m_pendingCapture = pane.m_item->takePendingCapture();
    }
}

void MultiPaneController::restorePausedFrame(Pane& pane)
{
    if (m_windowSuspended || !pane.m_visible || !pane.m_item || pane.m_item->hasFrame() || pane.m_waitForLanding)
        return;
    if (pane.m_pendingCapture.slot)
    {
        pane.m_pausedFrame = VideoItem::completedSnapshot(pane.m_pendingCapture.slot);
        if (pane.m_pausedFrame.slot)
            clearPendingCapture(pane);
        else
            pane.m_item->resumeCapture(pane.m_pendingCapture);
    }
    pane.m_item->restorePausedFrame(pane.m_pausedFrame);
}

void MultiPaneController::setPaneActive(Pane& pane, bool active)
{
    if (m_deviceRecoveryPending)
        return;
    if (!active && pane.m_paused)
    {
        savePausedFrame(pane);
        // A hidden delegate cannot complete a pending GPU publication.
        clearPendingCapture(pane);
        pane.m_waitForLanding = false;
    }
    if (pane.m_session)
        pane.m_session->setVisible(active);
    if (pane.m_item)
        pane.m_item->setPaneActive(active);
    if (active && pane.m_paused && pane.m_item)
    {
        restorePausedFrame(pane);
        if (!pane.m_item->hasFrame() && pane.m_info.hasVideo() && pane.m_object->seekable())
            seekPane(pane, pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
    }
    updateScheduling(pane.m_object->paneIndex());
}

void MultiPaneController::applyVisibility()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[static_cast<std::size_t>(index)]};
        const bool visible{m_zoomedPane >= 0 ? index == m_zoomedPane : index < m_layoutCount};
        if (visible == pane.m_visible)
            continue;
        pane.m_visible = visible;
        pane.m_object->setVisibleInGrid(pane.m_visible);
        if (!m_windowSuspended)
            setPaneActive(pane, visible);
    }
    syncAudioTracks();
    emit metricsChanged();
}

std::shared_ptr<mymedia::engine::PlaybackSession> MultiPaneController::sessionSnapshot(int index) const
{
    if (index < 0 || index >= kMaxMultiPanes)
        return {};
    std::lock_guard lock{m_sessionMutex};
    return m_panes[index].m_session;
}

std::optional<mymedia::engine::PlaybackSessionStats> MultiPaneController::paneSessionStats(int index) const
{
    const std::shared_ptr<mymedia::engine::PlaybackSession> session{sessionSnapshot(index)};
    if (!session)
        return std::nullopt;
    return session->stats();
}

std::optional<mymedia::engine::HwDecodeTelemetry> MultiPaneController::paneHardwareTelemetry(int index) const
{
    const std::shared_ptr<mymedia::engine::PlaybackSession> session{sessionSnapshot(index)};
    if (!session)
        return std::nullopt;
    return session->hwDecodeTelemetry();
}

uint32_t MultiPaneController::outstandingLeases() const
{
    return m_runtime->outstandingLeases();
}

int MultiPaneController::runtimeActiveSessions() const
{
    return static_cast<int>(m_runtime->activeSessionCount());
}
int MultiPaneController::runtimeVisibleSessions() const
{
    return static_cast<int>(m_runtime->visibleSessionCount());
}
int MultiPaneController::runtimeHwSessions() const
{
    return static_cast<int>(m_runtimeStats.activeHwSessions);
}
int MultiPaneController::runtimeDegradedSessions() const
{
    return static_cast<int>(m_runtimeStats.degradedSessionCount);
}
double MultiPaneController::audioCallbackP99Us() const
{
    return m_audioStats.callbackDurationP99Us;
}
qulonglong MultiPaneController::audioUnderrunCount() const
{
    return m_audioStats.underrunCount;
}
double MultiPaneController::workingSetMiB() const
{
    return static_cast<double>(m_runtimeStats.processWorkingSetBytes) / kBytesPerMiB;
}

QString MultiPaneController::displayUrl(const QString& url) const
{
    return QString::fromStdString(mymedia::engine::redactUrlForLog(url.toStdString()));
}

bool MultiPaneController::refreshMedia(Pane& pane)
{
    const mymedia::engine::MediaInfo info{pane.m_session->mediaInfo()};
    if (pane.m_object->hasMedia() && pane.m_info.sameStreamConfiguration(info)
        && pane.m_info.durationSec == info.durationSec)
        return false;
    pane.m_info = info;
    const bool network{networkUrl(pane.m_path)};
    const QString display{network ? displayUrl(pane.m_path) : pane.m_path};
    const QString title{network ? display.section('?', 0, 0).section('#', 0, 0) : QFileInfo{display}.fileName()};
    const bool live{pane.m_capabilities.isLive};
    pane.m_object->setMedia(true, info.hasVideo(), info.hasAudio(), live, pane.m_capabilities.seekable && !live, title, display, info.durationSec);
    updateScheduling(pane.m_object->paneIndex());
    return true;
}

void MultiPaneController::sampleRuntimeStats()
{
    m_runtimeStats = m_runtime->stats();
    m_audioStats = m_runtime->audioRouter()->stats();
}

void MultiPaneController::refreshMetrics()
{
    checkGraphicsDevice();
    if (m_deviceRecoveryPending)
        return;
    bool routingChanged{};
    const AudioTargets wanted{audioTargets()};
    for (Pane& pane : m_panes)
    {
        if (!pane.m_session)
            continue;
        if (refreshMedia(pane) || pane.m_session->audioTrackId() != pane.m_audioTrack)
            routingChanged = true;
        if (wanted[pane.m_object->paneIndex()] && pane.m_info.hasAudio() && pane.m_audioTrack == kInvalidAudioTrackId
            && (pane.m_object->playing() || pane.m_paused))
            routingChanged = true;
        if (pane.m_paused && pane.m_visible && !m_windowSuspended && pane.m_item)
        {
            if (!pane.m_item->hasFrame())
                restorePausedFrame(pane);
            if (pane.m_waitForLanding)
            {
                const double now{std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count()};
                tickPane(pane.m_object->paneIndex(), now);
            }
            if (!pane.m_waitForLanding && pane.m_item->hasFrame())
            {
                const VideoItem::PausedFrame snapshot{pane.m_item->pausedFrame()};
                if (snapshot.slot || snapshot.frame.valid())
                    pane.m_pausedFrame = snapshot;
            }
        }
        const mymedia::engine::PlaybackSessionStats stats{pane.m_session->stats()};
        if (pane.m_expectedEpoch != mymedia::engine::kInvalidEpoch && stats.streamEpoch < pane.m_expectedEpoch)
            continue;
        if (pane.m_object->paneIndex() != m_dragPane && mymedia::engine::isValidPts(stats.masterClockSec))
            pane.m_object->setPosition(stats.masterClockSec);
        pane.m_object->setMetrics(stats.hardwareDecode, tierName(stats.decodeTier));
        updateScheduling(pane.m_object->paneIndex());
        const double elapsed{pane.m_sampleClock.restart() / kMillisecondsPerSecond};
        const quint64 rendered{pane.m_item ? pane.m_item->renderedFrames() : 0};
        if (elapsed > 0)
        {
            pane.m_decodeFps = stats.decodedVideoFrames >= pane.m_decoded ? (stats.decodedVideoFrames - pane.m_decoded) / elapsed : 0.0;
            pane.m_renderFps = rendered >= pane.m_rendered ? (rendered - pane.m_rendered) / elapsed : 0.0;
        }
        pane.m_decoded = stats.decodedVideoFrames;
        pane.m_rendered = rendered;
    }
    if (routingChanged)
        syncAudioTracks();
    sampleRuntimeStats();
    refreshOsd();
    emit metricsChanged();
}

void MultiPaneController::refreshOsd()
{
    const QString summary{m_osdVisible ? osdMetricsSummary() : QString{}};
    if (m_osdSummary != summary)
    {
        m_osdSummary = summary;
        emit osdSummaryChanged();
    }
}

QString MultiPaneController::osdMetricsSummary() const
{
    if (!m_osdVisible)
        return {};
    using namespace mymedia::engine;
    const SourceManagerStats direct{m_ffmpegSourceManager ? m_ffmpegSourceManager->stats() : SourceManagerStats{}};
    SourceManagerStats protocol{};
#if MYMEDIA_HAS_PROTOCOL
    if (m_protocolSourceManager)
        protocol = m_protocolSourceManager->stats();
#endif
    const EngineRuntimeStats& runtime{m_runtimeStats};
    const AudioRouterStats& audio{m_audioStats};
    const Pane& pane{m_panes[m_focusPane]};
    const PlaybackSessionStats stats{pane.m_session ? pane.m_session->stats() : PlaybackSessionStats{}};
    const auto rate{[](double value) { return QString::number(value, 'f', kRatePrecision); }};
    const auto codec{[](const std::string& name) { return name.empty() ? QStringLiteral("-") : QString::fromStdString(name); }};
    const qint64 ticks{qRound64(positionSec() * kCentiseconds)};
    QString formattedSpeed{QString::number(pane.m_playbackRate, 'f', kPlaybackRatePrecision)};
    while (formattedSpeed.endsWith(QLatin1Char('0')))
        formattedSpeed.chop(1);
    if (formattedSpeed.endsWith(QLatin1Char('.')))
        formattedSpeed.chop(1);
    formattedSpeed += QLatin1Char('x');
    const QString clock{QStringLiteral("%1:%2.%3")
            .arg(ticks / kCentiseconds / kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks / kCentiseconds % kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks % kCentiseconds, kClockDigits, 10, QLatin1Char('0'))};
    const QString backend{m_streamBackend == PlayerKeys::kProtocol ? tr("Protocol") : tr("FFmpeg")};
    const QString mode{m_audioMixMode == kMixAll ? tr("MixAll") : tr("FocusOnly")};
    const QString source{pane.m_object->displaySource().isEmpty() ? QStringLiteral("-") : pane.m_object->displaySource()};
    QString audioState{};
    switch (stats.audioState)
    {
    case AudioActivationState::Active:
        audioState = tr("Active");
        break;
    case AudioActivationState::WarmingUp:
        audioState = tr("Warming up");
        break;
    case AudioActivationState::Draining:
        audioState = tr("Draining");
        break;
    default:
        audioState = tr("Dormant");
        break;
    }
    QStringList lines{};
    lines << tr("[Global Runtime]")
          << tr("Layout: %1 (Active %2 / Visible %3 / Hidden %4)").arg(m_layoutCount).arg(runtime.activeSessions).arg(runtime.visibleSessions).arg(hiddenActiveCount())
          << tr("Decode: HW %1 / SW %2 / Degraded %3 | RHI: %4").arg(runtime.activeHwSessions).arg(runtime.activeSessions - std::min<std::size_t>(runtime.activeSessions, runtime.activeHwSessions)).arg(runtime.degradedSessionCount).arg(rhiBackend())
          << tr("Audio: %1 | P99 %2 us | Underrun %3").arg(mode, rate(audio.callbackDurationP99Us)).arg(audio.underrunCount)
          << tr("Memory: Working Set %1 MiB | Queued %2 MiB").arg(rate(runtime.processWorkingSetBytes / kBytesPerMiB), rate(runtime.totalQueuedPacketBytes / kBytesPerMiB))
          << tr("Source: %1 | Upstream %2 | Merged %3 | Hubs %4 (Reuse %5 / Subs %6)").arg(backend).arg(direct.totalUpstreamOpens + protocol.totalUpstreamOpens).arg(direct.mergedWaiters + protocol.mergedWaiters).arg(direct.activeLiveHubs + protocol.activeLiveHubs).arg(direct.totalLiveReuses + protocol.totalLiveReuses).arg(direct.activeLiveSubscribers + protocol.activeLiveSubscribers)
          << QString{}
          << tr("[Focus Pane #%1]").arg(m_focusPane + 1)
          << tr("Source: %1").arg(source + (isLive() ? tr(" (LIVE)") : QString{}))
          << tr("Codec: Video %1 / Audio %2").arg(codec(pane.m_info.video.codec), codec(pane.m_info.audio.codec))
          << tr("State: %1 | %2 | Tier: %3").arg(pane.m_object->displayState(), stats.hardwareDecode ? tr("HW (D3D11VA)") : tr("SW"), pane.m_object->displayTier())
          << tr("Rate: Decode %1 fps | Render %2 fps | Drop %3").arg(rate(pane.m_decodeFps), rate(pane.m_renderFps)).arg(stats.droppedVideoFrames)
          << tr("Buffer: Packets %1 (%2 KiB) | Audio: %3 (Gain %4%, Boost %5)")
                 .arg(stats.queuedPacketItems).arg(rate(stats.queuedPacketBytes / kBytesPerKiB)).arg(audioState)
                 .arg(qRound(effectiveGain(pane.m_gain, pane.m_gainBoost) * kPercent))
                 .arg(pane.m_gainBoost ? tr("On") : tr("Off"))
          << tr("Clock: %1 | Speed: %2 | Epoch %3").arg(clock, formattedSpeed).arg(stats.streamEpoch);
    return lines.join('\n');
}

void MultiPaneController::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;
    disconnect(m_sceneGraphInvalidatedConnection);
    m_deviceRecoveryPending = false;
    m_window.clear();
    m_openTarget.reset();
    for (Pane& pane : m_panes)
        if (pane.m_cancelFlag)
            pane.m_cancelFlag->store(true, std::memory_order_release);
    m_metricsTimer.stop();
    m_scheduler->setWindow(nullptr);
    for (int index{}; index < kMaxMultiPanes; ++index)
        m_scheduler->unregisterPane(index);
    for (int index{}; index < kMaxMultiPanes; ++index)
        releasePane(index, false, true);
    syncAudioTracks();
    m_runtime->shutdown();
#if MYMEDIA_HAS_PROTOCOL
    m_protocolSourceManager.reset();
    m_protocolAvailable = false;
#endif
    m_ffmpegSourceManager.reset();
    m_runtime->detachAudioDevice();
    if (m_store)
    {
        AppConfig config{m_store->load()};
        if (m_i18n)
            config.language = m_i18n->language();
        config.loopMode = m_loopMode;
        config.windowSize = QSize{m_windowWidth, m_windowHeight};
        config.fontFamily = m_fontFamily;
        config.playlist = m_playlistModel ? m_playlistModel->paths() : QStringList{};
        if (m_focusPane >= 0)
        {
            config.volume = volume();
            config.muted = muted();
        }
        m_store->save(config);
    }
}

void MultiPaneController::attachWindow(QQuickWindow* window)
{
    disconnect(m_sceneGraphInvalidatedConnection);
    m_window = window;
    m_scheduler->setWindow(window);
    if (!window || !m_hostDevice || m_forceSoftware)
        return;
    // The callback runs on the GUI thread, even when swapchain creation fails
    // before any VideoItem can render. Recheck the currently bound device.
    m_sceneGraphInvalidatedConnection = connect(window, &QQuickWindow::sceneGraphInvalidated,
        this, [this] { checkGraphicsDevice(); }, Qt::QueuedConnection);
    if (!window->isSceneGraphInitialized() && !m_hostDevice->configureWindow(window))
        checkGraphicsDevice();
}

bool MultiPaneController::graphicsRecoveryActive() const noexcept
{
    return m_deviceRecoveryPending;
}

void MultiPaneController::checkGraphicsDevice(qint32 reason)
{
    if (m_shutdown || m_deviceRecoveryPending || m_forceSoftware || !m_hostDevice)
        return;
    if (reason == 0)
        reason = static_cast<qint32>(m_runtime ? m_runtime->decodeDeviceRemovedReason() : 0);
    if (reason == 0)
        reason = m_hostDevice->deviceRemovedReason();
    if (reason != 0)
        notifyGraphicsDeviceLost(m_hostDevice->generation(), reason);
}

void MultiPaneController::notifyGraphicsDeviceLost(quint64 generation, qint32 reason)
{
    if (m_hostDevice)
        m_hostDevice->dumpDebugMessages("graphics-device-lost");
    if (!reason || m_shutdown || m_deviceRecoveryPending || m_forceSoftware || !m_hostDevice
        || generation != m_hostDevice->generation() || generation == m_lostGeneration)
        return;
    if (m_lastRecoverySuccessTimer.isValid()
        && m_lastRecoverySuccessTimer.elapsed() >= kDeviceRecoveryCooldownMs)
        m_deviceRecoveryAttempts = 0;
    m_lostGeneration = generation;
    m_deviceRecoveryPending = true;
    qWarning() << "D3D11 device lost, generation" << generation << "HRESULT"
               << Qt::hex << Qt::showbase << static_cast<quint32>(reason);
    QMetaObject::invokeMethod(this, &MultiPaneController::recoverGraphicsDevice, Qt::QueuedConnection);
}

void MultiPaneController::recoverGraphicsDevice()
{
    if (m_shutdown || !m_deviceRecoveryPending)
        return;
    const bool wasVisible{m_window && m_window->isVisible()};
    m_scheduler->setWindow(nullptr);
    for (Pane& pane : m_panes)
    {
        m_scheduler->setPaneVisible(pane.m_object->paneIndex(), false);
        pane.m_waitForLanding = false;
        pane.m_pausedFrame = {};
        clearPendingCapture(pane);
        if (pane.m_item)
            pane.m_item->clear();
        if (pane.m_session && pane.m_info.hasVideo())
            pane.m_session->setVisible(false);
    }
    m_runtime->invalidateHostD3D11Device();
    finishGraphicsRecovery(wasVisible, kDeviceDrainChecks);
}

void MultiPaneController::finishGraphicsRecovery(bool wasVisible, int remainingChecks)
{
    if (m_shutdown || !m_deviceRecoveryPending)
        return;
    if (remainingChecks == kDeviceDrainChecks)
        (void)m_runtime->drainRetiredVideoBuffers(std::chrono::milliseconds{0});
    const bool drained{m_runtime->hostD3D11DeviceDrained()};
    if (!drained && remainingChecks > 0)
    {
        QTimer::singleShot(kDeviceDrainIntervalMs, this, [this, wasVisible, remainingChecks] {
            finishGraphicsRecovery(wasVisible, remainingChecks - 1);
        });
        return;
    }
    bool restored{};
    if (drained && m_deviceRecoveryAttempts < kMaxDeviceRecoveryAttempts)
    {
        ++m_deviceRecoveryAttempts;
        restored = m_hostDevice->rebuild();
    }
    if (restored)
    {
        m_lastRecoverySuccessTimer.start();
        m_runtime->configureHostD3D11Device(m_hostDevice->nativeDevice(), m_hostDevice->nativeContext(),
            m_hostDevice->adapterLuid());
        qInfo() << "Restored D3D11 device, generation" << m_hostDevice->generation();
    }
    else
    {
        m_forceSoftware = true;
        m_hostDevice->shutdown();
        disconnect(m_sceneGraphInvalidatedConnection);
        qWarning() << "Switching to software decode and Qt-owned graphics, drained" << drained;
    }
    m_scheduler->setWindow(m_window);
    const bool currentlyVisible{m_window && m_window->isVisible() && m_window->isExposed()
        && m_window->visibility() != QWindow::Hidden && m_window->visibility() != QWindow::Minimized};
    if (!currentlyVisible && m_window)
        m_scheduler->setWindowSuspended(true);
    else if (currentlyVisible)
        m_scheduler->setWindowSuspended(false);
    m_windowSuspended = m_scheduler->isWindowSuspended();
    m_deviceRecoveryPending = false;
    for (Pane& pane : m_panes)
    {
        bindGraphicsSignals(pane.m_object->paneIndex());
        if (!pane.m_session)
            continue;
        if (m_forceSoftware)
            pane.m_session->setHwDecodePreference(mymedia::engine::HwDecodePreference::Disabled);
        else if (restored)
            pane.m_session->setHwDecodePreference(engineHwPreference(pane.m_hwPreference));
        setPaneActive(pane, pane.m_visible && !m_windowSuspended);
    }
}

PaneObject* MultiPaneController::focusedPaneObject() const noexcept
{
    return m_panes[m_focusPane].m_object;
}
int MultiPaneController::hiddenActiveCount() const noexcept
{
    int count{};
    for (int index{}; index < kMaxMultiPanes; ++index)
        if (m_panes[static_cast<std::size_t>(index)].m_session && !m_panes[static_cast<std::size_t>(index)].m_visible)
            ++count;
    return count;
}
QString MultiPaneController::stateName() const
{
    return focusedPaneObject()->stateName();
}
bool MultiPaneController::opening() const
{
    return focusedPaneObject()->opening();
}
bool MultiPaneController::playing() const
{
    return focusedPaneObject()->playing();
}
bool MultiPaneController::paused() const
{
    return focusedPaneObject()->paused();
}
bool MultiPaneController::hasError() const
{
    return focusedPaneObject()->hasError();
}
QString MultiPaneController::errorMessage() const
{
    return focusedPaneObject()->errorMessage();
}
bool MultiPaneController::hasMedia() const
{
    return focusedPaneObject()->hasMedia();
}
bool MultiPaneController::hasVideo() const
{
    return focusedPaneObject()->hasVideo();
}
bool MultiPaneController::hasAudio() const
{
    return focusedPaneObject()->hasAudio();
}
bool MultiPaneController::isLive() const
{
    return focusedPaneObject()->isLive();
}
bool MultiPaneController::seekable() const
{
    return focusedPaneObject()->seekable();
}
QString MultiPaneController::title() const
{
    return focusedPaneObject()->title();
}
QString MultiPaneController::currentPath() const
{
    return m_panes[m_focusPane].m_path;
}
double MultiPaneController::positionSec() const
{
    return focusedPaneObject()->positionSec();
}
double MultiPaneController::durationSec() const
{
    return focusedPaneObject()->durationSec();
}
double MultiPaneController::playbackRate() const
{
    return focusedPaneObject()->playbackRate();
}
bool MultiPaneController::muted() const
{
    return focusedPaneObject()->muted();
}
double MultiPaneController::volume() const
{
    return focusedPaneObject()->gain();
}
bool MultiPaneController::solo() const
{
    return focusedPaneObject()->solo();
}
QString MultiPaneController::streamBackend() const
{
    return m_streamBackend;
}
void MultiPaneController::setStreamBackend(const QString& value)
{
    QString backend{value.toLower()};
    if (backend == PlayerKeys::kProtocol && !m_protocolAvailable)
        backend = PlayerKeys::kFfmpeg;
    if (backend != PlayerKeys::kProtocol && backend != PlayerKeys::kFfmpeg)
        return;
    if (m_streamBackend == backend)
        return;
    m_streamBackend = backend;
    emit streamBackendChanged();
}
int MultiPaneController::loopMode() const
{
    return m_loopMode;
}
void MultiPaneController::setLoopMode(int value)
{
    const int mode{std::clamp(value, AppConfig::kMinLoopMode, AppConfig::kMaxLoopMode)};
    if (m_loopMode == mode)
        return;
    m_loopMode = mode;
    emit loopModeChanged();
}
QStringList MultiPaneController::recentUrls() const
{
    return m_recentUrls;
}
bool MultiPaneController::osdVisible() const
{
    return m_osdVisible;
}
void MultiPaneController::setOsdVisible(bool value)
{
    if (m_osdVisible == value)
        return;
    m_osdVisible = value;
    refreshOsd();
    emit osdVisibleChanged();
}
QString MultiPaneController::osdSummary() const
{
    return m_osdSummary;
}
QString MultiPaneController::rhiBackend() const
{
    switch (QQuickWindow::graphicsApi())
    {
    case QSGRendererInterface::OpenGL:
        return QStringLiteral("OpenGL");
    case QSGRendererInterface::Direct3D11:
        return QStringLiteral("D3D11");
    case QSGRendererInterface::Software:
        return QStringLiteral("Software");
    default:
        return QStringLiteral("Unknown");
    }
}
int MultiPaneController::windowWidth() const noexcept
{
    return m_windowWidth;
}
int MultiPaneController::windowHeight() const noexcept
{
    return m_windowHeight;
}
QString MultiPaneController::fontFamily() const
{
    return m_fontFamily;
}
void MultiPaneController::setFontFamily(const QString& value)
{
    if (!value.isEmpty() && !SystemFonts::selectableFamilies().contains(value))
        return;
    if (m_fontFamily == value)
        return;
    m_fontFamily = value;
    emit fontFamilyChanged();
}
PlaylistModel* MultiPaneController::playlistModel() const noexcept
{
    return m_playlistModel;
}
void MultiPaneController::setFocusedPlaybackRate(double rate)
{
    setPlaybackRate(rate);
}
bool MultiPaneController::setPlaybackRate(double rate)
{
    return setPanePlaybackRate(m_focusPane, rate);
}
bool MultiPaneController::setPanePlaybackRate(int index, double rate)
{
    if (index < 0 || index >= kMaxMultiPanes || !mymedia::engine::isValidPlaybackRate(rate))
        return false;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (pane.m_capabilities.isLive && !mymedia::engine::isNormalPlaybackRate(rate))
        return false;
    if (pane.m_session && !pane.m_session->setPlaybackRate(rate).ok())
        return false;
    pane.m_playbackRate = pane.m_capabilities.isLive ? mymedia::engine::kDefaultPlaybackRate : rate;
    pane.m_object->setPlaybackRate(pane.m_playbackRate);
    if (index == m_focusPane)
        refreshOsd();
    return true;
}
void MultiPaneController::setAllPanesPlaybackRate(double rate)
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        setPanePlaybackRate(index, rate);
}
void MultiPaneController::setFocusedMuted(bool value)
{
    if (m_focusPane >= 0)
        setPaneMuted(m_focusPane, value);
}
void MultiPaneController::setFocusedVolume(double value)
{
    if (m_focusPane >= 0)
        setPaneGain(m_focusPane, value);
}

PaneObject* MultiPaneController::pane(int index) const
{
    return index >= 0 && index < kMaxMultiPanes ? m_panes[static_cast<std::size_t>(index)].m_object : nullptr;
}
bool MultiPaneController::openFocused(const QString& path)
{
    return openPane(m_focusPane < 0 ? 0 : m_focusPane, path);
}
bool MultiPaneController::openFile(const QString& path)
{
    return openFocused(path);
}
bool MultiPaneController::openFilesFromPane(int startIndex, const QList<QUrl>& urls)
{
    if (urls.isEmpty() || startIndex < 0 || startIndex >= m_layoutCount)
        return false;
    bool opened{};
    int index{startIndex};
    for (const QUrl& url : urls)
    {
        const QString path{mediaPath(url)};
        if (path.isEmpty())
            continue;
        if (index < m_layoutCount)
            opened = openPane(index++, path) || opened;
        else if (!networkUrl(path))
            m_playlistModel->addFile(path);
    }
    return opened;
}
bool MultiPaneController::openFiles(const QList<QUrl>& urls)
{
    return openFilesFromPane(m_focusPane, urls);
}
int MultiPaneController::fillCurrentGrid(const QString& path)
{
    if (path.isEmpty())
        return 0;
    int opened{};
    for (int index{}; index < m_layoutCount; ++index)
        if (openPane(index, path))
            ++opened;
    return opened;
}
int MultiPaneController::fillCurrentGridWithUrls(const QList<QUrl>& urls)
{
    if (urls.isEmpty())
        return 0;
    int opened{};
    for (int index{}; index < m_layoutCount; ++index)
    {
        const QUrl& url{urls.at(index % urls.size())};
        if (openPane(index, mediaPath(url)))
            ++opened;
    }
    return opened;
}
bool MultiPaneController::retryOpen(int index)
{
    const int target{index == kNoPane ? m_focusPane : index};
    return pane(target) && openPane(target, m_panes[target].m_path);
}
void MultiPaneController::cancelPaneOpen(int index)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (pane.m_object->opening())
        releasePane(index, true);
}
void MultiPaneController::clearHiddenPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        if (!m_panes[static_cast<std::size_t>(index)].m_visible)
            releasePane(index, false, true);
    syncAudioTracks();
    emit metricsChanged();
}
void MultiPaneController::togglePlayPause()
{
    if (playing() || paused())
        setPanePaused(m_focusPane, playing());
    else if (!opening())
        replay();
}

void MultiPaneController::stop()
{
    releasePane(m_focusPane, true);
}

void MultiPaneController::replay()
{
    if (!currentPath().isEmpty())
        retryOpen();
    else if (m_playlistModel->count())
        playPlaylistIndex(std::max(0, m_playlistModel->currentIndex()));
}

void MultiPaneController::beginSeekDrag()
{
    m_dragPane = seekable() && !isLive() ? m_focusPane : kNoPane;
    m_seekPreviewClock.invalidate();
}

void MultiPaneController::seekPane(Pane& pane, double seconds, mymedia::engine::SeekMode mode)
{
    if (!pane.m_session || !pane.m_session->seek(seconds, mode).ok())
        return;
    pane.m_expectedEpoch = pane.m_session->stats().streamEpoch;
    pane.m_waitForLanding = pane.m_paused && pane.m_info.hasVideo() && pane.m_visible && !m_windowSuspended;
    if (pane.m_paused)
    {
        pane.m_pausedFrame = {};
        clearPendingCapture(pane);
        if (pane.m_item)
            pane.m_item->preparePausedSeekFrame();
    }
    pane.m_object->setPosition(seconds);
    updateScheduling(pane.m_object->paneIndex());
}

void MultiPaneController::seekDragTo(double seconds)
{
    if (!seekable() || isLive() || m_dragPane != m_focusPane || !std::isfinite(seconds))
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(m_focusPane)]};
    seconds = std::clamp(seconds, 0.0, std::max(0.0, durationSec()));
    pane.m_object->setPosition(seconds);
    if (!m_seekPreviewClock.isValid() || m_seekPreviewClock.elapsed() >= kSeekPreviewThrottleMs)
    {
        seekPane(pane, seconds, mymedia::engine::SeekMode::KeyFrame);
        m_seekPreviewClock.restart();
    }
}
void MultiPaneController::endSeekDrag(double seconds)
{
    if (m_dragPane != m_focusPane)
        return;
    m_dragPane = kNoPane;
    seekAccurate(seconds);
}

void MultiPaneController::seekAccurate(double seconds)
{
    Pane& pane{m_panes[m_focusPane]};
    if (!pane.m_session || !seekable() || isLive() || !std::isfinite(seconds))
        return;
    seconds = std::clamp(seconds, 0.0, std::max(0.0, durationSec()));
    seekPane(pane, seconds, mymedia::engine::SeekMode::Accurate);
}
void MultiPaneController::seekRelative(double seconds)
{
    seekAccurate(positionSec() + seconds);
}
bool MultiPaneController::playPlaylistIndex(int index)
{
    if (!m_playlistModel || index < 0 || index >= m_playlistModel->count())
        return false;
    m_playlistModel->setCurrentIndex(index);
    return openFocused(m_playlistModel->pathAt(index));
}
bool MultiPaneController::playNext()
{
    if (!m_playlistModel || m_playlistModel->count() <= 0)
        return false;
    return playPlaylistIndex((m_playlistModel->currentIndex() + 1) % m_playlistModel->count());
}
bool MultiPaneController::playPrevious()
{
    if (!m_playlistModel || m_playlistModel->count() <= 0)
        return false;
    const int count{m_playlistModel->count()};
    return playPlaylistIndex((m_playlistModel->currentIndex() - 1 + count) % count);
}
void MultiPaneController::cycleLoopMode()
{
    setLoopMode((m_loopMode + 1) % kLoopModes);
}
void MultiPaneController::toggleMute()
{
    setFocusedMuted(!muted());
}
void MultiPaneController::adjustVolume(double delta)
{
    setFocusedVolume(volume() + delta);
}
void MultiPaneController::playAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        const PaneObject& object{*pane(index)};
        if (object.opening() || object.paused())
            setPanePaused(index, false);
        else if (object.stateName() == PlayerKeys::kStopped || object.stateName() == PlayerKeys::kEndOfFile)
            retryOpen(index);
    }
}
void MultiPaneController::pauseAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        setPanePaused(index, true);
}
void MultiPaneController::stopAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        if (!m_panes[static_cast<std::size_t>(index)].m_session && !m_panes[static_cast<std::size_t>(index)].m_object->opening())
            continue;
        releasePane(index, true, true);
    }
    syncAudioTracks();
    emit metricsChanged();
    emit focusedPaneChanged();
}
void MultiPaneController::closeAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        releasePane(index, false, true);
    syncAudioTracks();
    emit metricsChanged();
}
void MultiPaneController::setPaneHwDecodePreference(int index, int preference)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.m_hwPreference = std::clamp(preference, 0, kForceSw);
    pane.m_object->setHwDecodePreference(pane.m_hwPreference);
    if (pane.m_session)
        pane.m_session->setHwDecodePreference(engineHwPreference(m_forceSoftware ? kForceSw : pane.m_hwPreference));
}
void MultiPaneController::setAllPanesHwDecodePreference(int preference)
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        setPaneHwDecodePreference(index, preference);
}
void MultiPaneController::setPaneDecodeTierPolicy(int index, int policy)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.m_decodeTierPolicy = std::clamp(policy, 0, kForcePaused);
    pane.m_object->setDecodeTierPolicy(pane.m_decodeTierPolicy);
    if (pane.m_session)
        pane.m_session->setDecodeTierPolicy(engineTierPolicy(pane.m_decodeTierPolicy));
    updateScheduling(index);
}
void MultiPaneController::setAllPanesDecodeTierPolicy(int policy)
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        setPaneDecodeTierPolicy(index, policy);
}
void MultiPaneController::saveWindowSize(int width, int height)
{
    if (width > 0 && height > 0)
    {
        m_windowWidth = width;
        m_windowHeight = height;
        emit windowSizeChanged();
    }
}

void MultiPaneController::queuePaneEvent(int index, uint64_t generation, const mymedia::engine::PlayerEvent& event) noexcept
try
{
    QMetaObject::invokeMethod(this, [this, index, generation, event] {
        if (index < 0 || index >= kMaxMultiPanes || m_shutdown)
            return;
        Pane& pane{m_panes[static_cast<std::size_t>(index)]};
        if (generation != pane.m_sessionGeneration)
            return;
        using namespace mymedia::engine;
        if (!pane.m_session && event.type != PlayerEventType::Error)
            return;
        if (pane.m_expectedEpoch != kInvalidEpoch && event.epoch != kInvalidEpoch && event.epoch < pane.m_expectedEpoch)
            return;
        if (event.type == PlayerEventType::Error)
        {
            const bool expectedError{pane.m_expectedEpoch != kInvalidEpoch && event.epoch == pane.m_expectedEpoch};
            if (pane.m_session && event.epoch != kInvalidEpoch
                && event.epoch != pane.m_session->stats().streamEpoch && !expectedError)
                return;
            releasePane(index, true);
            pane.m_object->setError(displayUrl(QString::fromStdString(event.error.message)));
            if (index == m_focusPane && m_autoExit)
                emit autoExitRequested();
            return;
        }
        if (refreshMedia(pane))
            syncAudioTracks();
        if (isValidPts(event.positionSec) && m_dragPane != index && event.epoch == pane.m_session->stats().streamEpoch)
            pane.m_object->setPosition(event.positionSec);
        if (event.type != PlayerEventType::StateChanged || event.state != pane.m_session->state())
            return;
        switch (event.state)
        {
        case PlayerState::Playing:
            pane.m_object->setState(PlayerKeys::kPlaying);
            updateScheduling(index);
            break;
        case PlayerState::Paused:
        case PlayerState::Stopped:
            pane.m_object->setState(event.state == PlayerState::Paused ? PlayerKeys::kPaused : PlayerKeys::kStopped);
            updateScheduling(index);
            break;
        case PlayerState::EndOfFile:
        {
            if (event.epoch != pane.m_session->stats().streamEpoch)
                return;
            pane.m_expectedEpoch = kInvalidEpoch;
            m_scheduler->setPaneVisible(index, false);
            pane.m_object->setState(PlayerKeys::kEndOfFile);
            if (generation != pane.m_sessionGeneration || !pane.m_session || pane.m_paused
                || pane.m_session->state() != PlayerState::EndOfFile || m_dragPane == index)
                return;
            const int current{m_playlistModel->currentIndex()};
            const int count{m_playlistModel->count()};
            if (m_loopMode == kLoopSingle)
            {
                const mymedia::base::Status status{pane.m_session->replay()};
                if (!status.ok())
                {
                    releasePane(index, true);
                    pane.m_object->setError(displayUrl(QString::fromStdString(status.message)));
                    return;
                }
                pane.m_expectedEpoch = pane.m_session->stats().streamEpoch;
                updateScheduling(index);
            }
            else if (index == m_focusPane && count > 0 && (m_loopMode == kLoopPlaylist || (current >= 0 && current + 1 < count)))
                playNext();
            else if (m_autoExit && index == m_focusPane)
                emit autoExitRequested();
            break;
        }
        default: break;
        } }, Qt::AutoConnection);
}
catch (...)
{
}

bool MultiPaneController::protocolBackendAvailable() const noexcept
{
    return m_protocolAvailable;
}
