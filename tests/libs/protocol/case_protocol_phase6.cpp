#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#include "libs/engine/stage_c_test_helpers.h"
#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
#include "host_d3d11.h"
#endif
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/protocol_source_factory.h>
#include <mymedia/protocol/rtmp_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include <gtest/gtest.h>
extern "C" {
#include <libavutil/md5.h>
}
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mymedia::tests
{
namespace
{
using stage_c::Bytes;
using stage_c::Clock;
using engine::MediaPacket;
using engine::MediaType;
using namespace std::chrono_literals;
constexpr std::size_t kIoThreads{2U};
constexpr auto kShutdownBudget{500ms};
constexpr uint32_t kRetryDelayMs{20U};
constexpr uint32_t kRetries{2U};
constexpr auto kObserveAfterEnd{100ms};
constexpr std::size_t kRequestLimit{8192U};
constexpr std::size_t kReadBlock{4096U};
constexpr std::size_t kChallengeAndResponse{2U};
constexpr std::string_view kHeadersEnd{"\r\n\r\n"};

class RecordingFactory final : public engine::IMediaSourceFactory
{
public:
    base::Status createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& source) override
    {
        m_urls.push_back(url);
        source = std::make_shared<MockPushSource>();
        return {};
    }
    base::Status createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& source,
                              const std::shared_ptr<std::atomic<bool>>& cancelFlag) override
    {
        m_cancelFlag = cancelFlag;
        return engine::IMediaSourceFactory::createSource(url, source, cancelFlag);
    }
    std::vector<std::string> m_urls{};
    std::shared_ptr<std::atomic<bool>> m_cancelFlag{};
};

class PacketSink final : public engine::IMediaPacketSink
{
public:
    explicit PacketSink(engine::EngineRuntime* runtime = nullptr, engine::EngineRuntime* other = nullptr)
        : m_runtime{runtime}, m_other{other} {}
    bool onPacket(MediaPacket packet) noexcept override
    {
        if (m_runtime && !m_runtime->isProtocolIoWorkerThread())
            m_wrongThread = true;
        if (m_other && m_other->isProtocolIoWorkerThread())
            m_foreignOwner = true;
        m_packets.push_back(std::move(packet));
        return true;
    }
    void onConfigTransition(const engine::MediaInfo&, uint64_t) noexcept override {}
    void onEndOfStream(engine::StreamEpoch) noexcept override { ++m_ends; }
    void onSourceError(const base::Status& error, engine::StreamEpoch) noexcept override
    {
        m_error = error;
        ++m_errors;
    }
    bool waitForTerminal() const
    {
        const Clock::time_point deadline{Clock::now() + stage_c::kWaitLimit};
        while (!m_ends && !m_errors && Clock::now() < deadline)
            std::this_thread::sleep_for(stage_c::kPollDelay);
        return m_ends || m_errors;
    }

    // Inspect packet data only after detachSink has synchronized with the last callback.
    std::vector<MediaPacket> m_packets{};
    base::Status m_error{};
    std::atomic<unsigned> m_ends{}, m_errors{};
    bool m_wrongThread{};
    bool m_foreignOwner{};

private:
    engine::EngineRuntime* m_runtime{};
    engine::EngineRuntime* m_other{};
};

#if defined(_WIN32) || defined(__unix__)
class ScriptServer final : private LoopbackServer
{
public:
    using LoopbackServer::acceptedConnections;
    using LoopbackServer::port;
    using LoopbackServer::startServer;
    using LoopbackServer::stopServer;
    ~ScriptServer() { stopServer(); }
    bool running() const noexcept { return m_running; }
};

bool sendBytes(SOCKET client, std::string_view data)
{
#if defined(MSG_NOSIGNAL)
    constexpr int kFlags{MSG_NOSIGNAL};
#else
    constexpr int kFlags{};
#endif
    while (!data.empty())
    {
        const int sent{static_cast<int>(::send(client, data.data(), static_cast<int>(data.size()), kFlags))};
        if (sent <= 0)
            return false;
        data.remove_prefix(static_cast<std::size_t>(sent));
    }
    return true;
}

