#include <mymedia/protocol/async_client_source.h>
#include <atomic>
#include <boost/asio/connect.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>
#include <deque>
#include <mutex>
#include <optional>
#include "client_internal.h"
#include "digest_auth.h"
#include "io_context_pool_internal.h"

namespace mymedia::protocol
{
namespace
{
namespace asio = boost::asio;
using Tcp = asio::ip::tcp;
using Error = boost::system::error_code;
using Context = asio::io_context;
using Strand = asio::strand<Context::executor_type>;
using Millis = std::chrono::milliseconds;
constexpr std::size_t kReadBlock{32U * 1024U};
constexpr std::chrono::seconds kStableMediaWindow{1};
constexpr uint32_t kTeardownReplyTimeoutMs{250U};

struct Connection
{
    Connection(const Strand& strand, const ReconnectPolicy& policy) : m_resolver{strand}, m_socket{strand}, m_deadline{strand}, m_keepAlive{strand}, m_input(std::min(kReadBlock, policy.maxRecvBufferBytes)) {}
    void close()
    {
        Error ignored{};
        m_resolver.cancel();
        m_deadline.cancel();
        m_keepAlive.cancel();
        m_socket.cancel(ignored);
        m_socket.close(ignored);
    }
    Tcp::resolver m_resolver;
    Tcp::socket m_socket;
    asio::steady_timer m_deadline;
    asio::steady_timer m_keepAlive;
    Bytes m_input;
    std::deque<Bytes> m_output{};
    std::optional<Status> m_teardownEnd{};
    std::size_t m_bytes{};
};

using Link = std::shared_ptr<Connection>;

// Only the strand mutates wire state. The callback gate protects the borrowed
// sink across detach, including detach from inside a callback. Pending socket
// operations retain their buffers and only a weak reference to the session.
struct Session final : Transport, PoolClient, std::enable_shared_from_this<Session>
{
    Session(std::shared_ptr<Context> context, ParsedUrl url, ReconnectPolicy policy, engine::IMediaPacketSink* sink,
            engine::StreamEpoch epoch)
        : m_context{std::move(context)}, m_strand{asio::make_strand(*m_context)}, m_retry{m_strand}, m_url{std::move(url)}, m_policy{policy},
          m_sink{sink}, m_epoch{epoch}, m_delay{static_cast<double>(std::min(policy.initialDelayMs, policy.maxDelayMs))} {}

    ~Session() override
    {
        try
        {
            if (m_link)
                asio::dispatch(m_strand, [link = std::move(m_link)] { link->close(); });
        }
        catch (...)
        {
            // Outstanding operations own their buffers until the context exits.
        }
    }
    const ParsedUrl& url() const override
    {
        return m_url;
    }
    std::size_t limit() const override
    {
        return m_policy.maxRecvBufferBytes;
    }
    uint32_t readTimeoutMs() const noexcept override
    {
        return m_policy.readTimeoutMs;
    }
    std::string authorizationHeader(View method, View uri, View entity = {}) override
    {
        return m_auth.authorization(m_url.userInfo, method, uri, entity);
    }
    Status unauthorized(View headers) override
    {
        m_authResult = m_url.userInfo.empty() ? AuthResult::TerminalFailure : m_auth.challenge(headers);
        return Status::Error(ErrorCode::OpenFailed, "Authentication failed");
    }
    void healthy()
    {
        if (m_healthy)
            return;
        m_healthy = true;
        m_delay = static_cast<double>(std::min(m_policy.initialDelayMs, m_policy.maxDelayMs));
        m_consecutiveFailures = 0;
        m_stats.lastError = {};
    }

    void config(const engine::MediaInfo& info) override
    {
        std::lock_guard lock{m_gate};
        if (!m_sink)
            return;
        // The FLV parser accumulates sequence headers per connection. A
        // reconnect may announce video before audio. Wait for the first
        // packet before committing a removal, avoiding a transient track loss.
        if (m_url.protocol == ProtocolType::HttpFlv || m_url.protocol == ProtocolType::Rtmp)
        {
            if ((m_info.hasAudio() && !info.hasAudio()) || (m_info.hasVideo() && !info.hasVideo()))
            {
                m_pendingConfig = info;
                return;
            }
            m_pendingConfig.reset();
        }
        publishConfig(info);
    }

