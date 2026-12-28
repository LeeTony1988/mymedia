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
constexpr int kCentiseconds{100};
constexpr int kSecondsPerMinute{60};
constexpr int kClockDigits{2};
constexpr int kRatePrecision{1};
constexpr double kMillisecondsPerSecond{1000.0};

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
        return QStringLiteral("DropNonRef");
    case DecodeTier::KeyFrameOnly:
        return QStringLiteral("KeyFrameOnly");
    case DecodeTier::Suspended:
        return QStringLiteral("Suspended");
    default:
        return QStringLiteral("Full");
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
    MultiPaneController* m_owner{};
    int m_index{};
    uint64_t m_generation{};
    void onEvent(const mymedia::engine::PlayerEvent& event) noexcept override
    {
        if (m_owner)
            m_owner->queuePaneEvent(m_index, m_generation, event);
    }
};

MultiPaneController::MultiPaneController(HostD3D11Device* host, QObject* parent)
    : MultiPaneController{nullptr, nullptr, host, false, parent}
{
}

MultiPaneController::MultiPaneController(AppConfigStore* store, I18nManager* i18n, HostD3D11Device* host, bool autoExit, QObject* parent)
    : QObject{parent}, m_runtime{std::make_unique<mymedia::engine::EngineRuntime>()}, m_audioDevice{std::make_unique<mymedia::audio_sdl::SdlAudioDevice>()}, m_scheduler{std::make_unique<VsyncScheduler>(nullptr, this)}, m_store{store}, m_i18n{i18n}, m_autoExit{autoExit}
{
    m_ffmpegSourceManager = std::make_unique<mymedia::engine::SourceManager>(mymedia::engine::createFfmpegStreamSourceFactory());
#if MYMEDIA_HAS_PROTOCOL
    m_protocolSourceManager = std::make_unique<mymedia::engine::SourceManager>(
        std::make_shared<mymedia::protocol::ProtocolSourceFactory>());
    m_protocolAvailable = true;
#endif
    m_openPool.setMaxThreadCount(kOpenThreadPoolMaxThreads);
    m_metricsTimer.setInterval(kMetricsRefreshIntervalMs);
    connect(&m_metricsTimer, &QTimer::timeout, this, &MultiPaneController::refreshMetrics);
    const AppConfig config{m_store ? m_store->load() : AppConfig{}};
    m_loopMode = config.loopMode;
    m_windowWidth = config.windowSize.width();
    m_windowHeight = config.windowSize.height();
    setFontFamily(config.fontFamily);
    m_playlistModel = std::make_unique<PlaylistModel>(this);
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
        m_paneObjects[index] = std::make_unique<PaneObject>(index, this);
        pane.m_object = m_paneObjects[index].get();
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
        connect(pane.m_object, &PaneObject::policyChanged, this, notify);
        connect(pane.m_object, &PaneObject::mediaChanged, this, notify);
    }
    m_metricsTimer.start();
    if (host && host->isValid())
        m_runtime->configureHostD3D11Device(host->device(), host->context());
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
    if (count != 1 && count != 4 && count != 9 && count != 16 && count != 32 && count != 64)
        return;
    if (m_layoutCount == count)
        return;
    m_layoutCount = count;
    m_zoomedPane = -1;
    if (m_focusPane < 0 || m_focusPane >= count)
        setFocusPane(0);
    applyVisibility();
    emit layoutCountChanged();
    emit zoomedPaneChanged();
}

void MultiPaneController::setFocusPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes || (m_zoomedPane < 0 && index >= m_layoutCount) || m_focusPane == index)
        return;
    const int previous{m_focusPane};
    m_dragPane = kNoPane;
    m_focusPane = index;
    m_playlistModel->setCurrentIndex(m_playlistModel->indexOfPath(currentPath()));
    if (previous >= 0 && m_panes[previous].m_session)
        m_panes[previous].m_session->setPriority(mymedia::engine::DecodePriority::Normal);
    if (m_panes[index].m_session)
        m_panes[index].m_session->setPriority(mymedia::engine::DecodePriority::High);
    syncAudioTracks();
    emit focusPaneChanged();
    emit focusedPaneChanged();
}

void MultiPaneController::toggleZoomPane(int index)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    setFocusPane(index);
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
    mymedia::engine::SourceManager* sourceManager{m_ffmpegSourceManager.get()};
#if MYMEDIA_HAS_PROTOCOL
    if (m_streamBackend == QStringLiteral("protocol") && m_protocolSourceManager)
        sourceManager = m_protocolSourceManager.get();
