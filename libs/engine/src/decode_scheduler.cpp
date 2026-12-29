#include "decode_scheduler.h"
#include "wait_samples.h"
#include <algorithm>
#include <cmath>

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::milliseconds kAudioPollInterval{5};
constexpr std::size_t kMinimumSoftwareWorkers{2U};
constexpr std::size_t kMaxDefaultSoftwareWorkers{8U};
constexpr std::size_t kHighQueueQuota{4U};
constexpr std::size_t kNormalQueueQuota{2U};
constexpr std::size_t kLowQueueQuota{1U};
constexpr double kAgingThresholdMs{60.0};
// Keep High ahead of 2 x Low even while aging promotions are active.
constexpr uint64_t kHighToLowProtectionRatio{2U};
constexpr uint64_t kAgingHighLowMargin{4U};
constexpr std::size_t kWorkerThreadOffset{2U};
thread_local DecodeDomain t_domain{DecodeDomain::SoftwareCompute};
thread_local bool t_isDecodeWorker{false};

void retireDecodeWorker(std::thread& worker) noexcept
{
    if (worker.joinable())
        worker.get_id() == std::this_thread::get_id() ? worker.detach() : worker.join();
}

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
    m_nextDomain.store(domain, std::memory_order_release);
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
    if (m_inFlightThread == std::this_thread::get_id())
        return;
    m_inFlightCondition.wait(lock, [this] { return m_inFlightThread == std::thread::id{}; });
    m_state.store(DecodeStrandState::Idle, std::memory_order_release);
}

bool DecodeStrand::executeQuantum()
{
    DecodeStrandState expected{DecodeStrandState::Queued};
    {
        std::lock_guard lock{m_inFlightMutex};
        if (m_closing || !m_state.compare_exchange_strong(expected, DecodeStrandState::Running, std::memory_order_acq_rel))
            return false;
        m_inFlightThread = std::this_thread::get_id();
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
    m_inFlightThread = {};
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

struct DecodeScheduler::State
{
    bool enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain, DecodePriority priority);
    DecodeSchedulerStats stats(std::chrono::steady_clock::time_point since) const;
    struct WorkItem
    {
        std::shared_ptr<DecodeStrand> m_strand{};
        DecodePriority m_priority{DecodePriority::Normal};
        std::chrono::steady_clock::time_point m_enqueuedAt{};
    };

    struct AudioWatch
    {
        std::weak_ptr<DecodeStrand> m_strand;
        std::function<void()> m_check;
    };
    void runAudio();
    std::mutex m_audioMutex{};
    std::condition_variable m_audioCondition{};
    std::deque<WorkItem> m_audioQueue{};
    std::vector<AudioWatch> m_audioWatches{};
    void run(DecodeDomain domain);
    std::deque<WorkItem>& queueForPriorityLocked(DecodePriority priority);
    void normalizeQueueLocked(std::deque<WorkItem>& queue, DecodePriority bucket);
    void normalizeQueuesLocked();
    bool allNonEmptyQuotasExhaustedLocked() const;
    void resetQuotasLocked();
    bool takeSoftwareItemLocked(std::chrono::steady_clock::time_point now, WorkItem& item);
    static bool isAged(const WorkItem& item, std::chrono::steady_clock::time_point now);
    mutable std::mutex m_hardwareMutex{};
    mutable std::mutex m_softwareMutex{};
    std::condition_variable m_hardwareCondition{};
    std::condition_variable m_softwareCondition{};
    std::deque<WorkItem> m_hardwareQueue{};
    std::deque<WorkItem> m_highQueue{};
    std::deque<WorkItem> m_normalQueue{};
    std::deque<WorkItem> m_lowQueue{};
    WaitSamples m_waitSamples{};
    WaitSamples m_hwWaitSamples{};
    std::atomic<uint64_t> m_executedQuanta{};
    std::size_t m_highBudget{kHighQueueQuota};
    std::size_t m_normalBudget{kNormalQueueQuota};
    std::size_t m_lowBudget{kLowQueueQuota};
    bool m_agingPromotionUsed{false};
    uint64_t m_highPickCount{0U};
    uint64_t m_lowPickCount{0U};
    std::atomic<bool> m_stopping{false};
};

DecodeScheduler::DecodeScheduler(std::size_t hardwareWorkers, std::size_t softwareWorkers)
    : m_state{std::make_shared<State>()}
{
    m_audioWorker = std::thread{[state = m_state] { state->runAudio(); }};
    const std::size_t hardwareWorkerCount{std::max(hardwareWorkers, std::size_t{1U})};
    const std::size_t softwareWorkerCount{softwareWorkers == 0U
              ? std::min(kMaxDefaultSoftwareWorkers, std::max(kMinimumSoftwareWorkers, static_cast<std::size_t>(std::thread::hardware_concurrency() > kWorkerThreadOffset ? std::thread::hardware_concurrency() - kWorkerThreadOffset : kMinimumSoftwareWorkers)))
              : std::max(softwareWorkers, kMinimumSoftwareWorkers)};
    for (std::size_t index{0}; index < hardwareWorkerCount; ++index)
        m_hardwareWorkers.emplace_back([state = m_state] { state->run(DecodeDomain::HardwareSubmit); });
    for (std::size_t index{0}; index < softwareWorkerCount; ++index)
        m_softwareWorkers.emplace_back([state = m_state] { state->run(DecodeDomain::SoftwareCompute); });
}

DecodeScheduler::~DecodeScheduler()
{
    shutdown();
}

bool DecodeScheduler::enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain, DecodePriority priority)
{
    return m_state->enqueue(strand, domain, priority);
}

