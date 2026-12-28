#include "stage_c_loopback_servers.h"
#include "stage_c_media.h"
#include <mymedia/protocol/stream_parsers.h>

#ifdef _WIN32
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <tlhelp32.h>

namespace mymedia::tests
{
std::size_t processThreadCount() noexcept
{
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
}

bool HttpFlvLoopbackServer::start()
{
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return false;
    m_listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listener == INVALID_SOCKET)
        return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR
        || ::listen(m_listener, SOMAXCONN) == SOCKET_ERROR)
        return false;
    int length{sizeof(address)};
    if (::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
        return false;
    m_port = ntohs(address.sin_port);
    m_running = true;
    m_acceptThread = std::thread{&HttpFlvLoopbackServer::acceptLoop, this};
    return true;
}

void HttpFlvLoopbackServer::acceptLoop()
{
    while (m_running)
    {
        const SOCKET client{::accept(m_listener, nullptr, nullptr)};
        if (client == INVALID_SOCKET)
            break;
        ++m_accepted;
        std::lock_guard lock{m_clientsMutex};
        m_clients.push_back(client);
        m_clientThreads.emplace_back(&HttpFlvLoopbackServer::serve, this, client);
    }
}

void HttpFlvLoopbackServer::serve(SOCKET client)
{
    if (m_ending == Ending::Silent)
    {
        constexpr std::chrono::milliseconds kStopPoll{10};
        const auto deadline{std::chrono::steady_clock::now() + m_connectionLifetime};
        while (m_running && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(kStopPoll);
        ::shutdown(client, SD_BOTH);
        ::closesocket(client);
        return;
    }
    const char response[] = "HTTP/1.1 200 OK\r\nContent-Type: video/x-flv\r\nTransfer-Encoding: chunked\r\n\r\n";
    ::send(client, response, static_cast<int>(std::strlen(response)), 0);
    const std::string chunkHeader{[](std::size_t size) {
        char buffer[32]{};
        std::snprintf(buffer, sizeof(buffer), "%zx\r\n", size);
        return std::string{buffer};
    }(m_payload.size())};
    ::send(client, chunkHeader.data(), static_cast<int>(chunkHeader.size()), 0);
    std::size_t offset{};
    while (offset < m_payload.size() && m_running)
    {
        const int count{::send(client, reinterpret_cast<const char*>(m_payload.data() + offset),
                               static_cast<int>(std::min<std::size_t>(1024U, m_payload.size() - offset)), 0)};
        if (count <= 0)
            break;
        offset += static_cast<std::size_t>(count);
        constexpr std::chrono::milliseconds kLiveSendDelay{10};
        if (m_ending == Ending::Disconnect)
            std::this_thread::sleep_for(kLiveSendDelay);
    }
    const std::string chunkEnd{m_ending == Ending::FinalChunk ? "\r\n0\r\n\r\n" : "\r\n"};
    ::send(client, chunkEnd.data(), static_cast<int>(chunkEnd.size()), 0);
    const auto deadline{std::chrono::steady_clock::now() + m_connectionLifetime};
    while (m_running && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    ::shutdown(client, SD_BOTH);
    ::closesocket(client);
}

void HttpFlvLoopbackServer::stop() noexcept
{
    if (!m_running.exchange(false))
        return;
    if (m_listener != INVALID_SOCKET)
    {
        ::shutdown(m_listener, SD_BOTH);
        ::closesocket(m_listener);
    }
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    m_listener = INVALID_SOCKET;
    for (std::thread& thread : m_clientThreads)
        if (thread.joinable())
            thread.join();
    m_clientThreads.clear();
    WSACleanup();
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

#ifdef _WIN32
bool sendAll(SOCKET socket, const uint8_t* data, std::size_t size)
{
    while (size)
    {
        const int count{::send(socket, reinterpret_cast<const char*>(data), static_cast<int>(size), 0)};
        if (count <= 0)
            return false;
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

bool receiveAll(SOCKET socket, uint8_t* data, std::size_t size)
{
    while (size)
    {
        const int count{::recv(socket, reinterpret_cast<char*>(data), static_cast<int>(size), 0)};
        if (count <= 0)
            return false;
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

bool sendText(SOCKET socket, const std::string& text)
{
    return sendAll(socket, reinterpret_cast<const uint8_t*>(text.data()), text.size());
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
    if (!protocol::encodeChunkedMessage(message, 128, bytes).ok())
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
#endif
} // namespace

bool RtmpLoopbackServer::start()
{
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return false;
    m_listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listener == INVALID_SOCKET)
        return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR
        || ::listen(m_listener, SOMAXCONN) == SOCKET_ERROR)
        return false;
    int length{sizeof(address)};
    if (::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
        return false;
    m_port = ntohs(address.sin_port);
    m_running = true;
    m_acceptThread = std::thread{&RtmpLoopbackServer::acceptLoop, this};
    return true;
#else
    return false;
#endif
}

void RtmpLoopbackServer::stop() noexcept
{
#ifdef _WIN32
    if (!m_running.exchange(false))
        return;
    ::shutdown(m_listener, SD_BOTH);
    ::closesocket(m_listener);
    m_listener = INVALID_SOCKET;
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    WSACleanup();
#endif
}

#ifdef _WIN32
void RtmpLoopbackServer::acceptLoop()
{
    while (m_running)
    {
        const SOCKET client{::accept(m_listener, nullptr, nullptr)};
        if (client == INVALID_SOCKET)
            break;
        ++m_accepted;
        std::thread{&RtmpLoopbackServer::serve, this, client}.detach();
    }
}

void RtmpLoopbackServer::serve(SOCKET client)
{
    std::array<uint8_t, 1537> c0c1{};
    if (!receiveAll(client, c0c1.data(), c0c1.size()))
    {
        ::closesocket(client);
        return;
    }
    std::vector<uint8_t> handshake(3073, 0);
    handshake[0] = 3;
    std::copy(c0c1.begin() + 1, c0c1.end(), handshake.begin() + 1537);
    if (!sendAll(client, handshake.data(), handshake.size()))
    {
        ::closesocket(client);
        return;
    }
    std::array<uint8_t, 1536> c2{};
    receiveAll(client, c2.data(), c2.size());
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    sendCommand(client, {protocol::Amf0Value::makeString("_result"), protocol::Amf0Value::makeNumber(1),
                         protocol::Amf0Value::makeNull(), protocol::Amf0Value::makeObject({})});
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    sendCommand(client, {protocol::Amf0Value::makeString("_result"), protocol::Amf0Value::makeNumber(2),
                         protocol::Amf0Value::makeNull(), protocol::Amf0Value::makeNumber(1)});
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    sendCommand(client, {protocol::Amf0Value::makeString("onStatus"), protocol::Amf0Value::makeNumber(0),
                         protocol::Amf0Value::makeNull(), protocol::Amf0Value::makeObject({
                             {"level", protocol::Amf0Value::makeString("status")},
                             {"code", protocol::Amf0Value::makeString("NetStream.Play.Start")}})}, 1);
    for (const FlvTag& tag : extractTags(m_flv))
        if (tag.type == 8 || tag.type == 9)
            if (!sendChunk(client, {8, tag.timestamp, tag.type, 1, tag.payload}))
                break;
    std::this_thread::sleep_for(std::chrono::milliseconds{1000});
    ::shutdown(client, SD_BOTH);
    ::closesocket(client);
}
#endif

bool RtspLoopbackServer::start()
{
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return false;
    m_listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listener == INVALID_SOCKET)
        return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR
        || ::listen(m_listener, SOMAXCONN) == SOCKET_ERROR)
        return false;
    int length{sizeof(address)};
    if (::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
        return false;
    m_port = ntohs(address.sin_port);
    m_running = true;
    m_acceptThread = std::thread{&RtspLoopbackServer::acceptLoop, this};
    return true;
#else
    return false;
#endif
}

void RtspLoopbackServer::stop() noexcept
{
#ifdef _WIN32
    if (!m_running.exchange(false))
        return;
    ::shutdown(m_listener, SD_BOTH);
    ::closesocket(m_listener);
    {
        std::lock_guard lock{m_peerMutex};
        if (m_peer != INVALID_SOCKET)
            ::shutdown(m_peer, SD_BOTH);
    }
    if (m_acceptThread.joinable())
        m_acceptThread.join();
    m_listener = INVALID_SOCKET;
    WSACleanup();
#endif
}

#ifdef _WIN32
void RtspLoopbackServer::acceptLoop()
{
    while (m_running)
    {
        const SOCKET client{::accept(m_listener, nullptr, nullptr)};
        if (client == INVALID_SOCKET)
            break;
        ++m_accepted;
        {
            std::lock_guard lock{m_peerMutex};
            m_peer = client;
        }
        serve(client);
        std::lock_guard lock{m_peerMutex};
        ::shutdown(client, SD_BOTH);
        ::closesocket(client);
        m_peer = INVALID_SOCKET;
    }
}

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
        std::array<char, 4096> buffer{};
        const int count{::recv(client, buffer.data(), static_cast<int>(buffer.size()), 0)};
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
            std::string body{"v=0\r\n"
                "m=video 0 RTP/AVP 96\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1"};
            if (m_parameters == Parameters::Sdp)
                body += ";sprop-parameter-sets=" + base64(sps) + "," + base64(pps);
            body += "\r\na=control:trackID=0\r\n";
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\nContent-Base: rtsp://127.0.0.1/\r\nContent-Type: application/sdp\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        }
        else if (method == "SETUP")
            sendText(client, "RTSP/1.0 200 OK\r\nCSeq: " + cseq + "\r\nSession: 1234\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nContent-Length: 0\r\n\r\n");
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
#endif
}
#endif
