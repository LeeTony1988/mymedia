#include "player_controller.h"
#include "system_fonts.h"
#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <mymedia/base/log.h>
#include <QFileInfo>
#include <algorithm>
#include <cmath>

using mymedia::engine::MediaInfo;
using mymedia::engine::PlayerEvent;
using mymedia::engine::PlayerEventType;
using mymedia::engine::PlayerState;
using mymedia::engine::PlayerStats;
using mymedia::engine::SeekMode;

namespace
{
constexpr int kRefreshIntervalMs{100};
constexpr int kSeekPreviewIntervalMs{50};
constexpr int kFpsDigits{2};
constexpr int kClockDigits{3};

QString codecName(const std::string& codec)
{
    return codec.empty() ? QStringLiteral("-") : QString::fromStdString(codec);
}
} // namespace

// Each open has a distinct observer. A queued stop or EOF from an older file
// cannot alter the replacement session, even if the engine resets its epoch.
struct PlayerController::Observer final : mymedia::engine::IPlayerObserver
{
    Observer(PlayerController* owner, quint64 generation) : m_owner{owner}, m_generation{generation} {}
    void onEvent(const PlayerEvent& event) noexcept override
    {
        if (!m_owner)
            return;
        const auto deliver{[owner = m_owner, generation = m_generation, event] {
            if (owner && generation == owner->m_generation && !owner->m_shutdown)
                owner->handleEvent(event);
        }};
        QMetaObject::invokeMethod(m_owner.data(), deliver, Qt::QueuedConnection);
    }
    QPointer<PlayerController> m_owner{};
    quint64 m_generation{};
};

PlayerController::PlayerController(QObject* parent) : PlayerController{nullptr, nullptr, false, parent}
{
}

PlayerController::PlayerController(AppConfigStore* store, I18nManager* i18n, bool autoExit, QObject* parent)
    : QObject{parent}, m_store{store}, m_i18n{i18n}, m_config{store ? store->load() : AppConfig{}}, m_audio{std::make_unique<mymedia::audio_sdl::SdlAudioOutput>()}, m_player{std::make_unique<mymedia::engine::Player>()}, m_autoExit{autoExit}
{
    if (!m_config.fontFamily.isEmpty() && !SystemFonts::selectableFamilies().contains(m_config.fontFamily))
        m_config.fontFamily.clear();
    m_playlist.setPaths(m_config.playlist);
    m_audio->setVolume(m_config.volume);
    m_audio->setMuted(m_config.muted);
    if (m_i18n)
    {
        const QString language{m_config.language.isEmpty() ? I18nManager::detectSystemLanguage() : m_config.language};
        if (!m_i18n->setLanguage(language))
            qWarning() << "Translation unavailable for" << language;
        connect(m_i18n, &I18nManager::languageChanged, this, &PlayerController::refresh);
    }
    m_timer.setInterval(kRefreshIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, &PlayerController::refresh);
    refresh();
}

PlayerController::~PlayerController()
{
    shutdown();
}

QString PlayerController::stateName() const
{
    if (m_opening)
        return QStringLiteral("Opening");
    switch (m_state)
    {
    case PlayerState::Idle:
        return QStringLiteral("Idle");
    case PlayerState::Opened:
        return QStringLiteral("Opened");
    case PlayerState::Playing:
        return QStringLiteral("Playing");
    case PlayerState::Paused:
        return QStringLiteral("Paused");
    case PlayerState::EndOfFile:
        return QStringLiteral("EndOfFile");
    case PlayerState::Stopped:
        return QStringLiteral("Stopped");
    case PlayerState::Error:
        return QStringLiteral("Error");
    }
    Q_UNREACHABLE();
}

bool PlayerController::opening() const
{
    return m_opening;
}
bool PlayerController::playing() const
{
    return m_state == PlayerState::Playing;
}
bool PlayerController::paused() const
{
    return m_state == PlayerState::Paused;
}
bool PlayerController::hasError() const
{
    return !m_error.isEmpty();
}
QString PlayerController::errorMessage() const
{
    return m_error;
}
bool PlayerController::hasMedia() const
{
    return hasVideo() || hasAudio();
}
bool PlayerController::hasVideo() const
{
    return m_info.hasVideo();
}
bool PlayerController::hasAudio() const
{
    return m_info.hasAudio();
}
QString PlayerController::title() const
{
    return QFileInfo{m_path}.fileName();
}
QString PlayerController::currentPath() const
{
    return m_path;
}
double PlayerController::positionSec() const
{
    return m_position;
}
double PlayerController::durationSec() const
{
    return m_info.durationSec;
}
double PlayerController::volume() const
{
    return m_config.volume;
}
bool PlayerController::muted() const
{
    return m_config.muted;
}
int PlayerController::loopMode() const
{
    return m_config.loopMode;
}
bool PlayerController::osdVisible() const
{
    return m_osdVisible;
}
QString PlayerController::osdSummary() const
{
    return m_summary;
}
QString PlayerController::rhiBackend() const
{
    return m_backend;
}
PlaylistModel* PlayerController::playlistModel()
{
    return &m_playlist;
}
int PlayerController::windowWidth() const
{
    return m_config.windowSize.width();
}
int PlayerController::windowHeight() const
{
    return m_config.windowSize.height();
}

