#ifndef MYMEDIA_PLAYER_QT6_PANE_OBJECT_H
#define MYMEDIA_PLAYER_QT6_PANE_OBJECT_H
#include "player_keys.h"
#include "app_config_store.h"
#include <mymedia/engine/media_types.h>
#include <QtQml/qqmlregistration.h>
#include <QObject>
#include <QString>
class PaneObject final : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by MultiPaneController")
    Q_PROPERTY(int paneIndex READ paneIndex CONSTANT)
    Q_PROPERTY(QString stateName READ stateName NOTIFY stateChanged)
    Q_PROPERTY(bool opening READ opening NOTIFY stateChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY stateChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY stateChanged)
    Q_PROPERTY(bool hasError READ hasError NOTIFY stateChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY stateChanged)
    Q_PROPERTY(bool hasMedia READ hasMedia NOTIFY mediaChanged)
    Q_PROPERTY(bool hasVideo READ hasVideo NOTIFY mediaChanged)
    Q_PROPERTY(bool hasAudio READ hasAudio NOTIFY mediaChanged)
    Q_PROPERTY(bool isLive READ isLive NOTIFY mediaChanged)
    Q_PROPERTY(bool seekable READ seekable NOTIFY mediaChanged)
    Q_PROPERTY(QString title READ title NOTIFY mediaChanged)
    Q_PROPERTY(QString displaySource READ displaySource NOTIFY mediaChanged)
    Q_PROPERTY(double positionSec READ positionSec NOTIFY positionChanged)
    Q_PROPERTY(double durationSec READ durationSec NOTIFY positionChanged)
    Q_PROPERTY(double playbackRate READ playbackRate NOTIFY playbackRateChanged)
    Q_PROPERTY(bool muted READ muted NOTIFY audioChanged)
    Q_PROPERTY(bool solo READ solo NOTIFY audioChanged)
    Q_PROPERTY(double gain READ gain NOTIFY audioChanged)
    Q_PROPERTY(bool gainBoost READ gainBoost NOTIFY audioChanged)
    Q_PROPERTY(bool visibleInGrid READ visibleInGrid NOTIFY stateChanged)
    Q_PROPERTY(int hwDecodePreference READ hwDecodePreference NOTIFY policyChanged)
    Q_PROPERTY(int decodeTierPolicy READ decodeTierPolicy NOTIFY policyChanged)
    Q_PROPERTY(bool hwActive READ hwActive NOTIFY metricsChanged)
    Q_PROPERTY(QString decodeTierName READ decodeTierName NOTIFY metricsChanged)
public:
    struct Snapshot
    {
        QString stateName{PlayerKeys::kIdle};
        QString errorMessage{};
        QString title{};
        QString displaySource{};
        QString decodeTierName{PlayerKeys::kFull};
        bool opening{};
        bool hasError{};
        bool hasMedia{};
        bool hasVideo{};
        bool hasAudio{};
        bool isLive{};
        bool seekable{};
        bool visibleInGrid{};
        bool hwActive{};
        double positionSec{};
        double durationSec{};
        double playbackRate{mymedia::engine::kDefaultPlaybackRate};
    };
    explicit PaneObject(int index, QObject* parent = nullptr);
    void applySnapshot(const Snapshot& snapshot);
    int paneIndex() const noexcept;
    QString stateName() const;
    QString displayState() const;
    QString displayTier() const;
    bool opening() const noexcept;
    bool playing() const noexcept;
    bool paused() const noexcept;
    bool hasError() const noexcept;
    QString errorMessage() const;
    bool hasMedia() const noexcept;
    bool hasVideo() const noexcept;
    bool hasAudio() const noexcept;
    bool isLive() const noexcept;
    bool seekable() const noexcept;
    QString title() const;
    QString displaySource() const;
    double positionSec() const noexcept;
    double durationSec() const noexcept;
    double playbackRate() const noexcept;
    bool muted() const noexcept;
    bool solo() const noexcept;
    double gain() const noexcept;
    bool gainBoost() const noexcept;
    bool visibleInGrid() const noexcept;
    int hwDecodePreference() const noexcept;
    int decodeTierPolicy() const noexcept;
    bool hwActive() const noexcept;
    QString decodeTierName() const;

private:
    friend class MultiPaneController;
    friend struct PaneSession;
    Snapshot snapshot() const { return m_snapshot; }
    void resetPlayback(bool stopped);
    void setState(const QString& value);
    void setError(const QString& message);
    void setPosition(double position);
    void setVisibleInGrid(bool value);
    void setPlaybackRate(double value);
    void setMuted(bool value);
    void setSolo(bool value);
    void setGain(double value);
    void setGainBoost(bool value);
    void setHwDecodePreference(int value);
    void setDecodeTierPolicy(int value);
signals:
    void stateChanged();
    void mediaChanged();
    void positionChanged();
    void playbackRateChanged();
    void audioChanged();
    void policyChanged();
    void metricsChanged();

private:
    int m_paneIndex{};
    Snapshot m_snapshot{};
    bool m_muted{false};
    bool m_solo{false};
    double m_gain{AppConfig::kDefaultVolume};
    bool m_gainBoost{false};
    int m_hwDecodePreference{0};
    int m_decodeTierPolicy{0};
};
#endif
