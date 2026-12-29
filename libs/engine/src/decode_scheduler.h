#ifndef MYMEDIA_ENGINE_DECODE_SCHEDULER_H
#define MYMEDIA_ENGINE_DECODE_SCHEDULER_H

#include "thread_manager.h"
#include <mymedia/engine/media_types.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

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
    void setUrgent(bool urgent) noexcept;
    bool urgent() const noexcept;
    void setQuantum(Quantum quantum);
    DecodeStrandState state() const noexcept;
    void closeAsync(std::function<void()> onClosed = {}) noexcept;
    void close() noexcept;

private:
    friend class DecodeScheduler;
    bool schedule(DecodeScheduler& scheduler, DecodeDomain domain);
    void completeClose(const std::function<void()>& onClosed) noexcept;
    bool executeQuantum();
    std::atomic<DecodeDomain> m_nextDomain{DecodeDomain::SoftwareCompute};
    std::atomic<DecodeStrandState> m_state{DecodeStrandState::Idle};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    std::atomic<bool> m_controlBoost{false};
    std::atomic<bool> m_urgent{false};
    std::mutex m_inFlightMutex{};
    std::condition_variable m_inFlightCondition{};
    ThreadId m_inFlightThread{};
    ThreadId m_completionThread{};
    std::shared_ptr<const Quantum> m_quantum{};
    std::function<void()> m_onClosed{};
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
    explicit DecodeScheduler(std::size_t hardwareWorkers = EngineRuntimeConfig{}.hwDecodeWorkers,
                             std::size_t softwareWorkers = EngineRuntimeConfig{}.swDecodeWorkers);
    explicit DecodeScheduler(std::shared_ptr<ThreadManager> threads,
                             std::size_t hardwareWorkers = EngineRuntimeConfig{}.hwDecodeWorkers,
                             std::size_t softwareWorkers = EngineRuntimeConfig{}.swDecodeWorkers);
    ~DecodeScheduler();
    DecodeScheduler(const DecodeScheduler&) = delete;
    DecodeScheduler& operator=(const DecodeScheduler&) = delete;
    bool enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain);
    static bool isWorkerThread() noexcept;
    static DecodeDomain currentDomain() noexcept;
    DecodeSchedulerStats stats(std::chrono::steady_clock::time_point since = {}) const;
    double hwQueueWaitP95Ms() const;
    bool watchAudio(const std::shared_ptr<DecodeStrand>& strand, std::function<void()> check) noexcept;
    void unwatchAudio(const std::shared_ptr<DecodeStrand>& strand) noexcept;
    void shutdown(std::chrono::milliseconds timeout = kDefaultShutdownTimeoutMs) noexcept;

private:
    struct State;
    std::shared_ptr<State> m_state;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DECODE_SCHEDULER_H
