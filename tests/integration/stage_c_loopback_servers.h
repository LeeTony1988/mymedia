#ifndef MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H
#define MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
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

class HttpFlvLoopbackServer final
{
public:
    enum class Ending { Disconnect, FinalChunk, Silent };
    HttpFlvLoopbackServer(std::vector<uint8_t> payload, std::chrono::milliseconds connectionLifetime,
                          Ending ending = Ending::Disconnect)
        : m_payload{std::move(payload)}, m_connectionLifetime{connectionLifetime}, m_ending{ending} {}
    ~HttpFlvLoopbackServer() { stop(); }

    bool start();
    void stop() noexcept;
    uint16_t port() const noexcept { return m_port; }
    std::size_t acceptedConnections() const noexcept { return m_accepted.load(); }

private:
#ifdef _WIN32
    void acceptLoop();
    void serve(SOCKET client);
    SOCKET m_listener{INVALID_SOCKET};
    std::vector<SOCKET> m_clients{};
    std::vector<std::thread> m_clientThreads{};
#else
    int m_listener{-1};
#endif
    std::vector<uint8_t> m_payload{};
    std::chrono::milliseconds m_connectionLifetime{};
    Ending m_ending;
    std::thread m_acceptThread{};
    std::mutex m_clientsMutex{};
    std::atomic<bool> m_running{false};
    std::atomic<std::size_t> m_accepted{0};
    uint16_t m_port{};
};

class RtmpLoopbackServer final
{
public:
    explicit RtmpLoopbackServer(std::vector<uint8_t> flv) : m_flv{std::move(flv)} {}
    ~RtmpLoopbackServer() { stop(); }
    bool start();
    void stop() noexcept;
    uint16_t port() const noexcept { return m_port; }
    std::size_t acceptedConnections() const noexcept { return m_accepted.load(); }

private:
#ifdef _WIN32
    void acceptLoop();
    void serve(SOCKET client);
    SOCKET m_listener{INVALID_SOCKET};
#endif
    std::vector<uint8_t> m_flv{};
    std::thread m_acceptThread{};
    std::atomic<bool> m_running{false};
    std::atomic<std::size_t> m_accepted{0};
    uint16_t m_port{};
};

class RtspLoopbackServer final
{
public:
    enum class Parameters { Sdp, InBand };
    explicit RtspLoopbackServer(std::vector<uint8_t> flv, Parameters parameters = Parameters::Sdp)
        : m_flv{std::move(flv)}, m_parameters{parameters} {}
    ~RtspLoopbackServer() { stop(); }
    bool start();
    void stop() noexcept;
    uint16_t port() const noexcept { return m_port; }
    std::size_t acceptedConnections() const noexcept { return m_accepted.load(); }
    // In-band mode pauses at PLAY on each connection to expose the SDP-only state.
    std::size_t playRequests() const noexcept { return m_plays.load(); }
    void allowMedia() noexcept { ++m_permittedPlays; }
    void disconnectFirst() noexcept { m_disconnectFirst = true; }

private:
#ifdef _WIN32
    void acceptLoop();
    void serve(SOCKET client);
    SOCKET m_listener{INVALID_SOCKET};
    std::mutex m_peerMutex{};
    SOCKET m_peer{INVALID_SOCKET};
#endif
    std::vector<uint8_t> m_flv{};
    Parameters m_parameters{};
    std::atomic<std::size_t> m_plays{};
    std::atomic<std::size_t> m_permittedPlays{};
    std::atomic<bool> m_disconnectFirst{};
    std::thread m_acceptThread{};
    std::atomic<bool> m_running{false};
    std::atomic<std::size_t> m_accepted{0};
    uint16_t m_port{};
};
}
#ifndef _WIN32
namespace mymedia::tests
{
inline std::size_t processThreadCount() noexcept { return 0; }
}
#endif
#endif // MYMEDIA_TESTS_INTEGRATION_STAGE_C_LOOPBACK_SERVERS_H