    void publishConfig(engine::MediaInfo next)
    {
        if (m_config)
        {
            // SDP and PMT may identify a track before its in-band parameters arrive.
            if (next.hasVideo() && m_info.hasVideo() && next.video.codec == m_info.video.codec
                && next.video.extradata.empty() && !next.video.width && !next.video.height
                && (!m_info.video.extradata.empty() || m_info.video.width || m_info.video.height))
            {
                const int index{next.video.streamIndex};
                next.video = m_info.video;
                next.video.streamIndex = index;
            }
            if (next.hasAudio() && m_info.hasAudio() && next.audio.codec == m_info.audio.codec
                && next.audio.extradata.empty() && !next.audio.sampleRate && !next.audio.channels
                && (!m_info.audio.extradata.empty() || m_info.audio.sampleRate || m_info.audio.channels))
            {
                const int index{next.audio.streamIndex};
                next.audio = m_info.audio;
                next.audio.streamIndex = index;
            }
            if (next.sameStreamConfiguration(m_info))
                return;
        }
        m_info = std::move(next);
        m_sink->onConfigTransition(m_info, ++m_config);
    }

    void packet(engine::MediaPacket packet) override
    {
        std::lock_guard lock{m_gate};
        if (!m_sink)
            return;
        // SDP can arrive before a challenged SETUP or PLAY. Only media
        // confirms progress through the entire handshake.
        m_auth.authenticated();
        const std::chrono::steady_clock::time_point now{std::chrono::steady_clock::now()};
        if (!m_firstMedia)
        {
            m_firstMedia = now;
            if (m_stats.packetsEmitted)
            {
                m_sink->onDiscontinuity();
                if (!m_sink)
                    return;
            }
        }
        if (m_url.protocol != ProtocolType::Rtsp || now - *m_firstMedia >= kStableMediaWindow)
            healthy();
        if (m_pendingConfig)
        {
            publishConfig(std::move(*m_pendingConfig));
            m_pendingConfig.reset();
            if (!m_sink)
                return;
        }
        packet.streamEpoch = m_epoch;
        packet.configEpoch = m_config;
        ++m_stats.packetsEmitted;
        m_sink->onPacket(std::move(packet));
    }

    void poolStopping() override
    {
        // Keep all terminal callbacks on the strand, including when stop()
        // originates inside a packet callback. An explicit detach still wins.
        asio::post(m_strand, [weak = weak_from_this()] {
            const std::shared_ptr<Session> self{weak.lock()};
            if (!self)
                return;
            self->closeTransport();
            std::lock_guard lock{self->m_gate};
            if (self->m_cancelled.exchange(true))
                return;
            self->m_stats.connected = false;
            self->m_stats.lastError = Status::Error(ErrorCode::Aborted, "I/O pool stopped");
            if (engine::IMediaPacketSink* sink{std::exchange(self->m_sink, nullptr)})
                sink->onSourceError(self->m_stats.lastError, self->m_epoch);
        });
    }

    void closeTransport()
    {
        m_retry.cancel();
        if (m_link)
            std::exchange(m_link, {})->close();
        m_wire.reset();
    }

    void cancel(engine::IMediaPacketSink* expected = nullptr)
    {
        {
            std::lock_guard lock{m_gate};
            if ((expected && m_sink != expected) || m_cancelled.exchange(true))
                return;
            m_sink = nullptr;
            m_stats.connected = false;
        }
        asio::post(m_strand, [weak = weak_from_this()] {
            if (const std::shared_ptr<Session> self{weak.lock()})
                self->closeTransport();
        });
    }

