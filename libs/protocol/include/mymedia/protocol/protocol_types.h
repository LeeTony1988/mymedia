#ifndef MYMEDIA_PROTOCOL_PROTOCOL_TYPES_H
#define MYMEDIA_PROTOCOL_PROTOCOL_TYPES_H

#include <mymedia/base/status.h>
#include <mymedia/protocol/protocol_exports.h>
#include <cstddef>
#include <cstdint>
#include <string>

namespace mymedia::protocol
{
inline constexpr uint32_t kDefaultReconnectInitialDelayMs{200};
inline constexpr uint32_t kDefaultReconnectMaxDelayMs{5000};
inline constexpr double kDefaultReconnectMultiplier{2.0};
inline constexpr uint32_t kDefaultConnectTimeoutMs{5000};
inline constexpr uint32_t kDefaultReadTimeoutMs{10000};
inline constexpr std::size_t kDefaultMaxRecvBufferBytes{4U * 1024U * 1024U};
inline constexpr std::size_t kDefaultMaxSendBufferBytes{512U * 1024U};

enum class ProtocolType
{
    Unknown,
    HttpFlv,
    Rtmp,
    Rtsp,
    MpegTs
};

struct ParsedUrl
{
    ProtocolType protocol{ProtocolType::Unknown};
    std::string scheme{};
    std::string userInfo{};
    std::string host{};
    uint16_t port{};
    std::string path{};
    std::string query{};
    std::string rtmpApp{};
    std::string rtmpStream{};
};

MYMEDIA_PROTOCOL_API base::Status parseProtocolUrl(const std::string& url, ParsedUrl& out);

struct ReconnectPolicy
{
    bool enabled{true};
    uint32_t initialDelayMs{kDefaultReconnectInitialDelayMs};
    uint32_t maxDelayMs{kDefaultReconnectMaxDelayMs};
    double backoffMultiplier{kDefaultReconnectMultiplier};
    uint32_t maxRetries{};
    uint32_t connectTimeoutMs{kDefaultConnectTimeoutMs};
    uint32_t readTimeoutMs{kDefaultReadTimeoutMs};
    std::size_t maxRecvBufferBytes{kDefaultMaxRecvBufferBytes};
    std::size_t maxSendBufferBytes{kDefaultMaxSendBufferBytes};
};

struct ProtocolClientStats
{
    bool connected{};
    uint64_t reconnectCount{};
    uint64_t bytesReceived{};
    uint64_t packetsEmitted{};
    uint64_t parseErrors{};
    base::Status lastError{};
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_PROTOCOL_TYPES_H