bool DecodeScheduler::State::enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain, DecodePriority priority)
{
    if (domain == DecodeDomain::Audio)
    {
        std::lock_guard lock{m_audioMutex};
        if (!strand || m_stopping)
            return false;
        m_audioQueue.push_back({strand, priority, std::chrono::steady_clock::now()});
        m_audioCondition.notify_one();
        return true;
    }
    if (!strand || m_stopping.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard lock{domain == DecodeDomain::HardwareSubmit ? m_hardwareMutex : m_softwareMutex};
        if (m_stopping)
            return false;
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

DecodeDomain DecodeScheduler::currentDomain() noexcept { return t_domain; }

bool DecodeScheduler::isWorkerThread() noexcept
{
    return t_isDecodeWorker;
}

DecodeSchedulerStats DecodeScheduler::stats(std::chrono::steady_clock::time_point since) const
{
    return m_state->stats(since);
}

double DecodeScheduler::hwQueueWaitP95Ms() const
{
    return stats().hwQueueWaitP95Ms;
}

void DecodeScheduler::watchAudio(const std::shared_ptr<DecodeStrand>& strand, std::function<void()> check)
{
    std::lock_guard lock{m_state->m_audioMutex};
    m_state->m_audioWatches.push_back({strand, std::move(check)});
    m_state->m_audioCondition.notify_one();
}

void DecodeScheduler::State::runAudio()
{
    DecodeWorkerScope workerScope{};
    t_domain = DecodeDomain::Audio;
    using Clock = std::chrono::steady_clock;
    Clock::time_point next{Clock::now()};
    std::vector<AudioWatch> watches{};
    while (!m_stopping)
    {
        std::unique_lock lock{m_audioMutex};
        if (m_audioWatches.empty())
            m_audioCondition.wait(lock, [this] { return m_stopping || !m_audioQueue.empty() || !m_audioWatches.empty(); });
        else
            m_audioCondition.wait_until(lock, next, [this] { return m_stopping || !m_audioQueue.empty(); });
        if (m_stopping)
            return;
        if (Clock::now() >= next)
        {
            next = Clock::now() + kAudioPollInterval;
            m_audioWatches.erase(std::remove_if(m_audioWatches.begin(), m_audioWatches.end(),
                [](const AudioWatch& watch) { return watch.m_strand.expired(); }), m_audioWatches.end());
            watches = m_audioWatches;
            lock.unlock();
            for (const AudioWatch& watch : watches)
                watch.m_check();
            continue;
        }
        if (m_audioQueue.empty())
            continue;
        WorkItem item{std::move(m_audioQueue.front())};
        m_audioQueue.pop_front();
        lock.unlock();
        if (item.m_strand->executeQuantum())
            enqueue(item.m_strand, DecodeDomain::Audio, DecodePriority::High);
        ++m_executedQuanta;
    }
}

DecodeSchedulerStats DecodeScheduler::State::stats(std::chrono::steady_clock::time_point since) const
{
    DecodeSchedulerStats result{};
    {
        std::lock_guard lock{m_hardwareMutex};
        result.queuedHardware = m_hardwareQueue.size();
    }
    {
        std::lock_guard lock{m_softwareMutex};
        result.executedQuanta = m_executedQuanta;
        result.queuedSoftware = m_highQueue.size() + m_normalQueue.size() + m_lowQueue.size();
    }
    result.hwQueueWaitP95Ms = m_hwWaitSamples.p95Ms(since);
    result.swQueueWaitP95Ms = m_waitSamples.p95Ms(since);
    return result;
}

void DecodeScheduler::shutdown() noexcept
{
    {
        std::scoped_lock lock{m_state->m_hardwareMutex, m_state->m_softwareMutex, m_state->m_audioMutex};
        if (m_state->m_stopping.exchange(true, std::memory_order_acq_rel))
            return;
    }
    m_state->m_audioCondition.notify_all();
    m_state->m_hardwareCondition.notify_all();
    m_state->m_softwareCondition.notify_all();
    retireDecodeWorker(m_audioWorker);
    for (std::thread& worker : m_hardwareWorkers)
        retireDecodeWorker(worker);
    for (std::thread& worker : m_softwareWorkers)
        retireDecodeWorker(worker);
    m_hardwareWorkers.clear();
    m_softwareWorkers.clear();
}

void DecodeScheduler::State::run(DecodeDomain domain)
{
    DecodeWorkerScope workerScope{};
    t_domain = domain;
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
                m_hwWaitSamples.record(item.m_enqueuedAt, std::chrono::steady_clock::now());
            }
            else
            {
                const std::chrono::steady_clock::time_point now{std::chrono::steady_clock::now()};
                takeSoftwareItemLocked(now, item);
                m_waitSamples.record(item.m_enqueuedAt, now);
            }
        }
        if (item.m_strand && item.m_strand->executeQuantum())
            enqueue(item.m_strand, item.m_strand->m_nextDomain.load(), item.m_strand->effectivePriority());
        ++m_executedQuanta;
    }
}