#endif
    pane.m_object->setOpening(true);
    pane.m_object->clearError();
    pane.m_object->setState(QStringLiteral("Opening"));
    m_openPool.start([this, index, requestId, url, sourceManager, cancelFlag] {
        std::shared_ptr<mymedia::engine::IMediaSource> source{};
        mymedia::base::Status status{sourceManager->acquireSource(url, source, {}, cancelFlag)};
        QMetaObject::invokeMethod(this, [this, index, requestId, status, source = std::move(source)]() mutable { finishAsyncOpen(index, requestId, status, std::move(source)); }, Qt::QueuedConnection);
    });
    return true;
}

void MultiPaneController::finishAsyncOpen(int index, uint64_t requestId, const mymedia::base::Status& status, std::shared_ptr<mymedia::engine::IMediaSource> source)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (m_shutdown || requestId != pane.m_openRequestId || !pane.m_cancelFlag
        || pane.m_cancelFlag->load(std::memory_order_acquire))
    {
        if (source)
            source->cancel();
        return;
    }
    pane.m_cancelFlag.reset();
    const auto fail{[this, index, &pane](const std::string& message) {
        ++pane.m_sessionGeneration;
        if (pane.m_session)
        {
            pane.m_session->close();
            pane.m_session.reset();
            pane.m_observer.reset();
            pane.m_audioTrack = kInvalidAudioTrackId;
            syncAudioTracks();
        }
        pane.m_object->setError(displayUrl(QString::fromStdString(message)));
        emit metricsChanged();
        if (index == m_focusPane && m_autoExit)
            emit autoExitRequested();
    }};
    if (!status.ok() || !source)
        return fail(status.message);
    pane.m_session = m_runtime->createSession();
    if (!pane.m_session)
    {
        source->cancel();
        return fail("Session allocation failed");
    }
    pane.m_capabilities = source->capabilities();
    pane.m_observer = std::make_shared<PaneObserver>();
    pane.m_observer->m_owner = this;
    pane.m_observer->m_index = index;
    pane.m_observer->m_generation = ++pane.m_sessionGeneration;
    pane.m_session->setPriority(index == m_focusPane ? mymedia::engine::DecodePriority::High : mymedia::engine::DecodePriority::Normal);
    pane.m_session->setHwDecodePreference(engineHwPreference(pane.m_hwPreference));
    pane.m_session->setDecodeTierPolicy(engineTierPolicy(pane.m_decodeTierPolicy));
    const mymedia::base::Status opened{pane.m_session->openWithSource(std::move(source), nullptr, pane.m_observer.get())};
    if (!opened.ok())
        return fail(opened.message);
    pane.m_session->setVisible(pane.m_visible);
    // Route audio before starting the demux pool, including muted audio-only clocks.
    refreshMedia(pane);
    syncAudioTracks();
    const mymedia::base::Status started{pane.m_session->start()};
    if (!started.ok())
        return fail(started.message);
    pane.m_sampleClock.start();
    pane.m_rendered = pane.m_item ? pane.m_item->renderedFrames() : 0;
    pane.m_object->setOpening(false);
    pane.m_object->setState(QStringLiteral("Playing"));
    m_scheduler->registerPane(index, [this, index](double now) { tickPane(index, now); });
    m_scheduler->setPaneVisible(index, pane.m_visible && pane.m_item && !pane.m_paused);
    emit metricsChanged();
}

void MultiPaneController::closePane(int index)
{
    releasePane(index, false);
}

void MultiPaneController::releasePane(int index, bool stopped)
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
    if (m_dragPane == index)
        m_dragPane = kNoPane;
    if (pane.m_session)
    {
        pane.m_session->close();
        pane.m_session.reset();
        pane.m_audioTrack = kInvalidAudioTrackId;
        syncAudioTracks();
    }
    pane.m_observer.reset();
    pane.m_paused = false;
    pane.m_info = {};
    pane.m_capabilities = {};
    pane.m_decoded = 0;
    pane.m_decodeFps = pane.m_renderFps = 0.0;
    if (!stopped)
        pane.m_path.clear();
    pane.m_object->clearError();
    pane.m_object->setOpening(false);
    pane.m_object->setState(stopped ? QStringLiteral("Stopped") : QStringLiteral("Idle"));
    pane.m_object->setMetrics(false, tierName(mymedia::engine::DecodeTier::Full));
    pane.m_object->setMedia(false, false, false, false, false, {}, {}, 0.0);
    pane.m_object->setPosition(0.0);
    if (pane.m_item)
    {
        pane.m_item->setPausedSnapshot(false);
        pane.m_item->clear();
    }
    emit metricsChanged();
    if (index == m_focusPane)
        emit focusedPaneChanged();
}