    bool current(const Link& link) const
    {
        return !m_cancelled && link == m_link;
    }
    void fail(Status status)
    {
        if (!m_link || m_cancelled)
            return;
        std::exchange(m_link, {})->close();
        const AuthResult authResult{std::exchange(m_authResult, AuthResult::None)};
        const bool eof{status.code == ErrorCode::EndOfFile};
        if (eof && m_wire)
        {
            const Status final{m_wire->finish()};
            if (!final.ok() && !m_wire->transportEofIsEndOfStream())
                status = final;
        }
        m_wire.reset();
        {
            std::lock_guard lock{m_gate};
            if (!m_sink)
                return;
            m_pendingConfig.reset();
            m_stats.connected = false;
            if (status.code == ErrorCode::InvalidArgument)
                ++m_stats.parseErrors;
            if (authResult == AuthResult::Retry)
            {
                // A 401 may close the socket. Keep the challenge for this
                // immediate retry, outside the network reconnect budget.
                asio::post(m_strand, [weak = weak_from_this()] {
                    if (const std::shared_ptr<Session> self{weak.lock()})
                        self->connect();
                });
                return;
            }
            if (status.code == ErrorCode::EndOfFile)
            {
                engine::IMediaPacketSink* sink{std::exchange(m_sink, nullptr)};
                m_cancelled = true;
                sink->onEndOfStream(m_epoch);
                return;
            }
            m_stats.lastError = status;
            const bool permanentHttpError{m_url.protocol == ProtocolType::HttpFlv
                && (status.code == ErrorCode::InvalidArgument || status.code == ErrorCode::NotSupported
                    || status.code == ErrorCode::ResourceExhausted)};
            if (permanentHttpError || authResult == AuthResult::TerminalFailure || !m_policy.enabled
                || (m_policy.maxRetries && m_consecutiveFailures >= m_policy.maxRetries))
            {
                engine::IMediaPacketSink* sink{std::exchange(m_sink, nullptr)};
                m_cancelled = true;
                sink->onSourceError(status, m_epoch);
                return;
            }
            ++m_consecutiveFailures;
            ++m_stats.reconnectCount;
        }
        m_auth = {};
        m_retry.expires_after(Millis{static_cast<uint32_t>(m_delay)});
        m_delay = std::min<double>(m_policy.maxDelayMs, m_delay * m_policy.backoffMultiplier);
        m_retry.async_wait([weak = weak_from_this()](const Error& ec) {
            if (const std::shared_ptr<Session> self{weak.lock()}; self && !ec)
                self->connect();
        });
    }

    void deadline(const Link& link, uint32_t ms)
    {
        if (!ms)
            return;
        const uint64_t generation{++m_timerGeneration};
        link->m_deadline.expires_after(Millis{ms});
        link->m_deadline.async_wait([weak = weak_from_this(), link, generation](const Error& ec) {
            if (const std::shared_ptr<Session> self{weak.lock()}; self && !ec && self->current(link) && generation == self->m_timerGeneration)
                self->fail(link->m_teardownEnd ? std::move(*link->m_teardownEnd)
                                               : Status::Error(ErrorCode::OpenFailed, "Stream timed out"));
        });
    }
    void keepAliveAfter(Millis delay) override
    {
        const Link link{m_link};
        link->m_keepAlive.expires_after(delay);
        link->m_keepAlive.async_wait([weak = weak_from_this(), link](const Error& ec) {
            if (const std::shared_ptr<Session> self{weak.lock()}; self && !ec && self->current(link) && !link->m_teardownEnd)
            {
                const Status status{self->m_wire->keepAlive()};
                if (!status.ok())
                    self->fail(status);
            }
        });
    }

    void connect()
    {
        if (m_cancelled)
            return;
        const auto link{std::make_shared<Connection>(m_strand, m_policy)};
        m_link = link;
        m_healthy = false;
        m_firstMedia.reset();
        deadline(link, m_policy.connectTimeoutMs);
        link->m_resolver.async_resolve(m_url.host, std::to_string(m_url.port), [weak = weak_from_this(), link](const Error& ec, Tcp::resolver::results_type results) {
            const std::shared_ptr<Session> self{weak.lock()};
            if (!self || !self->current(link))
                return;
            if (ec)
                return self->fail(Status::Error(ErrorCode::OpenFailed, "Stream resolution failed"));
            asio::async_connect(link->m_socket, results, [weak, link](const Error& error, const Tcp::endpoint&) {
                const std::shared_ptr<Session> session{weak.lock()};
                if (!session || !session->current(link))
                    return;
                if (error)
                    return session->fail(Status::Error(ErrorCode::OpenFailed, "Stream connection failed"));
                session->connected(link);
            });
        });
    }

    void connected(const Link& link)
    {
        ++m_timerGeneration;
        link->m_deadline.cancel();
        {
            std::lock_guard lock{m_gate};
            if (!m_sink)
                return;
            m_stats.connected = true;
        }
        switch (m_url.protocol)
        {
        case ProtocolType::HttpFlv:
            m_wire = httpProtocol(*this);
            break;
        case ProtocolType::Rtmp:
            m_wire = rtmpProtocol(*this);
            break;
        case ProtocolType::Rtsp:
            m_wire = rtspProtocol(*this);
            break;
        default:
            return fail(invalid("Unknown stream type"));
        }
        const Status status{m_wire->start()};
        if (!status.ok())
            return fail(status);
        read(link);
    }

