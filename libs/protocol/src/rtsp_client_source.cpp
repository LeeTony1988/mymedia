#include <mymedia/protocol/rtsp_client_source.h>
#include <array>
#include <cmath>
#include <optional>
#include <algorithm>
#include <string_view>
#include "client_internal.h"

namespace mymedia::protocol
{
RtspClientSource::RtspClientSource(std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : AsyncClientSource{ProtocolType::Rtsp, std::move(pool), policy} {}
RtspClientSource::RtspClientSource(const std::string& url, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : RtspClientSource{std::move(pool), policy}
{
    open(url);
}
RtspClientSource::RtspClientSource(std::shared_ptr<IoContextPool> pool, const std::string& url, ReconnectPolicy policy)
    : RtspClientSource{url, std::move(pool), policy} {}
namespace
{
constexpr std::size_t kInterleavedHeader{4};
constexpr std::size_t kChannelOffset{1U};
constexpr std::size_t kLengthOffset{2U};
constexpr unsigned kChannelPair{2};
constexpr unsigned kRtcpChannelOffset{1U};
constexpr unsigned kMaxChannel{255};
constexpr uint32_t kDefaultTimeoutSec{60};
constexpr uint32_t kHalfSecondMs{500};
constexpr std::chrono::milliseconds kMinimumKeepAlive{1};
constexpr View kScheme{"rtsp://"};
constexpr View kSchemeRelative{"//"};
constexpr View kVersion{"RTSP/1.0"};
constexpr View kResponsePrefix{"RTSP/1."};
constexpr std::size_t kRtcpHeaderBytes{4U};
constexpr unsigned kRtcpVersionShift{6U};
constexpr unsigned kRtcpVersion{2U};
constexpr std::size_t kRtcpTypeOffset{1U};
constexpr uint8_t kRtcpByePacketType{203U};
constexpr uint8_t kSenderReportType{200U};
constexpr std::size_t kSenderReportBytes{28U};
constexpr std::size_t kNtpSecondsOffset{8U};
constexpr std::size_t kNtpFractionOffset{12U};
constexpr std::size_t kReportTimestampOffset{16U};
constexpr double kTimestampPeriod{4294967296.0};
constexpr double kMaxClockStepSec{0.002};
using Clock = std::chrono::steady_clock;
enum class Step
{
    Options,
    Describe,
    Setup,
    Play,
    Streaming
};

struct Track
{
    std::string m_uri{};
    unsigned m_channel{};
    std::unique_ptr<RtpDepacketizer> m_parser{};
    uint32_t m_rate{};
    std::optional<uint32_t> m_playTimestamp{};
    std::optional<double> m_offset{};
    std::optional<double> m_lastSource{};
    std::optional<double> m_targetOffset{};

    // Resolve a 32-bit reference against the depacketizer's extended clock.
    double reference(uint32_t raw, double source) const
    {
        return source + std::remainder(double(raw) - source * m_rate, kTimestampPeriod) / m_rate;
    }
};

class Rtsp final : public WireProtocol
{
public:
    explicit Rtsp(Transport& transport) : WireProtocol{transport} {}
    Status start() override
    {
        const ParsedUrl& url{m_transport.url()};
        m_uri = "rtsp://" + authority(url) + target(url);
        return request("OPTIONS", m_uri);
    }
    Status feed(const uint8_t* data, std::size_t size) override
    {
        while (size)
        {
            const std::size_t n{std::min(size, m_transport.limit() - m_input.size())};
            if (!n)
                return tooLarge();
            m_input.append(reinterpret_cast<const char*>(data), n);
            data += n;
            size -= n;
            std::size_t consumed{};
            while (consumed < m_input.size())
            {
                View buffer{m_input.data() + consumed, m_input.size() - consumed};
                if (buffer.front() == '$')
                {
                    if (buffer.size() < kInterleavedHeader)
                        break;
                    const uint8_t* p{reinterpret_cast<const uint8_t*>(buffer.data())};
                    const unsigned channel{p[kChannelOffset]};
                    const std::size_t length{read16(p + kLengthOffset)};
                    if (length + kInterleavedHeader > m_transport.limit())
                        return tooLarge();
                    if (buffer.size() < length + kInterleavedHeader)
                        break;
                    const uint8_t* payload{p + kInterleavedHeader};
                    // Only the tracks whose SETUP has completed own channels.
                    for (std::size_t index{}; index < m_index; ++index)
                    {
                        Track& track{m_tracks[index]};
                        if (channel == track.m_channel + kRtcpChannelOffset && length >= kRtcpHeaderBytes
                            && (payload[0] >> kRtcpVersionShift) == kRtcpVersion
                            && payload[kRtcpTypeOffset] == kRtcpByePacketType)
                            return Status::Error(ErrorCode::EndOfFile, "RTSP stream ended");
                        if (channel == track.m_channel + kRtcpChannelOffset && track.m_rate)
                            readReports(track, payload, length);
                        if (channel == track.m_channel)
                        {
                            const Status status{track.m_parser->feed(payload, length)};
                            if (!status.ok())
                                return status;
                            break;
                        }
                    }
                    consumed += kInterleavedHeader + length;
                    continue;
                }
                const std::size_t end{buffer.find(kHeaderEnd, m_search)};
                if (end == View::npos)
                {
                    m_search = buffer.size() > kHeaderEnd.size() ? buffer.size() - kHeaderEnd.size() : 0;
                    break;
                }
                m_search = end;
                const View headers{buffer.substr(0, end)};
                const View field{headerValue(headers, "content-length")};
                std::size_t length{};
                if (!field.empty() && !parseInteger(field, length))
                    return invalid("Invalid RTSP body length");
                const std::size_t offset{end + kHeaderEnd.size()};
                if (length > m_transport.limit() - offset)
                    return tooLarge();
                if (buffer.size() - offset < length)
                    break;
                const Status status{message(headers, buffer.substr(offset, length))};
                if (!status.ok())
                    return status;
                consumed += offset + length;
                m_search = 0;
            }
            m_input.erase(0, consumed);
        }
        return {};
    }

    Status finish() override
    {
        for (const Track& track : m_tracks)
        {
            const Status status{track.m_parser->flush()};
            if (!status.ok())
                return status;
        }
        return {};
    }
    bool transportEofIsEndOfStream() const noexcept override
    {
        return m_serverTeardown;
    }
    Status keepAlive() override
    {
        if (m_expectedSequence)
            return Status::Error(ErrorCode::OpenFailed, "Missing RTSP keep-alive response");
        scheduleKeepAlive();
        return request("OPTIONS", m_uri);
    }

private:
    bool sameOrigin(const std::string& value) const
    {
        ParsedUrl parsed{};
        if (!parseProtocolUrl(value, parsed).ok() || !parsed.userInfo.empty())
            return false;
        const ParsedUrl& original{m_transport.url()};
        return parsed.scheme == original.scheme && lower(parsed.host) == lower(original.host)
            && parsed.port == original.port;
    }

    void scheduleKeepAlive()
    {
        const std::chrono::milliseconds serverHalf{int64_t{m_serverTimeoutSec} * kHalfSecondMs};
        const std::chrono::milliseconds readTimeout{m_transport.readTimeoutMs()};
        const std::chrono::milliseconds interval{readTimeout.count() ? std::min(serverHalf, readTimeout / 2) : serverHalf};
        m_transport.keepAliveAfter(std::max(interval, kMinimumKeepAlive));
    }

    Status request(const std::string& method, const std::string& uri, const std::string& extra = {})
    {
        if (!sameOrigin(uri))
            return invalid("Unsafe RTSP URI");
        m_expectedSequence = ++m_sequence;
        std::string text{method + " " + uri + " RTSP/1.0\r\nCSeq: " + std::to_string(m_expectedSequence) + "\r\n"};
        if (!m_session.empty())
            text += "Session: " + m_session + "\r\n";
        text += m_transport.authorizationHeader(method, uri);
        return m_transport.sendText(text + extra + "\r\n");
    }

    std::string resolve(View control) const
    {
        if (control.empty() || control == "*")
            return m_uri;
        control = control.substr(0, control.find('#'));
        if (lower(control.substr(0, kScheme.size())) == kScheme)
            return std::string{control};
        if (control.substr(0, kSchemeRelative.size()) == kSchemeRelative)
            return "rtsp:" + std::string{control};
        if (control.find(':') < control.find_first_of("/?"))
            return {};

        // Relative RTSP track names extend the presentation path. Keep the
        // session query after the path unless the control supplies its own.
        View base{m_base.empty() ? m_uri : m_base};
        base = base.substr(0, base.find('#'));
        const View path{base.substr(0, base.find('?'))};
        const std::size_t query{control.find('?')};
        const View suffix{query == View::npos ? base.substr(path.size()) : control.substr(query)};
        control = control.substr(0, query);
        if (control.empty())
            return std::string{path}.append(suffix);

        const std::size_t root{std::min(path.size(), path.find('/', kScheme.size()))};
        std::string result{control.front() == '/' ? path.substr(0, root) : path};
        if (control.front() == '/')
            control.remove_prefix(1);
        else if (result.size() > root && result.back() == '/')
            result.pop_back();
        for (;;)
        {
            const bool last{control.find('/') == View::npos};
            const View segment{take(control, '/')};
            if (segment == ".." && result.size() > root)
                result.resize(result.rfind('/'));
            if (segment != "." && segment != "..")
            {
                result += '/';
                result += segment;
            }
            else if (last)
                result += '/';
            if (last)
                break;
        }
        return result.append(suffix);
    }
    void readPlayInfo(View entries)
    {
        while (!entries.empty())
        {
            View entry{take(entries, ',')};
            std::string uri{};
            std::optional<uint32_t> timestamp{};
            while (!entry.empty())
            {
                View option{trim(take(entry, ';'))};
                const std::string name{lower(trim(take(option, '=')))};
                uint32_t raw{};
                if (name == "url")
                    uri = resolve(trim(option));
                else if (name == "rtptime" && parseInteger(trim(option), raw))
                    timestamp = raw;
            }
            for (Track& track : m_tracks)
                if (track.m_rate && (track.m_uri == uri || (uri.empty() && m_tracks.size() == 1U)))
                    track.m_playTimestamp = timestamp;
        }
    }

    void readReports(Track& track, const uint8_t* data, std::size_t size)
    {
        while (size >= kRtcpHeaderBytes && (data[0] >> kRtcpVersionShift) == kRtcpVersion)
        {
            const std::size_t bytes{(std::size_t{read16(data + sizeof(uint16_t))} + 1U) * sizeof(uint32_t)};
            if (bytes > size)
                return;
            if (data[kRtcpTypeOffset] == kSenderReportType && bytes >= kSenderReportBytes)
            {
                const double ntp{double(read32(data + kNtpSecondsOffset))
                    + double(read32(data + kNtpFractionOffset)) / kTimestampPeriod};
                const uint32_t timestamp{read32(data + kReportTimestampOffset)};
                const double reference{track.reference(timestamp, track.m_lastSource.value_or(double(timestamp) / track.m_rate))};
                if (!m_ntpOrigin)
                {
                    const double baseline{track.m_offset.value_or(track.m_playTimestamp
                        ? -track.reference(*track.m_playTimestamp, reference) : -reference)};
                    m_ntpOrigin = ntp - (reference + baseline);
                }
                track.m_targetOffset = ntp - *m_ntpOrigin - reference;
            }
            data += bytes;
            size -= bytes;
        }
    }

    void mapTime(Track& track, engine::MediaPacket& packet)
    {
        const Clock::time_point arrival{Clock::now()};
        if (!m_firstArrival)
            m_firstArrival = arrival;
        const double source{packet.ptsSec};
        if (!track.m_offset)
        {
            const double elapsed{std::chrono::duration<double>{arrival - *m_firstArrival}.count()};
            if (track.m_targetOffset)
            {
                const double period{kTimestampPeriod / track.m_rate};
                *track.m_targetOffset -= std::round((source + *track.m_targetOffset - elapsed) / period) * period;
            }
            track.m_offset = track.m_playTimestamp ? -track.reference(*track.m_playTimestamp, source)
                : track.m_targetOffset.value_or(elapsed - source);
        }
        if (track.m_targetOffset && track.m_lastSource && *track.m_lastSource != source)
            *track.m_offset += std::clamp(*track.m_targetOffset - *track.m_offset, -kMaxClockStepSec, kMaxClockStepSec);
        track.m_lastSource = source;
        packet.ptsSec += *track.m_offset;
        packet.dtsSec += *track.m_offset;
    }

    Status describe(View headers, View body)
    {
        RtspSdpInfo sdp{};
        const Status status{parseRtspSdp(std::string{body}, sdp)};
        if (!status.ok())
            return status;
        m_base = headerValue(headers, "content-base");
        if (!m_base.empty() && !sameOrigin(m_base))
            return invalid("Cross-origin RTSP Content-Base");
        if (!sdp.control.empty() && sdp.control != "*")
            m_uri = resolve(sdp.control);
        if (!sameOrigin(m_uri))
            return invalid("Unsafe RTSP control URI");
        m_info = sdp.mediaInfo;
        std::stable_sort(sdp.tracks.begin(), sdp.tracks.end(), [](const RtspTrackInfo& a, const RtspTrackInfo& b) {
            return a.mediaType == engine::MediaType::Video && b.mediaType == engine::MediaType::Audio;
        });
        for (const RtspTrackInfo& info : sdp.tracks)
        {
            Track track{};
            track.m_uri = resolve(info.control);
            if (!sameOrigin(track.m_uri))
                return invalid("Unsafe RTSP track control URI");
            track.m_channel = static_cast<unsigned>(m_tracks.size()) * kChannelPair;
            StreamParserCallbacks callbacks{m_transport.callbacks()};
            if (!info.isMp2t)
            {
                track.m_rate = info.clockRate;
                callbacks.onPacket = [this, index = m_tracks.size()](engine::MediaPacket packet) {
                    mapTime(m_tracks[index], packet);
                    m_transport.packet(std::move(packet));
                };
                callbacks.onConfig = [this](const engine::MediaInfo& update, uint64_t) {
                    if (update.hasVideo())
                        m_info.video = update.video;
                    if (update.hasAudio())
                        m_info.audio = update.audio;
                    m_transport.config(m_info);
                };
            }
            track.m_parser = std::make_unique<RtpDepacketizer>(info, std::move(callbacks), m_transport.limit());
            m_tracks.push_back(std::move(track));
        }
        if (m_info.hasVideo() || m_info.hasAudio())
            m_transport.config(m_info);
        m_step = Step::Setup;
        return setup();
    }

    Status setup()
    {
        if (m_index == m_tracks.size())
        {
            m_step = Step::Play;
            return request("PLAY", m_uri, "Range: npt=0.000-\r\n");
        }
        const Track& track{m_tracks[m_index]};
        return request("SETUP", track.m_uri, "Transport: RTP/AVP/TCP;unicast;interleaved="
            + std::to_string(track.m_channel) + "-" + std::to_string(track.m_channel + kRtcpChannelOffset) + "\r\n");
    }

    Status message(View headers, View body)
    {
        const View first{headers.substr(0, headers.find('\r'))};
        if (first.substr(0, kResponsePrefix.size()) != kResponsePrefix)
        {
            View method{first};
            const std::string requestMethod{lower(take(method, ' '))};
            const View sequence{headerValue(headers, "cseq")};
            unsigned number{};
            if (!parseInteger(sequence, number))
                return invalid("Missing RTSP CSeq");
            const Status status{m_transport.sendText("RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(number) + "\r\nContent-Length: 0\r\n\r\n")};
            if (!status.ok())
                return status;
            if (requestMethod == "teardown")
            {
                m_serverTeardown = true;
                return Status::Error(ErrorCode::EndOfFile, "RTSP stream ended by TEARDOWN");
            }
            return {};
        }
        const View responseSequence{headerValue(headers, "cseq")};
        unsigned responseNumber{};
        if (!m_expectedSequence || !parseInteger(responseSequence, responseNumber) || responseNumber != m_expectedSequence)
            return invalid("Unexpected RTSP CSeq");
        m_expectedSequence = 0;
        const unsigned code{responseCode(first, kVersion)};
        if (code == kUnauthorized)
            return m_transport.unauthorized(headers);
        if (code != kSuccess)
            return Status::Error(ErrorCode::OpenFailed, "RTSP request rejected");
        View session{headerValue(headers, "session")};
        if (!session.empty())
        {
            m_session = trim(take(session, ';'));
            if (!validControlField(m_session))
                return invalid("Invalid RTSP session");
            while (!session.empty())
            {
                View option{trim(take(session, ';'))};
                if (lower(take(option, '=')) == "timeout")
                {
                    uint32_t seconds{};
                    if (parseInteger(trim(option), seconds) && seconds)
                        m_serverTimeoutSec = seconds;
                }
            }
        }
        switch (m_step)
        {
        case Step::Options:
            m_step = Step::Describe;
            return request("DESCRIBE", m_uri, "Accept: application/sdp\r\n");
        case Step::Describe:
            return describe(headers, body);
        case Step::Setup:
        {
            View transport{headerValue(headers, "transport")};
            if (lower(trim(take(transport, ';'))) != "rtp/avp/tcp" || transport.find(',') != View::npos)
                return invalid("RTSP server did not negotiate RTP/AVP/TCP");
            unsigned rtpChannel{};
            unsigned rtcpChannel{};
            bool foundChannels{};
            while (!transport.empty())
            {
                View option{trim(take(transport, ';'))};
                if (lower(take(option, '=')) == "interleaved")
                {
                    unsigned channelEnd{};
                    if (foundChannels || !parseInteger(take(option, '-'), rtpChannel) || !parseInteger(option, channelEnd)
                        || rtpChannel > kMaxChannel || channelEnd > kMaxChannel || (rtpChannel % kChannelPair) != 0U
                        || channelEnd != rtpChannel + kRtcpChannelOffset)
                        return invalid("Invalid RTP channel");
                    rtcpChannel = channelEnd;
                    foundChannels = true;
                }
            }
            if (!foundChannels || m_usedChannels[rtpChannel] || m_usedChannels[rtcpChannel])
                return invalid("RTSP interleaved channels are missing or duplicated");
            m_usedChannels[rtpChannel] = true;
            m_usedChannels[rtcpChannel] = true;
            m_tracks[m_index].m_channel = rtpChannel;
            ++m_index;
            return setup();
        }
        case Step::Play:
            readPlayInfo(headerValue(headers, "rtp-info"));
            m_step = Step::Streaming;
            scheduleKeepAlive();
            break;
        case Step::Streaming:
            break;
        }
        return {};
    }

    std::optional<Clock::time_point> m_firstArrival{};
    std::optional<double> m_ntpOrigin{};
    engine::MediaInfo m_info{};
    Step m_step{Step::Options};
    std::string m_base{}, m_uri{}, m_input{}, m_session{};
    std::size_t m_search{}, m_index{};
    uint32_t m_sequence{};
    std::vector<Track> m_tracks{};
    uint32_t m_serverTimeoutSec{kDefaultTimeoutSec};
    std::array<bool, kMaxChannel + 1U> m_usedChannels{};
    uint32_t m_expectedSequence{};
    bool m_serverTeardown{};
};
} // namespace
std::unique_ptr<WireProtocol> rtspProtocol(Transport& transport)
{
    return std::make_unique<Rtsp>(transport);
}
} // namespace mymedia::protocol
