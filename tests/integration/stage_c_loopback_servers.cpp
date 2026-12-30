#include "stage_c_loopback_servers.h"
#include "stage_c_media.h"
#include <mymedia/protocol/stream_parsers.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#include <tlhelp32.h>
#else
#include <cerrno>
#include <fstream>
#include <sys/select.h>
#include <sys/time.h>
#endif

namespace mymedia::tests
{
namespace
{
constexpr std::chrono::milliseconds kSendTimeout{200};
constexpr long kZeroTimeoutSec{0L};
constexpr std::size_t kMaxTransferBytes{std::numeric_limits<int>::max()};
constexpr int kHexRadix{16};
constexpr std::size_t kBitsPerHexDigit{4U};
constexpr std::size_t kChunkSizeDigits{std::numeric_limits<std::size_t>::digits / kBitsPerHexDigit};
#ifdef _WIN32
using SocketLength = int;
using TransferResult = int;
constexpr int kShutdownBoth{SD_BOTH};
constexpr int kSendFlags{0};
#else
using SocketLength = socklen_t;
using TransferResult = ssize_t;
constexpr int kShutdownBoth{SHUT_RDWR};
constexpr int kSendFlags{MSG_NOSIGNAL};
constexpr std::string_view kThreadsField{"Threads:"};
#endif

void closeSocket(SOCKET socket) noexcept
{
#ifdef _WIN32
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

bool retryRead() noexcept
{
#ifdef _WIN32
    const int code{::WSAGetLastError()};
    return code == WSAEINTR || code == WSAEWOULDBLOCK;
#else
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

bool setSendTimeout(SOCKET socket)
{
#ifdef _WIN32
    constexpr DWORD kTimeoutMs{static_cast<DWORD>(kSendTimeout.count())};
    return ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&kTimeoutMs), sizeof(kTimeoutMs)) == 0;
#else
    constexpr timeval kTimeout{kZeroTimeoutSec, std::chrono::duration_cast<std::chrono::microseconds>(kSendTimeout).count()};
    return ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &kTimeout, sizeof(kTimeout)) == 0;
#endif
}

bool sendAll(SOCKET socket, const uint8_t* data, std::size_t size)
{
    while (size)
    {
        const int bytes{static_cast<int>(std::min(size, kMaxTransferBytes))};
        const TransferResult count{::send(socket, reinterpret_cast<const char*>(data), bytes, kSendFlags)};
#ifndef _WIN32
        if (count < 0 && errno == EINTR)
            continue;
#endif
        if (count <= 0)
            return false;
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

bool sendText(SOCKET socket, std::string_view text)
{
    return sendAll(socket, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}
} // namespace

std::size_t processThreadCount() noexcept
{
#ifdef _WIN32
    const HANDLE snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)};
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    std::size_t count{};
    const DWORD processId{GetCurrentProcessId()};
    if (Thread32First(snapshot, &entry))
    {
        do
        {
            if (entry.th32OwnerProcessID == processId)
                ++count;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return count;
#else
    std::ifstream input{"/proc/self/status"};
    std::string field{};
    while (input >> field)
    {
        if (field == kThreadsField)
        {
            std::size_t count{};
            input >> count;
            return count;
        }
        input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return 0;
#endif
}

bool LoopbackServer::startServer(Handler handler)
{
    stopServer();
    struct Rollback
    {
        LoopbackServer& m_server;
        bool m_committed{};
        ~Rollback()
        {
            if (!m_committed)
                m_server.stopServer();
        }
    } rollback{*this};

#ifdef _WIN32
    constexpr WORD kWinsockVersion{MAKEWORD(2, 2)};
    WSADATA data{};
    if (WSAStartup(kWinsockVersion, &data) != 0)
        return false;
    m_wsaStarted = true;
#endif
    m_listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listener == kInvalidSocket)
        return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SocketLength length{sizeof(address)};
    if (::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), length) != 0
        || ::listen(m_listener, SOMAXCONN) != 0
        || ::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &length) != 0)
        return false;
    m_port = ntohs(address.sin_port);
    m_accepted = 0;
    m_running = true;
    try
    {
        m_acceptThread = std::thread{&LoopbackServer::acceptLoop, this, std::move(handler)};
    }
    catch (const std::system_error&)
    {
        return false;
    }
    rollback.m_committed = true;
    return true;
}

