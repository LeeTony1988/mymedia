#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include "common.h"

namespace mymedia::protocol
{
namespace
{
constexpr uint16_t kHttpPort{80};
constexpr uint16_t kRtmpPort{1935};
constexpr uint16_t kRtspPort{554};
constexpr View kSeparator{"://"};
} // namespace

Status parseProtocolUrl(const std::string& url, ParsedUrl& out)
{
    out = {};
    View text{url};
    const std::size_t end{text.find(kSeparator)};
    if (!end || end == View::npos || std::any_of(text.begin(), text.end(), [](unsigned char c) { return c <= ' ' || c == 127 || c == '\\'; }))
        return invalid("Malformed stream URL");
    ParsedUrl parsed{};
    parsed.scheme = lower(text.substr(0, end));
    if (parsed.scheme == "http")
    {
        parsed.port = kHttpPort;
        parsed.protocol = ProtocolType::HttpFlv;
    }
    else if (parsed.scheme == "rtmp")
    {
        parsed.port = kRtmpPort;
        parsed.protocol = ProtocolType::Rtmp;
    }
    else if (parsed.scheme == "rtsp")
    {
        parsed.port = kRtspPort;
        parsed.protocol = ProtocolType::Rtsp;
    }
    else
        return Status::Error(ErrorCode::NotSupported, "Unsupported stream scheme");
    text.remove_prefix(end + kSeparator.size());
    text = text.substr(0, text.find('#'));
    View authority{text.substr(0, text.find_first_of("/?"))};
    text.remove_prefix(authority.size());
    const std::size_t at{authority.find('@')};
    if (at != View::npos)
    {
        if (!at || at != authority.rfind('@'))
            return invalid("Invalid stream credentials");
        parsed.userInfo = authority.substr(0, at);
        authority.remove_prefix(at + 1);
    }
    if (authority.empty())
        return invalid("Missing stream host");
    if (authority.front() == '[')
    {
        const std::size_t bracket{authority.find(']')};
        if (bracket == View::npos)
            return invalid("Malformed IPv6 host");
        parsed.host = authority.substr(1, bracket - 1);
        boost::system::error_code error{};
        boost::asio::ip::make_address_v6(parsed.host, error);
        if (error)
            return invalid("Invalid IPv6 host");
        authority.remove_prefix(bracket + 1);
    }
    else
    {
        parsed.host = authority.substr(0, authority.find(':'));
        if (parsed.host.empty() || parsed.host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._") != std::string::npos)
            return invalid("Invalid stream host");
        if (parsed.host.front() == '.' || parsed.host.find("..") != std::string::npos)
            return invalid("Invalid stream host");
        if (parsed.host.find('.') != std::string::npos && parsed.host.find_first_not_of("0123456789.") == std::string::npos)
        {
            boost::system::error_code error{};
            boost::asio::ip::make_address_v4(parsed.host, error);
            if (error)
                return invalid("Invalid IPv4 host");
        }
        authority.remove_prefix(parsed.host.size());
    }
    if (!authority.empty() && (authority.front() != ':' || !parseInteger(authority.substr(1), parsed.port) || !parsed.port))
        return invalid("Invalid stream port");
    parsed.path = take(text, '?');
    if (parsed.path.empty())
        parsed.path = "/";
    parsed.query = text;
    if (parsed.protocol == ProtocolType::Rtmp)
    {
        View path{parsed.path};
        path.remove_prefix(1);
        parsed.rtmpApp = take(path, '/');
        if (parsed.rtmpApp.empty() || path.empty())
            return invalid("Missing RTMP app or stream");
        parsed.rtmpStream = path;
        if (!parsed.query.empty())
            parsed.rtmpStream += "?" + parsed.query;
    }
    out = std::move(parsed);
    return {};
}
} // namespace mymedia::protocol