void MultiPaneController::setPanePaused(int index, bool paused)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!pane.m_session || pane.m_paused == paused)
        return;
    const mymedia::base::Status result{paused ? pane.m_session->pause() : pane.m_session->resume()};
    if (!result.ok())
        return;
    pane.m_paused = paused;
    pane.m_object->setState(paused ? QStringLiteral("Paused") : QStringLiteral("Playing"));
    if (pane.m_item)
        pane.m_item->setPausedSnapshot(paused);
    m_scheduler->setPaneVisible(index, pane.m_visible && pane.m_item && !paused);
    if (index == m_focusPane)
        emit focusedPaneChanged();
}

void MultiPaneController::attachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    disconnect(pane.m_detachConnection);
    pane.m_item = item;
    if (item)
    {
        pane.m_detachConnection = connect(item, &VideoItem::aboutToDetach, this, [this, index, item] {
            detachPaneVideoItem(index, item);
        });
        pane.m_rendered = item->renderedFrames();
        item->setPaneActive(pane.m_visible);
        item->setPausedSnapshot(pane.m_paused);
    }
    m_scheduler->setPaneVisible(index, pane.m_visible && pane.m_item && !pane.m_paused);
}

void MultiPaneController::detachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!item || pane.m_item == item)
    {
        disconnect(pane.m_detachConnection);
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

void MultiPaneController::syncAudioTracks()
{
    if (m_shutdown)
        return;
    AudioRouter& router{*m_runtime->audioRouter()};
    std::array<bool, kMaxMultiPanes> wanted{};
    std::size_t remaining{mymedia::engine::kMaxAudioRouterTracks};
    const auto select = [&](int index) {
        const Pane& pane{m_panes[index]};
        if (remaining && !wanted[index] && pane.m_visible && pane.m_session
            && (pane.m_info.hasAudio() || (pane.m_capabilities.deliveryMode == mymedia::engine::SourceDeliveryMode::PushAsync && !pane.m_info.hasVideo())))
        {
            wanted[index] = true;
            --remaining;
        }
    };
    if (m_focusPane >= 0)
        select(m_focusPane);
    if (m_audioMixMode == kMixAll)
    {
        for (int index{}; index < kMaxMultiPanes && remaining; ++index)
            select(index);
    }

    // Retire old owners before requesting any of the bounded router slots.
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[index]};
        if (!pane.m_session)
            continue;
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
            router.setTrackGain(pane.m_audioTrack, pane.m_gain);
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
        pane.m_gain = static_cast<float>(std::clamp(gain, 0.0, kMaxTrackGain));
        pane.m_object->setGain(pane.m_gain);
        if (pane.m_audioTrack != kInvalidAudioTrackId)
            m_runtime->audioRouter()->setTrackGain(pane.m_audioTrack, pane.m_gain);
    }
}

void MultiPaneController::tickPane(int index, double steadyNowSec)
{
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!pane.m_visible || !pane.m_item || !pane.m_session || pane.m_paused)
        return;
    const mymedia::engine::PolledVideoFrame frame{pane.m_session->pollDueFrame(steadyNowSec)};
    if (frame.result == mymedia::engine::FramePollResult::EndOfStream)
        m_scheduler->setPaneVisible(index, false);
    if (frame.result != mymedia::engine::FramePollResult::FrameReady)
        return;
    if (frame.hasGpuFrame())
        pane.m_item->submitGpuFrame(frame.gpuFrame);
    else
        pane.m_item->onVideoFrame(frame.frame);
}

void MultiPaneController::applyVisibility()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        Pane& pane{m_panes[static_cast<std::size_t>(index)]};
        pane.m_visible = m_zoomedPane >= 0 ? index == m_zoomedPane : index < m_layoutCount;
        pane.m_object->setVisibleInGrid(pane.m_visible);
        if (pane.m_session)
            pane.m_session->setVisible(pane.m_visible);
        if (pane.m_item)
            pane.m_item->setPaneActive(pane.m_visible);
        m_scheduler->setPaneVisible(index, pane.m_visible && pane.m_item && !pane.m_paused);
    }
    syncAudioTracks();
}

