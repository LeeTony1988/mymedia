#include "decode_scheduler.h"
#include "wait_samples.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::milliseconds kAudioPollInterval{5};
constexpr std::size_t kNoDemuxWorkers{0U};
constexpr std::size_t kMinimumSoftwareWorkers{2U};
// Leave room for the driver threads on both the decode and presentation
// devices. An explicit software worker count still takes precedence.
constexpr std::size_t kMaxDefaultSoftwareWorkers{6U};
constexpr std::size_t kHighQueueQuota{4U};
constexpr std::size_t kNormalQueueQuota{2U};
constexpr std::size_t kLowQueueQuota{1U};
constexpr double kHwAgingThresholdMs{16.0};
constexpr double kSwAgingThresholdMs{60.0};
// Keep High ahead of 2 x Low even while aging promotions are active.
constexpr uint64_t kHighToLowProtectionRatio{2U};
constexpr uint64_t kAgingHighLowMargin{4U};
constexpr std::size_t kWorkerThreadOffset{2U};

using Clock = std::chrono::steady_clock;

void invokeSafely(const std::function<void()>& callback) noexcept
{
    try
    {
        if (callback)
            callback();
    }
    catch (...)
    {
        std::fputs("Decode callback failed\n", stderr);
    }
}
} // namespace