bool sendBytes(SOCKET client, const Bytes& bytes)
{
    return sendBytes(client, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

bool receiveExact(SOCKET client, uint8_t* data, std::size_t size)
{
    while (size)
    {
        const int count{static_cast<int>(::recv(client, reinterpret_cast<char*>(data), static_cast<int>(size), 0))};
        if (count <= 0)
            return false;
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

std::string receiveRequest(SOCKET client)
{
    std::string text{};
    std::array<char, kReadBlock> buffer{};
    while (text.size() < kRequestLimit)
    {
        const int count{static_cast<int>(::recv(client, buffer.data(), static_cast<int>(buffer.size()), 0))};
        if (count <= 0)
            break;
        text.append(buffer.data(), static_cast<std::size_t>(count));
        if (text.find(kHeadersEnd) != std::string::npos)
            return text;
    }
    return {};
}

protocol::ReconnectPolicy boundedReconnect()
{
    protocol::ReconnectPolicy policy{};
    policy.enabled = true;
    policy.initialDelayMs = kRetryDelayMs;
    policy.maxRetries = kRetries;
    return policy;
}

enum class HttpEnd { Chunked, ContentLength, Truncated };

bool sendHttp(SOCKET client, HttpEnd ending)
{
    const Bytes& bytes{stage_c::flv()};
    std::ostringstream header{};
    header << "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: video/x-flv\r\n";
    if (ending == HttpEnd::Chunked)
        header << "Transfer-Encoding: chunked\r\n\r\n" << std::hex << bytes.size() << "\r\n";
    else
    {
        constexpr std::size_t kHalfBodyFactor{2U};
        const std::size_t length{ending == HttpEnd::Truncated ? bytes.size() * kHalfBodyFactor : bytes.size()};
        header << "Content-Length: " << length << kHeadersEnd;
    }
    return sendBytes(client, header.str()) && sendBytes(client, bytes)
        && (ending != HttpEnd::Chunked || sendBytes(client, "\r\n0\r\n\r\n"));
}

void checkPoolDelivery(const std::shared_ptr<protocol::IoContextPool>& pool, engine::EngineRuntime& owner,
                       engine::EngineRuntime* other = nullptr)
{
    ScriptServer server{};
    ASSERT_TRUE(server.startServer([](SOCKET client) {
        if (!receiveRequest(client).empty())
            sendHttp(client, HttpEnd::ContentLength);
    }));
    protocol::ProtocolSourceFactory factory{pool};
    PacketSink sink{&owner, other};
    std::shared_ptr<engine::IMediaSource> source{};
    ASSERT_TRUE(factory.createSource(stage_c::liveUrl(server.port()), source).ok());
    ASSERT_NE(source, nullptr);
    // attachSink posts onto this pool's strand. The packet callback checks both runtime identities there.
    ASSERT_TRUE(source->attachSink(&sink, engine::kInitialEpoch).ok());
    EXPECT_TRUE(sink.waitForTerminal());
    source->detachSink();
    EXPECT_EQ(sink.m_ends.load(), 1U) << sink.m_error.message;
    EXPECT_EQ(sink.m_errors.load(), 0U);
    EXPECT_FALSE(sink.m_packets.empty());
    EXPECT_FALSE(sink.m_wrongThread);
    EXPECT_FALSE(sink.m_foreignOwner);
    if (other)
        std::cout << "[Phase6 pool delivery] packets=" << sink.m_packets.size()
                  << " wrongThread=" << sink.m_wrongThread << " foreignOwner=" << sink.m_foreignOwner << '\n';
}

void checkShutdown(bool runtimeFirst)
{
    SCOPED_TRACE(runtimeFirst ? "runtime first" : "pool first");
    auto runtime{std::make_shared<engine::EngineRuntime>()};
    auto pool{std::make_shared<protocol::IoContextPool>(kIoThreads, runtime)};
    ASSERT_TRUE(pool->start().ok());
    ASSERT_TRUE(pool->isRunning());
    ASSERT_EQ(pool->threadCount(), kIoThreads);
    ASSERT_NO_FATAL_FAILURE(checkPoolDelivery(pool, *runtime));
    const std::size_t active{runtime->stats().activeThreads};
    EXPECT_GE(active, kIoThreads);
    const Clock::time_point start{Clock::now()};
    if (!runtimeFirst)
        pool->stop();
    runtime->shutdown();
    const double elapsed{std::chrono::duration<double, std::milli>{Clock::now() - start}.count()};
    const engine::EngineRuntimeStats stopped{runtime->stats()};
    std::cout << "[Phase6 shutdown] runtimeFirst=" << runtimeFirst << " activeBefore=" << active
              << " shutdownMs=" << elapsed << " activeAfter=" << stopped.activeThreads
              << " reclaimingAfter=" << stopped.reclaimingThreads << " poolRunning=" << pool->isRunning() << std::endl;
    EXPECT_LT(elapsed, kShutdownBudget.count());
    EXPECT_EQ(stopped.reclaimingThreads, 0U);
    EXPECT_EQ(stopped.activeThreads, 0U);
    EXPECT_FALSE(pool->isRunning());
    if (runtimeFirst)
        pool->stop();
    EXPECT_FALSE(pool->isRunning());
}

constexpr char kNonce[]{"dcd98b7102dd2f0e8b11d0f600bfb0c093"};
constexpr char kOpaque[]{"5ccc069c403ebaf9f0171e9517f40e41"};
constexpr std::string_view kDigestPrefix{"Digest "};

std::string md5(const std::string& input)
{
    constexpr std::size_t kMd5Bytes{16};
    constexpr int kHexPair{2};
    std::array<uint8_t, kMd5Bytes> bytes{};
    av_md5_sum(bytes.data(), reinterpret_cast<const uint8_t*>(input.data()), input.size());
    std::ostringstream hex{};
    hex << std::hex << std::setfill('0');
    for (const uint8_t byte : bytes)
        hex << std::setw(kHexPair) << static_cast<unsigned>(byte);
    return hex.str();
}

std::string headerValue(const std::string& request, const std::string& name)
{
    const std::string prefix{"\r\n" + name + ":"};
    const std::size_t pos{request.find(prefix)};
    if (pos == std::string::npos)
        return {};
    const std::size_t start{request.find_first_not_of(" \t", pos + prefix.size())};
    return request.substr(start, request.find('\r', start) - start);
}

bool verifyDigest(const std::string& auth, const std::string& method, const std::string& uri)
{
    if (auth.compare(0, kDigestPrefix.size(), kDigestPrefix) != 0)
        return false;
    std::map<std::string, std::string> fields{};
    std::istringstream values{auth.substr(kDigestPrefix.size())};
    std::string pair{};
    while (std::getline(values >> std::ws, pair, ','))
    {
        const std::size_t equals{pair.find('=')};
        if (equals == std::string::npos)
            return false;
        std::string value{pair.substr(equals + 1)};
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        if (!fields.emplace(pair.substr(0, equals), value).second)
            return false;
    }
    constexpr std::size_t kNonceCountDigits{8};
    const std::string& nc{fields["nc"]};
    const std::string& cnonce{fields["cnonce"]};
    if (fields["username"] != "alice" || fields["realm"] != "mymedia" || fields["nonce"] != kNonce
        || (!fields["algorithm"].empty() && fields["algorithm"] != "MD5" && fields["algorithm"] != "md5")
        || fields["opaque"] != kOpaque || fields["qop"] != "auth" || fields["uri"] != uri || cnonce.empty()
        || nc.size() != kNonceCountDigits || nc == "00000000" || nc.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        return false;
    const std::string ha1{md5("alice:mymedia:secret")};
    const std::string ha2{md5(method + ":" + uri)};
    return fields["response"] == md5(ha1 + ":" + kNonce + ":" + nc + ":" + cnonce + ":auth:" + ha2);
}

void appendBigEndian(Bytes& out, std::size_t value, std::size_t width)
{
    constexpr std::size_t kByteBits{8U};
    while (width)
        out.push_back(static_cast<uint8_t>(value >> (--width * kByteBits)));
}

Bytes interleavedAudio(const MediaPacket& audio)
{
    constexpr std::size_t kRtpHeaderBytes{12U};
    constexpr std::size_t kAuHeaderBytes{4U};
    constexpr uint8_t kRtpVersion{0x80};
    constexpr uint8_t kMarkerAndPayloadType{0x80 | 97};
    constexpr uint32_t kSsrc{1U};
    constexpr uint16_t kFirstSequence{1U};
    constexpr uint8_t kAudioChannel{};
    Bytes data{'$', kAudioChannel};
    appendBigEndian(data, kRtpHeaderBytes + kAuHeaderBytes + audio.size, sizeof(uint16_t));
    data.insert(data.end(), {kRtpVersion, kMarkerAndPayloadType});
    appendBigEndian(data, kFirstSequence, sizeof(uint16_t));
    appendBigEndian(data, 0, sizeof(uint32_t));
    appendBigEndian(data, kSsrc, sizeof(uint32_t));
    appendBigEndian(data, protocol::kDefaultAuSizeLength + protocol::kDefaultAuIndexLength, sizeof(uint16_t));
    appendBigEndian(data, audio.size << protocol::kDefaultAuIndexLength, sizeof(uint16_t));
    data.insert(data.end(), audio.data, audio.data + audio.size);
    return data;
}

enum class RtspEnd { RtcpBye, Teardown };
constexpr char kTeardownSequence[]{"9876"};

class DigestServer final
{
public:
    DigestServer(bool rtsp, bool reject, const MediaPacket& audio, RtspEnd ending)
        : m_rtsp{rtsp}, m_challengeOptions{reject && rtsp}, m_audio{audio}, m_ending{ending} {}

    void serve(SOCKET client)
    {
        const std::string challenge{"WWW-Authenticate: Digest realm=\"mymedia\", nonce=\"" + std::string{kNonce}
            + "\", qop=\"auth\", opaque=\"" + kOpaque + "\"\r\nContent-Length: 0\r\n\r\n"};
        std::string expected{m_rtsp ? "OPTIONS" : "GET"};
        for (;;)
        {
            const std::string request{receiveRequest(client)};
            if (request.empty())
                return;
            const std::size_t index{++m_requests};
            std::istringstream line{request};
            std::string method{}, uri{};
            if (!(line >> method >> uri) || method != expected)
                return;
            const std::string auth{headerValue(request, "Authorization")};
            if (index == 1U)
                m_initialAuthorization = !auth.empty();
            const std::string seq{m_rtsp ? "CSeq: " + headerValue(request, "CSeq") + "\r\n" : ""};
            const std::string version{m_rtsp ? "RTSP/1.0 " : "HTTP/1.1 "};
            const std::string ok{version + "200 OK\r\n" + seq};
            // A DESCRIBE challenge allows OPTIONS discovery on both connections.
            // Challenge OPTIONS itself in the rejection case to count every request.
            if (method == "OPTIONS" && !m_challengeOptions)
            {
                if (!sendBytes(client, ok + "Content-Length: 0\r\n\r\n"))
                    return;
                expected = "DESCRIBE";
                continue;
            }
            if (auth.compare(0, kDigestPrefix.size(), kDigestPrefix) == 0)
                ++m_digestRequests;
            if (!verifyDigest(auth, method, uri))
            {
                ++m_challenges;
                sendBytes(client, version + "401 Unauthorized\r\n" + seq + challenge);
                return;
            }
            ++m_verified;
            if (method == "GET")
            {
                if (uri == "/live.flv")
                    sendHttp(client, HttpEnd::ContentLength);
                return;
            }
            if (method == "DESCRIBE")
            {
                const std::string sdp{"v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=mymedia\r\nt=0 0\r\n"
                    "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/48000/2\r\n"
                    "a=fmtp:97 mode=AAC-hbr;config=1190;SizeLength=13;IndexLength=3;IndexDeltaLength=3\r\n"
                    "a=control:trackID=0\r\n"};
                if (!sendBytes(client, ok + "Content-Type: application/sdp\r\nContent-Length: "
                    + std::to_string(sdp.size()) + "\r\n\r\n" + sdp))
                    return;
                expected = "SETUP";
            }
            else if (method == "SETUP")
            {
                if (!sendBytes(client, ok + "Session: 1234\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n"))
                    return;
                expected = "PLAY";
            }
            else
            {
                if (method == "PLAY" && headerValue(request, "Session") == "1234"
                    && sendBytes(client, ok + "Session: 1234\r\n\r\n"))
                {
                    if (!sendBytes(client, interleavedAudio(m_audio)))
                        return;
                    if (m_ending == RtspEnd::Teardown)
                    {
                        // Read the response before closing TCP. An EOS alone cannot prove the write drained.
                        const std::string teardown{"TEARDOWN " + uri + " RTSP/1.0\r\nCSeq: " + kTeardownSequence + "\r\n\r\n"};
                        if (!sendBytes(client, teardown))
                            return;
                        const std::string reply{receiveRequest(client)};
                        m_teardownOk = reply.rfind("RTSP/1.0 200 OK\r\n", 0) == 0;
                        m_teardownSequenceMatches = headerValue(reply, "CSeq") == kTeardownSequence;
                        m_replyRead = true;
                        return;
                    }
                    constexpr uint8_t kRtcpBye[]{'$', 1, 0, 8, 0x81, 203, 0, 1, 0, 0, 0, 1};
                    sendBytes(client, Bytes{std::begin(kRtcpBye), std::end(kRtcpBye)});
                }
                return;
            }
        }
    }

    std::atomic<std::size_t> m_requests{}, m_challenges{}, m_verified{}, m_digestRequests{};
    std::atomic<bool> m_initialAuthorization{};
    std::atomic<bool> m_replyRead{}, m_teardownOk{}, m_teardownSequenceMatches{};

private:
    bool m_rtsp;
    bool m_challengeOptions;
    MediaPacket m_audio;
    RtspEnd m_ending;
};

void checkDigest(bool rtsp, bool wrongPassword, const MediaPacket& audio,
                 const protocol::ReconnectPolicy& policy = boundedReconnect(), RtspEnd ending = RtspEnd::RtcpBye)
{
    SCOPED_TRACE(rtsp ? "RTSP" : "HTTP-FLV");
    SCOPED_TRACE(wrongPassword ? "wrong password" : "correct password");
    DigestServer digest{rtsp, wrongPassword, audio, ending};
    ScriptServer server{};
    ASSERT_TRUE(server.startServer([&digest](SOCKET client) { digest.serve(client); }));
    const std::string url{std::string{rtsp ? "rtsp://" : "http://"} + (wrongPassword ? "alice:wrong@" : "alice:secret@")
        + "127.0.0.1:" + std::to_string(server.port()) + (rtsp ? "/live" : "/live.flv")};
    protocol::ProtocolSourceFactory factory{{}, policy};
    PacketSink sink{};
    std::shared_ptr<engine::IMediaSource> source{};
    ASSERT_TRUE(factory.createSource(url, source).ok());
    ASSERT_NE(source, nullptr);
    const auto client{std::dynamic_pointer_cast<protocol::AsyncClientSource>(source)};
    ASSERT_NE(client, nullptr);
    const Clock::time_point start{Clock::now()};
    ASSERT_TRUE(source->attachSink(&sink, engine::kInitialEpoch).ok());
    EXPECT_TRUE(sink.waitForTerminal());
    const double elapsed{std::chrono::duration<double, std::milli>{Clock::now() - start}.count()};
    if (ending == RtspEnd::Teardown)
    {
        const Clock::time_point deadline{Clock::now() + stage_c::kWaitLimit};
        while (!digest.m_replyRead && Clock::now() < deadline)
            std::this_thread::sleep_for(stage_c::kPollDelay);
        std::this_thread::sleep_for(kObserveAfterEnd);
    }
    source->detachSink();
    server.stopServer();
    const protocol::ProtocolClientStats stats{client->stats()};
    std::cout << "[Phase6 Digest] protocol=" << (rtsp ? "RTSP" : "HTTP") << " wrong=" << wrongPassword
              << " maxRetries=" << policy.maxRetries << " reconnects=" << stats.reconnectCount << " terminalMs=" << elapsed
              << " initialAuthorization=" << digest.m_initialAuthorization << " requests=" << digest.m_requests
              << " 401s=" << digest.m_challenges << " digest=" << digest.m_digestRequests
              << " verified=" << digest.m_verified << " packets=" << sink.m_packets.size()
              << " ends=" << sink.m_ends << " error=" << sink.m_error.message << '\n';
    EXPECT_FALSE(digest.m_initialAuthorization.load()) << "Credentials sent before the first 401";
    EXPECT_EQ(stats.reconnectCount, 0U);
    EXPECT_GT(digest.m_digestRequests.load(), 0U);
    if (wrongPassword)
    {
        EXPECT_LE(digest.m_requests.load(), kChallengeAndResponse);
        EXPECT_EQ(digest.m_challenges.load(), kChallengeAndResponse);
        EXPECT_EQ(digest.m_digestRequests.load(), 1U);
        EXPECT_EQ(digest.m_verified.load(), 0U);
        EXPECT_EQ(sink.m_errors.load(), 1U);
        EXPECT_EQ(sink.m_error.code, base::ErrorCode::OpenFailed);
        EXPECT_EQ(sink.m_error.message, "Authentication failed");
        EXPECT_EQ(sink.m_ends.load(), 0U);
        EXPECT_TRUE(sink.m_packets.empty());
        return;
    }
    constexpr std::size_t kDescribeSetupPlay{3U};
    EXPECT_EQ(digest.m_challenges.load(), 1U);
    EXPECT_EQ(digest.m_verified.load(), rtsp ? kDescribeSetupPlay : 1U);
    EXPECT_EQ(sink.m_errors.load(), 0U) << sink.m_error.message;
    EXPECT_EQ(sink.m_ends.load(), 1U);
    if (ending == RtspEnd::Teardown)
    {
        std::cout << "[Phase6 TEARDOWN] reply200=" << digest.m_teardownOk
                  << " cseqMatches=" << digest.m_teardownSequenceMatches << " ends=" << sink.m_ends
                  << " errors=" << sink.m_errors << " reconnects=" << stats.reconnectCount << '\n';
        EXPECT_TRUE(digest.m_replyRead.load());
        EXPECT_TRUE(digest.m_teardownOk.load());
        EXPECT_TRUE(digest.m_teardownSequenceMatches.load());
    }
    const auto hasMedia{[&sink](MediaType type) {
        return std::any_of(sink.m_packets.begin(), sink.m_packets.end(), [type](const MediaPacket& packet) {
            return packet.mediaType == type && packet.data && packet.size;
        });
    }};
    EXPECT_TRUE(hasMedia(MediaType::Audio));
    if (rtsp)
    {
        ASSERT_EQ(sink.m_packets.size(), 1U);
        const MediaPacket& received{sink.m_packets.front()};
        ASSERT_NE(received.data, nullptr);
        ASSERT_EQ(received.size, audio.size);
        EXPECT_TRUE(std::equal(audio.data, audio.data + audio.size, received.data));
    }
    else
        EXPECT_TRUE(hasMedia(MediaType::Video));
}

using Amf = protocol::Amf0Value;
constexpr uint8_t kAmfCommand{20U};
constexpr uint8_t kUserControl{4U};
constexpr uint8_t kAggregate{22U};
constexpr uint8_t kVideoTag{9U};
constexpr uint8_t kAudioTag{8U};
constexpr uint32_t kControlChannel{2U};
constexpr uint32_t kCommandChannel{3U};
constexpr uint32_t kStreamChannel{8U};
constexpr uint32_t kStreamId{1U};
constexpr uint32_t kOuterMs{6000U};
constexpr uint32_t kSubBaseMs{321U};
constexpr uint32_t kAudioOffsetMs{21U};
constexpr uint32_t kVideoOffsetMs{40U};
constexpr std::size_t kTagHeaderBytes{11U};
constexpr std::size_t kU24Bytes{3U};
constexpr unsigned kTimestampShift{24U};

bool sendChunk(SOCKET client, const protocol::RtmpMessage& message)
{
    Bytes wire{};
    return protocol::encodeChunkedMessage(message, protocol::kDefaultRtmpChunkSize, wire).ok()
        && sendBytes(client, wire);
}

bool sendCommand(SOCKET client, const std::vector<Amf>& values, uint32_t stream = 0U)
{
    Bytes body{};
    return protocol::Amf0Codec::encode(values, body).ok()
        && sendChunk(client, {stream ? kStreamChannel : kCommandChannel, 0U, kAmfCommand, stream, std::move(body)});
}

bool sendStatus(SOCKET client, const std::string& code)
{
    return sendCommand(client, {Amf::makeString("onStatus"), Amf::makeNumber(0), Amf::makeNull(),
        Amf::makeObject({{"level", Amf::makeString("status")}, {"code", Amf::makeString(code)}})}, kStreamId);
}

bool startPlayback(SOCKET client)
{
    constexpr std::size_t kBlock{1536U};
    constexpr uint8_t kVersion{3U};
    constexpr double kConnectId{1.0};
    constexpr double kCreateId{2.0};
    Bytes hello(kBlock + 1);
    if (!receiveExact(client, hello.data(), hello.size()) || hello.front() != kVersion)
        return false;
    Bytes handshake(kBlock + hello.size());
    handshake.front() = kVersion;
    std::copy(hello.begin() + 1, hello.end(), handshake.begin() + hello.size());
    if (!sendBytes(client, handshake) || !receiveExact(client, hello.data(), kBlock))
        return false;

    std::string command{};
    protocol::RtmpChunkAssembler chunks{[&command](const protocol::RtmpMessage& message) {
        std::vector<Amf> args{};
        if (message.messageTypeId == kAmfCommand
            && protocol::Amf0Codec::decode(message.payload.data(), message.payload.size(), args).ok() && !args.empty())
            command = args.front().string;
    }};
    const auto expectCommand{[&](std::string_view name) {
        command.clear();
        std::array<uint8_t, kReadBlock> data{};
        while (command.empty())
        {
            const int count{static_cast<int>(::recv(client, reinterpret_cast<char*>(data.data()), static_cast<int>(data.size()), 0))};
            if (count <= 0 || !chunks.feed(data.data(), static_cast<std::size_t>(count)).ok())
                return false;
        }
        return command == name;
    }};
    return expectCommand("connect")
        && sendCommand(client, {Amf::makeString("_result"), Amf::makeNumber(kConnectId), Amf::makeNull(), Amf::makeObject({})})
        && expectCommand("createStream")
        && sendCommand(client, {Amf::makeString("_result"), Amf::makeNumber(kCreateId), Amf::makeNull(), Amf::makeNumber(kStreamId)})
        && expectCommand("play") && sendStatus(client, "NetStream.Play.Start");
}

Bytes flvPayload(const MediaPacket& packet)
{
    constexpr uint8_t kAvcIdr{0x17};
    constexpr uint8_t kAvcInter{0x27};
    constexpr uint8_t kAac{0xaf};
    constexpr uint8_t kCoded{1U};
    Bytes payload{packet.mediaType == MediaType::Audio ? Bytes{kAac, kCoded}
        : Bytes{packet.isKeyFrame ? kAvcIdr : kAvcInter, kCoded, 0, 0, 0}};
    payload.insert(payload.end(), packet.data, packet.data + packet.size);
    return payload;
}

void appendTag(Bytes& body, uint8_t type, uint32_t timestamp, const Bytes& payload)
{
    body.push_back(type);
    appendBigEndian(body, payload.size(), kU24Bytes);
    appendBigEndian(body, timestamp, kU24Bytes);
    body.push_back(static_cast<uint8_t>(timestamp >> kTimestampShift));
    appendBigEndian(body, 0U, kU24Bytes);
    body.insert(body.end(), payload.begin(), payload.end());
    appendBigEndian(body, kTagHeaderBytes + payload.size(), sizeof(uint32_t));
}

enum class RtmpEnd { Stop, StreamEof, Disconnect };

bool sendRtmp(SOCKET client, RtmpEnd ending, const MediaPacket& key)
{
    if (!startPlayback(client) || !sendChunk(client, {kStreamChannel, kOuterMs, kVideoTag, kStreamId, flvPayload(key)}))
        return false;
    if (ending == RtmpEnd::Stop)
        return sendStatus(client, "NetStream.Play.Stop");
    if (ending == RtmpEnd::StreamEof)
    {
        constexpr uint16_t kStreamEof{1U};
        Bytes event{};
        appendBigEndian(event, kStreamEof, sizeof(uint16_t));
        appendBigEndian(event, kStreamId, sizeof(uint32_t));
        return sendChunk(client, {kControlChannel, 0, kUserControl, 0, std::move(event)});
    }
    return true;
}

const MediaPacket* findPacket(const stage_c::Clip& clip, MediaType type, bool key = true)
{
    for (const MediaPacket& packet : clip.packets)
        if (packet.mediaType == type && packet.data && packet.size && (type == MediaType::Audio || packet.isKeyFrame == key))
            return &packet;
    return nullptr;
}

void checkEof(std::string_view label, bool rtmp, bool disconnect, std::size_t packetCount,
              const std::function<bool(SOCKET, bool)>& serve)
{
    SCOPED_TRACE(std::string{label});
    std::atomic<unsigned> requests{}, sent{};
    ScriptServer server{};
    // Only interrupt the first connection. A successful retry must deliver media and end cleanly.
    ASSERT_TRUE(server.startServer([&](SOCKET client) {
        if (serve(client, ++requests == 1U))
            ++sent;
    }));
    const std::string url{rtmp ? "rtmp://127.0.0.1:" + std::to_string(server.port()) + "/live/stream"
                               : stage_c::liveUrl(server.port())};
    protocol::ProtocolSourceFactory factory{{}, boundedReconnect()};
    PacketSink sink{};
    std::shared_ptr<engine::IMediaSource> source{};
    ASSERT_TRUE(factory.createSource(url, source).ok());
    const auto client{std::dynamic_pointer_cast<protocol::AsyncClientSource>(source)};
    ASSERT_NE(client, nullptr);
    ASSERT_TRUE(client->attachSink(&sink, engine::kInitialEpoch).ok());
    EXPECT_TRUE(sink.waitForTerminal());
    std::this_thread::sleep_for(kObserveAfterEnd);
    client->detachSink();
    server.stopServer();
    const protocol::ProtocolClientStats stats{client->stats()};
    const std::size_t accepted{server.acceptedConnections()};
    std::cout << "[Phase6 EOF] " << label << " connections=" << accepted << " reconnects=" << stats.reconnectCount
              << " ends=" << sink.m_ends << " packets=" << sink.m_packets.size() << " error=" << sink.m_error.message << '\n';
    EXPECT_EQ(sent.load(), accepted);
    EXPECT_EQ(sink.m_errors.load(), 0U) << sink.m_error.message;
    EXPECT_EQ(sink.m_ends.load(), 1U);
    EXPECT_EQ(sink.m_packets.size(), packetCount * accepted);
    if (disconnect)
    {
        constexpr std::size_t kMinimumConnections{2U};
        EXPECT_GE(accepted, kMinimumConnections);
        EXPECT_GE(stats.reconnectCount, 1U);
    }
    else
    {
        EXPECT_EQ(accepted, 1U);
        EXPECT_EQ(stats.reconnectCount, 0U);
    }
}

// Optional long run on the same runtime-backed protocol path. A continuous
// timestamp across clip boundaries keeps each subscriber's playback clock live.
void serveLive(SOCKET client, const ScriptServer& server, const stage_c::Clip& clip)
{
    if (receiveRequest(client).empty() || !sendBytes(client, "HTTP/1.1 200 OK\r\nContent-Type: video/x-flv\r\nConnection: close\r\n\r\n"))
        return;
    constexpr uint8_t kVideoOnlyHeader[]{'F', 'L', 'V', 1, 1, 0, 0, 0, 9, 0, 0, 0, 0};
    constexpr uint8_t kAvcSequenceHeader[]{0x17, 0, 0, 0, 0};
    Bytes header{std::begin(kVideoOnlyHeader), std::end(kVideoOnlyHeader)};
    Bytes config{std::begin(kAvcSequenceHeader), std::end(kAvcSequenceHeader)};
    const Bytes& avcc{clip.info.video.extradata};
    config.insert(config.end(), avcc.begin(), avcc.end());
    appendTag(header, kVideoTag, 0U, config);
    if (!sendBytes(client, header))
        return;
    constexpr auto kFrameInterval{1000ms / stage_c::kFps};
    const Clock::time_point start{Clock::now()};
    std::chrono::milliseconds timestamp{};
    while (server.running())
    {
        for (const MediaPacket& packet : clip.packets)
        {
            std::this_thread::sleep_until(start + timestamp);
            Bytes tag{};
            appendTag(tag, kVideoTag, static_cast<uint32_t>(timestamp.count()), flvPayload(packet));
            if (!server.running() || !sendBytes(client, tag))
                return;
            timestamp += kFrameInterval;
        }
    }
}

void runConfiguredLoad(const std::string& count)
{
    constexpr std::size_t kDailyRoutes{8U};
    constexpr std::size_t kLargestWall{64U};
    constexpr std::size_t kLiveSources{2U};
    constexpr auto kWarmup{2s};
    constexpr auto kSampleInterval{1s};
    constexpr auto kLongRun{120s};
    constexpr auto kStressRun{30s};
    const std::size_t routes{std::stoul(count)};
    ASSERT_GE(routes, kDailyRoutes);
    ASSERT_LE(routes, kLargestWall);
    const char* focus{std::getenv("MYMEDIA_PHASE6_FOCUS_FILE")};
    ASSERT_NE(focus, nullptr);
    const auto window{routes == kDailyRoutes ? kLongRun : kStressRun};
    std::array<stage_c::Clip, kLiveSources> clips{};
    std::array<ScriptServer, kLiveSources> servers{};
    for (std::size_t i{}; i < kLiveSources; ++i)
    {
        const Bytes& bytes{i ? stage_c::liveFlv() : stage_c::flv()};
        protocol::FlvStreamParser parser{{{}, [&, i](MediaPacket packet) {
            if (packet.mediaType == MediaType::Video)
                clips[i].packets.push_back(std::move(packet));
        }}};
        ASSERT_TRUE(parser.feed(bytes.data(), bytes.size()).ok());
        clips[i].info = parser.mediaInfo();
        ASSERT_FALSE(clips[i].info.video.extradata.empty());
        ASSERT_FALSE(clips[i].packets.empty());
        ASSERT_TRUE(servers[i].startServer([&, i](SOCKET client) { serveLive(client, servers[i], clips[i]); }));
    }
#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
#endif
    engine::EngineRuntimeConfig config{};
    config.maxStreams = routes;
    auto runtime{std::make_shared<engine::EngineRuntime>(config)};
#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
    runtime->configureHostD3D11Device(host.nativeDevice(), host.nativeContext(), host.adapterLuid());
#endif
    auto pool{std::make_shared<protocol::IoContextPool>(kIoThreads, runtime)};
    auto factory{std::make_shared<protocol::ProtocolSourceFactory>(pool)};
    engine::SourceManager manager{factory};
    std::vector<std::shared_ptr<engine::PlaybackSession>> sessions{};
    for (std::size_t i{}; i < routes; ++i)
    {
        const std::shared_ptr<engine::PlaybackSession> session{runtime->createSession()};
        ASSERT_NE(session, nullptr);
        session->setDecodeTierPolicy(engine::DecodeTierPolicy::LockFull);
        if (!i)
        {
            session->setPriority(engine::DecodePriority::High);
            ASSERT_TRUE(session->open(focus).ok()) << session->status().message;
        }
        else
        {
            std::shared_ptr<engine::IMediaSource> source{};
            ASSERT_TRUE(manager.acquireSource(stage_c::liveUrl(servers[i % kLiveSources].port()), source).ok());
            ASSERT_TRUE(session->openWithSource(source).ok()) << session->status().message;
        }
        ASSERT_TRUE(session->start().ok());
        sessions.push_back(session);
    }
    const engine::MediaInfo info{sessions.front()->mediaInfo()};
    std::cout << "[Phase6 load start] routes=" << routes << " focus=" << info.video.codec << " "
              << info.video.width << "x" << info.video.height << "@" << info.video.fps
              << " live0=" << clips.front().info.video.width << "x" << clips.front().info.video.height
              << " live1=" << clips.back().info.video.width << "x" << clips.back().info.video.height << std::endl;
    std::vector<uint64_t> frames(routes);
    const Clock::time_point start{Clock::now() + kWarmup};
    Clock::time_point nextSample{start};
    std::size_t peakThreads{};
    uint64_t peakRam{}, peakVram{};
    const auto sample{[&] {
        const engine::EngineRuntimeStats stats{runtime->stats()};
        const std::size_t threads{processThreadCount()};
        peakThreads = std::max(peakThreads, threads);
        peakRam = std::max(peakRam, stats.processWorkingSetBytes);
        peakVram = std::max(peakVram, stats.vramUsageBytes);
        std::cout << "[Phase6 sample] routes=" << routes << " t=" << std::chrono::duration<double>{Clock::now() - start}.count()
                  << " focusFrames=" << frames.front() << " threads=" << threads << " ram=" << stats.processWorkingSetBytes
                  << " vram=" << stats.vramUsageBytes << " budget=" << stats.vramBudgetBytes
                  << " hw=" << stats.activeHwSessions << " leases=" << stats.outstandingLeases << std::endl;
    }};
    while (Clock::now() < start + window)
    {
        const Clock::time_point now{Clock::now()};
        const double time{std::chrono::duration<double>{now.time_since_epoch()}.count()};
        for (std::size_t i{}; i < routes; ++i)
            if (sessions[i]->pollDueFrame(time).result == engine::FramePollResult::FrameReady && now >= start)
                ++frames[i];
        if (now >= nextSample)
        {
            sample();
            nextSample += kSampleInterval;
        }
        std::this_thread::sleep_for(stage_c::kPollDelay);
    }
    const double seconds{std::chrono::duration<double>{Clock::now() - start}.count()};
    sample();
    const engine::SourceManagerStats live{manager.stats()};
    EXPECT_EQ(live.totalUpstreamOpens, kLiveSources);
    EXPECT_EQ(live.activeLiveSubscribers, routes - 1U);
    for (const ScriptServer& server : servers)
        EXPECT_EQ(server.acceptedConnections(), 1U);
    std::cout << "[Phase6 load] routes=" << routes << " seconds=" << seconds << " focusFps=" << frames.front() / seconds
              << " minLiveFps=" << *std::min_element(frames.begin() + 1, frames.end()) / seconds
              << " peakThreads=" << peakThreads << " peakRam=" << peakRam << " peakVram=" << peakVram
              << " upstream=" << live.totalUpstreamOpens << " subscribers=" << live.activeLiveSubscribers << " frames=";
    for (const uint64_t shown : frames)
        std::cout << ' ' << shown;
    std::cout << std::endl;
    for (std::size_t i{}; i < routes; ++i)
    {
        SCOPED_TRACE(i);
        EXPECT_GT(frames[i], 0U);
        EXPECT_TRUE(sessions[i]->status().ok()) << sessions[i]->status().message;
        sessions[i]->close();
    }
    sessions.clear();
    pool->stop();
    runtime->shutdown();
    const engine::EngineRuntimeStats end{runtime->stats()};
    std::cout << "[Phase6 load end] active=" << end.activeSessions << " threads=" << end.activeThreads
              << " reclaiming=" << end.reclaimingThreads << " leases=" << end.outstandingLeases
              << " hubs=" << manager.stats().activeLiveHubs << std::endl;
    EXPECT_EQ(end.activeSessions, 0U);
    EXPECT_EQ(end.activeThreads, 0U);
    EXPECT_EQ(end.reclaimingThreads, 0U);
    EXPECT_EQ(end.outstandingLeases, 0U);
    EXPECT_EQ(manager.stats().activeLiveHubs, 0U);
}
#endif
} // namespace

#if defined(_WIN32) || defined(__unix__)
TEST(ProtocolPhase6Test, IoContextPoolRunsOnEngineRuntimeProtocolIoThreadsAndShutsDownCleanly)
{
    ASSERT_FALSE(stage_c::flv().empty());
    checkShutdown(false);
    checkShutdown(true);
    if (const char* routes{std::getenv("MYMEDIA_PHASE6_ROUTES")})
        runConfiguredLoad(routes);
}

TEST(ProtocolPhase6Test, IoContextPoolRestartsAndChecksWorkerOwnershipAcrossRuntimes)
{
    constexpr std::size_t kStartCycles{2U};
    ASSERT_FALSE(stage_c::flv().empty());
    auto owner{std::make_shared<engine::EngineRuntime>()};
    auto other{std::make_shared<engine::EngineRuntime>()};
    auto pool{std::make_shared<protocol::IoContextPool>(kIoThreads, owner)};
    EXPECT_FALSE(owner->isProtocolIoWorkerThread());
    for (std::size_t cycle{}; cycle < kStartCycles; ++cycle)
    {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(pool->start().ok());
        ASSERT_TRUE(pool->isRunning());
        ASSERT_NO_FATAL_FAILURE(checkPoolDelivery(pool, *owner, other.get()));
        pool->stop();
        EXPECT_FALSE(pool->isRunning());
    }
    owner->shutdown();
    other->shutdown();
    EXPECT_EQ(owner->stats().activeThreads, 0U);
    EXPECT_EQ(owner->stats().reclaimingThreads, 0U);
}

TEST(ProtocolPhase6Test, StopTerminatesActiveSourceReleasesSocketAndAllowsFreshAttachment)
{
    std::atomic<unsigned> requests{};
    std::atomic<unsigned> closed{};
    ScriptServer server{};
    ASSERT_TRUE(server.startServer([&](SOCKET socket) {
        if (receiveRequest(socket).empty())
            return;
        ++requests;
        uint8_t next{};
        if (!receiveExact(socket, &next, sizeof(next)))
            ++closed;
    }));
    const auto waitFor{[](const std::atomic<unsigned>& count, unsigned expected) {
        const Clock::time_point deadline{Clock::now() + stage_c::kWaitLimit};
        while (count.load() < expected && Clock::now() < deadline)
            std::this_thread::sleep_for(stage_c::kPollDelay);
        return count.load() == expected;
    }};
    auto pool{std::make_shared<protocol::IoContextPool>()};
    PacketSink first{}, second{};
    protocol::HttpFlvClientSource source{stage_c::liveUrl(server.port()), pool};
    ASSERT_TRUE(source.attachSink(&first, engine::kInitialEpoch).ok());
    ASSERT_TRUE(waitFor(requests, 1U));
    ASSERT_TRUE(source.stats().connected);
    pool->stop();
    ASSERT_TRUE(first.waitForTerminal());
    EXPECT_EQ(first.m_errors.load(), 1U);
    EXPECT_EQ(first.m_error.code, base::ErrorCode::Aborted);
    EXPECT_EQ(source.stats().lastError.code, base::ErrorCode::Aborted);
    EXPECT_FALSE(source.stats().connected);
    ASSERT_TRUE(waitFor(closed, 1U));
    ASSERT_TRUE(pool->start().ok());
    ASSERT_TRUE(source.attachSink(&second, engine::kInitialEpoch + 1U).ok());
    ASSERT_TRUE(waitFor(requests, 2U));
    EXPECT_TRUE(source.stats().connected);
    EXPECT_TRUE(source.stats().lastError.ok());
    source.detachSink();
    pool->stop();
    ASSERT_TRUE(waitFor(closed, 2U));
    EXPECT_EQ(first.m_errors.load(), 1U);
    EXPECT_EQ(second.m_errors.load(), 0U);
    EXPECT_EQ(server.acceptedConnections(), 2U);
}

TEST(ProtocolPhase6Test, HttpFlvAndRtspDigestAuthChallengeSuccessAndRejectsWrongPassword)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const MediaPacket* audio{findPacket(clip, MediaType::Audio)};
    ASSERT_NE(audio, nullptr);
    for (const bool rtsp : {false, true})
        for (const bool wrongPassword : {false, true})
            checkDigest(rtsp, wrongPassword, *audio);
}

TEST(ProtocolPhase6Test, WrongPasswordIsTerminalEvenWithDefaultUnlimitedReconnect)
{
    const protocol::ReconnectPolicy policy{};
    ASSERT_TRUE(policy.enabled);
    ASSERT_EQ(policy.maxRetries, 0U);
    for (const bool rtsp : {false, true})
        checkDigest(rtsp, true, {}, policy);
}

TEST(ProtocolPhase6Test, RtspServerTeardownIsAcknowledgedBeforeCleanEof)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const MediaPacket* audio{findPacket(clip, MediaType::Audio)};
    ASSERT_NE(audio, nullptr);
    checkDigest(true, false, *audio, boundedReconnect(), RtspEnd::Teardown);
}

TEST(ProtocolPhase6Test, RtmpAggregateType22UnpacksSubMessagesAndRejectsTruncatedFrames)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const MediaPacket* key{findPacket(clip, MediaType::Video)};
    const MediaPacket* audio{findPacket(clip, MediaType::Audio)};
    const MediaPacket* inter{findPacket(clip, MediaType::Video, false)};
    ASSERT_NE(key, nullptr);
    ASSERT_NE(audio, nullptr);
    ASSERT_NE(inter, nullptr);
    Bytes aggregate{};
    appendTag(aggregate, kVideoTag, kSubBaseMs, flvPayload(*key));
    appendTag(aggregate, kAudioTag, kSubBaseMs + kAudioOffsetMs, flvPayload(*audio));
    appendTag(aggregate, kVideoTag, kSubBaseMs + kVideoOffsetMs, flvPayload(*inter));
    Bytes truncated{};
    appendTag(truncated, kVideoTag, kSubBaseMs, flvPayload(*key));
    truncated.pop_back(); // A complete RTMP message with a short inner BackPointer.
    std::atomic<bool> sent{};
    ScriptServer server{};
    ASSERT_TRUE(server.startServer([&](SOCKET client) {
        sent = startPlayback(client)
            && sendChunk(client, {kStreamChannel, kOuterMs, kAggregate, kStreamId, aggregate})
            && sendChunk(client, {kStreamChannel, kOuterMs, kAggregate, kStreamId, truncated});
    }));
    protocol::ReconnectPolicy policy{};
    policy.enabled = false;
    PacketSink sink{};
    protocol::RtmpClientSource client{"rtmp://127.0.0.1:" + std::to_string(server.port()) + "/live/stream", {}, policy};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    EXPECT_TRUE(sink.waitForTerminal());
    client.detachSink();
    server.stopServer();
    ASSERT_TRUE(sent.load());
    EXPECT_EQ(sink.m_errors.load(), 1U);
    EXPECT_EQ(sink.m_ends.load(), 0U);
    EXPECT_EQ(sink.m_error.code, base::ErrorCode::InvalidArgument) << sink.m_error.message;
    EXPECT_NE(sink.m_error.message.find("aggregate"), std::string::npos);
    EXPECT_EQ(client.stats().parseErrors, 1U);
    constexpr double kMsPerSecond{1000.0};
    constexpr uint32_t kOffsets[]{0U, kAudioOffsetMs, kVideoOffsetMs};
    const MediaPacket* expected[]{key, audio, inter};
    ASSERT_EQ(sink.m_packets.size(), std::size(expected));
    std::cout << "[Phase6 Aggregate] error=" << sink.m_error.message << " timestamps=";
    for (std::size_t i{}; i < sink.m_packets.size(); ++i)
    {
        SCOPED_TRACE(i);
        const MediaPacket& packet{sink.m_packets[i]};
        EXPECT_EQ(packet.mediaType, expected[i]->mediaType);
        EXPECT_EQ(packet.isKeyFrame, expected[i]->isKeyFrame);
        EXPECT_DOUBLE_EQ(packet.dtsSec, (kOuterMs + kOffsets[i]) / kMsPerSecond);
        EXPECT_DOUBLE_EQ(packet.ptsSec, packet.dtsSec);
        if (i)
            EXPECT_GT(packet.dtsSec, sink.m_packets[i - 1].dtsSec);
        ASSERT_EQ(packet.size, expected[i]->size);
        ASSERT_NE(packet.data, nullptr);
        EXPECT_TRUE(std::equal(packet.data, packet.data + packet.size, expected[i]->data));
        std::cout << ' ' << packet.dtsSec;
    }
    std::cout << '\n';
}

TEST(ProtocolPhase6Test, RtmpRejectsNestedAggregateBeforeDeliveringInnerMedia)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const MediaPacket* key{findPacket(clip, MediaType::Video)};
    ASSERT_NE(key, nullptr);
    // Both lengths and BackPointers are valid. Only the nested type should cause rejection.
    Bytes inner{}, outer{};
    appendTag(inner, kVideoTag, kSubBaseMs, flvPayload(*key));
    appendTag(outer, kAggregate, kSubBaseMs, inner);
    std::atomic<bool> sent{};
    ScriptServer server{};
    ASSERT_TRUE(server.startServer([&](SOCKET client) {
        sent = startPlayback(client) && sendChunk(client, {kStreamChannel, kOuterMs, kAggregate, kStreamId, outer});
        // The parser must reject the aggregate without waiting for TCP EOF.
        while (server.running())
            std::this_thread::sleep_for(stage_c::kPollDelay);
    }));
    protocol::ReconnectPolicy policy{};
    policy.enabled = false;
    PacketSink sink{};
    protocol::RtmpClientSource client{"rtmp://127.0.0.1:" + std::to_string(server.port()) + "/live/nested", {}, policy};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    EXPECT_TRUE(sink.waitForTerminal());
    client.detachSink();
    server.stopServer();
    ASSERT_TRUE(sent.load());
    const protocol::ProtocolClientStats stats{client.stats()};
    std::cout << "[Phase6 nested aggregate] error=" << sink.m_error.message << " parseErrors=" << stats.parseErrors
              << " packets=" << sink.m_packets.size() << " ends=" << sink.m_ends << '\n';
    EXPECT_EQ(sink.m_error.code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(sink.m_error.message, "Nested RTMP aggregate message");
    EXPECT_EQ(sink.m_errors.load(), 1U);
    EXPECT_EQ(sink.m_ends.load(), 0U);
    EXPECT_TRUE(sink.m_packets.empty());
    EXPECT_EQ(stats.parseErrors, 1U);
    EXPECT_EQ(stats.packetsEmitted, 0U);
}

TEST(ProtocolPhase6Test, CleanEofDoesNotReconnectWhileUnexpectedDisconnectTriggersReconnect)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const MediaPacket* key{findPacket(clip, MediaType::Video)};
    ASSERT_NE(key, nullptr);
    const auto http{[&](std::string_view label, HttpEnd ending) {
        checkEof(label, false, ending == HttpEnd::Truncated, clip.packets.size(), [ending](SOCKET client, bool first) {
            return !receiveRequest(client).empty() && sendHttp(client, first ? ending : HttpEnd::ContentLength);
        });
    }};
    http("HTTP zero chunk", HttpEnd::Chunked);
    http("HTTP complete length", HttpEnd::ContentLength);
    http("HTTP short body", HttpEnd::Truncated);
    const auto rtmp{[&](std::string_view label, RtmpEnd ending) {
        checkEof(label, true, ending == RtmpEnd::Disconnect, 1U, [&](SOCKET client, bool first) {
            return sendRtmp(client, first ? ending : RtmpEnd::StreamEof, *key);
        });
    }};
    rtmp("RTMP Play.Stop", RtmpEnd::Stop);
    rtmp("RTMP StreamEOF", RtmpEnd::StreamEof);
    rtmp("RTMP disconnect", RtmpEnd::Disconnect);
}

