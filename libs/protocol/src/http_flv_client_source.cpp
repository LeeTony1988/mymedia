#include <mymedia/protocol/http_flv_client_source.h>
#include "client_internal.h"

namespace mymedia::protocol
{
HttpFlvClientSource::HttpFlvClientSource(std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : AsyncClientSource{ProtocolType::HttpFlv, std::move(pool), policy} {}
HttpFlvClientSource::HttpFlvClientSource(const std::string& url, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : HttpFlvClientSource{std::move(pool), policy}
{
    open(url);
}
HttpFlvClientSource::HttpFlvClientSource(std::shared_ptr<IoContextPool> pool, const std::string& url, ReconnectPolicy policy)
    : HttpFlvClientSource{url, std::move(pool), policy} {}
namespace
{
constexpr int kHexRadix{16};

class Http final : public WireProtocol
{
public:
    explicit Http(Transport& transport) : WireProtocol{transport}, m_flv{transport.callbacks(), transport.limit()} {}
    Status start() override
    {
        const ParsedUrl& url{m_transport.url()};
        const std::string uri{target(url)};
        return m_transport.sendText("GET " + uri + " HTTP/1.1\r\nHost: " + authority(url) + "\r\n"
            + m_transport.authorizationHeader("GET", uri) + "Accept: */*\r\nConnection: close\r\n\r\n");
    }
    Status feed(const uint8_t* data, std::size_t size) override
    {
        while (size)
        {
            if (m_state == State::Body || m_state == State::Raw)
            {
                const std::size_t count{std::min(m_remaining, size)};
                const Status status{m_flv.feed(data, count)};
                if (!status.ok())
                    return status;
                data += count;
                size -= count;
                if (m_closeDelimited)
                    continue;
                m_remaining -= count;
                if (!m_remaining)
                {
                    if (m_state == State::Raw)
                        return endOfBody();
                    m_state = State::BodyEnd;
                }
                continue;
            }
            if (m_line.size() >= m_transport.limit())
                return tooLarge();
            m_line += static_cast<char>(*data++);
            --size;
            const View delimiter{m_state == State::Headers ? kHeaderEnd : kLineEnd};
            if (m_line.size() < delimiter.size() || View{m_line}.substr(m_line.size() - delimiter.size()) != delimiter)
                continue;
            const View line{m_line.data(), m_line.size() - delimiter.size()};
            if (m_state == State::Headers)
            {
                const View statusLine{line.substr(0, line.find('\r'))};
                const unsigned code{responseCode(statusLine, "HTTP/1.")};
                if (code == kUnauthorized)
                    return m_transport.unauthorized(line);
                if (code != kSuccess)
                    return Status::Error(ErrorCode::OpenFailed, "HTTP stream request rejected");
                const Status framing{parseFraming(line)};
                if (!framing.ok())
                    return framing;
            }
            else if (m_state == State::BodyEnd)
            {
                if (!line.empty())
                    return invalid("Invalid HTTP chunk delimiter");
                m_state = State::Chunk;
            }
            else if (m_state == State::Trailers)
            {
                if (line.empty())
                    return endOfBody();
                if (line.find(':') == View::npos)
                    return invalid("Invalid HTTP trailer");
            }
            else
            {
                if (!parseInteger(trim(line.substr(0, line.find(';'))), m_remaining, kHexRadix))
                    return invalid("Invalid HTTP chunk size");
                m_state = m_remaining ? State::Body : State::Trailers;
            }
            m_line.clear();
        }
        return {};
    }

    bool transportEofIsEndOfStream() const noexcept override
    {
        return m_state == State::Raw && m_closeDelimited && m_flv.atTagBoundary();
    }

private:
    Status parseFraming(View headers)
    {
        take(headers, '\n');
        bool chunked{};
        bool hasLength{};
        while (!headers.empty())
        {
            View field{take(headers, '\n')};
            const std::string key{lower(take(field, ':'))};
            if (trim(key) != key)
                return invalid("Invalid HTTP field name");
            field = trim(field);
            if (key == "transfer-encoding")
            {
                // No transfer decoder other than chunked is installed. Reject
                // unknown, repeated and non-final codings, including split fields.
                for (;;)
                {
                    const bool last{field.find(',') == View::npos};
                    const std::string coding{lower(trim(take(field, ',')))};
                    if (chunked || coding != "chunked")
                        return invalid("Unsupported HTTP transfer encoding");
                    chunked = true;
                    if (last)
                        break;
                }
            }
            else if (key == "content-length")
            {
                std::size_t length{};
                if (!parseInteger(field, length) || (hasLength && length != m_remaining))
                    return invalid("Invalid HTTP content length");
                hasLength = true;
                m_remaining = length;
            }
        }
        if (chunked && hasLength)
            return invalid("Conflicting HTTP body framing");
        m_state = chunked ? State::Chunk : State::Raw;
        m_closeDelimited = !chunked && !hasLength;
        return hasLength && !m_remaining ? endOfBody() : Status{};
    }

    Status endOfBody() const
    {
        if (!m_flv.atTagBoundary())
            return invalid("Truncated FLV body");
        return Status::Error(ErrorCode::EndOfFile, "HTTP stream ended");
    }
    enum class State
    {
        Headers,
        Raw,
        Chunk,
        Body,
        BodyEnd,
        Trailers
    };
    State m_state{State::Headers};
    bool m_closeDelimited{};
    std::string m_line{};
    std::size_t m_remaining{std::numeric_limits<std::size_t>::max()};
    FlvStreamParser m_flv;
};
} // namespace
std::unique_ptr<WireProtocol> httpProtocol(Transport& transport)
{
    return std::make_unique<Http>(transport);
}
} // namespace mymedia::protocol