DecodeStrand::DecodeStrand(Quantum quantum)
{
    setQuantum(std::move(quantum));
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
                if (!m_closing && scheduler.enqueue(shared_from_this(), domain))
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

void DecodeStrand::setUrgent(bool urgent) noexcept
{
    m_urgent.store(urgent, std::memory_order_release);
}

bool DecodeStrand::urgent() const noexcept
{
    return m_urgent.load(std::memory_order_acquire);
}

void DecodeStrand::setQuantum(Quantum quantum)
{
    std::shared_ptr<const Quantum> next{};
    if (quantum)
        next = std::make_shared<const Quantum>(std::move(quantum));
    std::lock_guard lock{m_inFlightMutex};
    m_quantum.swap(next);
}

DecodeStrandState DecodeStrand::state() const noexcept
{
    return m_state.load(std::memory_order_acquire);
}

void DecodeStrand::closeAsync(std::function<void()> onClosed) noexcept
{
    {
        std::lock_guard lock{m_inFlightMutex};
        if (m_closing.exchange(true, std::memory_order_acq_rel))
            return;
        if (m_inFlightThread != ThreadId{})
        {
            m_onClosed = std::move(onClosed);
            return;
        }
        m_state.store(DecodeStrandState::Idle, std::memory_order_release);
        if (!onClosed)
            return;
        m_completionThread = std::this_thread::get_id();
    }
    // The inline callback may release the caller's last strand reference.
    const std::shared_ptr<DecodeStrand> keepAlive{weak_from_this().lock()};
    completeClose(onClosed);
}

void DecodeStrand::close() noexcept
{
    closeAsync();
    std::unique_lock lock{m_inFlightMutex};
    const ThreadId self{std::this_thread::get_id()};
    if (m_inFlightThread == self || m_completionThread == self)
        return;
    m_inFlightCondition.wait(lock, [this] {
        return m_inFlightThread == ThreadId{} && m_completionThread == ThreadId{};
    });
}

bool DecodeStrand::executeQuantum()
{
    std::shared_ptr<const Quantum> quantum{};
    {
        std::lock_guard lock{m_inFlightMutex};
        if (m_closing || m_state.load(std::memory_order_acquire) != DecodeStrandState::Queued)
            return false;
        // Consume this boost before publishing Running. A control wake that
        // reschedules the running strand must keep its boost for the next pick.
        m_controlBoost.store(false, std::memory_order_release);
        m_state.store(DecodeStrandState::Running, std::memory_order_release);
        m_inFlightThread = std::this_thread::get_id();
        quantum = m_quantum;
    }
    if (quantum)
        invokeSafely(*quantum);

    std::function<void()> onClosed{};
    {
        std::lock_guard lock{m_inFlightMutex};
        m_inFlightThread = {};
        if (!m_closing)
        {
            DecodeStrandState expected{DecodeStrandState::Running};
            if (m_state.compare_exchange_strong(expected, DecodeStrandState::Idle, std::memory_order_acq_rel))
                return false;
            m_state.store(DecodeStrandState::Queued, std::memory_order_release);
            return true;
        }
        m_state.store(DecodeStrandState::Idle, std::memory_order_release);
        onClosed = std::move(m_onClosed);
        if (onClosed)
            m_completionThread = std::this_thread::get_id();
    }
    completeClose(onClosed);
    return false;
}

void DecodeStrand::completeClose(const std::function<void()>& onClosed) noexcept
{
    if (onClosed)
    {
        // A synchronous closer may retire objects borrowed by the callback.
        // Allow the callback itself to re-enter close without self-waiting.
        invokeSafely(onClosed);
        std::lock_guard lock{m_inFlightMutex};
        m_completionThread = {};
    }
    m_inFlightCondition.notify_all();
}

struct DecodeScheduler::State final : ThreadManager::GroupHandle::Ticket, std::enable_shared_from_this<State>
{
    struct WorkItem
    {
        std::shared_ptr<DecodeStrand> m_strand{};
        Clock::time_point m_enqueuedAt{};
    };

    struct VideoQueue
    {
        ThreadManager::GroupHandle m_group;
        std::mutex m_mutex{};
        std::deque<WorkItem> m_items{};
        WaitSamples m_waitSamples{};
        bool m_servedUrgentFocus{};
    };

    struct AudioWatch
    {
        std::weak_ptr<DecodeStrand> m_strand;
        std::function<void()> m_check;
        std::atomic<bool> m_active{true};
    };

    explicit State(std::shared_ptr<ThreadManager> threads)
        : m_ownsThreads{!threads},
          m_threads{threads ? std::move(threads) : std::make_shared<ThreadManager>(
              ElasticGroupConfig{kNoDemuxWorkers, kNoDemuxWorkers})},
          m_hardware{m_threads->group(ThreadRole::DecodeHw)},
          m_software{m_threads->group(ThreadRole::DecodeSw)},
          m_audioGroup{m_threads->group(ThreadRole::DecodeAudio)}
    {
    }

    using Iterator = std::deque<WorkItem>::iterator;
    bool enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain);
    void dispatch() override;
    void execute(const std::shared_ptr<DecodeStrand>& strand);
    Iterator selectLocked(VideoQueue& queue, Clock::time_point now);
    Iterator selectSoftwareLocked(Iterator high, Iterator normal, Iterator low, Clock::time_point now);
    bool scheduleAudioLocked();
    void runAudio();

    const bool m_ownsThreads;
    std::shared_ptr<ThreadManager> m_threads;
    VideoQueue m_hardware;
    VideoQueue m_software;
    ThreadManager::GroupHandle m_audioGroup;
    std::mutex m_audioMutex{};
    std::condition_variable m_audioCondition{};
    std::deque<std::shared_ptr<DecodeStrand>> m_audioQueue{};
    std::vector<std::shared_ptr<AudioWatch>> m_audioWatches{};
    bool m_audioScheduled{};
    std::atomic<uint64_t> m_executedQuanta{};
    std::size_t m_highBudget{kHighQueueQuota};
    std::size_t m_normalBudget{kNormalQueueQuota};
    std::size_t m_lowBudget{kLowQueueQuota};
    bool m_agingPromotionUsed{};
    uint64_t m_highPickCount{};
    uint64_t m_lowPickCount{};
    std::atomic<bool> m_stopping{};
};

DecodeScheduler::DecodeScheduler(std::size_t hardwareWorkers, std::size_t softwareWorkers)
    : DecodeScheduler{nullptr, hardwareWorkers, softwareWorkers}
{
}

DecodeScheduler::DecodeScheduler(std::shared_ptr<ThreadManager> threads, std::size_t hardwareWorkers,
                                 std::size_t softwareWorkers)
    : m_state{std::make_shared<State>(std::move(threads))}
{
    const std::size_t cores{ThreadManager::hardwareConcurrency()};
    const std::size_t available{cores > kWorkerThreadOffset ? cores - kWorkerThreadOffset : kMinimumSoftwareWorkers};
    const std::size_t hardwareCount{std::max(hardwareWorkers, kSingleWorker)};
    const std::size_t softwareCount{softwareWorkers == 0U
        ? std::clamp(available, kMinimumSoftwareWorkers, kMaxDefaultSoftwareWorkers)
        : std::max(softwareWorkers, kMinimumSoftwareWorkers)};
    ThreadManager& manager{*m_state->m_threads};
    if (!manager.configureFixed(ThreadRole::DecodeHw, {hardwareCount, ThreadPriority::AboveNormal, true})
        || !manager.configureFixed(ThreadRole::DecodeSw, {softwareCount, ThreadPriority::Normal, true})
        || !manager.configureFixed(ThreadRole::DecodeAudio, {kSingleWorker, ThreadPriority::AboveNormal, true}))
        throw std::runtime_error{"Cannot configure decode worker groups"};
}

