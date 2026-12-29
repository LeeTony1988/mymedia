#ifndef MYMEDIA_PROTOCOL_CLIENT_INTERNAL_H
#define MYMEDIA_PROTOCOL_CLIENT_INTERNAL_H

#include <chrono>
#include "common.h"

namespace mymedia::protocol
{
inline constexpr View kHeaderEnd{"\r\n\r\n"};
inline constexpr View kLineEnd{"\r\n"};
inline constexpr unsigned kSuccess{200};
inline constexpr View kEncoding{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};

inline std::string authority(const ParsedUrl& url)
{
    const std::string host{url.host.find(':') == std::string::npos ? url.host : "[" + url.host + "]"};
    return host + ":" + std::to_string(url.port);
}
inline std::string target(const ParsedUrl& url)
{
    return url.path + (url.query.empty() ? "" : "?" + url.query);
}

inline std::string basicAuthorization(const ParsedUrl& url)
{
    if (url.userInfo.empty())
        return {};
    std::string out{};
    uint32_t acc{};
    unsigned bits{};
    for (unsigned char c : url.userInfo)
    {
        acc = (acc << 8) | c;
        bits += 8;
        while (bits >= 6)
        {
            bits -= 6;
            out.push_back(kEncoding[(acc >> bits) & 63]);
        }
    }
    if (bits)
        out.push_back(kEncoding[(acc << (6 - bits)) & 63]);
    while (out.size() % 4)
        out += '=';
    return "Authorization: Basic " + out + "\r\n";
}

inline View headerValue(View headers, View name)
{
    while (!headers.empty())
    {
        View field{take(headers, '\n')};
        const View key{trim(take(field, ':'))};
        if (lower(key) == name)
            return trim(field);
    }
    return {};
}

inline bool successResponse(View line, View prefix)
{
    if (line.substr(0, prefix.size()) != prefix)
        return false;
    take(line, ' ');
    unsigned code{};
    return parseInteger(take(line, ' '), code) && code == kSuccess;
}

struct Transport
{
    virtual ~Transport() = default;
    virtual Status send(Bytes data) = 0;
    Status sendText(const std::string& text)
    {
        return send(Bytes(text.begin(), text.end()));
    }
    virtual void keepAliveAfter(std::chrono::milliseconds delay) = 0;
    virtual void config(const engine::MediaInfo& info) = 0;
    virtual void packet(engine::MediaPacket value) = 0;
    virtual const ParsedUrl& url() const = 0;
    virtual std::size_t limit() const = 0;
    virtual uint32_t readTimeoutMs() const noexcept = 0;

    StreamParserCallbacks callbacks()
    {
        return {[this](const engine::MediaInfo& info, uint64_t) { config(info); },
            [this](engine::MediaPacket value) { packet(std::move(value)); }};
    }
};

struct WireProtocol
{
    explicit WireProtocol(Transport& transport) : m_transport{transport} {}
    virtual ~WireProtocol() = default;
    virtual Status start() = 0;
    virtual Status feed(const uint8_t* data, std::size_t size) = 0;
    virtual Status keepAlive()
    {
        return {};
    }
    virtual Status finish()
    {
        return {};
    }
    virtual bool transportEofIsEndOfStream() const noexcept
    {
        return false;
    }
    Transport& m_transport;
};
std::unique_ptr<WireProtocol> httpProtocol(Transport& transport);
std::unique_ptr<WireProtocol> rtmpProtocol(Transport& transport);
std::unique_ptr<WireProtocol> rtspProtocol(Transport& transport);
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_CLIENT_INTERNAL_H