void PlayerController::attachVideoItem(VideoItem* item)
{
    if (m_shutdown || item == m_videoItem)
        return;
    if (m_videoItem)
        detachVideoItem(m_videoItem);
    m_videoItem = item;
    if (item)
    {
        connect(item, &VideoItem::rhiBackendNameChanged, this, &PlayerController::updateBackend);
        connect(item, &VideoItem::aboutToDetach, this, [this, item] { detachVideoItem(item); });
        connect(item, &VideoItem::renderedFramesChanged, this, [this] {
            if (!playing())
                refresh();
        });
    }
    updateBackend();
    if (item && m_opening)
        startCurrent();
}

void PlayerController::detachVideoItem(VideoItem* item)
{
    if (m_shutdown || !m_videoItem || (item && item != m_videoItem))
        return;
    const QPointer<VideoItem> attached{m_videoItem};
    closeSession(false);
    disconnect(attached.data(), nullptr, this, nullptr);
    m_videoItem.clear();
    updateBackend();
    if (hasMedia())
    {
        setMedia({});
        setState(PlayerState::Stopped, false, false);
    }
}

void PlayerController::updateBackend()
{
    const QString name{m_videoItem ? m_videoItem->rhiBackendName() : QString{}};
    if (m_backend == name)
        return;
    m_backend = name;
    emit rhiBackendChanged();
    refresh();
}

void PlayerController::closeSession(bool clearVideoItem)
{
    ++m_generation;
    m_timer.stop();
    m_dragging = false;
    m_player->stop();
    m_observer.reset();
    if (clearVideoItem && m_videoItem)
        m_videoItem->clear();
}

bool PlayerController::openFile(const QString& pathOrUrl)
{
    if (m_shutdown)
        return false;
    const QString path{PlaylistModel::normalizedPath(pathOrUrl)};
    if (path.isEmpty())
        return false;
    closeSession();
    m_path = path;
    m_playlist.addFile(path);
    m_playlist.setCurrentIndex(m_playlist.indexOfPath(path));
    setError({});
    setMedia({});
    setPosition(0.0);
    setState(PlayerState::Idle, true);
    return !m_videoItem || startCurrent();
}

bool PlayerController::startCurrent()
{
    m_renderedBase = m_videoItem->renderedFrames();
    m_observer = std::make_unique<Observer>(this, m_generation);
    mymedia::base::Status status{m_player->open(m_path.toStdString(), m_videoItem.data(), m_audio.get(), m_observer.get())};
    if (status.ok())
    {
        setMedia(m_player->mediaInfo());
        status = m_player->start();
    }
    if (!status.ok())
    {
        closeSession();
        setMedia({});
        setError(QString::fromStdString(status.message));
        setState(PlayerState::Error);
        return false;
    }
    return true;
}

bool PlayerController::openFiles(const QList<QUrl>& urls)
{
    if (m_shutdown)
        return false;
    QStringList files{};
    for (const QUrl& url : urls)
    {
        const QString path{url.isLocalFile() ? url.toLocalFile() : url.toString()};
        const QString local{PlaylistModel::normalizedPath(path)};
        if (!local.isEmpty())
            files.append(local);
    }
    if (files.isEmpty())
        return false;
    m_playlist.addFiles(files);
    return openFile(files.front());
}

bool PlayerController::retryOpen()
{
    return openFile(m_path);
}
bool PlayerController::playPlaylistIndex(int index)
{
    return openFile(m_playlist.pathAt(index));
}

bool PlayerController::playNext()
{
    if (!m_playlist.count())
        return false;
    return playPlaylistIndex((m_playlist.currentIndex() + 1) % m_playlist.count());
}

bool PlayerController::playPrevious()
{
    if (!m_playlist.count())
        return false;
    const int current{m_playlist.currentIndex()};
    return playPlaylistIndex(current <= 0 ? m_playlist.count() - 1 : current - 1);
}

void PlayerController::togglePlayPause()
{
    if (playing())
        pause();
    else if (paused() || m_state == PlayerState::EndOfFile)
        resume();
    else if (!m_opening)
    {
        if (!m_path.isEmpty())
            retryOpen();
        else
            playPlaylistIndex(std::max(0, m_playlist.currentIndex()));
    }
}