DecodeScheduler::~DecodeScheduler()
{
    shutdown();
}

DecodeDomain DecodeScheduler::currentDomain() noexcept
{
    switch (ThreadManager::currentRole())
    {
    case ThreadRole::DecodeHw: return DecodeDomain::HardwareSubmit;
    case ThreadRole::DecodeAudio: return DecodeDomain::Audio;
    case ThreadRole::DecodeSw:
    default: return DecodeDomain::SoftwareCompute;
    }
}

bool DecodeScheduler::isWorkerThread() noexcept
{
    const ThreadRole role{ThreadManager::currentRole()};
    return role == ThreadRole::DecodeHw || role == ThreadRole::DecodeSw || role == ThreadRole::DecodeAudio;
}

DecodeSchedulerStats DecodeScheduler::stats() const
{
    DecodeSchedulerStats result{};
    {
        std::lock_guard lock{m_state->m_hardware.m_mutex};
        result.queuedHardware = m_state->m_hardware.m_items.size();
    }
    {
        std::lock_guard lock{m_state->m_software.m_mutex};
        result.queuedSoftware = m_state->m_software.m_items.size();
    }
    result.executedQuanta = m_state->m_executedQuanta.load(std::memory_order_relaxed);
    result.hwQueueWaitP95Ms = m_state->m_hardware.m_waitSamples.p95Ms();
    result.swQueueWaitP95Ms = m_state->m_software.m_waitSamples.p95Ms();
    return result;
}

double DecodeScheduler::hwQueueWaitP95Ms() const
{
    return m_state->m_hardware.m_waitSamples.p95Ms();
}

bool DecodeScheduler::shutdown(std::chrono::milliseconds timeout) noexcept
try
{
    const Clock::time_point deadline{Clock::now() + timeout};
    std::deque<State::WorkItem> hardware{};
    std::deque<State::WorkItem> software{};
    std::deque<std::shared_ptr<DecodeStrand>> audio{};
    std::vector<std::shared_ptr<State::AudioWatch>> watches{};
    {
        std::scoped_lock lock{m_state->m_hardware.m_mutex, m_state->m_software.m_mutex, m_state->m_audioMutex};
        m_state->m_stopping.store(true);
        hardware.swap(m_state->m_hardware.m_items);
        software.swap(m_state->m_software.m_items);
        audio.swap(m_state->m_audioQueue);
        watches.swap(m_state->m_audioWatches);
        for (const std::shared_ptr<State::AudioWatch>& watch : watches)
            watch->m_active.store(false, std::memory_order_release);
    }
    m_state->m_audioCondition.notify_all();
    for (const State::WorkItem& item : hardware)
        item.m_strand->closeAsync();
    for (const State::WorkItem& item : software)
        item.m_strand->closeAsync();
    for (const std::shared_ptr<DecodeStrand>& strand : audio)
        strand->closeAsync();

    const auto remaining{[deadline] {
        return std::max(std::chrono::milliseconds::zero(),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()));
    }};
    bool stopped{true};
    for (const ThreadRole role : {ThreadRole::DecodeHw, ThreadRole::DecodeSw, ThreadRole::DecodeAudio})
        stopped = m_state->m_threads->shutdownGroup(role, remaining()) && stopped;
    if (m_state->m_ownsThreads)
        stopped = m_state->m_threads->shutdownAll(remaining()) && stopped;
    return stopped;
}
catch (...)
{
    return false;
}

bool DecodeScheduler::enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain)
try
{
    return m_state->enqueue(strand, domain);
}
catch (...)
{
    // Let schedule() restore Idle after a queue allocation failure.
    return false;
}

