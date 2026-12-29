#ifndef MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H
#define MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <utility>
#include <thread>
#include <vector>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace mymedia::tests
{
std::size_t processThreadCount() noexcept;

class LoopbackServer
{
protected:
    uint16_t port() const noexcept { return m_port; }
    std::size_t acceptedConnections() const noexcept { return m_accepted.load(); }
#ifdef _WIN32
    using Handler = std::function<void(SOCKET)>;
    bool startServer(Handler handler);
    void stopServer() noexcept;
    ~LoopbackServer() { stopServer(); }

    std::atomic<bool> m_running{};
#endif

private:
#ifdef _WIN32
    struct Connection
    {
        SOCKET m_socket{INVALID_SOCKET};
        std::thread m_worker{};
    };

    void acceptLoop(const Handler& handler);
    bool m_wsaStarted{};
    SOCKET m_listener{INVALID_SOCKET};
    std::thread m_acceptThread{};
    std::mutex m_clientsMutex{};
    std::list<Connection> m_clients{};
#endif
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

    bool start();
    void stop() noexcept;
    using LoopbackServer::port;
    using LoopbackServer::acceptedConnections;

private:
#ifdef _WIN32
    void serve(SOCKET client);
#endif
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
#ifdef _WIN32
    void serve(SOCKET client, const std::vector<uint8_t>& flv);
#endif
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
#ifdef _WIN32
    void serve(SOCKET client);
#endif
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