void PlayerController::pause()
{
    if (!m_shutdown && playing())
        m_player->pause();
}

void PlayerController::resume()
{
    if (!m_shutdown && (paused() || m_state == PlayerState::EndOfFile))
        m_player->resume();
}

void PlayerController::stop()
{
    if (m_shutdown || m_state == PlayerState::Stopped)
        return;
    closeSession();
    setMedia({});
    setPosition(0.0);
    setError({});
    setState(PlayerState::Stopped);
}

void PlayerController::replay()
{
    if (m_state == PlayerState::EndOfFile)
        resume();
    else if (playing() || paused())
    {
        seekAccurate(0.0);
        if (paused())
            resume();
    }
    else if (!m_opening)
        retryOpen();
}

void PlayerController::handleEvent(const PlayerEvent& event)
{
    switch (event.type)
    {
    case PlayerEventType::Error:
        closeSession();
        setMedia({});
        setError(QString::fromStdString(event.error.message));
        setState(PlayerState::Error);
        break;
    case PlayerEventType::StateChanged:
        if (event.state == PlayerState::EndOfFile && (m_player->state() != event.state || event.epoch != m_player->stats().epoch))
            return;
        setState(event.state);
        break;
    case PlayerEventType::SeekCompleted:
        if (!m_dragging && event.epoch == m_player->stats().epoch)
            setPosition(event.positionSec - m_info.startSec);
        updateOsd(m_player->stats());
        break;
    }
}

void PlayerController::setState(PlayerState state, bool opening, bool allowAutoExit)
{
    if (state == m_state && m_opening == opening)
        return;
    m_opening = opening;
    m_state = state;
    MYMEDIA_LOG_INFO("Player state: {}", stateName().toStdString());
    if (playing())
        m_timer.start();
    else
        m_timer.stop();
    refresh();
    emit stateChanged();
    if (m_shutdown)
        return;
    if (state == PlayerState::EndOfFile)
        handleEnd();
    else if (allowAutoExit && m_autoExit && (state == PlayerState::Error || state == PlayerState::Stopped))
        emit autoExitRequested();
}

void PlayerController::handleEnd()
{
    MYMEDIA_LOG_INFO("Playback summary: {}", m_summary.toStdString());
    const int count{m_playlist.count()};
    const int next{m_playlist.currentIndex() + 1};
    const LoopMode mode{static_cast<LoopMode>(loopMode())};
    if (mode == LoopMode::LoopSingle || (mode == LoopMode::LoopPlaylist && count == 1))
        resume();
    else if (next < count)
        playPlaylistIndex(next);
    else if (mode == LoopMode::LoopPlaylist && count > 0)
        playPlaylistIndex(0);
    else if (m_autoExit)
        emit autoExitRequested();
}

void PlayerController::setMedia(const MediaInfo& info)
{
    const double previous{durationSec()};
    m_info = info;
    if (!std::isfinite(m_info.durationSec) || m_info.durationSec < 0.0)
        m_info.durationSec = 0.0;
    emit mediaChanged();
    if (previous != durationSec())
        emit durationChanged();
}

void PlayerController::setError(const QString& message)
{
    if (m_error == message)
        return;
    m_error = message;
    if (hasError())
        MYMEDIA_LOG_ERROR("Playback failed: {}", message.toStdString());
    emit errorChanged();
}

void PlayerController::refresh()
{
    const PlayerStats stats{hasMedia() ? m_player->stats() : PlayerStats{}};
    if (!m_dragging)
    {
        if (m_state == PlayerState::EndOfFile && durationSec() > 0.0)
            setPosition(durationSec());
        else if (playing())
            setPosition(stats.masterClockSec - m_info.startSec);
    }
    updateOsd(stats);
}

void PlayerController::updateOsd(const PlayerStats& stats)
{
    const quint64 rendered{m_videoItem && hasVideo() ? m_videoItem->renderedFrames() - m_renderedBase : 0};
    const QString clock{std::isfinite(stats.masterClockSec) ? QString::number(stats.masterClockSec, 'f', kClockDigits) : QStringLiteral("-")};
    const QString summary{tr(
        "Video: %1  %2x%3  %4 FPS\nAudio: %5  %6 Hz  %7 ch\n"
        "Decoded: %8  Presented: %9\nDropped: %10  Rendered: %11\n"
        "Master clock: %12 s  Epoch: %13\nRHI: %14")
            .arg(codecName(m_info.video.codec))
            .arg(m_info.video.width)
            .arg(m_info.video.height)
            .arg(m_info.video.fps, 0, 'f', kFpsDigits)
            .arg(codecName(m_info.audio.codec))
            .arg(m_info.audio.sampleRate)
            .arg(m_info.audio.channels)
            .arg(stats.decodedVideoFrames)
            .arg(stats.presentedVideoFrames)
            .arg(stats.droppedVideoFrames)
            .arg(rendered)
            .arg(clock)
            .arg(stats.epoch)
            .arg(m_backend.isEmpty() ? QStringLiteral("-") : m_backend)};
    if (summary == m_summary)
        return;
    m_summary = summary;
    emit osdSummaryChanged();
}