bool DecodeScheduler::State::enqueue(const std::shared_ptr<DecodeStrand>& strand, DecodeDomain domain)
{
    if (!strand)
        return false;
    if (domain == DecodeDomain::Audio)
    {
        std::lock_guard lock{m_audioMutex};
        if (m_stopping)
            return false;
        m_audioQueue.push_back(strand);
        if (scheduleAudioLocked())
            return true;
        m_audioQueue.pop_back();
        return false;
    }

    // Tickets represent runnable slots. Pick the strand only when a worker
    // starts, so changes to control, urgency and focus take effect in queue.
    VideoQueue& queue{domain == DecodeDomain::HardwareSubmit ? m_hardware : m_software};
    std::lock_guard lock{queue.m_mutex};
    if (m_stopping)
        return false;
    queue.m_items.push_back({strand, Clock::now()});
    if (queue.m_group.submitTicket(shared_from_this()))
        return true;
    queue.m_items.pop_back();
    return false;
}

void DecodeScheduler::State::dispatch()
{
    const DecodeDomain domain{currentDomain()};
    if (domain == DecodeDomain::Audio)
    {
        runAudio();
        return;
    }

    VideoQueue& queue{domain == DecodeDomain::HardwareSubmit ? m_hardware : m_software};
    WorkItem item{};
    {
        std::lock_guard lock{queue.m_mutex};
        if (m_stopping || queue.m_items.empty())
            return;
        const Clock::time_point now{Clock::now()};
        const Iterator next{selectLocked(queue, now)};
        item = std::move(*next);
        queue.m_items.erase(next);
        queue.m_waitSamples.record(item.m_enqueuedAt, now);
    }
    execute(item.m_strand);
}

void DecodeScheduler::State::execute(const std::shared_ptr<DecodeStrand>& strand)
{
    if (strand->executeQuantum() && !enqueue(strand, strand->m_nextDomain.load(std::memory_order_acquire)))
        strand->closeAsync();
    m_executedQuanta.fetch_add(1U, std::memory_order_relaxed);
}

DecodeScheduler::State::Iterator DecodeScheduler::State::selectLocked(VideoQueue& queue, Clock::time_point now)
{
    const Iterator end{queue.m_items.end()};
    Iterator high{end};
    Iterator normal{end};
    Iterator low{end};
    Iterator urgent{end};
    DecodePriority urgentPriority{DecodePriority::Low};
    for (Iterator item{queue.m_items.begin()}; item != end; ++item)
    {
        const DecodeStrand& strand{*item->m_strand};
        if (strand.m_controlBoost.load(std::memory_order_acquire))
            return item;
        const DecodePriority priority{strand.m_priority.load(std::memory_order_acquire)};
        if (strand.urgent() && (urgent == end || priority < urgentPriority))
        {
            urgent = item;
            urgentPriority = priority;
        }
        Iterator& first{priority == DecodePriority::High ? high : priority == DecodePriority::Normal ? normal : low};
        if (first == end)
            first = item;
    }

    // A continuous stream of empty rings must not starve an older submission.
    // Without urgency the software quotas already guarantee regular service.
    const bool hardware{&queue == &m_hardware};
    const double ageMs{std::chrono::duration<double, std::milli>{now - queue.m_items.front().m_enqueuedAt}.count()};
    const double thresholdMs{hardware ? kHwAgingThresholdMs : kSwAgingThresholdMs};
    if ((hardware || urgent != end) && ageMs >= thresholdMs)
    {
        // Bound both directions of starvation: while the oldest item is
        // overdue, every other pick still serves an empty focus route.
        if (urgent != end && urgentPriority == DecodePriority::High && !queue.m_servedUrgentFocus)
        {
            queue.m_servedUrgentFocus = true;
            return urgent;
        }
        queue.m_servedUrgentFocus = false;
        return queue.m_items.begin();
    }
    queue.m_servedUrgentFocus = false;
    if (urgent != end)
        return urgent;
    if (hardware)
        return high != end ? high : normal != end ? normal : low;
    return selectSoftwareLocked(high, normal, low, now);
}