int MultiPaneController::runtimeActiveSessions() const
{
    return static_cast<int>(m_runtime->stats().activeSessions);
}
int MultiPaneController::runtimeVisibleSessions() const
{
    return static_cast<int>(m_runtime->stats().visibleSessions);
}
int MultiPaneController::runtimeHwSessions() const
{
    return static_cast<int>(m_runtime->stats().activeHwSessions);
}
int MultiPaneController::runtimeDegradedSessions() const
{
    return static_cast<int>(m_runtime->stats().degradedSessionCount);
}
double MultiPaneController::audioCallbackP99Us() const
{
    return m_runtime->audioRouter()->stats().callbackDurationP99Us;
}
qulonglong MultiPaneController::audioUnderrunCount() const
{
    return m_runtime->audioRouter()->stats().underrunCount;
}
double MultiPaneController::workingSetMiB() const
{
    return static_cast<double>(m_runtime->stats().processWorkingSetBytes) / kBytesPerMiB;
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
    return true;
}

void MultiPaneController::refreshMetrics()
{
    bool routingChanged{};
    for (Pane& pane : m_panes)
    {
        if (!pane.m_session)
            continue;
        if (refreshMedia(pane) || pane.m_session->audioTrackId() != pane.m_audioTrack)
            routingChanged = true;
        const mymedia::engine::PlaybackSessionStats stats{pane.m_session->stats()};
        if (pane.m_object->paneIndex() != m_dragPane && mymedia::engine::isValidPts(stats.masterClockSec))
            pane.m_object->setPosition(stats.masterClockSec);
        pane.m_object->setMetrics(stats.hardwareDecode, tierName(stats.decodeTier));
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
    const SourceManagerStats direct{m_ffmpegSourceManager->stats()};
    SourceManagerStats protocol{};
#if MYMEDIA_HAS_PROTOCOL
    protocol = m_protocolSourceManager->stats();
#endif
    const EngineRuntimeStats runtime{m_runtime->stats()};
    const AudioRouterStats audio{m_runtime->audioRouter()->stats()};
    const Pane& pane{m_panes[m_focusPane]};
    const PlaybackSessionStats stats{pane.m_session ? pane.m_session->stats() : PlaybackSessionStats{}};
    const auto rate{[](double value) { return QString::number(value, 'f', kRatePrecision); }};
    const auto codec{[](const std::string& name) { return name.empty() ? QStringLiteral("-") : QString::fromStdString(name); }};
    const qint64 ticks{qRound64(positionSec() * kCentiseconds)};
    const QString clock{QStringLiteral("%1:%2.%3")
            .arg(ticks / kCentiseconds / kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks / kCentiseconds % kSecondsPerMinute, kClockDigits, 10, QLatin1Char('0'))
            .arg(ticks % kCentiseconds, kClockDigits, 10, QLatin1Char('0'))};
    const QString backend{m_streamBackend == "protocol" ? QStringLiteral("Protocol") : QStringLiteral("FFmpeg")};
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
          << tr("State: %1 | %2 | Tier: %3").arg(stateName(), stats.hardwareDecode ? QStringLiteral("HW (D3D11VA)") : QStringLiteral("SW"), tierName(stats.decodeTier))
          << tr("Rate: Decode %1 fps | Render %2 fps | Drop %3").arg(rate(pane.m_decodeFps), rate(pane.m_renderFps)).arg(stats.droppedVideoFrames)
          << tr("Buffer: Packets %1 (%2 KiB) | Audio: %3 (Gain %4%)").arg(stats.queuedPacketItems).arg(rate(stats.queuedPacketBytes / kBytesPerKiB)).arg(audioState).arg(qRound(pane.m_gain * kPercent))
          << tr("Clock: %1 | Epoch %2").arg(clock).arg(stats.streamEpoch);
    return lines.join('\n');
}

void MultiPaneController::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;
    for (Pane& pane : m_panes)
        if (pane.m_cancelFlag)
            pane.m_cancelFlag->store(true, std::memory_order_release);
    m_metricsTimer.stop();
    m_scheduler->setWindow(nullptr);
    for (int index{}; index < kMaxMultiPanes; ++index)
        m_scheduler->unregisterPane(index);
    m_openPool.clear();
    m_openPool.waitForDone();
    m_runtime->audioRouter()->stop();
    for (int index{}; index < kMaxMultiPanes; ++index)
        closePane(index);
    m_runtime->shutdown();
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
            config.volume = static_cast<float>(std::clamp(volume(), 0.0, 1.0));
            config.muted = muted();
        }
        m_store->save(config);
    }
}