void PlayerController::setPosition(double seconds)
{
    if (!std::isfinite(seconds))
        return;
    const double bounded{durationSec() > 0.0 ? std::clamp(seconds, 0.0, durationSec()) : std::max(0.0, seconds)};
    if (m_position == bounded)
        return;
    m_position = bounded;
    emit positionChanged();
}

void PlayerController::seek(double seconds, SeekMode mode)
{
    if (m_shutdown || !hasMedia() || !std::isfinite(seconds))
        return;
    setPosition(seconds);
    m_player->seek(m_info.startSec + m_position, mode);
}

void PlayerController::beginSeekDrag()
{
    m_dragging = hasMedia();
    m_lastPreview.invalidate();
}

void PlayerController::seekDragTo(double seconds)
{
    if (!m_dragging || !std::isfinite(seconds))
        return;
    setPosition(seconds);
    if (m_lastPreview.isValid() && m_lastPreview.elapsed() < kSeekPreviewIntervalMs)
        return;
    m_lastPreview.start();
    seek(seconds, SeekMode::KeyFrame);
}

void PlayerController::endSeekDrag(double seconds)
{
    m_dragging = false;
    seekAccurate(seconds);
}

void PlayerController::seekAccurate(double seconds)
{
    seek(seconds, SeekMode::Accurate);
}
void PlayerController::seekRelative(double deltaSeconds)
{
    seekAccurate(m_position + deltaSeconds);
}

void PlayerController::setVolume(double value)
{
    if (!std::isfinite(value))
        return;
    const float level{static_cast<float>(std::clamp(value, double(AppConfig::kMinVolume), double(AppConfig::kMaxVolume)))};
    if (m_config.volume == level)
        return;
    m_config.volume = level;
    m_audio->setVolume(level);
    emit volumeChanged();
}

void PlayerController::adjustVolume(double delta)
{
    setVolume(volume() + delta);
}
void PlayerController::toggleMute()
{
    setMuted(!muted());
}

void PlayerController::setMuted(bool value)
{
    if (m_config.muted == value)
        return;
    m_config.muted = value;
    m_audio->setMuted(value);
    emit mutedChanged();
}

void PlayerController::setLoopMode(int value)
{
    const int mode{std::clamp(value, AppConfig::kMinLoopMode, AppConfig::kMaxLoopMode)};
    if (mode == m_config.loopMode)
        return;
    m_config.loopMode = mode;
    emit loopModeChanged();
}

void PlayerController::cycleLoopMode()
{
    setLoopMode(loopMode() == AppConfig::kMaxLoopMode ? AppConfig::kMinLoopMode : loopMode() + 1);
}

void PlayerController::setOsdVisible(bool value)
{
    if (m_osdVisible == value)
        return;
    m_osdVisible = value;
    if (value)
        refresh();
    emit osdVisibleChanged();
}

QString PlayerController::fontFamily() const
{
    return m_config.fontFamily;
}

void PlayerController::setFontFamily(const QString& family)
{
    if (family == m_config.fontFamily || (!family.isEmpty() && !SystemFonts::selectableFamilies().contains(family)))
        return;
    m_config.fontFamily = family;
    emit fontFamilyChanged();
}

void PlayerController::saveWindowSize(int width, int height)
{
    const QSize size{QSize{width, height}.expandedTo(AppConfig::kMinimumWindowSize)};
    if (size == m_config.windowSize)
        return;
    m_config.windowSize = size;
    emit windowSizeChanged();
}

void PlayerController::shutdown()
{
    if (m_shutdown)
        return;
    m_shutdown = true;
    closeSession();
    if (m_videoItem)
    {
        disconnect(m_videoItem, nullptr, this, nullptr);
        m_videoItem.clear();
    }
    m_audio->close();
    setMedia({});
    setPosition(0.0);
    setState(PlayerState::Stopped);
    if (m_store)
    {
        if (m_i18n)
            m_config.language = m_i18n->language();
        m_config.playlist = m_playlist.paths();
        if (!m_store->save(m_config))
            qWarning() << "Could not save configuration" << m_store->filePath();
    }
}