void LoopbackServer::acceptLoop(const Handler& handler)
{
    while (m_running)
    {
        const SOCKET client{::accept(m_listener, nullptr, nullptr)};
        if (client == kInvalidSocket)
        {
            if (retryRead())
                continue;
            break;
        }
        std::lock_guard lock{m_clientsMutex};
        if (!m_running || !setSendTimeout(client))
        {
            closeSocket(client);
            break;
        }
        try
        {
            // List nodes remain stable until stopServer has joined every worker.
            Connection& connection{m_clients.emplace_back()};
            connection.m_socket = client;
            connection.m_worker = std::thread{[this, &connection, client, handler] {
                handler(client);
                std::lock_guard clientLock{m_clientsMutex};
                ::shutdown(client, kShutdownBoth);
                closeSocket(client);
                connection.m_socket = kInvalidSocket;
            }};
            ++m_accepted;
        }
        catch (const std::exception&)
        {
            if (!m_clients.empty() && m_clients.back().m_socket == client)
                m_clients.pop_back();
            closeSocket(client);
            break;
        }
    }
}

void LoopbackServer::stopServer() noexcept
{
    m_running = false;
    if (m_listener != kInvalidSocket)
    {
        ::shutdown(m_listener, kShutdownBoth);
        closeSocket(m_listener);
    }
    {
        // Wake blocked reads/writes. Each worker owns the only close, so an
        // already recycled handle can never be closed from another thread.
        std::lock_guard lock{m_clientsMutex};
        for (const Connection& connection : m_clients)
            if (connection.m_socket != kInvalidSocket)
                ::shutdown(connection.m_socket, kShutdownBoth);
    }
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    m_listener = kInvalidSocket;
    for (Connection& connection : m_clients)
        if (connection.m_worker.joinable())
            connection.m_worker.join();
    m_clients.clear();
    m_port = 0;
#ifdef _WIN32
    if (m_wsaStarted)
    {
        WSACleanup();
        m_wsaStarted = false;
    }
#endif
}

bool HttpFlvLoopbackServer::start()
{
    return startServer([this](SOCKET client) { serve(client); });
}

void HttpFlvLoopbackServer::stop() noexcept { stopServer(); }

