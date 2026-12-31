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
constexpr int kLoopModes{AppConfig::kMaxLoopMode + 1};
constexpr int kNoPane{-1};
constexpr int kForceSw{2};
constexpr int kForcePaused{3};
QString mediaPath(const QUrl& url)
{
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

} // namespace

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
        if (m_shutdown || m_recovery.pending())
            return;
        m_windowSuspended = suspended;
        for (Pane& pane : m_panes)
        {
            if (!pane.m_visible)
                continue;
            pane.setActive(!suspended);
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
        pane.m_owner = this;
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
    if (m_ffmpegSourceManager)
        m_ffmpegSourceManager->bindRuntime(m_runtime);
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
        m_protocolSourceManager->bindRuntime(m_runtime);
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
    m_audioAvailable = status.ok();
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
    if (!PlayerKeys::supportsLayout(count))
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
    return m_panes[index].open(local);
}

void MultiPaneController::finishAsyncOpen(int index, uint64_t requestId, const mymedia::base::Status& status,
                                           std::shared_ptr<mymedia::engine::PlaybackSession> session,
                                           const mymedia::engine::SourceCapabilities& capabilities)
{
    m_panes[index].acceptOpen(requestId, status, std::move(session), capabilities);
}

void MultiPaneController::closePane(int index)
{
    releasePane(index, false);
}

void MultiPaneController::releasePane(int index, bool stopped, bool batch)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    m_panes[index].close(stopped, batch);
}

void MultiPaneController::setPanePaused(int index, bool paused)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    m_panes[index].setPaused(paused);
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
    const AudioTargets wanted{m_audioAvailable ? audioTargets() : AudioTargets{}};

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
            router.setTrackGain(pane.m_audioTrack, static_cast<float>(PaneSession::effectiveGain(pane.m_gain, pane.m_gainBoost)));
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
                static_cast<float>(PaneSession::effectiveGain(pane.m_gain, pane.m_gainBoost)));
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
            static_cast<float>(PaneSession::effectiveGain(pane.m_gain, enabled)));
    if (index == m_focusPane)
        refreshOsd();
}

void MultiPaneController::updateScheduling(int index)
{
    const Pane& pane{m_panes[index]};
    m_scheduler->setPaneVisible(index, !m_recovery.pending() && pane.m_session && pane.m_visible && !m_windowSuspended && pane.m_item
        && (!pane.m_paused || pane.m_waitForLanding)
        && pane.m_info.hasVideo() && pane.m_decodeTierPolicy != kForcePaused
        && (pane.m_object->playing() || pane.m_waitForLanding));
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
            pane.setActive(visible);
    }
    syncAudioTracks();
    emit metricsChanged();
}

QString MultiPaneController::displayUrl(const QString& url) const
{
    return QString::fromStdString(mymedia::engine::redactUrlForLog(url.toStdString()));
}

void MultiPaneController::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;
    disconnect(m_sceneGraphInvalidatedConnection);
    m_recovery.cancel();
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
        if (!m_store->save(config))
            qWarning() << "Cannot safely save player configuration";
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
    const QString& path{m_panes[m_focusPane].m_path};
    return PaneSession::networkUrl(path) ? displayUrl(path) : path;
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
    QStringList labels{};
    for (const QString& url : m_recentUrls)
        labels.append(displayUrl(url));
    return labels;
}
bool MultiPaneController::openRecent(int index, bool fill)
{
    if (index < 0 || index >= m_recentUrls.size())
        return false;
    const QString url{m_recentUrls.at(index)};
    return fill ? fillCurrentGrid(url) > 0 : openFocused(url);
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
        else if (!PaneSession::networkUrl(path))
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

void MultiPaneController::seekDragTo(double seconds)
{
    if (!seekable() || isLive() || m_dragPane != m_focusPane || !std::isfinite(seconds))
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(m_focusPane)]};
    seconds = std::clamp(seconds, 0.0, std::max(0.0, durationSec()));
    pane.m_object->setPosition(seconds);
    if (!m_seekPreviewClock.isValid() || m_seekPreviewClock.elapsed() >= kSeekPreviewThrottleMs)
    {
        pane.seek(seconds, mymedia::engine::SeekMode::KeyFrame);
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
    pane.seek(seconds, mymedia::engine::SeekMode::Accurate);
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
        pane.m_session->setHwDecodePreference(PaneSession::engineHwPreference(m_recovery.softwareOnly() ? kForceSw : pane.m_hwPreference));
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
        pane.m_session->setDecodeTierPolicy(PaneSession::engineTierPolicy(pane.m_decodeTierPolicy));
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
        m_panes[index].applyEvent(generation, event);
    }, Qt::AutoConnection);
}
catch (...)
{
}

bool MultiPaneController::protocolBackendAvailable() const noexcept
{
    return m_protocolAvailable;
}
