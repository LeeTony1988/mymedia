#include <mymedia/protocol/rtsp_client_source.h>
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
constexpr unsigned kChannelPair{2};
constexpr unsigned kMaxChannel{255};
constexpr uint32_t kDefaultTimeoutSec{60};
constexpr uint32_t kHalfSecondMs{500};
constexpr View kVersion{"RTSP/1.0"};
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
};

class Rtsp final : public WireProtocol
{
public:
    explicit Rtsp(Transport& transport) : WireProtocol{transport} {}
    Status start() override
    {
        const ParsedUrl& url{m_transport.url()};
        m_origin = "rtsp://" + authority(url);
        m_uri = m_origin + target(url);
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
                    const std::size_t length{read16(p + 2)};
                    if (length + kInterleavedHeader > m_transport.limit())
                        return tooLarge();
                    if (buffer.size() < length + kInterleavedHeader)
                        break;
                    for (const Track& track : m_tracks)
                        if (track.m_channel == p[1])
                        {
                            const Status status{track.m_parser->feed(p + kInterleavedHeader, length)};
                            if (!status.ok())
                                return status;
                            break;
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
    Status keepAlive() override
    {
        m_transport.keepAliveAfter(m_interval);
        return request("OPTIONS", m_uri);
    }

private:
    Status request(const std::string& method, const std::string& uri, const std::string& extra = {})
    {
        std::string text{method + " " + uri + " RTSP/1.0\r\nCSeq: " + std::to_string(++m_sequence) + "\r\n"};
        if (!m_session.empty())
            text += "Session: " + m_session + "\r\n";
        text += basicAuthorization(m_transport.url());
        return m_transport.sendText(text + extra + "\r\n");
    }

    std::string resolve(View control) const
    {
        if (control.empty() || control == "*")
            return m_uri;
        if (control.substr(0, 7) == "rtsp://")
            return std::string{control};
        if (control.front() == '/')
            return m_origin + std::string{control};
        std::string base{m_base.empty() ? m_origin + m_transport.url().path : m_base};
        if (base.back() != '/')
            base += '/';
        return base + std::string{control};
    }
    Status describe(View headers, View body)
    {
        RtspSdpInfo sdp{};
        const Status status{parseRtspSdp(std::string{body}, sdp)};
        if (!status.ok())
            return status;
        m_base = headerValue(headers, "content-base");
        if (!sdp.control.empty() && sdp.control != "*")
            m_uri = resolve(sdp.control);
        m_info = sdp.mediaInfo;
        if (m_info.hasVideo() || m_info.hasAudio())
            m_transport.config(m_info);
        std::stable_sort(sdp.tracks.begin(), sdp.tracks.end(), [](const RtspTrackInfo& a, const RtspTrackInfo& b) {
            return a.mediaType == engine::MediaType::Video && b.mediaType == engine::MediaType::Audio;
        });
        for (const RtspTrackInfo& info : sdp.tracks)
        {
            Track track{};
            track.m_uri = resolve(info.control);
            track.m_channel = static_cast<unsigned>(m_tracks.size()) * kChannelPair;
            StreamParserCallbacks callbacks{m_transport.callbacks()};
            if (!info.isMp2t)
            {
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
        return request("SETUP", track.m_uri, "Transport: RTP/AVP/TCP;unicast;interleaved=" + std::to_string(track.m_channel) + "-" + std::to_string(track.m_channel + 1) + "\r\n");
    }

    Status message(View headers, View body)
    {
        const View first{headers.substr(0, headers.find('\r'))};
        if (first.substr(0, kVersion.size()) != kVersion)
        {
            const View sequence{headerValue(headers, "cseq")};
            unsigned number{};
            if (!parseInteger(sequence, number))
                return invalid("Missing RTSP CSeq");
            return m_transport.sendText("RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(number) + "\r\nContent-Length: 0\r\n\r\n");
        }
        if (!successResponse(first, kVersion))
            return Status::Error(ErrorCode::OpenFailed, "RTSP request rejected");
        View session{headerValue(headers, "session")};
        if (!session.empty())
        {
            m_session = trim(take(session, ';'));
            while (!session.empty())
            {
                View option{trim(take(session, ';'))};
                if (lower(take(option, '=')) == "timeout")
                {
                    uint32_t seconds{};
                    if (parseInteger(trim(option), seconds) && seconds)
                        m_interval = std::chrono::milliseconds{int64_t{seconds} * kHalfSecondMs};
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
            while (!transport.empty())
            {
                View option{trim(take(transport, ';'))};
                if (lower(take(option, '=')) == "interleaved")
                {
                    unsigned channel{};
                    if (!parseInteger(take(option, '-'), channel) || channel > kMaxChannel)
                        return invalid("Invalid RTP channel");
                    m_tracks[m_index].m_channel = channel;
                }
            }
            ++m_index;
            return setup();
        }
        case Step::Play:
            m_step = Step::Streaming;
            m_transport.keepAliveAfter(m_interval);
            break;
        case Step::Streaming:
            break;
        }
        return {};
    }

    engine::MediaInfo m_info{};
    Step m_step{Step::Options};
    std::string m_origin{}, m_base{}, m_uri{}, m_input{}, m_session{};
    std::size_t m_search{}, m_index{};
    uint32_t m_sequence{};
    std::vector<Track> m_tracks{};
    std::chrono::milliseconds m_interval{kDefaultTimeoutSec * kHalfSecondMs};
};
} // namespace
std::unique_ptr<WireProtocol> rtspProtocol(Transport& transport)
{
    return std::make_unique<Rtsp>(transport);
}
} // namespace mymedia::protocol
