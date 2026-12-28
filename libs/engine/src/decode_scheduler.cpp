#include "decode_scheduler.h"
#include <algorithm>
#include <cmath>

namespace mymedia::engine
{
namespace
{
constexpr std::size_t kMinimumSoftwareWorkers{2U};
constexpr std::size_t kMaxDefaultSoftwareWorkers{8U};
constexpr std::size_t kHighQueueQuota{4U};
constexpr std::size_t kNormalQueueQuota{2U};
constexpr std::size_t kLowQueueQuota{1U};
constexpr double kAgingThresholdMs{60.0};
// Keep High ahead of 2 x Low even while aging promotions are active.
constexpr uint64_t kHighToLowProtectionRatio{2U};
constexpr uint64_t kAgingHighLowMargin{4U};
constexpr std::size_t kP95WindowSize{128U};
constexpr std::size_t kP95Percentile{95U};
constexpr std::size_t kPercentScale{100U};
constexpr std::size_t kWorkerThreadOffset{2U};
thread_local bool t_isDecodeWorker{false};

struct DecodeWorkerScope
{
    bool m_previous{false};

    DecodeWorkerScope()
        : m_previous{t_isDecodeWorker}
    {
        t_isDecodeWorker = true;
    }

    ~DecodeWorkerScope()
    {
        t_isDecodeWorker = m_previous;
    }