DecodeScheduler::State::Iterator DecodeScheduler::State::selectSoftwareLocked(
    Iterator high, Iterator normal, Iterator low, Clock::time_point now)
{
    const Iterator end{m_software.m_items.end()};
    if ((high == end || !m_highBudget) && (normal == end || !m_normalBudget) && (low == end || !m_lowBudget))
    {
        m_highBudget = kHighQueueQuota;
        m_normalBudget = kNormalQueueQuota;
        m_lowBudget = kLowQueueQuota;
        m_agingPromotionUsed = false;
    }

    const auto aged{[now](Iterator item) {
        return std::chrono::duration<double, std::milli>{now - item->m_enqueuedAt}.count() >= kSwAgingThresholdMs;
    }};
    if (m_highBudget)
    {
        if (high != end)
        {
            --m_highBudget;
            ++m_highPickCount;
            return high;
        }
        if (normal != end && !m_agingPromotionUsed && aged(normal))
        {
            --m_highBudget;
            m_agingPromotionUsed = true;
            return normal;
        }
    }
    if (m_normalBudget)
    {
        const bool highHeadroom{high == end || m_highPickCount > m_lowPickCount * kHighToLowProtectionRatio + kAgingHighLowMargin};
        if (highHeadroom && !m_agingPromotionUsed && low != end && aged(low))
        {
            --m_normalBudget;
            m_agingPromotionUsed = true;
            ++m_lowPickCount;
            return low;
        }
        if (normal != end)
        {
            --m_normalBudget;
            return normal;
        }
    }
    --m_lowBudget;
    ++m_lowPickCount;
    return low;
}

bool DecodeScheduler::State::scheduleAudioLocked()
{
    if (!m_audioScheduled)
        m_audioScheduled = m_audioGroup.submitTicket(shared_from_this());
    else
        m_audioCondition.notify_one();
    return m_audioScheduled;
}

bool DecodeScheduler::watchAudio(const std::shared_ptr<DecodeStrand>& strand, std::function<void()> check) noexcept
try
{
    if (!strand || !check)
        return false;
    auto watch{std::make_shared<State::AudioWatch>()};
    watch->m_strand = strand;
    watch->m_check = std::move(check);
    std::lock_guard lock{m_state->m_audioMutex};
    if (m_state->m_stopping)
        return false;
    for (std::shared_ptr<State::AudioWatch>& current : m_state->m_audioWatches)
    {
        if (current->m_strand.lock() == strand)
        {
            current->m_active.store(false, std::memory_order_release);
            current.swap(watch);
            return true;
        }
    }
    m_state->m_audioWatches.push_back(watch);
    if (m_state->scheduleAudioLocked())
        return true;
    m_state->m_audioWatches.pop_back();
    return false;
}
catch (...)
{
    return false;
}

void DecodeScheduler::unwatchAudio(const std::shared_ptr<DecodeStrand>& strand) noexcept
{
    std::shared_ptr<State::AudioWatch> retired{};
    std::lock_guard lock{m_state->m_audioMutex};
    for (std::shared_ptr<State::AudioWatch>& watch : m_state->m_audioWatches)
    {
        if (watch->m_strand.lock() == strand)
        {
            watch->m_active.store(false, std::memory_order_release);
            retired.swap(watch);
            watch.swap(m_state->m_audioWatches.back());
            m_state->m_audioWatches.pop_back();
            m_state->m_audioCondition.notify_one();
            return;
        }
    }
}

void DecodeScheduler::State::runAudio()
{
    Clock::time_point next{};
    std::vector<std::shared_ptr<AudioWatch>> watches{};
    std::unique_lock lock{m_audioMutex};
    while (!m_stopping && m_audioGroup.canContinue())
    {
        if (m_audioQueue.empty())
        {
            if (m_audioWatches.empty())
                break;
            if (Clock::now() < next)
            {
                m_audioCondition.wait_until(lock, next);
                continue;
            }
        }
        if (!m_audioWatches.empty() && Clock::now() >= next)
        {
            next = Clock::now() + kAudioPollInterval;
            // Pin callbacks through pruning so their captures retire unlocked.
            watches = m_audioWatches;
            m_audioWatches.erase(std::remove_if(m_audioWatches.begin(), m_audioWatches.end(),
                [](const std::shared_ptr<AudioWatch>& watch) { return watch->m_strand.expired(); }), m_audioWatches.end());
            lock.unlock();
            for (const std::shared_ptr<AudioWatch>& watch : watches)
            {
                if (m_stopping || !m_audioGroup.canContinue())
                    break;
                if (watch->m_active.load(std::memory_order_acquire) && !watch->m_strand.expired())
                    invokeSafely(watch->m_check);
            }
            watches.clear();
            lock.lock();
        }
        if (m_stopping || m_audioQueue.empty())
            continue;
        std::shared_ptr<DecodeStrand> strand{std::move(m_audioQueue.front())};
        m_audioQueue.pop_front();
        lock.unlock();
        execute(strand);
        strand.reset();
        lock.lock();
    }
    m_audioScheduled = false;
}
} // namespace mymedia::engine
