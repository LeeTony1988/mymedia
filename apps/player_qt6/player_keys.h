#ifndef MYMEDIA_PLAYER_QT6_PLAYER_KEYS_H
#define MYMEDIA_PLAYER_QT6_PLAYER_KEYS_H

#include <QString>

namespace PlayerKeys
{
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
