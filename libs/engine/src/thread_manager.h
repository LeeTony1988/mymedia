#ifndef MYMEDIA_ENGINE_THREAD_MANAGER_H
#define MYMEDIA_ENGINE_THREAD_MANAGER_H

#include <mymedia/engine/engine_runtime.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace mymedia::engine
{
enum class ThreadRole { None, Demux, ProtocolIo, DecodeHw, DecodeSw, DecodeAudio, Control, Shutdown, Recorder };
enum class ThreadPriority { Normal, AboveNormal };
enum class BlockingType { MayBlock, WillBlock };

using ThreadId = decltype(std::this_thread::get_id());
using CancelFlag = std::shared_ptr<std::atomic<bool>>;

inline constexpr std::size_t kThreadRoleCount{static_cast<std::size_t>(ThreadRole::Recorder) + 1U};
inline constexpr std::size_t kSingleWorker{1U};
inline constexpr std::size_t kDemuxReclaimHeadroom{8U};
inline constexpr std::chrono::milliseconds kBlockingCompensateThresholdMs{10};
inline constexpr std::chrono::seconds kIdleWorkerKeepAliveSec{30};
inline constexpr std::chrono::milliseconds kDefaultShutdownTimeoutMs{1500};

inline constexpr std::size_t kMaxQueuedOpens{128U};
inline constexpr std::chrono::milliseconds kOpenQueueTimeout{4000};

struct ElasticGroupConfig
{
    std::size_t minWorkers{kMinDemuxWorkers};
    std::size_t maxWorkers{kDefaultStreamCount + kDemuxReclaimHeadroom};
    std::chrono::milliseconds blockingCompensateThreshold{kBlockingCompensateThresholdMs};
    std::chrono::milliseconds idleKeepAlive{kIdleWorkerKeepAliveSec};
    ThreadPriority priority{ThreadPriority::Normal};
    std::size_t maxQueuedOpens{kMaxQueuedOpens};
    std::chrono::milliseconds openQueueTimeout{kOpenQueueTimeout};
};

struct FixedGroupConfig
{
    std::size_t workers{kSingleWorker};
    ThreadPriority priority{ThreadPriority::Normal};
    bool lazy{true};
};

struct ThreadRoleStats
{
    std::size_t active{};
    std::size_t idle{};
    std::size_t reclaiming{};
    std::size_t peak{};
};

struct ThreadManagerStats
{
    std::array<ThreadRoleStats, kThreadRoleCount> roles{};
    std::size_t activeThreads{};
    std::size_t idleThreads{};
    std::size_t reclaimingThreads{};
    std::size_t peakThreads{};

    const ThreadRoleStats& forRole(ThreadRole role) const noexcept
    {
        return roles[static_cast<std::size_t>(role)];
    }
};

class ThreadManager
{
    struct State;

public:
    // Keeps queue state alive without extending the manager's ownership of workers.
    class GroupHandle
    {
    public:
        struct Ticket
        {
            virtual ~Ticket() = default;
            virtual void dispatch() = 0;
        };
        bool submit(std::function<void()> work, CancelFlag cancel = {}) const;
        bool submitOpen(std::function<void()> work, CancelFlag cancel, std::function<void()> onTimeout) const;
        bool submitTicket(std::shared_ptr<Ticket> ticket) const noexcept;
        bool ownsCurrentThread() const noexcept;
        bool canContinue() const noexcept;
        bool shutdown(std::chrono::milliseconds timeout) const noexcept;

    private:
        friend class ThreadManager;
        GroupHandle(std::shared_ptr<State> state, ThreadRole role) : m_state{std::move(state)}, m_role{role} {}
        std::shared_ptr<State> m_state;
        ThreadRole m_role;
    };

    GroupHandle group(ThreadRole role) const { return {m_state, role}; }
    void setDemuxMaxWorkers(std::size_t workers) noexcept;

    // A zero Demux budget is useful for a standalone recorder.
    explicit ThreadManager(ElasticGroupConfig demux = {}, std::size_t recorderSlots = kSingleWorker);
    ~ThreadManager();
    static std::size_t hardwareConcurrency() noexcept;
    static ThreadRole currentRole() noexcept;
    static bool isEngineWorkerThread() noexcept;
    bool ownsCurrentThread() const noexcept;

    class ScopedBlockingCall
    {
    public:
        explicit ScopedBlockingCall(BlockingType type, CancelFlag cancel = {}, CancelFlag sourceCancel = {}) noexcept;
        ~ScopedBlockingCall();
        ScopedBlockingCall(const ScopedBlockingCall&) = delete;
        ScopedBlockingCall& operator=(const ScopedBlockingCall&) = delete;

    private:
        friend struct State;
        std::chrono::steady_clock::time_point m_previousDeadline{};
        const ScopedBlockingCall* m_previous{};
        CancelFlag m_cancel{};
        CancelFlag m_sourceCancel{};
    };

    class DedicatedLease
    {
    public:
        DedicatedLease() = default;
        DedicatedLease(DedicatedLease&&) noexcept = default;
        DedicatedLease& operator=(DedicatedLease&&) noexcept = default;
        bool valid() const noexcept { return m_done.valid(); }
        void wait() noexcept;

    private:
        friend class ThreadManager;
        std::future<void> m_done{};
    };

    bool configureFixed(ThreadRole role, FixedGroupConfig config);
    bool submit(ThreadRole role, std::function<void()> work, CancelFlag cancel = {});
    template<class Work>
    DedicatedLease acquireDedicated(Work&& work)
    {
        return acquireLease(std::packaged_task<void()>{std::forward<Work>(work)});
    }
    ThreadManagerStats stats() const noexcept;
    std::size_t reclaimingCount() const noexcept;
    bool shutdownGroup(ThreadRole role, std::chrono::milliseconds timeout = kDefaultShutdownTimeoutMs) noexcept;
    void onReaped(std::function<void()> completion);
    bool shutdownAll(std::chrono::milliseconds timeout = kDefaultShutdownTimeoutMs) noexcept;

private:
    DedicatedLease acquireLease(std::packaged_task<void()> work);
    std::shared_ptr<State> m_state;
    ThreadManager(const ThreadManager&) = delete;
    ThreadManager& operator=(const ThreadManager&) = delete;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_THREAD_MANAGER_H