void HttpFlvLoopbackServer::serve(SOCKET client)
{
    constexpr std::chrono::milliseconds kStopPoll{10};
    constexpr std::size_t kSendBytes{1024};
    while (m_running && m_mediaHeld)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    if (!m_running)
        return;
    if (m_ending == Ending::Silent)
    {
        const auto deadline{std::chrono::steady_clock::now() + m_connectionLifetime};
        while (m_running && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(kStopPoll);
        return;
    }
    constexpr char kResponse[]{"HTTP/1.1 200 OK\r\nContent-Type: video/x-flv\r\nTransfer-Encoding: chunked\r\n\r\n"};
    std::array<char, kChunkSizeDigits> buffer{};
    const std::to_chars_result result{std::to_chars(buffer.data(), buffer.data() + buffer.size(), m_payload.size(), kHexRadix)};
    if (result.ec != std::errc{} || !sendText(client, kResponse)
        || !sendText(client, std::string{buffer.data(), result.ptr} + "\r\n"))
        return;
    std::size_t offset{};
    while (offset < m_payload.size() && m_running)
    {
        const std::size_t count{std::min(kSendBytes, m_payload.size() - offset)};
        if (!sendAll(client, m_payload.data() + offset, count))
            return;
        offset += count;
        constexpr std::chrono::milliseconds kLiveSendDelay{10};
        if (m_ending == Ending::Disconnect)
            std::this_thread::sleep_for(kLiveSendDelay);
    }
    if (!m_running || !sendText(client, m_ending == Ending::FinalChunk ? "\r\n0\r\n\r\n" : "\r\n"))
        return;
    const auto deadline{std::chrono::steady_clock::now() + m_connectionLifetime};
    while (m_running && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kStopPoll);
}

namespace
{
uint32_t read24(const uint8_t* data)
{
    return (static_cast<uint32_t>(data[0]) << 16) | (static_cast<uint32_t>(data[1]) << 8) | data[2];
}

struct FlvTag
{
    uint8_t type{};
    uint32_t timestamp{};
    std::vector<uint8_t> payload{};
};

std::vector<FlvTag> extractTags(const std::vector<uint8_t>& bytes)
{
    std::vector<FlvTag> tags{};
    if (bytes.size() < 13 || bytes[0] != 'F' || bytes[1] != 'L' || bytes[2] != 'V')
        return tags;
    std::size_t offset{13};
    while (offset + 15 <= bytes.size())
    {
        const uint8_t* header{bytes.data() + offset};
        const std::size_t size{read24(header + 1)};
        if (offset + 11 + size + 4 > bytes.size())
            break;
        FlvTag& tag{tags.emplace_back()};
        tag.type = header[0];
        tag.timestamp = read24(header + 4) | (static_cast<uint32_t>(header[7]) << 24);
        tag.payload.assign(header + 11, header + 11 + size);
        offset += 11 + size + 4;
    }
    return tags;
}

std::string base64(const std::vector<uint8_t>& bytes)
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

// Winsock shutdown alone may leave a blocking recv pending on a silent peer.
// There is a single reader per socket, so recv follows readiness without racing another reader.
int receiveWhileRunning(SOCKET socket, char* data, std::size_t size, const std::atomic<bool>& running)
{
    constexpr long kPollMicroseconds{20000};
    const int bytes{static_cast<int>(std::min(size, kMaxTransferBytes))};
#ifndef _WIN32
    if (socket < 0 || socket >= FD_SETSIZE)
        return 0;
#endif
    while (running)
    {
        fd_set readable{};
        FD_SET(socket, &readable);
        timeval timeout{kZeroTimeoutSec, kPollMicroseconds};
#ifdef _WIN32
        const int ready{::select(0, &readable, nullptr, nullptr, &timeout)};
#else
        const int ready{::select(socket + 1, &readable, nullptr, nullptr, &timeout)};
#endif
        if (ready < 0)
        {
            if (retryRead())
                continue;
            break;
        }
        if (!running)
            break;
        if (ready > 0)
        {
            const TransferResult received{::recv(socket, data, bytes, 0)};
            if (received < 0 && retryRead())
                continue;
            return static_cast<int>(received);
        }
    }
    return 0;
}

bool receiveAll(SOCKET socket, uint8_t* data, std::size_t size, const std::atomic<bool>& running)
{
    while (size)
    {
        const int count{receiveWhileRunning(socket, reinterpret_cast<char*>(data), size, running)};
        if (count <= 0)
            return false;
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

constexpr uint8_t kAvcVideoTag{9};
constexpr uint8_t kAvcMedia{1};
constexpr std::size_t kAvcHeaderBytes{5};
constexpr uint8_t kNalTypeMask{0x1f};
constexpr uint8_t kIdr{5};
constexpr uint8_t kSlice{1};
constexpr uint8_t kStapA{0x78};
constexpr uint8_t kRtpVersionTwo{0x80};
constexpr uint8_t kVideoMarker{0x80 | 96};
constexpr std::size_t kRtpHeaderSize{12};
constexpr uint32_t kSsrc{1};
constexpr uint32_t kTicksPerFrame{protocol::kVideoClockRate / stage_c::kFps};

void append16(stage_c::Bytes& bytes, std::size_t value)
{
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void append32(stage_c::Bytes& bytes, uint32_t value)
{
    append16(bytes, value >> 16);
    append16(bytes, value);
}

bool sendInterleaved(SOCKET client, uint16_t sequence, uint32_t timestamp, const stage_c::Bytes& payload)
{
    const std::size_t length{kRtpHeaderSize + payload.size()};
    if (length > std::numeric_limits<uint16_t>::max())
        return false;
    stage_c::Bytes bytes{'$', 0};
    append16(bytes, length);
    bytes.insert(bytes.end(), {kRtpVersionTwo, kVideoMarker});
    append16(bytes, sequence);
    append32(bytes, timestamp);
    append32(bytes, kSsrc);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return sendAll(client, bytes.data(), bytes.size());
}

// A video tag may contain an SEI before the first IDR. Walk every AVCC length.
bool sendGop(SOCKET client, const std::vector<FlvTag>& tags, const stage_c::Bytes& parameters,
             uint32_t firstFrame, const std::atomic<bool>& running)
{
    uint16_t sequence{};
    for (const FlvTag& tag : tags)
    {
        const stage_c::Bytes& bytes{tag.payload};
        if (tag.type != kAvcVideoTag || bytes.size() <= kAvcHeaderBytes || bytes[1] != kAvcMedia)
            continue;
        std::size_t offset{kAvcHeaderBytes};
        while (bytes.size() - offset >= sizeof(uint32_t))
        {
            const std::size_t length{(std::size_t{bytes[offset]} << 24) | read24(bytes.data() + offset + 1)};
            offset += sizeof(uint32_t);
            if (!length || length > bytes.size() - offset || !running)
                return false;
            const uint8_t type{static_cast<uint8_t>(bytes[offset] & kNalTypeMask)};
            const std::size_t begin{offset};
            offset += length;
            if (type != kSlice && type != kIdr)
                continue;
            stage_c::Bytes payload{};
            if (type == kIdr && !parameters.empty())
            {
                // STAP-A delivers a complete parameter pair and the IDR as one access unit.
                payload = parameters;
                append16(payload, length);
            }
            payload.insert(payload.end(), bytes.begin() + begin, bytes.begin() + offset);
            if (!sendInterleaved(client, sequence, (firstFrame + sequence) * kTicksPerFrame, payload))
                return false;
            ++sequence;
            if (!parameters.empty() && sequence == stage_c::kGopFrames)
                return true;
            std::this_thread::sleep_for(stage_c::kPollDelay);
        }
    }
    return parameters.empty();
}

bool sendChunk(SOCKET socket, const protocol::RtmpMessage& message)
{
    std::vector<uint8_t> bytes{};
    if (!protocol::encodeChunkedMessage(message, protocol::kDefaultRtmpChunkSize, bytes).ok())
        return false;
    return sendAll(socket, bytes.data(), bytes.size());
}

bool sendCommand(SOCKET socket, const std::vector<protocol::Amf0Value>& values, uint32_t streamId = 0)
{
    std::vector<uint8_t> body{};
    if (!protocol::Amf0Codec::encode(values, body).ok())
        return false;
    return sendChunk(socket, {streamId ? 8U : 3U, 0, 20, streamId, std::move(body)});
}

constexpr std::size_t kHandshakeBlock{1536};
constexpr uint8_t kRtmpVersion{3};
constexpr std::size_t kRequestBufferBytes{4096};
constexpr uint8_t kAmfCommand{20};
constexpr uint8_t kAudioTag{8};

bool receiveCommand(SOCKET client, const std::string& expected, const std::atomic<bool>& running)
{
    bool found{};
    protocol::RtmpChunkAssembler assembler{[&](protocol::RtmpMessage message) {
        if (message.messageTypeId != kAmfCommand)
            return;
        std::vector<protocol::Amf0Value> values{};
        if (protocol::Amf0Codec::decode(message.payload.data(), message.payload.size(), values).ok()
            && !values.empty() && values.front().string == expected)
            found = true;
    }};
    std::array<uint8_t, kRequestBufferBytes> buffer{};
    while (!found)
    {
        const int received{receiveWhileRunning(client, reinterpret_cast<char*>(buffer.data()), buffer.size(), running)};
        if (received <= 0 || !assembler.feed(buffer.data(), static_cast<std::size_t>(received)).ok())
            return false;
    }
    return true;
}
} // namespace

bool RtmpLoopbackServer::start()
{
    return startServer([this, flv = m_flv](SOCKET client) { serve(client, flv); });
}

void RtmpLoopbackServer::stop() noexcept { stopServer(); }

void RtmpLoopbackServer::serve(SOCKET client, const std::vector<uint8_t>& flv)
{
    std::array<uint8_t, kHandshakeBlock + 1> c0c1{};
    if (!receiveAll(client, c0c1.data(), c0c1.size(), m_running))
        return;
    std::array<uint8_t, 2 * kHandshakeBlock + 1> handshake{};
    handshake.front() = kRtmpVersion;
    std::copy(c0c1.begin() + 1, c0c1.end(), handshake.begin() + c0c1.size());
    std::array<uint8_t, kHandshakeBlock> c2{};
    if (!sendAll(client, handshake.data(), handshake.size()) || !receiveAll(client, c2.data(), c2.size(), m_running))
        return;
    using Value = protocol::Amf0Value;
    if (!receiveCommand(client, "connect", m_running)
        || !sendCommand(client, {Value::makeString("_result"), Value::makeNumber(1),
                                 Value::makeNull(), Value::makeObject({})})
        || !receiveCommand(client, "createStream", m_running)
        || !sendCommand(client, {Value::makeString("_result"), Value::makeNumber(2),
                                 Value::makeNull(), Value::makeNumber(1)})
        || !receiveCommand(client, "play", m_running)
        || !sendCommand(client, {Value::makeString("onStatus"), Value::makeNumber(0),
                                 Value::makeNull(), Value::makeObject({
                                     {"level", Value::makeString("status")},
                                     {"code", Value::makeString("NetStream.Play.Start")}})}, 1))
        return;

    for (const FlvTag& tag : extractTags(flv))
        if ((tag.type == kAudioTag || tag.type == kAvcVideoTag)
            && !sendChunk(client, {8, tag.timestamp, tag.type, 1, tag.payload}))
            return;

    // Keep the stream live until the peer disconnects or stopServer interrupts recv.
    std::array<char, kRequestBufferBytes> buffer{};
    while (receiveWhileRunning(client, buffer.data(), buffer.size(), m_running) > 0)
    {
    }
}

bool RtspLoopbackServer::start()
{
    return startServer([this](SOCKET client) { serve(client); });
}

void RtspLoopbackServer::stop() noexcept { stopServer(); }

void RtspLoopbackServer::serve(SOCKET client)
{
    const std::vector<FlvTag> tags{extractTags(m_flv)};
    std::vector<uint8_t> sps{};
    std::vector<uint8_t> pps{};
    for (const FlvTag& tag : tags)
    {
        if (tag.type != 9 || tag.payload.size() < 10 || tag.payload[1] != 0)
            continue;
        const std::vector<uint8_t> avcc{tag.payload.begin() + 5, tag.payload.end()};
        if (avcc.size() < 8)
            continue;
        const std::size_t spsSize{static_cast<std::size_t>((avcc[6] << 8) | avcc[7])};
        if (8 + spsSize + 3 > avcc.size())
            continue;
        sps.assign(avcc.begin() + 8, avcc.begin() + 8 + spsSize);
        const std::size_t ppsOffset{8 + spsSize + 1};
        const std::size_t ppsSize{static_cast<std::size_t>((avcc[ppsOffset] << 8) | avcc[ppsOffset + 1])};
        if (ppsOffset + 2 + ppsSize <= avcc.size())
            pps.assign(avcc.begin() + ppsOffset + 2, avcc.begin() + ppsOffset + 2 + ppsSize);
        break;
    }
    if (sps.empty() || pps.empty())
        return;
    stage_c::Bytes parameters{};
    if (m_parameters == Parameters::InBand)
    {
        parameters.push_back(kStapA);
        append16(parameters, sps.size());
        parameters.insert(parameters.end(), sps.begin(), sps.end());
        append16(parameters, pps.size());
        parameters.insert(parameters.end(), pps.begin(), pps.end());
    }
    std::string input{};
    bool playing{};
    while (m_running)
    {
        std::array<char, kRequestBufferBytes> buffer{};
        const int count{receiveWhileRunning(client, buffer.data(), buffer.size(), m_running)};
        if (count <= 0)
            break;
        input.append(buffer.data(), static_cast<std::size_t>(count));
        const std::size_t end{input.find("\r\n\r\n")};
        if (end == std::string::npos)
            continue;
        const std::string request{input.substr(0, end)};
        input.erase(0, end + 4);
        const std::size_t firstSpace{request.find(' ')};
        const std::size_t secondSpace{request.find(' ', firstSpace + 1)};
        if (firstSpace == std::string::npos || secondSpace == std::string::npos)
            break;
        const std::string method{request.substr(0, firstSpace)};
        const std::size_t cseqPos{request.find("CSeq:")};
        const std::string cseq{cseqPos == std::string::npos ? "1" : request.substr(cseqPos + 5, request.find("\r", cseqPos) - cseqPos - 5)};
        if (method == "DESCRIBE")
        {
            const bool sessionControl{m_parameters == Parameters::SessionControl};
            std::string body{"v=0\r\n"};
            if (sessionControl)
                body += "a=control:group/./main\r\n";
            body += "m=video 0 RTP/AVP 96\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1";
            if (m_parameters != Parameters::InBand)
                body += ";sprop-parameter-sets=" + base64(sps) + "," + base64(pps);
            body += "\r\na=control:trackID=0\r\n";
            const std::string base{sessionControl ? "" : "Content-Base: rtsp://127.0.0.1:" + std::to_string(port()) + "/\r\n"};
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\n" + base + "Content-Type: application/sdp\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        }
        else if (method == "SETUP")
        {
            {
                std::lock_guard lock{m_uriMutex};
                m_setupUri = request.substr(firstSpace + 1, secondSpace - firstSpace - 1);
            }
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\nSession: 1234\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nContent-Length: 0\r\n\r\n");
        }
        else if (method == "PLAY")
        {
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\nSession: 1234\r\nContent-Length: 0\r\n\r\n");
            playing = true;
        }
        else
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\nContent-Length: 0\r\n\r\n");
        if (playing)
        {
            const std::size_t play{++m_plays};
            if (m_parameters == Parameters::InBand)
            {
                while (m_running && m_permittedPlays < play)
                    std::this_thread::sleep_for(stage_c::kPollDelay);
            }
            const uint32_t firstFrame{static_cast<uint32_t>((play - 1) * stage_c::kGopFrames)};
            if (!sendGop(client, tags, parameters, firstFrame, m_running))
                return;
            if (m_parameters == Parameters::InBand && play == 1)
            {
                while (m_running && !m_disconnectFirst)
                    std::this_thread::sleep_for(stage_c::kPollDelay);
                return;
            }
            playing = false;
        }
    }
}
} // namespace mymedia::tests
