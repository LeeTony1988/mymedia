#include "pane_object.h"
#include <algorithm>
#include <cmath>
PaneObject::PaneObject(int index, QObject* parent) : QObject{parent}, m_paneIndex{index} {}
void PaneObject::applySnapshot(const Snapshot& value)
{
    Snapshot snapshot{value};
    snapshot.positionSec = std::isfinite(snapshot.positionSec) ? std::max(0.0, snapshot.positionSec) : 0.0;
    snapshot.durationSec = std::isfinite(snapshot.durationSec) ? std::max(0.0, snapshot.durationSec) : 0.0;
    const bool stateChangedValue{m_snapshot.stateName != snapshot.stateName || m_snapshot.opening != snapshot.opening
        || m_snapshot.hasError != snapshot.hasError || m_snapshot.errorMessage != snapshot.errorMessage};
    const bool mediaChangedValue{m_snapshot.hasMedia != snapshot.hasMedia || m_snapshot.hasVideo != snapshot.hasVideo
        || m_snapshot.hasAudio != snapshot.hasAudio || m_snapshot.isLive != snapshot.isLive || m_snapshot.seekable != snapshot.seekable
        || m_snapshot.title != snapshot.title || m_snapshot.displaySource != snapshot.displaySource};
    const bool positionChangedValue{m_snapshot.positionSec != snapshot.positionSec || m_snapshot.durationSec != snapshot.durationSec};
    const bool metricsChangedValue{m_snapshot.hwActive != snapshot.hwActive || m_snapshot.decodeTierName != snapshot.decodeTierName};
    const bool rateChangedValue{m_snapshot.playbackRate != snapshot.playbackRate};
    const bool visibleChangedValue{m_snapshot.visibleInGrid != snapshot.visibleInGrid};
    m_snapshot = snapshot;
    if (stateChangedValue || visibleChangedValue)
        emit stateChanged();
    if (mediaChangedValue)
        emit mediaChanged();
    if (positionChangedValue)
        emit positionChanged();
    if (rateChangedValue)
        emit playbackRateChanged();
    if (metricsChangedValue)
        emit metricsChanged();
}
int PaneObject::paneIndex() const noexcept
{
    return m_paneIndex;
}
QString PaneObject::stateName() const
{
    return m_snapshot.stateName;
}
QString PaneObject::displayState() const
{
    if (m_snapshot.stateName == PlayerKeys::kIdle)
        return tr("Idle");
    if (opening())
        return tr("Opening");
    if (playing())
        return tr("Playing");
    if (paused())
        return tr("Paused");
    if (m_snapshot.stateName == PlayerKeys::kStopped)
        return tr("Stopped");
    if (m_snapshot.stateName == PlayerKeys::kEndOfFile)
        return tr("End of file");
    if (m_snapshot.stateName == PlayerKeys::kError)
        return tr("Error");
    return m_snapshot.stateName;
}

QString PaneObject::displayTier() const
{
    if (m_snapshot.decodeTierName == PlayerKeys::kDropNonRef)
        return tr("Drop non-reference frames");
    if (m_snapshot.decodeTierName == PlayerKeys::kKeyFrameOnly)
        return tr("Keyframes only");
    if (m_snapshot.decodeTierName == PlayerKeys::kSuspended)
        return tr("Suspended");
    return tr("Full");
}

bool PaneObject::opening() const noexcept
{
    return m_snapshot.opening;
}
bool PaneObject::playing() const noexcept
{
    return m_snapshot.stateName == PlayerKeys::kPlaying;
}
bool PaneObject::paused() const noexcept
{
    return m_snapshot.stateName == PlayerKeys::kPaused;
}
bool PaneObject::hasError() const noexcept
{
    return m_snapshot.hasError;
}
QString PaneObject::errorMessage() const
{
    return m_snapshot.errorMessage;
}
bool PaneObject::hasMedia() const noexcept
{
    return m_snapshot.hasMedia;
}
bool PaneObject::hasVideo() const noexcept
{
    return m_snapshot.hasVideo;
}
bool PaneObject::hasAudio() const noexcept
{
    return m_snapshot.hasAudio;
}
bool PaneObject::isLive() const noexcept
{
    return m_snapshot.isLive;
}
bool PaneObject::seekable() const noexcept
{
    return m_snapshot.seekable;
}
QString PaneObject::title() const
{
    return m_snapshot.title;
}
QString PaneObject::displaySource() const
{
    return m_snapshot.displaySource;
}
double PaneObject::positionSec() const noexcept
{
    return m_snapshot.positionSec;
}
double PaneObject::durationSec() const noexcept
{
    return m_snapshot.durationSec;
}
double PaneObject::playbackRate() const noexcept
{
    return m_snapshot.playbackRate;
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
    return m_snapshot.visibleInGrid;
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
    return m_snapshot.hwActive;
}
QString PaneObject::decodeTierName() const
{
    return m_snapshot.decodeTierName;
}
void PaneObject::resetPlayback(bool stopped)
{
    Snapshot next{};
    next.stateName = stopped ? PlayerKeys::kStopped : PlayerKeys::kIdle;
    next.playbackRate = m_snapshot.playbackRate;
    next.visibleInGrid = m_snapshot.visibleInGrid;
    applySnapshot(next);
}

void PaneObject::setState(const QString& value)
{
    if (m_snapshot.stateName == value)
        return;
    m_snapshot.stateName = value;
    emit stateChanged();
}
void PaneObject::setError(const QString& message)
{
    m_snapshot.hasError = true;
    m_snapshot.errorMessage = message;
    m_snapshot.stateName = PlayerKeys::kError;
    m_snapshot.opening = false;
    emit stateChanged();
}
void PaneObject::setPosition(double position)
{
    if (!std::isfinite(position))
        return;
    const double bounded{std::max(0.0, position)};
    if (m_snapshot.positionSec == bounded)
        return;
    m_snapshot.positionSec = bounded;
    emit positionChanged();
}
void PaneObject::setVisibleInGrid(bool value)
{
    if (m_snapshot.visibleInGrid == value)
        return;
    m_snapshot.visibleInGrid = value;
    emit stateChanged();
}
void PaneObject::setPlaybackRate(double value)
{
    if (m_snapshot.playbackRate == value)
        return;
    m_snapshot.playbackRate = value;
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
