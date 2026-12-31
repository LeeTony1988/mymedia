#ifndef MYMEDIA_PLAYER_QT6_PLAYER_KEYS_H
#define MYMEDIA_PLAYER_QT6_PLAYER_KEYS_H

#include <QStringList>
#include <algorithm>
#include <array>

namespace PlayerKeys
{
inline constexpr std::array kLayouts{1, 4, 9, 16, 32, 64};
inline bool supportsLayout(int count)
{
    return std::find(kLayouts.begin(), kLayouts.end(), count) != kLayouts.end();
}
inline QStringList layoutLabels()
{
    QStringList labels{};
    for (int layout : kLayouts)
        labels.append(QString::number(layout));
    return labels;
}
inline constexpr QLatin1StringView kProtocol{"protocol"};
inline constexpr QLatin1StringView kFfmpeg{"ffmpeg"};
inline constexpr QLatin1StringView kIdle{"Idle"};
inline constexpr QLatin1StringView kOpening{"Opening"};
inline constexpr QLatin1StringView kPlaying{"Playing"};
inline constexpr QLatin1StringView kPaused{"Paused"};
inline constexpr QLatin1StringView kStopped{"Stopped"};
inline constexpr QLatin1StringView kEndOfFile{"EndOfFile"};
inline constexpr QLatin1StringView kError{"Error"};
inline constexpr QLatin1StringView kFull{"Full"};
inline constexpr QLatin1StringView kDropNonRef{"DropNonRef"};
inline constexpr QLatin1StringView kKeyFrameOnly{"KeyFrameOnly"};
inline constexpr QLatin1StringView kSuspended{"Suspended"};
} // namespace PlayerKeys

#endif