std::deque<DecodeScheduler::State::WorkItem>& DecodeScheduler::State::queueForPriorityLocked(DecodePriority priority)
{
    if (priority == DecodePriority::High)
        return m_highQueue;
    if (priority == DecodePriority::Low)
        return m_lowQueue;
    return m_normalQueue;
}

void DecodeScheduler::State::normalizeQueueLocked(std::deque<WorkItem>& queue, DecodePriority bucket)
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

void DecodeScheduler::State::normalizeQueuesLocked()
{
    normalizeQueueLocked(m_highQueue, DecodePriority::High);
    normalizeQueueLocked(m_normalQueue, DecodePriority::Normal);
    normalizeQueueLocked(m_lowQueue, DecodePriority::Low);
}

bool DecodeScheduler::State::allNonEmptyQuotasExhaustedLocked() const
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

void DecodeScheduler::State::resetQuotasLocked()
{
    m_highBudget = kHighQueueQuota;
    m_normalBudget = kNormalQueueQuota;
    m_lowBudget = kLowQueueQuota;
    m_agingPromotionUsed = false;
}

bool DecodeScheduler::State::isAged(const WorkItem& item, std::chrono::steady_clock::time_point now)
{
    return std::chrono::duration<double, std::milli>(now - item.m_enqueuedAt).count() >= kAgingThresholdMs;
}

bool DecodeScheduler::State::takeSoftwareItemLocked(std::chrono::steady_clock::time_point now, WorkItem& item)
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
