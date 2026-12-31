#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#include "libs/engine/stage_c_test_helpers.h"
#include <mymedia/protocol/protocol_types.h>
#include <mymedia/protocol/stream_parsers.h>
#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/rtmp_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mymedia::tests
{
namespace
{
using Bytes = std::vector<uint8_t>;

void append24(Bytes& bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>(value >> 16));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void append32(Bytes& bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>(value >> 24));
    bytes.push_back(static_cast<uint8_t>(value >> 16));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void appendTag(Bytes& bytes, uint8_t type, uint32_t timestamp, const Bytes& payload)
{
    bytes.push_back(type);
    append24(bytes, static_cast<uint32_t>(payload.size()));
    append24(bytes, timestamp & 0x00ffffffU);
    bytes.push_back(static_cast<uint8_t>(timestamp >> 24));
    append24(bytes, 0);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    append32(bytes, static_cast<uint32_t>(payload.size() + 11));
}

Bytes makeFlv(bool audio = true)
{
    Bytes result{'F', 'L', 'V', 1, static_cast<uint8_t>(audio ? 5 : 1)};
    append32(result, 9);
    append32(result, 0);
    const Bytes avcc{1, 0x42, 0, 0x1e, 0xff, 0xe1, 0, 2, 0x67, 0x42, 1,
                     0, 2, 0x68, 0xce};
    Bytes videoConfig{0x17, 0, 0, 0, 0};
    videoConfig.insert(videoConfig.end(), avcc.begin(), avcc.end());
    appendTag(result, 9, 0, videoConfig);
    if (audio)
        appendTag(result, 8, 0, {0xaf, 0, 0x11, 0x90});
    appendTag(result, 9, 1000, {0x17, 1, 0, 0, 66, 0, 0, 0, 2, 0x65, 0x88});
    appendTag(result, 9, 1000, {0x27, 1, 0xff, 0xff, 0xdf, 0, 0, 0, 2, 0x41, 0x9a});
    if (audio)
        appendTag(result, 8, 1020, {0xaf, 1, 0x11, 0x22, 0x33});
    return result;
}

Bytes makeRtp(uint16_t sequence, uint32_t timestamp, uint8_t payloadType, const Bytes& payload,
              bool marker = true)
{
    Bytes packet(12, 0);
    packet[0] = 0x80;
    packet[1] = static_cast<uint8_t>(payloadType | (marker ? 0x80 : 0));
    packet[2] = static_cast<uint8_t>(sequence >> 8);
    packet[3] = static_cast<uint8_t>(sequence);
    packet[4] = static_cast<uint8_t>(timestamp >> 24);
    packet[5] = static_cast<uint8_t>(timestamp >> 16);
    packet[6] = static_cast<uint8_t>(timestamp >> 8);
    packet[7] = static_cast<uint8_t>(timestamp);
    packet[11] = 1;
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

std::string base64Encode(const std::vector<uint8_t>& bytes)
{
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result{};
    for (std::size_t index{}; index < bytes.size(); index += 3)
    {
        const uint32_t value{static_cast<uint32_t>(bytes[index]) << 16
            | (index + 1 < bytes.size() ? static_cast<uint32_t>(bytes[index + 1]) << 8 : 0)
            | (index + 2 < bytes.size() ? bytes[index + 2] : 0)};
        result.push_back(kAlphabet[(value >> 18) & 63]);
        result.push_back(kAlphabet[(value >> 12) & 63]);
        result.push_back(index + 1 < bytes.size() ? kAlphabet[(value >> 6) & 63] : '=');
        result.push_back(index + 2 < bytes.size() ? kAlphabet[value & 63] : '=');
    }
    return result;
}
} // namespace

TEST(ProtocolParsersTest, PublicHeadersContainZeroThirdPartyLeakage)
{
#ifdef MYMEDIA_TEST_SOURCE_ROOT
    const std::filesystem::path root{MYMEDIA_TEST_SOURCE_ROOT};
    EXPECT_FALSE(std::filesystem::exists(root / "libs/engine/include/mymedia/engine/d3d11_diagnostics.h"));
    constexpr const char* kForbidden[]{"boost/", "winsock", "windows.h", "libav", "d3d11", "dxgi", "sdl"};
    for (const std::string module : {"base", "engine", "protocol"})
    {
        const std::filesystem::path directory{root / "libs" / module / "include"};
        ASSERT_TRUE(std::filesystem::is_directory(directory));
        std::size_t scanned{};
        for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
        {
            if (!entry.is_regular_file())
                continue;
            std::ifstream input{entry.path()};
            ASSERT_TRUE(input.is_open()) << entry.path();
            ++scanned;
            std::string line{};
            while (std::getline(input, line))
            {
                if (line.find('#') == std::string::npos)
                    continue;
                std::string directive{};
                for (const unsigned char ch : line)
                    if (!std::isspace(ch))
                        directive.push_back(static_cast<char>(std::tolower(ch)));
                constexpr std::string_view kInclude{"#include"};
                if (directive.compare(0, kInclude.size(), kInclude) != 0 || directive.size() <= kInclude.size()
                    || (directive[kInclude.size()] != '<' && directive[kInclude.size()] != '"'))
                    continue;
                const std::string_view header{std::string_view{directive}.substr(kInclude.size() + 1)};
                for (const char* prefix : kForbidden)
                    EXPECT_NE(header.find(prefix), 0U) << entry.path() << ": " << line;
                if (module == "engine")
                    EXPECT_NE(header.find("mymedia/protocol/"), 0U) << entry.path() << ": " << line;
            }
            EXPECT_TRUE(input.eof()) << entry.path();
        }
        EXPECT_GT(scanned, 0U) << directory;
    }
#else
    GTEST_SKIP() << "Source root was not supplied by the build";
#endif
}

TEST(ProtocolParsersTest, UrlParserParsesAllProtocolsAndRejectsMalformed)
{
    protocol::ParsedUrl parsed{};
    ASSERT_TRUE(protocol::parseProtocolUrl(
                    "http://user:pass@127.0.0.1:8080/live/ch1.flv?token=123", parsed)
                    .ok());
    EXPECT_EQ(parsed.protocol, protocol::ProtocolType::HttpFlv);
    EXPECT_EQ(parsed.userInfo, "user:pass");
    EXPECT_EQ(parsed.port, 8080);
    ASSERT_TRUE(protocol::parseProtocolUrl("rtmp://127.0.0.1/live/stream1?k=v", parsed).ok());
    EXPECT_EQ(parsed.port, 1935);
    EXPECT_EQ(parsed.rtmpApp, "live");
    EXPECT_EQ(parsed.rtmpStream, "stream1?k=v");
    ASSERT_TRUE(protocol::parseProtocolUrl("rtsp://[::1]:8554/stream0", parsed).ok());
    EXPECT_EQ(parsed.host, "::1");
    EXPECT_EQ(parsed.port, 8554);
    ASSERT_TRUE(protocol::parseProtocolUrl("rtsp://127.0.0.1/cam", parsed).ok());
    EXPECT_EQ(parsed.port, 554);
    for (const std::string& malformed : {"", "rtmp://", "rtmp:/bad", "ftp://host/x", "rtsp://[bad/x"})
        EXPECT_FALSE(protocol::parseProtocolUrl(malformed, parsed).ok());
}

TEST(ProtocolParsersTest, UrlConstructorsPreserveOpenErrorsUntilSuccessfulRetry)
{
    CaptureSink sink{};
    protocol::HttpFlvClientSource http{"ftp://localhost/stream.flv"};
    protocol::RtmpClientSource rtmp{"rtmp://localhost/app"};
    protocol::RtspClientSource rtsp{"http://localhost/live"};
    const auto expectError{[&](protocol::AsyncClientSource& source, base::ErrorCode code, const std::string& message) {
        const base::Status status{source.attachSink(&sink, engine::kInitialEpoch)};
        EXPECT_EQ(status.code, code);
        EXPECT_EQ(status.message, message);
    }};
    expectError(http, base::ErrorCode::NotSupported, "Unsupported stream scheme");
    EXPECT_EQ(http.attachSink(nullptr, engine::kInitialEpoch).code, base::ErrorCode::NotSupported);
    expectError(rtmp, base::ErrorCode::InvalidArgument, "Missing RTMP app or stream");
    expectError(rtsp, base::ErrorCode::InvalidArgument, "Mismatched stream type");
    const base::Status retry{rtsp.open("rtsp://")};
    ASSERT_FALSE(retry.ok());
    expectError(rtsp, retry.code, retry.message);
    ASSERT_TRUE(rtsp.open("rtsp://127.0.0.1/live").ok());
    EXPECT_TRUE(rtsp.attachSink(&sink, engine::kInitialEpoch).ok());
    rtsp.detachSink();
}

#ifdef _WIN32
namespace
{
constexpr DWORD kPeerTimeoutMs{4000};
constexpr std::size_t kReadSize{2048};
constexpr uint32_t kIdleTimeoutMs{1000};
constexpr char kVideoSdp[]{"v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:"};
constexpr char kTcpSetup[]{"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n"};

class TestPeer
{
public:
    bool listenLocal()
    {
        WSADATA data{};
        m_started = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        if (!m_started)
            return false;
        m_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int length{sizeof(address)};
        if (bind(m_listener, reinterpret_cast<sockaddr*>(&address), length) || listen(m_listener, 1)
            || getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &length))
            return false;
        m_address = "127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        return true;
    }
    ~TestPeer()
    {
        if (m_peer != INVALID_SOCKET)
            closesocket(m_peer);
        if (m_listener != INVALID_SOCKET)
            closesocket(m_listener);
        if (m_started)
            WSACleanup();
    }
    bool receive(const std::string& method)
    {
        if (m_peer == INVALID_SOCKET)
        {
            fd_set ready{};
            FD_SET(m_listener, &ready);
            timeval timeout{static_cast<long>(stage_c::kWaitLimit.count()), 0};
            if (select(0, &ready, nullptr, nullptr, &timeout) <= 0)
                return false;
            m_peer = accept(m_listener, nullptr, nullptr);
            if (setsockopt(m_peer, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kPeerTimeoutMs), sizeof(kPeerTimeoutMs)))
                return false;
        }
        std::string request{};
        std::array<char, kReadSize> buffer{};
        while (request.find("\r\n\r\n") == std::string::npos)
        {
            const int received{recv(m_peer, buffer.data(), static_cast<int>(buffer.size()), 0)};
            if (received <= 0)
                return false;
            request.append(buffer.data(), received);
        }
        return request.find(method + " ") == 0;
    }
    bool sendText(const std::string& response)
    {
        const int size{static_cast<int>(response.size())};
        return send(m_peer, response.data(), size, 0) == size;
    }
    bool reply(unsigned sequence, const std::string& headers = {}, const std::string& body = {})
    {
        return sendText("RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(sequence) + "\r\n" + headers
            + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    }
    void finish()
    {
        shutdown(m_peer, SD_SEND);
        closesocket(m_peer);
        m_peer = INVALID_SOCKET;
    }
    std::string m_address{};

private:
    bool m_started{};
    SOCKET m_listener{INVALID_SOCKET};
    SOCKET m_peer{INVALID_SOCKET};
};

void awaitDisconnect(protocol::AsyncClientSource& client)
{
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (client.stats().connected && stage_c::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    client.detachSink();
}
} // namespace

TEST(ProtocolParsersTest, CloseDelimitedFlvEndsAfterNonemptyBody)
{
    TestPeer peer{};
    ASSERT_TRUE(peer.listenLocal());
    CaptureSink sink{};
    protocol::HttpFlvClientSource client{"http://" + peer.m_address + "/live"};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(peer.receive("GET"));
    const Bytes bytes{makeFlv()};
    ASSERT_TRUE(peer.sendText("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + std::string(bytes.begin(), bytes.end())));
    peer.finish();
    awaitDisconnect(client);
    EXPECT_TRUE(sink.m_ended);
    EXPECT_FALSE(sink.m_packets.empty());
    EXPECT_EQ(client.stats().reconnectCount, 0U);
    EXPECT_EQ(sink.m_errors, 0U);
}

TEST(ProtocolParsersTest, HttpRejectsNonOkAndMalformedChunkResponses)
{
    for (const bool malformedChunk : {false, true})
    {
        SCOPED_TRACE(malformedChunk);
        TestPeer peer{};
        ASSERT_TRUE(peer.listenLocal());
        CaptureSink sink{};
        protocol::ReconnectPolicy policy{};
        policy.enabled = false;
        protocol::HttpFlvClientSource client{"http://" + peer.m_address + "/live", {}, policy};
        ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
        ASSERT_TRUE(peer.receive("GET"));
        ASSERT_TRUE(peer.sendText(malformedChunk
            ? "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n"
            : "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"));
        awaitDisconnect(client);
        EXPECT_EQ(sink.m_errors, 1U);
        EXPECT_EQ(sink.m_error.code, malformedChunk ? base::ErrorCode::InvalidArgument : base::ErrorCode::OpenFailed);
        EXPECT_TRUE(sink.m_packets.empty());
        EXPECT_FALSE(sink.m_ended);
    }
}

TEST(ProtocolParsersTest, HttpInvalidFramingIsTerminalWithRetriesEnabled)
{
    for (const std::string headers : {"Transfer-Encoding: notchunked", "Transfer-Encoding: gzip, chunked",
             "Transfer-Encoding: chunked, gzip", "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked",
             "Transfer-Encoding: chunked\r\nContent-Length: 1", "Content-Length: 1\r\nContent-Length: 2"})
    {
        SCOPED_TRACE(headers);
        TestPeer peer{};
        ASSERT_TRUE(peer.listenLocal());
        CaptureSink sink{};
        protocol::HttpFlvClientSource client{"http://" + peer.m_address + "/live"};
        ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
        ASSERT_TRUE(peer.receive("GET"));
        ASSERT_TRUE(peer.sendText("HTTP/1.1 200 OK\r\n" + headers + "\r\n\r\n"));
        awaitDisconnect(client);
        EXPECT_EQ(sink.m_errors, 1U);
        EXPECT_EQ(client.stats().reconnectCount, 0U);
    }
}

TEST(ProtocolParsersTest, RtspSetupFailureHonorsFiniteRetryBudgetDespiteValidSdp)
{
    constexpr uint32_t kRetryLimit{1U};
    constexpr uint32_t kShortDelayMs{10U};
    TestPeer peer{};
    ASSERT_TRUE(peer.listenLocal());
    CaptureSink sink{};
    protocol::ReconnectPolicy policy{};
    policy.maxRetries = kRetryLimit;
    policy.initialDelayMs = kShortDelayMs;
    protocol::RtspClientSource client{"rtsp://" + peer.m_address + "/camera", {}, policy};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    for (uint32_t attempt{}; attempt <= kRetryLimit; ++attempt)
    {
        ASSERT_TRUE(peer.receive("OPTIONS"));
        ASSERT_TRUE(peer.reply(1));
        ASSERT_TRUE(peer.receive("DESCRIBE"));
        ASSERT_TRUE(peer.reply(2, {}, std::string{kVideoSdp} + "video\r\n"));
        ASSERT_TRUE(peer.receive("SETUP"));
        ASSERT_TRUE(peer.sendText("RTSP/1.0 500 Failed\r\nCSeq: 3\r\n\r\n"));
        peer.finish();
    }
    awaitDisconnect(client);
    EXPECT_EQ(client.stats().reconnectCount, kRetryLimit);
    EXPECT_EQ(sink.m_errors, 1U);
}

TEST(ProtocolParsersTest, RtspMapsIndependentAudioVideoOriginsAcrossWrapAndSenderReports)
{
    enum class Reference { Arrival, PlayInfo, SenderReport };
    constexpr uint32_t kVideoOrigin{0xfffffff0U};
    constexpr uint32_t kAudioOrigin{1200000000U};
    constexpr uint32_t kVideoStep{9000U};
    constexpr uint32_t kAudioStep{4800U};
    constexpr double kStepSec{0.1};
    constexpr double kTolerance{0.00001};
    constexpr double kArrivalTolerance{0.25};
    constexpr uint8_t kVideoPayload{96U};
    constexpr uint8_t kAudioPayload{97U};
    constexpr std::size_t kExpectedPackets{4U};
    for (Reference mode : {Reference::Arrival, Reference::PlayInfo, Reference::SenderReport})
    {
        SCOPED_TRACE(static_cast<int>(mode));
        TestPeer peer{};
        ASSERT_TRUE(peer.listenLocal());
        CaptureSink sink{};
        protocol::ReconnectPolicy policy{};
        policy.enabled = false;
        const std::string url{"rtsp://" + peer.m_address + "/camera"};
        protocol::RtspClientSource client{url, {}, policy};
        ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
        ASSERT_TRUE(peer.receive("OPTIONS"));
        ASSERT_TRUE(peer.reply(1));
        ASSERT_TRUE(peer.receive("DESCRIBE"));
        ASSERT_TRUE(peer.reply(2, {}, std::string{kVideoSdp} + "video\r\nm=audio 0 RTP/AVP 97\r\n"
            "a=rtpmap:97 MPEG4-GENERIC/48000/2\r\na=fmtp:97 sizeLength=13;indexLength=3;indexDeltaLength=3;config=1190\r\na=control:sound\r\n"));
        ASSERT_TRUE(peer.receive("SETUP"));
        ASSERT_TRUE(peer.reply(3, kTcpSetup));
        ASSERT_TRUE(peer.receive("SETUP"));
        ASSERT_TRUE(peer.reply(4, "Transport: RTP/AVP/TCP;interleaved=2-3\r\n"));
        ASSERT_TRUE(peer.receive("PLAY"));
        const std::string info{"RTP-Info: url=" + url + "/video;rtptime=" + std::to_string(kVideoOrigin)
            + ",url=" + url + "/sound;rtptime=" + std::to_string(kAudioOrigin) + "\r\n"};
        ASSERT_TRUE(peer.reply(5, mode == Reference::PlayInfo ? info : std::string{}));
        const auto frame{[](uint8_t channel, const Bytes& payload) {
            const Bytes prefix{'$', channel, 0, static_cast<uint8_t>(payload.size())};
            return std::string(prefix.begin(), prefix.end()) + std::string(payload.begin(), payload.end());
        }};
        const auto report{[](uint32_t timestamp) {
            Bytes bytes{0x80, 200, 0, 6};
            append32(bytes, 1U);
            append32(bytes, 100U);
            append32(bytes, 0U);
            append32(bytes, timestamp);
            append32(bytes, 0U);
            append32(bytes, 0U);
            return bytes;
        }};
        std::string wire{};
        if (mode == Reference::SenderReport)
            wire = frame(1, report(kVideoOrigin)) + frame(3, report(kAudioOrigin));
        const uint32_t offset{mode == Reference::Arrival ? 0U : kAudioStep};
        for (uint16_t n{}; n < 2U; ++n)
        {
            wire += frame(0, makeRtp(n, kVideoOrigin + n * kVideoStep, kVideoPayload, {0x65, 0x88}));
            wire += frame(2, makeRtp(n, kAudioOrigin + offset + n * kAudioStep, kAudioPayload, {0, 16, 0, 16, 1, 2}));
        }
        ASSERT_TRUE(peer.sendText(wire));
        peer.finish();
        awaitDisconnect(client);
        ASSERT_EQ(sink.m_packets.size(), kExpectedPackets) << sink.m_error.message;
        EXPECT_NEAR(sink.m_packets.front().ptsSec, 0.0, kTolerance);
        EXPECT_NEAR(sink.m_packets[1].ptsSec, mode == Reference::Arrival ? 0.0 : kStepSec,
                    mode == Reference::Arrival ? kArrivalTolerance : kTolerance);
        EXPECT_NEAR(sink.m_packets[2].ptsSec - sink.m_packets.front().ptsSec, kStepSec, kTolerance);
        EXPECT_NEAR(sink.m_packets[3].ptsSec - sink.m_packets[1].ptsSec, kStepSec, kTolerance);
    }
}

TEST(ProtocolParsersTest, RtspRejectsNonOkAndMalformedSdpResponses)
{
    for (const bool malformedSdp : {false, true})
    {
        SCOPED_TRACE(malformedSdp);
        TestPeer peer{};
        ASSERT_TRUE(peer.listenLocal());
        CaptureSink sink{};
        protocol::ReconnectPolicy policy{};
        policy.enabled = false;
        protocol::RtspClientSource client{"rtsp://" + peer.m_address + "/camera", {}, policy};
        ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
        ASSERT_TRUE(peer.receive("OPTIONS"));
        ASSERT_TRUE(peer.reply(1));
        ASSERT_TRUE(peer.receive("DESCRIBE"));
        if (malformedSdp)
            ASSERT_TRUE(peer.reply(2, "Content-Type: application/sdp\r\n", "v=0\r\nm=video 0 RTP/AVP BAD\r\n"));
        else
            ASSERT_TRUE(peer.sendText("RTSP/1.0 404 Not Found\r\nCSeq: 2\r\nContent-Length: 0\r\n\r\n"));
        awaitDisconnect(client);
        EXPECT_EQ(sink.m_errors, 1U);
        EXPECT_EQ(sink.m_error.code, malformedSdp ? base::ErrorCode::InvalidArgument : base::ErrorCode::OpenFailed);
        EXPECT_TRUE(sink.m_packets.empty());
        EXPECT_FALSE(sink.m_ended);
    }
}

TEST(ProtocolParsersTest, ReconnectPublishesOnlyTracksPresentOnNewConnection)
{
    TestPeer peer{};
    ASSERT_TRUE(peer.listenLocal());
    CaptureSink sink{};
    protocol::HttpFlvClientSource client{"http://" + peer.m_address + "/live"};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(peer.receive("GET"));
    const Bytes first{makeFlv()};
    // A truncated fixed-length body must reconnect.
    ASSERT_TRUE(peer.sendText("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(first.size() + 1U)
                              + "\r\n\r\n" + std::string(first.begin(), first.end())));
    peer.finish();
    ASSERT_TRUE(peer.receive("GET"));
    const Bytes second{makeFlv(false)};
    ASSERT_TRUE(peer.sendText("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + std::string(second.begin(), second.end())));
    peer.finish();
    awaitDisconnect(client);
    ASSERT_TRUE(sink.m_ended);
    ASSERT_GE(sink.m_infos.size(), 2U);
    EXPECT_TRUE(sink.m_infos[sink.m_infos.size() - 2U].hasAudio());
    EXPECT_FALSE(sink.m_infos.back().hasAudio());
    EXPECT_TRUE(sink.m_infos.back().hasVideo());
    EXPECT_GT(sink.m_epochs.back(), sink.m_epochs[sink.m_epochs.size() - 2U]);
    EXPECT_EQ(client.stats().reconnectCount, 1U);
}

TEST(ProtocolParsersTest, RtspRejectsForeignOriginsUnsafeFieldsAndInvalidNegotiation)
{
    enum class Fault { Base, Host, Port, Scheme, Whitespace, Control, Sequence, Udp, Missing, Collision };
    for (Fault fault : {Fault::Base, Fault::Host, Fault::Port, Fault::Scheme, Fault::Whitespace, Fault::Control,
                        Fault::Sequence, Fault::Udp, Fault::Missing, Fault::Collision})
    {
        SCOPED_TRACE(static_cast<int>(fault));
        TestPeer peer{};
        ASSERT_TRUE(peer.listenLocal());
        CaptureSink sink{};
        protocol::ReconnectPolicy policy{};
        policy.enabled = false;
        protocol::RtspClientSource client{"rtsp://user:pass@" + peer.m_address + "/camera", {}, policy};
        ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
        ASSERT_TRUE(peer.receive("OPTIONS"));
        ASSERT_TRUE(peer.reply(fault == Fault::Sequence ? 2U : 1U));
        if (fault != Fault::Sequence)
        {
            ASSERT_TRUE(peer.receive("DESCRIBE"));
            std::string control{"track"};
            std::string headers{};
            if (fault == Fault::Base)
                headers = "Content-Base: rtsp://other.invalid/camera\r\n";
            if (fault == Fault::Host)
                control = "//other.invalid/track";
            if (fault == Fault::Port)
                control = "rtsp://127.0.0.1:554/track";
            if (fault == Fault::Scheme)
                control = "http://" + peer.m_address + "/track";
            if (fault == Fault::Whitespace)
                control = "track id";
            if (fault == Fault::Control)
                control = "track\rInjected";
            std::string body{std::string{kVideoSdp} + control + "\r\n"};
            if (fault == Fault::Collision)
                body += "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/48000/2\r\na=control:sound\r\n";
            ASSERT_TRUE(peer.reply(2, headers, body));
            if (fault == Fault::Udp || fault == Fault::Missing || fault == Fault::Collision)
            {
                ASSERT_TRUE(peer.receive("SETUP"));
                if (fault == Fault::Collision)
                {
                    ASSERT_TRUE(peer.reply(3, kTcpSetup));
                    ASSERT_TRUE(peer.receive("SETUP"));
                    ASSERT_TRUE(peer.reply(4, "Transport: RTP/AVP/TCP;interleaved=1-2\r\n"));
                }
                else
                    ASSERT_TRUE(peer.reply(3, fault == Fault::Udp ? "Transport: RTP/AVP;interleaved=0-1\r\n"
                                                                  : "Transport: RTP/AVP/TCP;unicast\r\n"));
            }
        }
        awaitDisconnect(client);
        EXPECT_EQ(sink.m_error.code, base::ErrorCode::InvalidArgument);
    }
}

TEST(ProtocolParsersTest, RtspKeepAlivePrecedesReadTimeout)
{
    TestPeer peer{};
    ASSERT_TRUE(peer.listenLocal());
    CaptureSink sink{};
    protocol::ReconnectPolicy policy{};
    policy.enabled = false;
    policy.readTimeoutMs = kIdleTimeoutMs;
    protocol::RtspClientSource client{"rtsp://" + peer.m_address + "/camera", {}, policy};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(peer.receive("OPTIONS"));
    ASSERT_TRUE(peer.reply(1));
    ASSERT_TRUE(peer.receive("DESCRIBE"));
    ASSERT_TRUE(peer.reply(2, "Content-Base: RTSP://" + peer.m_address + "/camera/\r\n", std::string{kVideoSdp} + "track\r\n"));
    ASSERT_TRUE(peer.receive("SETUP"));
    ASSERT_TRUE(peer.reply(3, std::string{kTcpSetup} + "Session: demo;timeout=60\r\n"));
    ASSERT_TRUE(peer.receive("PLAY"));
    ASSERT_TRUE(peer.reply(4));
    EXPECT_TRUE(peer.receive("OPTIONS"));
    client.detachSink();
}

TEST(ProtocolParsersTest, RtspSetupUsesSessionControlAndOriginalQueryWithoutContentBase)
{
    RtspLoopbackServer server{stage_c::flv(), RtspLoopbackServer::Parameters::SessionControl};
    ASSERT_TRUE(server.start());
    const std::string base{"rtsp://127.0.0.1:" + std::to_string(server.port()) + "/live/ch1"};
    const std::string query{"?token=a%2Fb&mode=full"};
    CaptureSink sink{};
    protocol::RtspClientSource client{base + query};
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (server.setupUri().empty() && stage_c::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    EXPECT_EQ(server.setupUri(), base + "/group/main/trackID=0" + query);
    client.detachSink();
}
#endif

TEST(ProtocolParsersTest, RejectsInvalidAudioChannelsAndRtpBufferOverrun)
{
    protocol::RtspSdpInfo info{};
    const std::string audio{"m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/48000/"};
    for (const char* count : {"0", "9", "1000000"})
        EXPECT_FALSE(protocol::parseRtspSdp(audio + count + "\r\n", info).ok());
    protocol::FlvStreamParser flv{{}};
    const Bytes invalidAac{0xaf, 0, 0x11, 0x80};
    EXPECT_FALSE(flv.feedTagPayload(8, 0, invalidAac.data(), invalidAac.size()).ok());
    protocol::RtspTrackInfo track{};
    track.codec = "h264";
    track.clockRate = 90000;
    track.payloadType = 96;
    constexpr std::size_t kTinyNalLimit{5U};
    protocol::RtpDepacketizer parser{track, {}, kTinyNalLimit};
    const Bytes single{makeRtp(1, 0, track.payloadType, {0x65, 0x88})};
    const Bytes aggregate{makeRtp(2, 0, track.payloadType, {0x78, 0, 1, 0x65, 0, 1, 0x41})};
    EXPECT_EQ(parser.feed(single.data(), single.size()).code, base::ErrorCode::ResourceExhausted);
    EXPECT_EQ(parser.feed(aggregate.data(), aggregate.size()).code, base::ErrorCode::ResourceExhausted);
    track.codec = "unknown";
    protocol::RtpDepacketizer unsupported{track, {}};
    EXPECT_EQ(unsupported.feed(single.data(), single.size()).code, base::ErrorCode::NotSupported);
}

TEST(ProtocolParsersTest, RejectsInvalidRtmpChunkSizeBeforeDispatch)
{
    constexpr uint32_t kControlChannel{2};
    constexpr uint8_t kSetChunkSize{1};
    constexpr uint32_t kMinChunkSize{1};
    constexpr uint32_t kReservedBit{0x80000000U};
    constexpr uint32_t kInvalidSizes[]{0, protocol::kMaxRtmpChunkSize + 1, kReservedBit, kReservedBit | kMinChunkSize};
    std::size_t delivered{};
    protocol::RtmpChunkAssembler assembler{[&](protocol::RtmpMessage) { ++delivered; }};
    for (const uint32_t size : kInvalidSizes)
    {
        EXPECT_EQ(assembler.setInChunkSize(size).code, base::ErrorCode::InvalidArgument);
        protocol::RtmpMessage control{kControlChannel, 0, kSetChunkSize, 0, {}};
        append32(control.payload, size);
        Bytes wire{};
        ASSERT_TRUE(protocol::encodeChunkedMessage(control, protocol::kDefaultRtmpChunkSize, wire).ok());
        EXPECT_EQ(assembler.feed(wire.data(), wire.size()).code, base::ErrorCode::InvalidArgument);
    }
    EXPECT_EQ(delivered, 0U);
    EXPECT_TRUE(assembler.setInChunkSize(kMinChunkSize).ok());
    EXPECT_TRUE(assembler.setInChunkSize(protocol::kMaxRtmpChunkSize).ok());
}

TEST(ProtocolParsersTest, ValidRtmpChunkSizeTakesEffectWithinTheSameFeed)
{
    constexpr uint32_t kControlChannel{2};
    constexpr uint32_t kVideoChannel{6};
    constexpr uint8_t kSetChunkSize{1};
    constexpr uint8_t kVideoMessage{9};
    constexpr uint32_t kNewSize{2};
    protocol::RtmpMessage control{kControlChannel, 0, kSetChunkSize, 0, {}};
    append32(control.payload, kNewSize);
    const protocol::RtmpMessage video{kVideoChannel, 0, kVideoMessage, 0, {'a', 'b', 'c'}};
    Bytes wire{}, chunks{};
    ASSERT_TRUE(protocol::encodeChunkedMessage(control, protocol::kDefaultRtmpChunkSize, wire).ok());
    ASSERT_TRUE(protocol::encodeChunkedMessage(video, kNewSize, chunks).ok());
    wire.insert(wire.end(), chunks.begin(), chunks.end());
    Bytes received{};
    protocol::RtmpChunkAssembler assembler{[&](protocol::RtmpMessage message) {
        if (message.messageTypeId == kVideoMessage)
            received = std::move(message.payload);
    }};
    ASSERT_TRUE(assembler.feed(wire.data(), wire.size()).ok());
    EXPECT_EQ(received, video.payload);
}

TEST(ProtocolParsersTest, FlvParserFragmentedByteByByteWithNegativeCtsSignExtensionAndAac)
{
    std::vector<engine::MediaPacket> packets{};
    std::vector<std::pair<engine::MediaInfo, uint64_t>> configs{};
    protocol::FlvStreamParser parser{{
        [&configs](const engine::MediaInfo& info, uint64_t epoch) { configs.emplace_back(info, epoch); },
        [&packets](engine::MediaPacket packet) { packets.push_back(std::move(packet)); }}};
    const Bytes data{makeFlv()};
    for (const uint8_t byte : data)
        ASSERT_TRUE(parser.feed(&byte, 1).ok());
    ASSERT_GE(configs.size(), 2U);
    EXPECT_EQ(configs.front().first.video.codec, "h264");
    EXPECT_EQ(configs.back().first.audio.codec, "aac");
    EXPECT_EQ(configs.back().first.audio.sampleRate, 48000);
    EXPECT_EQ(configs.back().first.audio.channels, 2);
    ASSERT_GE(packets.size(), 3U);
    EXPECT_TRUE(packets[0].isKeyFrame);
    EXPECT_NE(packets[0].owner, nullptr);
    EXPECT_NEAR(packets[1].ptsSec - packets[1].dtsSec, -0.033, 1e-9);
    EXPECT_LT(packets[1].ptsSec, packets[1].dtsSec);
    EXPECT_EQ(packets[2].mediaType, engine::MediaType::Audio);
    parser.reset();
    const Bytes corrupt{'X', 'L', 'V', 1, 5};
    EXPECT_FALSE(parser.feed(corrupt.data(), corrupt.size()).ok());
}

TEST(ProtocolParsersTest, Amf0AndRtmpChunkAssemblerRoundTripFragmentedAndMalformed)
{
    const protocol::Amf0Value command{protocol::Amf0Value::makeObject({
        {"name", protocol::Amf0Value::makeString("connect")},
        {"tx", protocol::Amf0Value::makeNumber(1.0)},
        {"props", protocol::Amf0Value::makeObject({
                     {"app", protocol::Amf0Value::makeString("live")},
                     {"fpad", protocol::Amf0Value::makeBoolean(false)}})}})};
    Bytes encoded{};
    ASSERT_TRUE(protocol::Amf0Codec::encode({command}, encoded).ok());
    std::vector<protocol::Amf0Value> decoded{};
    ASSERT_TRUE(protocol::Amf0Codec::decode(encoded.data(), encoded.size(), decoded).ok());
    ASSERT_EQ(decoded.size(), 1U);
    ASSERT_NE(decoded[0].find("props"), nullptr);
    EXPECT_EQ(decoded[0].find("props")->find("app")->string, "live");
    EXPECT_FALSE(protocol::Amf0Codec::decode(encoded.data(), encoded.size() - 1, decoded).ok());

    protocol::RtmpMessage message{};
    message.csid = 3;
    message.timestamp = 0xFFFFFFU + 12U;
    message.messageTypeId = 9;
    message.messageStreamId = 7;
    message.payload.resize(512);
    for (std::size_t index{}; index < message.payload.size(); ++index)
        message.payload[index] = static_cast<uint8_t>(index);
    Bytes chunks{};
    ASSERT_TRUE(protocol::encodeChunkedMessage(message, 128, chunks).ok());
    std::vector<protocol::RtmpMessage> output{};
    protocol::RtmpChunkAssembler assembler{
        [&output](protocol::RtmpMessage result) { output.push_back(std::move(result)); }};
    assembler.setInChunkSize(128);
    for (const uint8_t byte : chunks)
        ASSERT_TRUE(assembler.feed(&byte, 1).ok());
    ASSERT_EQ(output.size(), 1U);
    EXPECT_EQ(output[0].timestamp, message.timestamp);
    EXPECT_EQ(output[0].payload, message.payload);
}

TEST(ProtocolParsersTest, RtmpChunkAssemblerHandlesFmt0AbsoluteThenFmt3AndExtendedTimestamps)
{
    constexpr uint8_t kCsid{4};
    constexpr uint8_t kFmt0{kCsid};
    constexpr uint8_t kFmt1{0x40U | kCsid};
    constexpr uint8_t kFmt3{0xc0U | kCsid};
    constexpr uint8_t kVideoMessage{9};
    constexpr uint8_t kMessageStreamId{1};
    constexpr uint32_t kPayloadBytes{1};
    constexpr uint32_t kExtendedMarker{0x00ffffffU};
    constexpr uint32_t kNoTimestampField{};
    constexpr uint32_t kAbsoluteMs{3'600'000};
    constexpr uint32_t kDeltaMs{40};
    constexpr uint32_t kExtendedAbsoluteMs{0x01000000U};
    constexpr uint32_t kNextAbsoluteMs{0x01000040U};
    constexpr uint32_t kExtendedDeltaMs{0x01000010U};
    constexpr uint32_t kNextDeltaMs{0x01000020U};

    struct MessageCase
    {
        uint8_t header;
        uint32_t wireTime;
        uint8_t payload;
        uint32_t expectedTimestamp;
    };
    constexpr MessageCase kMessages[]{
        {kFmt0, kAbsoluteMs, 'A', kAbsoluteMs},
        {kFmt3, kNoTimestampField, 'B', kAbsoluteMs},
        {kFmt1, kDeltaMs, 'C', kAbsoluteMs + kDeltaMs},
        {kFmt3, kNoTimestampField, 'D', kAbsoluteMs + kDeltaMs + kDeltaMs},
        {kFmt0, kExtendedAbsoluteMs, 'E', kExtendedAbsoluteMs},
        {kFmt3, kNextAbsoluteMs, 'F', kNextAbsoluteMs},
        {kFmt1, kExtendedDeltaMs, 'G', kNextAbsoluteMs + kExtendedDeltaMs},
        {kFmt3, kNextDeltaMs, 'H', kNextAbsoluteMs + kExtendedDeltaMs + kNextDeltaMs}};

    // Each one-byte payload completes its message before the next basic header.
    Bytes wire{};
    for (const MessageCase& message : kMessages)
    {
        wire.push_back(message.header);
        if (message.header != kFmt3)
        {
            append24(wire, std::min(message.wireTime, kExtendedMarker));
            append24(wire, kPayloadBytes);
            wire.push_back(kVideoMessage);
            if (message.header == kFmt0)
                wire.insert(wire.end(), {kMessageStreamId, 0, 0, 0}); // Little-endian stream ID.
        }
        if (message.wireTime >= kExtendedMarker)
            append32(wire, message.wireTime);
        wire.push_back(message.payload);
    }

    std::vector<protocol::RtmpMessage> output{};
    protocol::RtmpChunkAssembler assembler{
        [&output](protocol::RtmpMessage message) { output.push_back(std::move(message)); }};
    ASSERT_TRUE(assembler.feed(wire.data(), wire.size()).ok());
    ASSERT_EQ(output.size(), std::size(kMessages));
    for (std::size_t index{}; index < output.size(); ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(output[index].csid, kCsid);
        EXPECT_EQ(output[index].messageStreamId, kMessageStreamId);
        EXPECT_EQ(output[index].messageTypeId, kVideoMessage);
        EXPECT_EQ(output[index].payload, Bytes{kMessages[index].payload});
        EXPECT_EQ(output[index].timestamp, kMessages[index].expectedTimestamp);
    }
}

TEST(ProtocolParsersTest, RtpDepacketizerHandlesH264SingleStapAFuADropRecoveryAacAndWrap)
{
    protocol::RtspTrackInfo videoTrack{};
    videoTrack.mediaType = engine::MediaType::Video;
    videoTrack.payloadType = 96;
    videoTrack.codec = "h264";
    videoTrack.clockRate = 90000;
    std::vector<engine::MediaPacket> videoPackets{};
    protocol::RtpDepacketizer video{
        videoTrack,
        {{}, [&videoPackets](engine::MediaPacket packet) { videoPackets.push_back(std::move(packet)); }}};
    ASSERT_TRUE(video.feed(makeRtp(1, 0xFFFFFF00U, 96, {0x65, 0x88, 0x99}).data(), 15).ok());
    const Bytes stap{24, 0, 2, 0x41, 0x01, 0, 2, 0x61, 0x02};
    const Bytes stapPacket{makeRtp(2, 1000, 96, stap)};
    ASSERT_TRUE(video.feed(stapPacket.data(), stapPacket.size()).ok());
    const Bytes start{0x7c, 0x85, 0x11, 0x22};
    const Bytes middle{0x7c, 0x05, 0x33, 0x44};
    const Bytes end{0x7c, 0x45, 0x55, 0x66};
    const Bytes startPacket{makeRtp(3, 2000, 96, start, false)};
    const Bytes middlePacket{makeRtp(4, 2000, 96, middle, false)};
    const Bytes endPacket{makeRtp(5, 2000, 96, end)};
    ASSERT_TRUE(video.feed(startPacket.data(), startPacket.size()).ok());
    ASSERT_TRUE(video.feed(middlePacket.data(), middlePacket.size()).ok());
    ASSERT_TRUE(video.feed(endPacket.data(), endPacket.size()).ok());
    const Bytes droppedStart{makeRtp(10, 3000, 96, start, false)};
    const Bytes droppedEnd{makeRtp(12, 3000, 96, end)};
    ASSERT_TRUE(video.feed(droppedStart.data(), droppedStart.size()).ok());
    ASSERT_TRUE(video.feed(droppedEnd.data(), droppedEnd.size()).ok());
    const Bytes nonReferencePacket{makeRtp(13, 4000, 96, {0x01, 0x02})};
    ASSERT_TRUE(video.feed(nonReferencePacket.data(), nonReferencePacket.size()).ok());
    ASSERT_GE(videoPackets.size(), 4U);
    EXPECT_TRUE(videoPackets.front().isKeyFrame);
    EXPECT_FALSE(videoPackets.back().isKeyFrame);
    EXPECT_TRUE(videoPackets.back().isDiscardable);
    EXPECT_GT(videoPackets.back().ptsSec, videoPackets.front().ptsSec);

    protocol::RtspTrackInfo audioTrack{};
    audioTrack.mediaType = engine::MediaType::Audio;
    audioTrack.payloadType = 97;
    audioTrack.codec = "aac";
    audioTrack.clockRate = 48000;
    audioTrack.channels = 2;
    audioTrack.sizeLength = 13;
    audioTrack.indexLength = 3;
    std::vector<engine::MediaPacket> audioPackets{};
    protocol::RtpDepacketizer audio{
        audioTrack,
        {{}, [&audioPackets](engine::MediaPacket packet) { audioPackets.push_back(std::move(packet)); }}};
    const Bytes au{0, 16, 0, 16, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const Bytes auPacket{makeRtp(1, 100, 97, au)};
    ASSERT_TRUE(audio.feed(auPacket.data(), auPacket.size()).ok());
    ASSERT_EQ(audioPackets.size(), 1U);
    EXPECT_EQ(audioPackets.front().mediaType, engine::MediaType::Audio);
}

namespace
{
constexpr unsigned kVideoPid{0x101};
constexpr unsigned kAudioPid{0x102};
constexpr unsigned kProgramPid{0x100};
constexpr uint8_t kLastCounter{15};
constexpr uint8_t kFirstCounter{};
constexpr uint8_t kAfterGap{3};
constexpr uint8_t kAfterRecovery{4};
const Bytes kVideoStart{0, 0, 1, 0xe0, 0, 8, 0x80, 0, 0, 0, 0, 1};
const Bytes kVideoTail{0x65, 0x88};
const Bytes kAudioPes{0, 0, 1, 0xc0, 0, 11, 0x80, 0, 0, 0xff, 0xf1, 0x4c, 0x80, 1, 0x1f, 0xfc, 0x42};

struct TsSequence
{
    void send(unsigned pid, uint8_t counter, bool start, const Bytes& payload, bool discontinuity = false)
    {
        constexpr std::size_t kHeaderAndLength{5};
        constexpr uint8_t kPusi{0x40};
        constexpr uint8_t kAdaptationOnly{0x20};
        constexpr uint8_t kAdaptationAndPayload{0x30};
        constexpr uint8_t kDiscontinuityFlag{0x80};
        std::array<uint8_t, protocol::kTsPacketSize> packet{};
        ASSERT_LT(payload.size(), packet.size() - kHeaderAndLength);
        packet[0] = 0x47;
        packet[1] = static_cast<uint8_t>((pid >> 8) | (start ? kPusi : 0));
        packet[2] = static_cast<uint8_t>(pid);
        packet[3] = (payload.empty() ? kAdaptationOnly : kAdaptationAndPayload) | counter;
        packet[4] = static_cast<uint8_t>(packet.size() - kHeaderAndLength - payload.size());
        packet[5] = discontinuity ? kDiscontinuityFlag : 0;
        std::copy(payload.begin(), payload.end(), packet.end() - payload.size());
        ASSERT_TRUE(m_parser.feed(packet.data(), packet.size()).ok());
    }

    void tables()
    {
        // Pointer field, PAT/PMT for program 1, H.264 and AAC, then CRC padding.
        send(0, kFirstCounter, true, {0, 0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0});
        send(kProgramPid, kFirstCounter, true, {0, 2, 0xb0, 23, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0,
            0x1b, 0xe1, 1, 0xf0, 0, 0x0f, 0xe1, 2, 0xf0, 0, 0, 0, 0, 0});
        ASSERT_TRUE(m_parser.mediaInfo().hasVideo());
        ASSERT_TRUE(m_parser.mediaInfo().hasAudio());
    }

    std::vector<engine::MediaPacket> m_packets{};
    protocol::MpegTsDemuxer m_parser{{{}, [this](engine::MediaPacket packet) {
        m_packets.push_back(std::move(packet));
    }}};
};
} // namespace

TEST(ProtocolParsersTest, TsDuplicatesWrapAndAdaptationOnlyPreservePes)
{
    TsSequence ts{};
    ASSERT_NO_FATAL_FAILURE(ts.tables());
    ts.send(kVideoPid, kLastCounter, true, kVideoStart);
    ts.send(kVideoPid, kLastCounter, true, kVideoStart);
    ts.send(kVideoPid, kLastCounter, false, {});
    ts.send(kVideoPid, kFirstCounter, false, kVideoTail);
    ts.send(kVideoPid, kFirstCounter, false, kVideoTail);
    ts.send(kAudioPid, kFirstCounter, true, kAudioPes);
    ts.send(kAudioPid, kFirstCounter, true, kAudioPes);
    ASSERT_TRUE(ts.m_parser.flush().ok());
    ASSERT_EQ(ts.m_packets.size(), 2U);
    EXPECT_TRUE(ts.m_packets.front().isKeyFrame);
    EXPECT_EQ(ts.m_packets.back().mediaType, engine::MediaType::Audio);
}

TEST(ProtocolParsersTest, TsGapAndAdaptationDiscontinuityDiscardOnlyDamagedPidUntilPusi)
{
    for (const bool explicitBreak : {false, true})
    {
        TsSequence ts{};
        ASSERT_NO_FATAL_FAILURE(ts.tables());
        ts.send(kVideoPid, kLastCounter, true, kVideoStart);
        if (explicitBreak)
            ts.send(kVideoPid, kLastCounter, false, {}, true);
        ts.send(kAudioPid, kFirstCounter, true, kAudioPes);
        ts.send(kVideoPid, explicitBreak ? kFirstCounter : kAfterGap, false, kVideoTail);
        ASSERT_EQ(ts.m_packets.size(), 1U);
        EXPECT_EQ(ts.m_packets.front().mediaType, engine::MediaType::Audio);
        ts.send(kVideoPid, kAfterRecovery, true, kVideoStart);
        ts.send(kVideoPid, kAfterRecovery + 1U, false, kVideoTail);
        ASSERT_TRUE(ts.m_parser.flush().ok());
        ASSERT_EQ(ts.m_packets.size(), 2U);
        EXPECT_EQ(ts.m_packets.back().mediaType, engine::MediaType::Video);
        EXPECT_TRUE(ts.m_packets.back().isKeyFrame);
    }
}

TEST(ProtocolParsersTest, MpegTsDemuxerResyncsAndDemuxesRealFfmpegH264AacTs)
{
    const Bytes& media{stage_c::transportStream()};
    ASSERT_FALSE(media.empty());
    ASSERT_GT(media.size(), protocol::kTsPacketSize);
    Bytes inputWithGarbage(17, 0x7f);
    inputWithGarbage.insert(inputWithGarbage.end(), media.begin(), media.end());
    std::vector<engine::MediaPacket> packets{};
    std::vector<std::pair<engine::MediaInfo, uint64_t>> configs{};
    protocol::MpegTsDemuxer demuxer{{
        [&configs](const engine::MediaInfo& info, uint64_t epoch) { configs.emplace_back(info, epoch); },
        [&packets](engine::MediaPacket packet) { packets.push_back(std::move(packet)); }}};
    for (std::size_t offset{}; offset < inputWithGarbage.size(); offset += 37U)
    {
        const std::size_t count{std::min<std::size_t>(37U, inputWithGarbage.size() - offset)};
        ASSERT_TRUE(demuxer.feed(inputWithGarbage.data() + offset, count).ok());
    }
    ASSERT_TRUE(demuxer.flush().ok());
    const engine::MediaInfo info{demuxer.mediaInfo()};
    EXPECT_TRUE(info.hasVideo());
    EXPECT_TRUE(info.hasAudio());
    EXPECT_EQ(info.video.codec, "h264");
    EXPECT_EQ(info.audio.codec, "aac");
    ASSERT_FALSE(packets.empty());
    double lastDtsVideo{-1.0};
    double lastDtsAudio{-1.0};
    for (const engine::MediaPacket& packet : packets)
    {
        EXPECT_TRUE(packet.owner != nullptr);
        if (engine::isValidPts(packet.dtsSec))
        {
            double& lastDts{packet.mediaType == engine::MediaType::Video ? lastDtsVideo : lastDtsAudio};
            EXPECT_GE(packet.dtsSec + 0.001, lastDts);
            lastDts = std::max(lastDts, packet.dtsSec);
        }
    }
}

TEST(ProtocolParsersTest, SpsParserPopulatesRealDimensionsInFlvRtspAndMpegTs)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const Bytes& avcc{clip.info.video.extradata};
    constexpr std::size_t kFirstSpsOffset{8};
    constexpr std::size_t kLengthBytes{sizeof(uint16_t)};
    ASSERT_GE(avcc.size(), kFirstSpsOffset);
    const auto lengthAt{[&avcc](std::size_t pos) -> std::size_t {
        return (avcc[pos] << 8) | avcc[pos + 1];
    }};
    const std::size_t spsEnd{kFirstSpsOffset + lengthAt(kFirstSpsOffset - kLengthBytes)};
    const std::size_t ppsOffset{spsEnd + 1 + kLengthBytes};
    ASSERT_LE(ppsOffset, avcc.size());
    ASSERT_EQ(avcc[spsEnd], 1U);
    const std::size_t ppsEnd{ppsOffset + lengthAt(ppsOffset - kLengthBytes)};
    ASSERT_LE(ppsEnd, avcc.size());
    const std::string sps{base64Encode({avcc.begin() + kFirstSpsOffset, avcc.begin() + spsEnd})};
    const std::string pps{base64Encode({avcc.begin() + ppsOffset, avcc.begin() + ppsEnd})};
    const std::string description{
        "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=" + sps + "," + pps + "\r\n"};
    protocol::RtspSdpInfo sdp{};
    ASSERT_TRUE(protocol::RtspSdpParser::parse(description, sdp).ok());
    EXPECT_EQ(sdp.mediaInfo.video.width, stage_c::kWidth);
    EXPECT_EQ(sdp.mediaInfo.video.height, stage_c::kHeight);

    const Bytes& tsBytes{stage_c::transportStream()};
    ASSERT_FALSE(tsBytes.empty());
    protocol::MpegTsDemuxer ts{};
    ASSERT_TRUE(ts.feed(tsBytes.data(), tsBytes.size()).ok());
    ASSERT_TRUE(ts.flush().ok());
    EXPECT_EQ(ts.mediaInfo().video.width, stage_c::kWidth);
    EXPECT_EQ(ts.mediaInfo().video.height, stage_c::kHeight);
}

TEST(ProtocolParsersTest, H264SpsPreservesValidDimensionsWhenOptionalVuiIsTruncated)
{
    constexpr uint8_t kVideoTag{9};
    constexpr uint32_t kConfigTimestampMs{};
    constexpr int kWidth{320};
    constexpr int kHeight{180};
    constexpr double kFullFps{25.0};
    constexpr double kUnknownFps{0.0};
    // Baseline SPS, 20x12 macroblocks cropped by 12 lines. Both VUI and timing
    // flags are set, with num_units_in_tick = 1 and time_scale = 50.
    constexpr uint8_t kSps[]{
        0x67, 0x42, 0xc0, 0x1e, 0xda, 0x05, 0x06, 0x7e, 0x78, 0x40,
        0x00, 0x00, 0x03, 0x00, 0x40, 0x00, 0x00, 0x0c, 0xa1};
    constexpr std::size_t kTruncatedSpsBytes{15}; // Only six bits of time_scale remain.

    const auto checkConfig{[&](std::size_t spsBytes, double expectedFps) {
        SCOPED_TRACE(spsBytes);
        Bytes payload{
            0x17, 0, 0, 0, 0,                     // FLV AVC sequence header
            1, 0x42, 0xc0, 0x1e, 0xff, 0xe1,      // avcC with one SPS
            0, static_cast<uint8_t>(spsBytes)};
        payload.insert(payload.end(), kSps, kSps + spsBytes);
        payload.insert(payload.end(), {1, 0, 4, 0x68, 0xce, 0x3c, 0x80}); // One PPS.

        protocol::FlvStreamParser parser{};
        ASSERT_TRUE(parser.feedTagPayload(kVideoTag, kConfigTimestampMs, payload.data(), payload.size()).ok());
        const engine::VideoStreamInfo video{parser.mediaInfo().video};
        EXPECT_EQ(video.width, kWidth);
        EXPECT_EQ(video.height, kHeight);
        EXPECT_DOUBLE_EQ(video.fps, expectedFps);
    }};
    checkConfig(std::size(kSps), kFullFps);
    checkConfig(kTruncatedSpsBytes, kUnknownFps);
}

TEST(ProtocolParsersTest, FlvParserDeduplicatesRepeatedIdenticalSequenceHeaders)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    std::vector<uint64_t> epochs{};
    protocol::FlvStreamParser parser{{
        [&epochs](const engine::MediaInfo&, uint64_t epoch) { epochs.push_back(epoch); }, {}}};
    constexpr uint8_t kVideoTag{9};
    constexpr uint8_t kAudioTag{8};
    constexpr uint32_t kRepeatMs{20};
    Bytes video{0x17, 0, 0, 0, 0};
    Bytes audio{0xaf, 0};
    video.insert(video.end(), clip.info.video.extradata.begin(), clip.info.video.extradata.end());
    audio.insert(audio.end(), clip.info.audio.extradata.begin(), clip.info.audio.extradata.end());
    ASSERT_TRUE(parser.feedTagPayload(kVideoTag, 0, video.data(), video.size()).ok());
    ASSERT_TRUE(parser.feedTagPayload(kAudioTag, 0, audio.data(), audio.size()).ok());
    ASSERT_EQ(epochs, (std::vector<uint64_t>{1, 2}));
    const uint64_t original{parser.configEpoch()};
    ASSERT_EQ(original, epochs.back());
    ASSERT_TRUE(parser.feedTagPayload(kVideoTag, kRepeatMs, video.data(), video.size()).ok());
    EXPECT_EQ(parser.configEpoch(), original);
    ASSERT_TRUE(parser.feedTagPayload(kAudioTag, kRepeatMs, audio.data(), audio.size()).ok());
    EXPECT_EQ(parser.configEpoch(), original);
    EXPECT_EQ(epochs, (std::vector<uint64_t>{1, 2}));
}

TEST(ProtocolParsersTest, Amf0DecoderHandlesStrictArrayUndefinedDateAndTypedObject)
{
    const Bytes metadata{
        0x08, 0, 0, 0, 1, 0, 9, 'k', 'e', 'y', 'f', 'r', 'a', 'm', 'e', 's',
        0x0a, 0, 0, 0, 2, // Strict array containing undefined and a date
        0x06, 0x0b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 9};
    const Bytes typed{0x10, 0, 3, 'f', 'o', 'o', 0, 3, 'v', 'a', 'l', 2, 0, 1, 'x', 0, 0, 9};
    const Bytes reference{0x07, 0, 0};
    Bytes bytes{metadata};
    bytes.insert(bytes.end(), typed.begin(), typed.end());
    bytes.insert(bytes.end(), reference.begin(), reference.end());
    std::vector<protocol::Amf0Value> decoded{};
    const base::Status status{protocol::Amf0Codec::decode(bytes.data(), bytes.size(), decoded)};
    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_EQ(decoded.size(), 3U);
    const protocol::Amf0Value* frames{decoded.front().find("keyframes")};
    ASSERT_NE(frames, nullptr);
    EXPECT_EQ(frames->object.size(), 2U);
    ASSERT_NE(decoded[1].find("val"), nullptr);
    EXPECT_EQ(decoded[1].find("val")->string, "x");
    EXPECT_FALSE(protocol::Amf0Codec::decode(bytes.data(), bytes.size() - 1, decoded).ok());
    for (const Bytes& value : {metadata, typed, reference})
        for (std::size_t length{1}; length < value.size(); ++length)
            EXPECT_FALSE(protocol::Amf0Codec::decode(value.data(), length, decoded).ok())
                << "marker=" << int{value.front()} << " length=" << length;
}

TEST(ProtocolParsersTest, DefaultClientsShareSingleDefaultIoContextPool)
{
    const std::shared_ptr<protocol::IoContextPool> first{protocol::IoContextPool::sharedDefault()};
    const std::shared_ptr<protocol::IoContextPool> second{protocol::IoContextPool::sharedDefault()};
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first, second);
    ASSERT_TRUE(first->start().ok());
    const long owners{first.use_count()};
    constexpr std::size_t kClientsPerProtocol{4};
    constexpr long kProtocols{3};
    {
        std::array<protocol::HttpFlvClientSource, kClientsPerProtocol> http;
        std::array<protocol::RtmpClientSource, kClientsPerProtocol> rtmp;
        std::array<protocol::RtspClientSource, kClientsPerProtocol> rtsp;
        // A private pool per client would leave the shared pool's owner count unchanged.
        EXPECT_EQ(first.use_count(), owners + kProtocols * kClientsPerProtocol);
        EXPECT_EQ(first->threadCount(), 2U);
    }
    EXPECT_EQ(first.use_count(), owners);
    first->stop();
}
} // namespace mymedia::tests
