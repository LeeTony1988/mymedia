#ifndef MYMEDIA_PLAYER_QT6_PLAYER_CONTROLLER_H
#define MYMEDIA_PLAYER_QT6_PLAYER_CONTROLLER_H

#include <mymedia/engine/player.h>
#include <QElapsedTimer>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <memory>
#include "app_config_store.h"
#include "i18n_manager.h"
#include "playlist_model.h"
#include "video_item.h"

namespace mymedia::audio_sdl
{
class SdlAudioOutput;
}

class PlayerController final : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by application")
    Q_PROPERTY(QString stateName READ stateName NOTIFY stateChanged)
    Q_PROPERTY(bool opening READ opening NOTIFY stateChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY stateChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY stateChanged)
    Q_PROPERTY(bool hasError READ hasError NOTIFY errorChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorChanged)
    Q_PROPERTY(bool hasMedia READ hasMedia NOTIFY mediaChanged)
    Q_PROPERTY(bool hasVideo READ hasVideo NOTIFY mediaChanged)
    Q_PROPERTY(bool hasAudio READ hasAudio NOTIFY mediaChanged)
    Q_PROPERTY(QString title READ title NOTIFY mediaChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY mediaChanged)
    Q_PROPERTY(double positionSec READ positionSec NOTIFY positionChanged)
    Q_PROPERTY(double durationSec READ durationSec NOTIFY durationChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY mutedChanged)
    Q_PROPERTY(int loopMode READ loopMode WRITE setLoopMode NOTIFY loopModeChanged)
    Q_PROPERTY(bool osdVisible READ osdVisible WRITE setOsdVisible NOTIFY osdVisibleChanged)
    Q_PROPERTY(QString osdSummary READ osdSummary NOTIFY osdSummaryChanged)
    Q_PROPERTY(QString rhiBackend READ rhiBackend NOTIFY rhiBackendChanged)
    Q_PROPERTY(PlaylistModel* playlistModel READ playlistModel CONSTANT)
    Q_PROPERTY(int windowWidth READ windowWidth NOTIFY windowSizeChanged)
    Q_PROPERTY(int windowHeight READ windowHeight NOTIFY windowSizeChanged)
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily NOTIFY fontFamilyChanged)

public:
    enum class LoopMode
    {
        StopAtEnd = 0,
        LoopPlaylist = 1,
        LoopSingle = 2
    };
    Q_ENUM(LoopMode)
    explicit PlayerController(QObject* parent = nullptr);
    PlayerController(AppConfigStore* store, I18nManager* i18n, bool autoExit = false, QObject* parent = nullptr);
    ~PlayerController() override;

    QString stateName() const;
    bool opening() const;
    bool playing() const;
    bool paused() const;
    bool hasError() const;
    QString errorMessage() const;
    bool hasMedia() const;
    bool hasVideo() const;
    bool hasAudio() const;
    QString title() const;
    QString currentPath() const;
    double positionSec() const;
    double durationSec() const;
    double volume() const;
    void setVolume(double value);
    bool muted() const;
    void setMuted(bool value);
    int loopMode() const;
    void setLoopMode(int value);
    bool osdVisible() const;
    void setOsdVisible(bool value);
    QString osdSummary() const;
    QString rhiBackend() const;
    PlaylistModel* playlistModel();
    int windowWidth() const;
    int windowHeight() const;
    QString fontFamily() const;
    void setFontFamily(const QString& family);

    Q_INVOKABLE void attachVideoItem(VideoItem* item);
    Q_INVOKABLE void detachVideoItem(VideoItem* item = nullptr);
    Q_INVOKABLE bool openFile(const QString& pathOrUrl);
    Q_INVOKABLE bool openFiles(const QList<QUrl>& urls);
    Q_INVOKABLE bool retryOpen();
    Q_INVOKABLE bool playPlaylistIndex(int index);
    Q_INVOKABLE bool playNext();
    Q_INVOKABLE bool playPrevious();
    Q_INVOKABLE void togglePlayPause();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void resume();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void replay();
    Q_INVOKABLE void beginSeekDrag();
    Q_INVOKABLE void seekDragTo(double seconds);
    Q_INVOKABLE void endSeekDrag(double seconds);
    Q_INVOKABLE void seekAccurate(double seconds);
    Q_INVOKABLE void seekRelative(double deltaSeconds);
    Q_INVOKABLE void adjustVolume(double delta);
    Q_INVOKABLE void toggleMute();
    Q_INVOKABLE void cycleLoopMode();
    Q_INVOKABLE void saveWindowSize(int width, int height);
    Q_INVOKABLE void shutdown();
signals:
    void stateChanged();
    void errorChanged();
    void mediaChanged();
    void positionChanged();
    void durationChanged();
    void volumeChanged();
    void mutedChanged();
    void loopModeChanged();
    void osdVisibleChanged();
    void osdSummaryChanged();
    void rhiBackendChanged();
    void windowSizeChanged();
    void fontFamilyChanged();
    void autoExitRequested();

private:
    struct Observer;
    void closeSession(bool clearVideoItem = true);
    bool startCurrent();
    void handleEvent(const mymedia::engine::PlayerEvent& event);
    void handleEnd();
    void setState(mymedia::engine::PlayerState state, bool opening = false, bool allowAutoExit = true);
    void setError(const QString& message);
    void setMedia(const mymedia::engine::MediaInfo& info);
    void refresh();
    void updateBackend();
    void updateOsd(const mymedia::engine::PlayerStats& stats);
    void setPosition(double seconds);
    void seek(double seconds, mymedia::engine::SeekMode mode);

    AppConfigStore* m_store{};
    QPointer<I18nManager> m_i18n{};
    AppConfig m_config{};
    PlaylistModel m_playlist{};
    QPointer<VideoItem> m_videoItem{};
    std::unique_ptr<mymedia::audio_sdl::SdlAudioOutput> m_audio{};
    std::unique_ptr<Observer> m_observer{};
    std::unique_ptr<mymedia::engine::Player> m_player{};
    mymedia::engine::PlayerState m_state{mymedia::engine::PlayerState::Idle};
    mymedia::engine::MediaInfo m_info{};
    QString m_path{};
    QString m_error{};
    QString m_backend{};
    QString m_summary{};
    QTimer m_timer{};
    QElapsedTimer m_lastPreview{};
    double m_position{};
    quint64 m_generation{};
    quint64 m_renderedBase{};
    bool m_opening{};
    bool m_dragging{};
    bool m_osdVisible{};
    bool m_autoExit{};
    bool m_shutdown{};
};
#endif