    DecodeWorkerScope(const DecodeWorkerScope&) = delete;
    DecodeWorkerScope& operator=(const DecodeWorkerScope&) = delete;
};
} // namespace

DecodeStrand::DecodeStrand(Quantum quantum)
    : m_quantum{std::move(quantum)}
{
}

DecodeStrand::~DecodeStrand()
{
    close();
}

bool DecodeStrand::notifyWorkAvailable(DecodeScheduler& scheduler, DecodeDomain domain, DecodePriority priority)
{
    m_priority.store(priority, std::memory_order_release);
    return schedule(scheduler, domain);
}

bool DecodeStrand::notifyControlWorkAvailable(DecodeScheduler& scheduler, DecodeDomain domain)
{
    m_controlBoost.store(true, std::memory_order_release);
    return schedule(scheduler, domain);
}

void DecodeStrand::setPriority(DecodePriority priority) noexcept
{
    m_priority.store(priority, std::memory_order_release);
}

DecodePriority DecodeStrand::effectivePriority() const noexcept
{
    if (m_controlBoost.load(std::memory_order_acquire))
        return DecodePriority::High;
    return m_priority.load(std::memory_order_acquire);
}

bool DecodeStrand::schedule(DecodeScheduler& scheduler, DecodeDomain domain)
{
    if (m_closing.load(std::memory_order_acquire))
        return false;
    DecodeStrandState state{m_state.load(std::memory_order_acquire)};
    for (;;)
    {
        if (state == DecodeStrandState::Idle)
        {
            if (m_state.compare_exchange_weak(state, DecodeStrandState::Queued, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                if (scheduler.enqueue(shared_from_this(), domain, effectivePriority()))
                    return true;
                DecodeStrandState expected{DecodeStrandState::Queued};
                m_state.compare_exchange_strong(expected, DecodeStrandState::Idle, std::memory_order_acq_rel);
                return false;
            }
            continue;
        }
        if (state == DecodeStrandState::Queued || state == DecodeStrandState::RunningAndRescheduled)
            return true;
        if (state == DecodeStrandState::Running)
        {
            if (m_state.compare_exchange_weak(state, DecodeStrandState::RunningAndRescheduled, std::memory_order_acq_rel, std::memory_order_acquire))
                return true;
            continue;
        }
        return false;
    }
}

void DecodeStrand::setQuantum(Quantum quantum)
{
    std::lock_guard lock{m_mutex};
    m_quantum = std::move(quantum);
}

DecodeStrandState DecodeStrand::state() const noexcept
{
    return m_state.load(std::memory_order_acquire);
}

void DecodeStrand::close() noexcept
{
    std::unique_lock lock{m_inFlightMutex};
    m_closing.store(true, std::memory_order_release);
    if (m_inFlight && DecodeScheduler::isWorkerThread())
        return;
    m_inFlightCondition.wait(lock, [this] { return !m_inFlight; });
    m_state.store(DecodeStrandState::Idle, std::memory_order_release);
}

bool DecodeStrand::executeQuantum()
{
    DecodeStrandState expected{DecodeStrandState::Queued};
    {
        std::lock_guard lock{m_inFlightMutex};
        if (m_closing || !m_state.compare_exchange_strong(expected, DecodeStrandState::Running, std::memory_order_acq_rel))
            return false;
        m_inFlight = true;
    }
    // A control wake only boosts the quantum it requested; concurrent control
    // wakes set the flag again while the quantum is running.
    m_controlBoost.store(false, std::memory_order_release);
    Quantum quantum{};
    {
        std::lock_guard lock{m_mutex};
        quantum = m_quantum;
    }
    if (quantum)
        quantum();
    std::lock_guard lock{m_inFlightMutex};
    m_inFlight = false;
    m_inFlightCondition.notify_all();
    if (m_closing)
    {
        m_state.store(DecodeStrandState::Idle, std::memory_order_release);
        return false;
    }
    expected = DecodeStrandState::Running;
    if (m_state.compare_exchange_strong(expected, DecodeStrandState::Idle, std::memory_order_acq_rel))
        return false;
    expected = DecodeStrandState::RunningAndRescheduled;
    if (m_state.compare_exchange_strong(expected, DecodeStrandState::Queued, std::memory_order_acq_rel))
        return !m_closing.load(std::memory_order_acquire);
    return false;
}

DecodeScheduler::DecodeScheduler(std::size_t hardwareWorkers, std::size_t softwareWorkers)
    : m_hardwareWorkerCount{std::max(hardwareWorkers, std::size_t{1U})},
      m_softwareWorkerCount{softwareWorkers == 0U
              ? std::min(kMaxDefaultSoftwareWorkers, std::max(kMinimumSoftwareWorkers, static_cast<std::size_t>(std::thread::hardware_concurrency() > kWorkerThreadOffset ? std::thread::hardware_concurrency() - kWorkerThreadOffset : kMinimumSoftwareWorkers)))
              : std::max(softwareWorkers, kMinimumSoftwareWorkers)}
{
    for (std::size_t index{0}; index < m_hardwareWorkerCount; ++index)
        m_hardwareWorkers.emplace_back([this] { run(DecodeDomain::HardwareSubmit); });
    for (std::size_t index{0}; index < m_softwareWorkerCount; ++index)
        m_softwareWorkers.emplace_back([this] { run(DecodeDomain::SoftwareCompute); });
}

DecodeScheduler::~DecodeScheduler()
{
    shutdown();
}

bool DecodeScheduler::enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain, DecodePriority priority)
{
    if (!strand || m_stopping.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard lock{domain == DecodeDomain::HardwareSubmit ? m_hardwareMutex : m_softwareMutex};
        WorkItem item{strand, priority, std::chrono::steady_clock::now()};
        if (domain == DecodeDomain::HardwareSubmit)
            m_hardwareQueue.push_back(std::move(item));
        else
            queueForPriorityLocked(priority).push_back(std::move(item));
    }
    if (domain == DecodeDomain::HardwareSubmit)
        m_hardwareCondition.notify_one();
    else
        m_softwareCondition.notify_one();
    return true;
}

bool DecodeScheduler::isWorkerThread() noexcept
{
    return t_isDecodeWorker;
}

DecodeSchedulerStats DecodeScheduler::stats() const
{
    DecodeSchedulerStats result{};
    std::vector<double> values{};
    {
        std::lock_guard lock{m_hardwareMutex};
        result.queuedHardware = m_hardwareQueue.size();
    }
    {
        std::lock_guard lock{m_softwareMutex};
        result.executedQuanta = m_executedQuanta;
        result.queuedSoftware = m_highQueue.size() + m_normalQueue.size() + m_lowQueue.size();
        values = m_waitSamples;
    }
    if (!values.empty())
    {
        const std::size_t index{std::min(values.size() - 1U, (values.size() * kP95Percentile) / kPercentScale)};
        std::nth_element(values.begin(), values.begin() + index, values.end());
        result.swQueueWaitP95Ms = values[index];
    }
    return result;
}

void DecodeScheduler::shutdown() noexcept
{
    {
        std::scoped_lock lock{m_hardwareMutex, m_softwareMutex};
        if (m_stopping.exchange(true, std::memory_order_acq_rel))
            return;
    }
    m_hardwareCondition.notify_all();
    m_softwareCondition.notify_all();
    for (std::thread& worker : m_hardwareWorkers)
        if (worker.joinable())
            worker.join();
    for (std::thread& worker : m_softwareWorkers)
        if (worker.joinable())
            worker.join();
    m_hardwareWorkers.clear();
    m_softwareWorkers.clear();
}

void DecodeScheduler::run(DecodeDomain domain)
{
    DecodeWorkerScope workerScope{};
    while (!m_stopping.load(std::memory_order_acquire))
    {
        WorkItem item{};
        {
            std::unique_lock lock{domain == DecodeDomain::HardwareSubmit ? m_hardwareMutex : m_softwareMutex};
            std::condition_variable& condition{domain == DecodeDomain::HardwareSubmit ? m_hardwareCondition : m_softwareCondition};
            condition.wait(lock, [this, domain] { return m_stopping.load(std::memory_order_acquire) || (domain == DecodeDomain::HardwareSubmit ? !m_hardwareQueue.empty() : (!m_highQueue.empty() || !m_normalQueue.empty() || !m_lowQueue.empty())); });
            if (m_stopping.load(std::memory_order_acquire))
                return;
            if (domain == DecodeDomain::HardwareSubmit)
            {
                // Focus can change after enqueue. Preserve FIFO within a tier
                // and service the oldest submission once it has aged.
                std::deque<WorkItem>::iterator next{m_hardwareQueue.begin()};
                if (!isAged(*next, std::chrono::steady_clock::now()))
                {
                    const auto focus{std::find_if(next, m_hardwareQueue.end(), [](const WorkItem& work) {
                        return work.m_strand->effectivePriority() == DecodePriority::High;
                    })};
                    if (focus != m_hardwareQueue.end())
                        next = focus;
                }
                item = std::move(*next);
                m_hardwareQueue.erase(next);
            }
            else
            {
                const std::chrono::steady_clock::time_point now{std::chrono::steady_clock::now()};
                takeSoftwareItemLocked(now, item);
                m_waitSamples.push_back(std::chrono::duration<double, std::milli>(now - item.m_enqueuedAt).count());
                if (m_waitSamples.size() > kP95WindowSize)
                    m_waitSamples.erase(m_waitSamples.begin());
            }
        }
        if (item.m_strand && item.m_strand->executeQuantum())
            enqueue(item.m_strand, domain, item.m_strand->effectivePriority());
        {
            std::lock_guard lock{m_softwareMutex};
            ++m_executedQuanta;
        }
    }
}

std::deque<DecodeScheduler::WorkItem>& DecodeScheduler::queueForPriorityLocked(DecodePriority priority)
{
    if (priority == DecodePriority::High)
        return m_highQueue;
    if (priority == DecodePriority::Low)
        return m_lowQueue;
    return m_normalQueue;
}

void DecodeScheduler::normalizeQueueLocked(std::deque<WorkItem>& queue, DecodePriority bucket)
{
    for (std::deque<WorkItem>::iterator iterator{queue.begin()}; iterator != queue.end();)
    {
        const DecodePriority current{iterator->m_strand ? iterator->m_strand->effectivePriority() : iterator->m_priority};
        iterator->m_priority = current;
        if (current == bucket)
        {
            ++iterator;
            continue;
        }
        WorkItem item{std::move(*iterator)};
        iterator = queue.erase(iterator);
        std::deque<WorkItem>& target{queueForPriorityLocked(current)};
        std::deque<WorkItem>::iterator position{target.begin()};
        while (position != target.end() && position->m_enqueuedAt <= item.m_enqueuedAt)
            ++position;
        target.insert(position, std::move(item));
    }
}

void DecodeScheduler::normalizeQueuesLocked()
{
    normalizeQueueLocked(m_highQueue, DecodePriority::High);
    normalizeQueueLocked(m_normalQueue, DecodePriority::Normal);
    normalizeQueueLocked(m_lowQueue, DecodePriority::Low);
}

bool DecodeScheduler::allNonEmptyQuotasExhaustedLocked() const
{
    bool hasQueued{false};
    if (!m_highQueue.empty())
    {
        hasQueued = true;
        if (m_highBudget > 0U)
            return false;
    }
    if (!m_normalQueue.empty())
    {
        hasQueued = true;
        if (m_normalBudget > 0U)
            return false;
    }
    if (!m_lowQueue.empty())
    {
        hasQueued = true;
        if (m_lowBudget > 0U)
            return false;
    }
    return hasQueued;
}

void DecodeScheduler::resetQuotasLocked()
{
    m_highBudget = kHighQueueQuota;
    m_normalBudget = kNormalQueueQuota;
    m_lowBudget = kLowQueueQuota;
    m_agingPromotionUsed = false;
}

bool DecodeScheduler::isAged(const WorkItem& item, std::chrono::steady_clock::time_point now)
{
    return std::chrono::duration<double, std::milli>(now - item.m_enqueuedAt).count() >= kAgingThresholdMs;
}

bool DecodeScheduler::takeSoftwareItemLocked(std::chrono::steady_clock::time_point now, WorkItem& item)
{
    normalizeQueuesLocked();
    if (allNonEmptyQuotasExhaustedLocked())
        resetQuotasLocked();

    // High tier: base High queue first; an aged Normal item is temporarily
    // promoted by exactly one level when the High queue has nothing ready.
    if (m_highBudget > 0U)
    {
        if (!m_highQueue.empty())
        {
            item = std::move(m_highQueue.front());
            m_highQueue.pop_front();
            --m_highBudget;
            ++m_highPickCount;
            return true;
        }
        if (!m_normalQueue.empty() && !m_agingPromotionUsed && isAged(m_normalQueue.front(), now))
        {
            item = std::move(m_normalQueue.front());
            m_normalQueue.pop_front();
            --m_highBudget;
            m_agingPromotionUsed = true;
            return true;
        }
    }

    // Normal tier: base Normal queue first; an aged Low item is promoted by
    // exactly one level and can never jump straight into the High tier.
    if (m_normalBudget > 0U)
    {
        const bool highHeadroom{m_highQueue.empty() || (m_highPickCount > m_lowPickCount * kHighToLowProtectionRatio + kAgingHighLowMargin)};
        if (highHeadroom && !m_agingPromotionUsed && !m_lowQueue.empty() && isAged(m_lowQueue.front(), now))
        {
            item = std::move(m_lowQueue.front());
            m_lowQueue.pop_front();
            --m_normalBudget;
            m_agingPromotionUsed = true;
            ++m_lowPickCount;
            return true;
        }
        if (!m_normalQueue.empty())
        {
            item = std::move(m_normalQueue.front());
            m_normalQueue.pop_front();
            --m_normalBudget;
            return true;
        }
    }

    if (m_lowBudget > 0U && !m_lowQueue.empty())
    {
        item = std::move(m_lowQueue.front());
        m_lowQueue.pop_front();
        --m_lowBudget;
        ++m_lowPickCount;
        return true;
    }

    // The budgets of every non-empty queue were exhausted while an empty
    // higher queue still kept tokens: reset immediately and retry once.
    resetQuotasLocked();
    if (!m_highQueue.empty())
    {
        item = std::move(m_highQueue.front());
        m_highQueue.pop_front();
        --m_highBudget;
        return true;
    }
    if (!m_normalQueue.empty())
    {
        item = std::move(m_normalQueue.front());
        m_normalQueue.pop_front();
        --m_normalBudget;
        return true;
    }
    if (!m_lowQueue.empty())
    {
        item = std::move(m_lowQueue.front());
        m_lowQueue.pop_front();
        --m_lowBudget;
        ++m_lowPickCount;
        return true;
    }
    return false;
}
} // namespace mymedia::engine
