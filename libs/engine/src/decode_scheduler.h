#ifndef MYMEDIA_ENGINE_DECODE_SCHEDULER_H
#define MYMEDIA_ENGINE_DECODE_SCHEDULER_H

#include <mymedia/engine/media_types.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace mymedia::engine
{
enum class DecodeDomain
{
    HardwareSubmit,
    SoftwareCompute,
    Audio
};

enum class DecodeStrandState : uint8_t
{
    Idle,
    Queued,
    Running,
    RunningAndRescheduled
};

class DecodeScheduler;

class DecodeStrand final : public std::enable_shared_from_this<DecodeStrand>
{
public:
    using Quantum = std::function<void()>;

    explicit DecodeStrand(Quantum quantum = {});
    ~DecodeStrand();
    DecodeStrand(const DecodeStrand&) = delete;
    DecodeStrand& operator=(const DecodeStrand&) = delete;
    bool notifyWorkAvailable(DecodeScheduler& scheduler, DecodeDomain domain, DecodePriority priority);
    bool notifyControlWorkAvailable(DecodeScheduler& scheduler, DecodeDomain domain);
    void setPriority(DecodePriority priority) noexcept;
    DecodePriority effectivePriority() const noexcept;
    void setQuantum(Quantum quantum);
    DecodeStrandState state() const noexcept;
    void close() noexcept;

private:
    friend class DecodeScheduler;
    bool schedule(DecodeScheduler& scheduler, DecodeDomain domain);
    bool executeQuantum();
    std::atomic<DecodeDomain> m_nextDomain{DecodeDomain::SoftwareCompute};
    std::atomic<DecodeStrandState> m_state{DecodeStrandState::Idle};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    std::atomic<bool> m_controlBoost{false};
    mutable std::mutex m_mutex{};
    std::mutex m_inFlightMutex{};
    std::condition_variable m_inFlightCondition{};
    std::thread::id m_inFlightThread{};
    Quantum m_quantum{};
    std::atomic<bool> m_closing{false};
};

struct DecodeSchedulerStats
{
    double hwQueueWaitP95Ms{};
    double swQueueWaitP95Ms{0.0};
    uint64_t executedQuanta{0};
    std::size_t queuedSoftware{0};
    std::size_t queuedHardware{0};
};

class DecodeScheduler
{
public:
    explicit DecodeScheduler(std::size_t hardwareWorkers = 2U, std::size_t softwareWorkers = 0U);
    ~DecodeScheduler();
    DecodeScheduler(const DecodeScheduler&) = delete;
    DecodeScheduler& operator=(const DecodeScheduler&) = delete;
    bool enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain, DecodePriority priority);
    static bool isWorkerThread() noexcept;
    static DecodeDomain currentDomain() noexcept;
    DecodeSchedulerStats stats(std::chrono::steady_clock::time_point since = {}) const;
    double hwQueueWaitP95Ms() const;
    void watchAudio(const std::shared_ptr<DecodeStrand>& strand, std::function<void()> check);
    void shutdown() noexcept;

private:
    struct State;
    std::shared_ptr<State> m_state;
    std::thread m_audioWorker{};
    std::vector<std::thread> m_hardwareWorkers{};
    std::vector<std::thread> m_softwareWorkers{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DECODE_SCHEDULER_H