    void read(const Link& link)
    {
        if (!current(link))
            return;
        deadline(link, m_policy.readTimeoutMs);
        link->m_socket.async_read_some(asio::buffer(link->m_input), [weak = weak_from_this(), link](const Error& ec, std::size_t size) {
            const std::shared_ptr<Session> self{weak.lock()};
            if (!self || !self->current(link))
                return;
            if (size)
            {
                {
                    std::lock_guard lock{self->m_gate};
                    self->m_stats.bytesReceived += size;
                }
                Status status{self->m_wire->feed(link->m_input.data(), size)};
                // TEARDOWN was acknowledged via async_write. Give the reply a
                // bounded chance to drain, preserving EOS even if the peer left.
                if (status.code == ErrorCode::EndOfFile && self->m_url.protocol == ProtocolType::Rtsp
                    && self->m_wire->transportEofIsEndOfStream() && !link->m_output.empty())
                {
                    link->m_teardownEnd = std::move(status);
                    link->m_keepAlive.cancel();
                    self->deadline(link, kTeardownReplyTimeoutMs);
                    return;
                }
                if (!status.ok())
                    return self->fail(status);
            }
            if (ec)
            {
                if (ec == asio::error::eof && self->m_wire->transportEofIsEndOfStream())
                    return self->fail(Status::Error(ErrorCode::EndOfFile, "Stream ended"));
                return self->fail(Status::Error(ErrorCode::OpenFailed, ec == asio::error::eof ? "Unexpected stream disconnect" : "Stream read failed"));
            }
            self->read(link);
        });
    }
    Status send(Bytes data) override
    {
        if (data.size() > m_policy.maxSendBufferBytes - m_link->m_bytes)
            return tooLarge();
        m_link->m_bytes += data.size();
        m_link->m_output.push_back(std::move(data));
        if (m_link->m_output.size() == 1)
            write(m_link);
        return {};
    }
    void write(const Link& link)
    {
        asio::async_write(link->m_socket, asio::buffer(link->m_output.front()), [weak = weak_from_this(), link](const Error& ec, std::size_t) {
            const std::shared_ptr<Session> self{weak.lock()};
            if (!self || !self->current(link))
                return;
            if (ec)
                return self->fail(link->m_teardownEnd ? std::move(*link->m_teardownEnd)
                                                       : Status::Error(ErrorCode::OpenFailed, "Stream write failed"));
            link->m_bytes -= link->m_output.front().size();
            link->m_output.pop_front();
            if (!link->m_output.empty())
                self->write(link);
            else if (link->m_teardownEnd)
                self->fail(std::move(*link->m_teardownEnd));
        });
    }