void MultiPaneController::attachWindow(QQuickWindow* window)
{
    m_scheduler->setWindow(window);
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
    if (backend == QStringLiteral("protocol") && !m_protocolAvailable)
        backend = QStringLiteral("ffmpeg");
    if (backend != QStringLiteral("protocol") && backend != QStringLiteral("ffmpeg"))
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
    return m_playlistModel.get();
}
void MultiPaneController::setFocusedMuted(bool value)
{
    if (m_focusPane >= 0)
        setPaneMuted(m_focusPane, value);
}
void MultiPaneController::setFocusedVolume(double value)
{
    if (m_focusPane >= 0)
        setPaneGain(m_focusPane, std::clamp(value, 0.0, 1.0));
}

PaneObject* MultiPaneController::pane(int index) const
{
    return index >= 0 && index < kMaxMultiPanes ? m_paneObjects[static_cast<std::size_t>(index)].get() : nullptr;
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
            closePane(index);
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
void MultiPaneController::seekDragTo(double seconds)
{
    if (!seekable() || isLive() || m_dragPane != m_focusPane || !std::isfinite(seconds))
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(m_focusPane)]};
    seconds = std::clamp(seconds, 0.0, std::max(0.0, durationSec()));
    pane.m_object->setPosition(seconds);
    if (!m_seekPreviewClock.isValid() || m_seekPreviewClock.elapsed() >= kSeekPreviewThrottleMs)
    {
        if (pane.m_session)
            pane.m_session->seek(seconds, mymedia::engine::SeekMode::KeyFrame);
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
    if (pane.m_session->seek(seconds, mymedia::engine::SeekMode::Accurate).ok())
        pane.m_object->setPosition(seconds);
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
        if (object.paused())
            setPanePaused(index, false);
        else if (object.stateName() == "Stopped" || object.stateName() == "EndOfFile")
            retryOpen(index);
    }
}
void MultiPaneController::pauseAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        if (m_panes[static_cast<std::size_t>(index)].m_session)
            setPanePaused(index, true);
}
void MultiPaneController::stopAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
    {
        if (!m_panes[static_cast<std::size_t>(index)].m_session && !m_panes[static_cast<std::size_t>(index)].m_object->opening())
            continue;
        releasePane(index, true);
    }
    emit focusedPaneChanged();
}
void MultiPaneController::closeAllPanes()
{
    for (int index{}; index < kMaxMultiPanes; ++index)
        closePane(index);
}
void MultiPaneController::setPaneHwDecodePreference(int index, int preference)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    pane.m_hwPreference = std::clamp(preference, 0, kForceSw);
    pane.m_object->setHwDecodePreference(pane.m_hwPreference);
    if (pane.m_session)
        pane.m_session->setHwDecodePreference(engineHwPreference(pane.m_hwPreference));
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
{
    QMetaObject::invokeMethod(this, [this, index, generation, event] {
        if (index < 0 || index >= kMaxMultiPanes || m_shutdown)
            return;
        Pane& pane{m_panes[static_cast<std::size_t>(index)]};
        if (generation != pane.m_sessionGeneration)
            return;
        using namespace mymedia::engine;
        if (!pane.m_session)
            return;
        if (refreshMedia(pane))
            syncAudioTracks();
        if (event.type == PlayerEventType::Error)
        {
            pane.m_object->setError(displayUrl(QString::fromStdString(event.error.message)));
            if (index == m_focusPane && m_autoExit)
                emit autoExitRequested();
            return;
        }
        if (isValidPts(event.positionSec) && m_dragPane != index && event.epoch == pane.m_session->stats().streamEpoch)
            pane.m_object->setPosition(event.positionSec);
        if (event.type != PlayerEventType::StateChanged || event.state != pane.m_session->state())
            return;
        switch (event.state)
        {
        case PlayerState::Playing: pane.m_object->setState(QStringLiteral("Playing")); break;
        case PlayerState::Paused: pane.m_object->setState(QStringLiteral("Paused")); break;
        case PlayerState::Stopped: pane.m_object->setState(QStringLiteral("Stopped")); break;
        case PlayerState::EndOfFile:
        {
            pane.m_object->setState(QStringLiteral("EndOfFile"));
            const int current{m_playlistModel->currentIndex()};
            const int count{m_playlistModel->count()};
            if (m_loopMode == kLoopSingle)
                retryOpen(index);
            else if (index == m_focusPane && count > 0 && (m_loopMode == kLoopPlaylist || (current >= 0 && current + 1 < count)))
                playNext();
            else if (m_autoExit && index == m_focusPane)
                emit autoExitRequested();
            break;
        }
        default: break;
        } }, Qt::QueuedConnection);
}

bool MultiPaneController::protocolBackendAvailable() const noexcept
{
    return m_protocolAvailable;
}
