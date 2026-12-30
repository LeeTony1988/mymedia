#include "pane_object.h"
#include <algorithm>
#include <cmath>
PaneObject::PaneObject(int index, QObject* parent) : QObject{parent}, m_paneIndex{index} {}
int PaneObject::paneIndex() const noexcept
{
    return m_paneIndex;
}
QString PaneObject::stateName() const
{
    return m_stateName;
}
QString PaneObject::displayState() const
{
    if (m_stateName == PlayerKeys::kIdle)
        return tr("Idle");
    if (opening())
        return tr("Opening");
    if (playing())
        return tr("Playing");
    if (paused())
        return tr("Paused");
    if (m_stateName == PlayerKeys::kStopped)
        return tr("Stopped");
    if (m_stateName == PlayerKeys::kEndOfFile)
        return tr("End of file");
    if (m_stateName == PlayerKeys::kError)
        return tr("Error");
    return m_stateName;
}

QString PaneObject::displayTier() const
{
    if (m_decodeTierName == PlayerKeys::kDropNonRef)
        return tr("Drop non-reference frames");
    if (m_decodeTierName == PlayerKeys::kKeyFrameOnly)
        return tr("Keyframes only");
    if (m_decodeTierName == PlayerKeys::kSuspended)
        return tr("Suspended");
    return tr("Full");
}

bool PaneObject::opening() const noexcept
{
    return m_opening;
}
bool PaneObject::playing() const noexcept
{
    return m_stateName == PlayerKeys::kPlaying;
}
bool PaneObject::paused() const noexcept
{
    return m_stateName == PlayerKeys::kPaused;
}
bool PaneObject::hasError() const noexcept
{
    return m_hasError;
}
QString PaneObject::errorMessage() const
{
    return m_errorMessage;
}
bool PaneObject::hasMedia() const noexcept
{
    return m_hasMedia;
}
bool PaneObject::hasVideo() const noexcept
{
    return m_hasVideo;
}
bool PaneObject::hasAudio() const noexcept
{
    return m_hasAudio;
}
bool PaneObject::isLive() const noexcept
{
    return m_isLive;
}
bool PaneObject::seekable() const noexcept
{
    return m_seekable;
}
QString PaneObject::title() const
{
    return m_title;
}
QString PaneObject::displaySource() const
{
    return m_displaySource;
}
double PaneObject::positionSec() const noexcept
{
    return m_positionSec;
}
double PaneObject::durationSec() const noexcept
{
    return m_durationSec;
}
double PaneObject::playbackRate() const noexcept
{
    return m_playbackRate;
}
bool PaneObject::muted() const noexcept
{
    return m_muted;
}
bool PaneObject::solo() const noexcept
{
    return m_solo;
}
double PaneObject::gain() const noexcept
{
    return m_gain;
}
bool PaneObject::gainBoost() const noexcept
{
    return m_gainBoost;
}
bool PaneObject::visibleInGrid() const noexcept
{
    return m_visibleInGrid;
}
int PaneObject::hwDecodePreference() const noexcept
{
    return m_hwDecodePreference;
}
int PaneObject::decodeTierPolicy() const noexcept
{
    return m_decodeTierPolicy;
}
bool PaneObject::hwActive() const noexcept
{
    return m_hwActive;
}
QString PaneObject::decodeTierName() const
{
    return m_decodeTierName;
}
void PaneObject::setState(const QString& value)
{
    if (m_stateName == value)
        return;
    m_stateName = value;
    emit stateChanged();
}
void PaneObject::setOpening(bool value)
{
    if (m_opening == value)
        return;
    m_opening = value;
    emit stateChanged();
}
void PaneObject::setMedia(bool hasMedia, bool hasVideo, bool hasAudio, bool live, bool canSeek, const QString& title, const QString& source, double duration)
{
    const bool durationChanged{m_durationSec != duration};
    const bool changed{m_hasMedia != hasMedia || m_hasVideo != hasVideo || m_hasAudio != hasAudio || m_isLive != live || m_seekable != canSeek || m_title != title || m_displaySource != source || m_durationSec != duration};
    m_hasMedia = hasMedia;
    m_hasVideo = hasVideo;
    m_hasAudio = hasAudio;
    m_isLive = live;
    m_seekable = canSeek;
    m_title = title;
    m_displaySource = source;
    m_durationSec = duration;
    if (changed)
        emit mediaChanged();
    if (durationChanged)
        emit positionChanged();
}
void PaneObject::setError(const QString& message)
{
    m_hasError = true;
    m_errorMessage = message;
    m_stateName = PlayerKeys::kError;
    m_opening = false;
    emit stateChanged();
}
void PaneObject::clearError()
{
    if (!m_hasError && m_errorMessage.isEmpty())
        return;
    m_hasError = false;
    m_errorMessage.clear();
    emit stateChanged();
}
void PaneObject::setPosition(double position)
{
    if (!std::isfinite(position))
        return;
    const double bounded{std::max(0.0, position)};
    if (m_positionSec == bounded)
        return;
    m_positionSec = bounded;
    emit positionChanged();
}
void PaneObject::setVisibleInGrid(bool value)
{
    if (m_visibleInGrid == value)
        return;
    m_visibleInGrid = value;
    emit stateChanged();
}
void PaneObject::setMetrics(bool hw, const QString& tier)
{
    if (m_hwActive == hw && m_decodeTierName == tier)
        return;
    m_hwActive = hw;
    m_decodeTierName = tier;
    emit metricsChanged();
}
void PaneObject::setPlaybackRate(double value)
{
    if (m_playbackRate == value)
        return;
    m_playbackRate = value;
    emit playbackRateChanged();
}
void PaneObject::setMuted(bool value)
{
    if (m_muted == value)
        return;
    m_muted = value;
    emit audioChanged();
}
void PaneObject::setSolo(bool value)
{
    if (m_solo == value)
        return;
    m_solo = value;
    emit audioChanged();
}
void PaneObject::setGain(double value)
{
    if (m_gain == value)
        return;
    m_gain = value;
    emit audioChanged();
}
void PaneObject::setGainBoost(bool value)
{
    if (m_gainBoost == value)
        return;
    m_gainBoost = value;
    emit audioChanged();
}
void PaneObject::setHwDecodePreference(int value)
{
    if (m_hwDecodePreference == value)
        return;
    m_hwDecodePreference = value;
    emit policyChanged();
}
void PaneObject::setDecodeTierPolicy(int value)
{
    if (m_decodeTierPolicy == value)
        return;
    m_decodeTierPolicy = value;
    emit policyChanged();
}