    std::shared_ptr<Context> m_context;
    Strand m_strand;
    asio::steady_timer m_retry;
    ParsedUrl m_url;
    ReconnectPolicy m_policy;
    std::recursive_mutex m_gate{};
    engine::IMediaPacketSink* m_sink{};
    engine::StreamEpoch m_epoch{};
    double m_delay{};
    engine::MediaInfo m_info{};
    std::optional<engine::MediaInfo> m_pendingConfig{};
    ProtocolClientStats m_stats{};
    uint64_t m_config{};
    uint64_t m_timerGeneration{};
    uint32_t m_consecutiveFailures{};
    bool m_healthy{};
    std::optional<std::chrono::steady_clock::time_point> m_firstMedia{};
    std::atomic<bool> m_cancelled{};
    ClientAuth m_auth{};
    AuthResult m_authResult{AuthResult::None};
    Link m_link{};
    std::unique_ptr<WireProtocol> m_wire{};
};
} // namespace

struct AsyncClientSource::Impl
{
    Impl(ProtocolType type, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy) : m_type{type}, m_pool{pool ? std::move(pool) : IoContextPool::sharedDefault()}, m_policy{policy} {}
    std::shared_ptr<Session> current()
    {
        std::lock_guard lock{m_mutex};
        return m_session;
    }
    ProtocolType m_type;
    std::shared_ptr<IoContextPool> m_pool;
    ReconnectPolicy m_policy;
    std::mutex m_mutex{};
    ParsedUrl m_url{};
    Status m_openStatus{};
    std::shared_ptr<Session> m_session{};
};
AsyncClientSource::AsyncClientSource(ProtocolType type, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy) : m_impl{std::make_unique<Impl>(type, std::move(pool), policy)} {}
AsyncClientSource::~AsyncClientSource()
{
    cancel();
}

Status AsyncClientSource::open(const std::string& url)
{
    ParsedUrl parsed{};
    Status status{parseProtocolUrl(url, parsed)};
    std::lock_guard lock{m_impl->m_mutex};
    if (m_impl->m_session && !m_impl->m_session->m_cancelled)
        return invalid("Stream already active");
    if (status.ok() && parsed.protocol != m_impl->m_type)
        status = invalid("Mismatched stream type");
    // URL constructors cannot return a Status. Preserve it until the next open.
    m_impl->m_openStatus = status;
    if (!status.ok())
        return status;
    m_impl->m_session.reset();
    m_impl->m_url = std::move(parsed);
    return {};
}
Status AsyncClientSource::attachSink(engine::IMediaPacketSink* sink, engine::StreamEpoch epoch)
{
    std::lock_guard lock{m_impl->m_mutex};
    if (!m_impl->m_openStatus.ok())
        return m_impl->m_openStatus;
    const ReconnectPolicy& policy{m_impl->m_policy};
    if (!sink || !policy.maxRecvBufferBytes || !policy.maxSendBufferBytes
        || !std::isfinite(policy.backoffMultiplier) || policy.backoffMultiplier < 1.0)
        return invalid("Invalid stream sink or policy");
    if (m_impl->m_url.protocol == ProtocolType::Unknown)
        return invalid("No stream URL");
    if (m_impl->m_session && !m_impl->m_session->m_cancelled)
        return invalid("Stream already active");
    const Status status{m_impl->m_pool->start()};
    if (!status.ok())
        return status;
    std::shared_ptr<Context> context{PoolAccess::context(*m_impl->m_pool)};
    if (!context)
        return Status::Error(ErrorCode::Aborted, "I/O pool stopped");
    auto session{std::make_shared<Session>(context, m_impl->m_url, policy, sink, epoch)};
    if (!PoolAccess::registerClient(*m_impl->m_pool, context, session))
        return Status::Error(ErrorCode::Aborted, "I/O pool generation retired");
    m_impl->m_session = session;
    asio::post(session->m_strand, [weak = session->weak_from_this()] {
        if (const std::shared_ptr<Session> self{weak.lock()})
            self->connect();
    });
    return {};
}
void AsyncClientSource::detachSink() noexcept
{
    cancel();
}
void AsyncClientSource::cancel() noexcept
{
    detachSinkIf(nullptr);
}
void AsyncClientSource::detachSinkIf(engine::IMediaPacketSink* expected) noexcept
try
{
    if (const std::shared_ptr<Session> session{m_impl->current()})
        session->cancel(expected);
}
catch (...)
{
    // Session::cancel revokes the sink before posting strand cleanup. A failed
    // post leaves the transport owned by the session until its destructor.
}
void AsyncClientSource::setDemandActive(bool) noexcept {}
engine::MediaInfo AsyncClientSource::mediaInfo() const
{
    const std::shared_ptr<Session> session{m_impl->current()};
    if (!session)
        return {};
    std::lock_guard lock{session->m_gate};
    return session->m_info;
}
ProtocolClientStats AsyncClientSource::stats() const
{
    const std::shared_ptr<Session> session{m_impl->current()};
    if (!session)
        return {};
    std::lock_guard lock{session->m_gate};
    return session->m_stats;
}
engine::SourceCapabilities AsyncClientSource::capabilities() const noexcept
{
    return {engine::SourceDeliveryMode::PushAsync, true, false, false, 0.0};
}
Status AsyncClientSource::pullBatch(std::size_t, engine::StreamEpoch, bool& eof)
{
    eof = false;
    return Status::Error(ErrorCode::NotSupported, "Push-only source");
}
Status AsyncClientSource::requestSeek(double, engine::SeekMode, engine::StreamEpoch)
{
    return Status::Error(ErrorCode::NotSupported, "Live stream is not seekable");
}
Status AsyncClientSource::switchProfile(engine::StreamProfile, engine::StreamEpoch)
{
    return Status::Error(ErrorCode::NotSupported, "No alternate profile");
}
} // namespace mymedia::protocol
