#ifndef MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H
#define MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mymedia::tests
{
#ifdef _WIN32
inline constexpr SOCKET kInvalidSocket{INVALID_SOCKET};
#else
using SOCKET = int;
inline constexpr SOCKET kInvalidSocket{-1};
#endif

std::size_t processThreadCount() noexcept;

class LoopbackServer
{
protected:
    uint16_t port() const noexcept { return m_port; }
    std::size_t acceptedConnections() const noexcept { return m_accepted.load(); }
    using Handler = std::function<void(SOCKET)>;
    bool startServer(Handler handler);
    void stopServer() noexcept;
    ~LoopbackServer() { stopServer(); }

    std::atomic<bool> m_running{};

private:
    struct Connection
    {
        SOCKET m_socket{kInvalidSocket};
        std::thread m_worker{};
    };

    void acceptLoop(const Handler& handler);
#ifdef _WIN32
    bool m_wsaStarted{};
#endif
    SOCKET m_listener{kInvalidSocket};
    std::thread m_acceptThread{};
    std::mutex m_clientsMutex{};
    std::list<Connection> m_clients{};
    std::atomic<std::size_t> m_accepted{};
    uint16_t m_port{};
};

class HttpFlvLoopbackServer final : private LoopbackServer
{
public:
    enum class Ending { Disconnect, FinalChunk, Silent };
    HttpFlvLoopbackServer(std::vector<uint8_t> payload, std::chrono::milliseconds connectionLifetime,
                          Ending ending = Ending::Disconnect)
        : m_payload{std::move(payload)}, m_connectionLifetime{connectionLifetime}, m_ending{ending} {}
    ~HttpFlvLoopbackServer() { stop(); }

    // Hold the first response until all subscribers have started.
    void holdMedia() noexcept { m_mediaHeld = true; }
    void allowMedia() noexcept { m_mediaHeld = false; }
    bool start();
    void stop() noexcept;
    using LoopbackServer::port;
    using LoopbackServer::acceptedConnections;

private:
    void serve(SOCKET client);
    std::atomic<bool> m_mediaHeld{};
    std::vector<uint8_t> m_payload{};
    std::chrono::milliseconds m_connectionLifetime{};
    Ending m_ending;
};

class RtmpLoopbackServer final : private LoopbackServer
{
public:
    explicit RtmpLoopbackServer(std::vector<uint8_t> flv) : m_flv{std::move(flv)} {}
    ~RtmpLoopbackServer() { stop(); }
    bool start();
    void stop() noexcept;
    using LoopbackServer::port;
    using LoopbackServer::acceptedConnections;

private:
    void serve(SOCKET client, const std::vector<uint8_t>& flv);
    std::vector<uint8_t> m_flv{};
};

class RtspLoopbackServer final : private LoopbackServer
{
public:
    enum class Parameters { Sdp, InBand, SessionControl };
    explicit RtspLoopbackServer(std::vector<uint8_t> flv, Parameters parameters = Parameters::Sdp)
        : m_flv{std::move(flv)}, m_parameters{parameters} {}
    ~RtspLoopbackServer() { stop(); }
    bool start();
    void stop() noexcept;
    using LoopbackServer::port;
    using LoopbackServer::acceptedConnections;
    // In-band mode pauses at PLAY on each connection to expose the SDP-only state.
    std::size_t playRequests() const noexcept { return m_plays.load(); }
    std::string setupUri() const
    {
        std::lock_guard lock{m_uriMutex};
        return m_setupUri;
    }
    void allowMedia() noexcept { ++m_permittedPlays; }
    void disconnectFirst() noexcept { m_disconnectFirst = true; }

private:
    void serve(SOCKET client);
    std::vector<uint8_t> m_flv{};
    Parameters m_parameters{};
    mutable std::mutex m_uriMutex{};
    std::string m_setupUri{};
    std::atomic<std::size_t> m_plays{};
    std::atomic<std::size_t> m_permittedPlays{};
    std::atomic<bool> m_disconnectFirst{};
};
}
#endif // MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H