TEST(ProtocolPhase6Test, RtmpsDefaultFallbackPassesDemuxerProtocolWhitelist)
{
    constexpr std::size_t kTlsRecordHeaderBytes{5U};
    constexpr uint8_t kHandshakeRecord{0x16};
    constexpr uint8_t kClientHello{0x01};
    std::atomic<bool> clientHello{};
    ScriptServer server{};
    // FFmpeg can log a whitelist rejection but return a generic error. Require wire evidence too.
    ASSERT_TRUE(server.startServer([&](SOCKET client) {
        std::array<uint8_t, kTlsRecordHeaderBytes + 1U> prefix{};
        clientHello = receiveExact(client, prefix.data(), prefix.size())
            && prefix.front() == kHandshakeRecord && prefix.back() == kClientHello;
        // Returning closes the connection before the TLS handshake completes.
    }));

    protocol::ProtocolSourceFactory factory{};
    std::shared_ptr<engine::IMediaSource> source{};
    const std::string url{"rtmps://127.0.0.1:" + std::to_string(server.port()) + "/live"};
    const base::Status status{factory.createSource(url, source)};
    server.stopServer();
    std::cout << "[Phase6 RTMPS] accepted=" << server.acceptedConnections() << " clientHello=" << clientHello.load()
              << " statusCode=" << static_cast<int>(status.code) << " error=" << status.message << '\n';
    EXPECT_EQ(server.acceptedConnections(), 1U);
    EXPECT_TRUE(clientHello.load());
    EXPECT_EQ(source, nullptr);
    EXPECT_EQ(status.code, base::ErrorCode::OpenFailed) << status.message;
    EXPECT_FALSE(status.message.empty());
    std::string message{status.message};
    std::transform(message.begin(), message.end(), message.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    EXPECT_EQ(message.find("not on whitelist"), std::string::npos) << status.message;
    EXPECT_EQ(message.find("protocol not found"), std::string::npos) << status.message;
}
#endif

TEST(ProtocolPhase6Test, HttpsRtmpsRtspsAndHlsWithQueryFallbackToFfmpegFactory)
{
    auto fallback{std::make_shared<RecordingFactory>()};
    protocol::ProtocolSourceFactory factory{{}, {}, fallback};
    for (const char* url : {"C:/video/test.mp4", "file:///C:/video/test.mp4",
             "https://example.com/live/stream.flv", "rtmps://example.com/live/stream",
             "rtsps://example.com/live/stream", "http://example.com/live/index.m3u8",
             "http://example.com/live/index.m3u8?token=abc&sig=123", "http://example.com/live/MASTER.M3U8#frag"})
    {
        SCOPED_TRACE(url);
        const std::size_t before{fallback->m_urls.size()};
        std::shared_ptr<engine::IMediaSource> source{};
        const base::Status status{factory.createSource(url, source)};
        EXPECT_TRUE(status.ok()) << status.message;
        EXPECT_NE(source, nullptr);
        EXPECT_EQ(fallback->m_urls.size(), before + 1U);
        if (fallback->m_urls.size() > before)
            EXPECT_EQ(fallback->m_urls.back(), url);
    }
    for (const char* url : {"http://127.0.0.1:8080/live/stream.flv", "rtmp://127.0.0.1:1935/live/stream",
             "rtsp://127.0.0.1:8554/live/stream"})
    {
        SCOPED_TRACE(url);
        const std::size_t before{fallback->m_urls.size()};
        std::shared_ptr<engine::IMediaSource> source{};
        const base::Status status{factory.createSource(url, source)};
        EXPECT_TRUE(status.ok()) << status.message;
        EXPECT_NE(std::dynamic_pointer_cast<protocol::AsyncClientSource>(source), nullptr);
        EXPECT_EQ(fallback->m_urls.size(), before);
    }
}

TEST(ProtocolPhase6Test, FactoryIgnoresQuerySuffixRejectsMalformedSchemeAndForwardsCancellation)
{
    auto fallback{std::make_shared<RecordingFactory>()};
    protocol::ProtocolSourceFactory factory{{}, {}, fallback};
    std::shared_ptr<engine::IMediaSource> source{};
    ASSERT_TRUE(factory.createSource("http://example.com/live.flv?next=a.m3u8", source).ok());
    EXPECT_NE(std::dynamic_pointer_cast<protocol::HttpFlvClientSource>(source), nullptr);
    EXPECT_TRUE(fallback->m_urls.empty());
    EXPECT_EQ(factory.createSource("foo:bar", source).code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(source, nullptr);
    EXPECT_TRUE(fallback->m_urls.empty());

    const std::string hls{"http://example.com/live/master.m3u8?token=test"};
    auto cancelFlag{std::make_shared<std::atomic<bool>>(false)};
    ASSERT_TRUE(factory.createSource(hls, source, cancelFlag).ok());
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(fallback->m_cancelFlag, cancelFlag);
    ASSERT_EQ(fallback->m_urls.size(), 1U);
    EXPECT_EQ(fallback->m_urls.front(), hls);
    cancelFlag->store(true);
    EXPECT_EQ(factory.createSource(hls, source, cancelFlag).code, base::ErrorCode::Aborted);
    EXPECT_EQ(source, nullptr);
    EXPECT_EQ(fallback->m_urls.size(), 1U);
}
} // namespace mymedia::tests
