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
    SoftwareCompute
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
    std::atomic<DecodeStrandState> m_state{DecodeStrandState::Idle};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    std::atomic<bool> m_controlBoost{false};
    mutable std::mutex m_mutex{};
    std::mutex m_inFlightMutex{};
    std::condition_variable m_inFlightCondition{};
    bool m_inFlight{false};
    Quantum m_quantum{};
    std::atomic<bool> m_closing{false};
};

struct DecodeSchedulerStats
{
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
    DecodeSchedulerStats stats() const;
    void shutdown() noexcept;

private:
    struct WorkItem
    {
        std::shared_ptr<DecodeStrand> m_strand{};
        DecodePriority m_priority{DecodePriority::Normal};
        std::chrono::steady_clock::time_point m_enqueuedAt{};
    };

    void run(DecodeDomain domain);
    std::deque<WorkItem>& queueForPriorityLocked(DecodePriority priority);
    void normalizeQueueLocked(std::deque<WorkItem>& queue, DecodePriority bucket);
    void normalizeQueuesLocked();
    bool allNonEmptyQuotasExhaustedLocked() const;
    void resetQuotasLocked();
    bool takeSoftwareItemLocked(std::chrono::steady_clock::time_point now, WorkItem& item);
    static bool isAged(const WorkItem& item, std::chrono::steady_clock::time_point now);
    std::size_t m_hardwareWorkerCount{2U};
    std::size_t m_softwareWorkerCount{2U};
    mutable std::mutex m_hardwareMutex{};
    mutable std::mutex m_softwareMutex{};
    std::condition_variable m_hardwareCondition{};
    std::condition_variable m_softwareCondition{};
    std::deque<WorkItem> m_hardwareQueue{};
    std::deque<WorkItem> m_highQueue{};
    std::deque<WorkItem> m_normalQueue{};
    std::deque<WorkItem> m_lowQueue{};
    std::vector<double> m_waitSamples{};
    uint64_t m_executedQuanta{0};
    std::size_t m_highBudget{4U};
    std::size_t m_normalBudget{2U};
    std::size_t m_lowBudget{1U};
    bool m_agingPromotionUsed{false};
    uint64_t m_highPickCount{0U};
    uint64_t m_lowPickCount{0U};
    std::atomic<bool> m_stopping{false};
    std::vector<std::thread> m_hardwareWorkers{};
    std::vector<std::thread> m_softwareWorkers{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DECODE_SCHEDULER_H
