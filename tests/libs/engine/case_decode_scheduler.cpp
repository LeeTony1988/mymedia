#include <gtest/gtest.h>
#include "decode_scheduler.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using mymedia::engine::DecodeDomain;
using mymedia::engine::DecodePriority;
using mymedia::engine::DecodeScheduler;
using mymedia::engine::DecodeSchedulerStats;
using mymedia::engine::DecodeStrand;
using mymedia::engine::DecodeStrandState;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kSingleWorker{1U};
constexpr std::size_t kHardwareWorkerCount{2U};
constexpr std::size_t kSoftwareWorkerCount{2U};
constexpr std::size_t kHardwareQuantaCount{10U};
constexpr std::chrono::milliseconds kSoftwareQuantumDuration{120ms};
constexpr double kHardwareIsolationLimitMs{40.0};
constexpr std::chrono::milliseconds kStartWaitTimeout{2000ms};
constexpr std::chrono::milliseconds kCompletionWaitTimeout{2000ms};

constexpr std::size_t kProducerThreads{8U};
constexpr std::size_t kNotificationsPerThread{100U};
constexpr std::size_t kTotalNotifications{kProducerThreads * kNotificationsPerThread};
constexpr std::chrono::microseconds kSerializationQuantumWork{100us};
constexpr std::chrono::milliseconds kSerializationWaitTimeout{10000ms};

constexpr std::size_t kHighPriorityStrands{8U};
constexpr std::size_t kNormalPriorityStrands{4U};
constexpr std::size_t kLowPriorityStrands{5U};
constexpr std::chrono::milliseconds kPriorityQuantumWork{5ms};
constexpr std::chrono::milliseconds kPriorityRunDuration{900ms};
constexpr std::chrono::microseconds kAgingThresholdUs{60000};
constexpr std::chrono::microseconds kMaxAllowedLowWaitUs{250000};
constexpr double kHighToLowMinimumRatio{2.0};
constexpr std::chrono::milliseconds kPriorityStopGrace{100ms};

constexpr std::chrono::milliseconds kInFlightQuantumDuration{30ms};
constexpr std::chrono::milliseconds kCloseWaitMinimum{10ms};
constexpr std::chrono::milliseconds kCloseWaitTimeout{2000ms};
constexpr std::chrono::milliseconds kAfterCloseObservation{80ms};

template <typename Predicate>
bool waitFor(std::mutex& mutex, std::condition_variable& condition, std::chrono::milliseconds timeout, Predicate predicate)
{
    std::unique_lock lock{mutex};
    return condition.wait_for(lock, timeout, std::move(predicate));
}

int64_t nowMicroseconds()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

void updatePeak(std::atomic<int>& peak, int value)
{
    int observed{peak.load(std::memory_order_acquire)};
    while (value > observed && !peak.compare_exchange_weak(observed, value, std::memory_order_acq_rel))
    {
    }
}

void updatePeak(std::atomic<int64_t>& peak, int64_t value)
{
    int64_t observed{peak.load(std::memory_order_acquire)};
    while (value > observed && !peak.compare_exchange_weak(observed, value, std::memory_order_acq_rel))
    {
    }
}

struct PriorityProbe
{
    DecodePriority m_priority{DecodePriority::Normal};
    std::atomic<uint64_t> m_executions{0};
    std::atomic<int64_t> m_maxWaitUs{0};
    std::atomic<uint64_t> m_waitsAtOrAboveAgingUs{0};
    std::atomic<int64_t> m_nextEnqueueUs{0};
    std::shared_ptr<DecodeStrand> m_strand{};
};

TEST(DecodeSchedulerTest, AudioProgressesWhileHardwareQueueIsBlockedAndWaitIsSampled)
{
    std::promise<void> started{};
    std::promise<void> resume{};
    std::promise<DecodeDomain> audioDone{};
    std::promise<void> hwDone{};
    auto blocker{std::make_shared<DecodeStrand>([&] {
        started.set_value();
        resume.get_future().wait_for(kCloseWaitTimeout);
    })};
    auto hw{std::make_shared<DecodeStrand>([&] { hwDone.set_value(); })};
    auto audio{std::make_shared<DecodeStrand>([&] { audioDone.set_value(DecodeScheduler::currentDomain()); })};
    DecodeScheduler scheduler{kSingleWorker, kSoftwareWorkerCount};
    ASSERT_TRUE(blocker->notifyWorkAvailable(scheduler, DecodeDomain::HardwareSubmit, DecodePriority::High));
    ASSERT_EQ(started.get_future().wait_for(kStartWaitTimeout), std::future_status::ready);
    ASSERT_TRUE(hw->notifyWorkAvailable(scheduler, DecodeDomain::HardwareSubmit, DecodePriority::High));
    ASSERT_TRUE(audio->notifyWorkAvailable(scheduler, DecodeDomain::Audio, DecodePriority::High));
    std::future<DecodeDomain> ran{audioDone.get_future()};
    ASSERT_EQ(ran.wait_for(kSoftwareQuantumDuration), std::future_status::ready);
    EXPECT_EQ(ran.get(), DecodeDomain::Audio);
    std::this_thread::sleep_for(kInFlightQuantumDuration);
    resume.set_value();
    ASSERT_EQ(hwDone.get_future().wait_for(kCompletionWaitTimeout), std::future_status::ready);
    EXPECT_GE(scheduler.hwQueueWaitP95Ms(), kCloseWaitMinimum.count());
    const Clock::time_point nextSample{Clock::now()};
    EXPECT_DOUBLE_EQ(scheduler.stats(nextSample).hwQueueWaitP95Ms, 0.0);
    EXPECT_GE(scheduler.hwQueueWaitP95Ms(), kCloseWaitMinimum.count());
}

TEST(DecodeSchedulerTest, HardwareAndSoftwareDomainsArePhysicallyIsolated)
{
    std::mutex mutex{};
    std::condition_variable condition{};

    std::atomic<int> softwareStarted{0};
    std::atomic<int> softwareFinished{0};
    std::atomic<int> hardwareFinished{0};
    std::vector<std::shared_ptr<DecodeStrand>> softwareStrands{};
    DecodeScheduler scheduler{kHardwareWorkerCount, kSoftwareWorkerCount};
    softwareStrands.reserve(2U);
    for (std::size_t index{0}; index < 2U; ++index)
    {
        auto strand{std::make_shared<DecodeStrand>()};
        strand->setQuantum([&] {
            softwareStarted.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard lock{mutex};
                condition.notify_all();
            }
            // Windows timer granularity can expire a single sleep early.
            // Occupy the software workers for the full measured interval.
            const Clock::time_point deadline{Clock::now() + kSoftwareQuantumDuration};
            {
                std::unique_lock lock{mutex};
                while (Clock::now() < deadline)
                    condition.wait_until(lock, deadline);
            }
            softwareFinished.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard lock{mutex};
                condition.notify_all();
            }
        });
        softwareStrands.push_back(strand);
    }
    const Clock::time_point softwareStart{Clock::now()};
    for (const auto& strand : softwareStrands)
        ASSERT_TRUE(strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
    ASSERT_TRUE(waitFor(mutex, condition, kStartWaitTimeout, [&] { return softwareStarted.load() == 2; }));
    EXPECT_EQ(softwareFinished.load(), 0);

    const Clock::time_point hardwareStart{Clock::now()};
    std::vector<std::shared_ptr<DecodeStrand>> hardwareStrands{};
    hardwareStrands.reserve(kHardwareQuantaCount);
    for (std::size_t index{0}; index < kHardwareQuantaCount; ++index)
    {
        auto strand{std::make_shared<DecodeStrand>()};
        strand->setQuantum([&] {
            hardwareFinished.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard lock{mutex};
                condition.notify_all();
            }
        });
        hardwareStrands.push_back(strand);
        ASSERT_TRUE(strand->notifyWorkAvailable(scheduler, DecodeDomain::HardwareSubmit, DecodePriority::Normal));
    }
    const bool hardwareDone{waitFor(mutex, condition, kCompletionWaitTimeout, [&] { return hardwareFinished.load() == static_cast<int>(kHardwareQuantaCount); })};
    const double hardwareElapsedMs{std::chrono::duration<double, std::milli>(Clock::now() - hardwareStart).count()};
    ASSERT_TRUE(hardwareDone) << "Hardware domain failed to complete quanta";
    EXPECT_LT(hardwareElapsedMs, kHardwareIsolationLimitMs);
    EXPECT_EQ(softwareFinished.load(), 0) << "Hardware domain must finish long before software quanta complete";

    ASSERT_TRUE(waitFor(mutex, condition, kCompletionWaitTimeout, [&] { return softwareFinished.load() == 2; }));
    EXPECT_GE(Clock::now() - softwareStart, kSoftwareQuantumDuration);
}

TEST(DecodeSchedulerTest, DecodeStrandGuaranteesStrictSerializationAndDeduplication)
{
    std::mutex mutex{};
    std::condition_variable condition{};
    std::atomic<int> pending{0};
    std::atomic<int> processed{0};
    std::atomic<int> active{0};
    std::atomic<int> peakActive{0};
    DecodeScheduler scheduler{kHardwareWorkerCount, kSoftwareWorkerCount};
    auto strand{std::make_shared<DecodeStrand>()};
    const std::weak_ptr<DecodeStrand> weakStrand{strand};
    strand->setQuantum([&, weakStrand] {
        const int concurrent{active.fetch_add(1, std::memory_order_acq_rel) + 1};
        updatePeak(peakActive, concurrent);
        std::this_thread::sleep_for(kSerializationQuantumWork);
        bool hasWork{false};
        int remaining{pending.load(std::memory_order_acquire)};
        while (remaining > 0)
        {
            if (pending.compare_exchange_weak(remaining, remaining - 1, std::memory_order_acq_rel))
            {
                hasWork = true;
                break;
            }
        }
        if (hasWork)
            processed.fetch_add(1, std::memory_order_acq_rel);
        active.fetch_sub(1, std::memory_order_acq_rel);
        {
            std::lock_guard lock{mutex};
            condition.notify_all();
        }
        if (pending.load(std::memory_order_acquire) > 0)
        {
            if (const std::shared_ptr<DecodeStrand> self{weakStrand.lock()})
                self->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal);
        }
    });

    ASSERT_TRUE(strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
    std::vector<std::thread> producers{};
    producers.reserve(kProducerThreads);
    std::atomic<int> notifyFailures{0};
    for (std::size_t threadIndex{0}; threadIndex < kProducerThreads; ++threadIndex)
    {
        producers.emplace_back([&] {
            for (std::size_t iteration{0}; iteration < kNotificationsPerThread; ++iteration)
            {
                pending.fetch_add(1, std::memory_order_acq_rel);
                if (!strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal))
                    notifyFailures.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::yield();
            }
        });
    }
    for (std::thread& producer : producers)
        producer.join();
    EXPECT_EQ(notifyFailures.load(), 0);

    ASSERT_TRUE(waitFor(mutex, condition, kSerializationWaitTimeout, [&] { return processed.load() == static_cast<int>(kTotalNotifications); }));
    EXPECT_EQ(processed.load(), static_cast<int>(kTotalNotifications));
    EXPECT_EQ(pending.load(), 0);
    EXPECT_EQ(peakActive.load(), 1) << "DecodeStrand quantum must never run concurrently";

    const bool becameIdle{waitFor(mutex, condition, kCompletionWaitTimeout, [&] { return strand->state() == DecodeStrandState::Idle; })};
    EXPECT_TRUE(becameIdle) << "Strand remained in state " << static_cast<int>(strand->state());
    EXPECT_EQ(strand->state(), DecodeStrandState::Idle);
    strand->close();
    EXPECT_EQ(strand->state(), DecodeStrandState::Idle);
    EXPECT_FALSE(strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
}

TEST(DecodeSchedulerTest, WeightedPriorityQuotaAndAgingPreventStarvation)
{
    std::atomic<bool> stop{false};
    std::vector<std::shared_ptr<PriorityProbe>> probes{};
    DecodeScheduler scheduler{kSingleWorker, kSoftwareWorkerCount};
    probes.reserve(kHighPriorityStrands + kNormalPriorityStrands + kLowPriorityStrands);

    const auto addProbes{[&](std::size_t count, DecodePriority priority) {
        for (std::size_t index{0}; index < count; ++index)
        {
            auto probe{std::make_shared<PriorityProbe>()};
            probe->m_priority = priority;
            probe->m_strand = std::make_shared<DecodeStrand>();
            const std::weak_ptr<PriorityProbe> weakProbe{probe};
            const std::weak_ptr<DecodeStrand> weakStrand{probe->m_strand};
            probe->m_strand->setQuantum([&, weakProbe, weakStrand] {
                const int64_t nowUs{nowMicroseconds()};
                if (const std::shared_ptr<PriorityProbe> current{weakProbe.lock()})
                {
                    const int64_t enqueuedUs{current->m_nextEnqueueUs.exchange(0, std::memory_order_acq_rel)};
                    if (enqueuedUs > 0)
                    {
                        const int64_t waitUs{std::max<int64_t>(0, nowUs - enqueuedUs)};
                        updatePeak(current->m_maxWaitUs, waitUs);
                        if (current->m_priority == DecodePriority::Low && waitUs >= kAgingThresholdUs.count())
                            current->m_waitsAtOrAboveAgingUs.fetch_add(1, std::memory_order_acq_rel);
                    }
                    current->m_executions.fetch_add(1, std::memory_order_acq_rel);
                    std::this_thread::sleep_for(kPriorityQuantumWork);
                    if (!stop.load(std::memory_order_acquire))
                    {
                        current->m_nextEnqueueUs.store(nowMicroseconds(), std::memory_order_release);
                        if (const std::shared_ptr<DecodeStrand> self{weakStrand.lock()})
                            self->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, current->m_priority);
                    }
                }
            });
            probes.push_back(probe);
        }
    }};

    addProbes(kHighPriorityStrands, DecodePriority::High);
    addProbes(kNormalPriorityStrands, DecodePriority::Normal);
    addProbes(kLowPriorityStrands, DecodePriority::Low);

    for (const auto& probe : probes)
    {
        probe->m_nextEnqueueUs.store(nowMicroseconds(), std::memory_order_release);
        ASSERT_TRUE(probe->m_strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, probe->m_priority));
    }
    std::this_thread::sleep_for(kPriorityRunDuration);
    stop.store(true, std::memory_order_release);
    std::this_thread::sleep_for(kPriorityStopGrace);

    uint64_t highExecutions{0};
    uint64_t normalExecutions{0};
    uint64_t lowExecutions{0};
    int64_t maxLowWaitUs{0};
    uint64_t lowAgedExecutions{0};
    for (const auto& probe : probes)
    {
        if (probe->m_priority == DecodePriority::High)
            highExecutions += probe->m_executions.load();
        else if (probe->m_priority == DecodePriority::Normal)
            normalExecutions += probe->m_executions.load();
        else
        {
            lowExecutions += probe->m_executions.load();
            maxLowWaitUs = std::max(maxLowWaitUs, probe->m_maxWaitUs.load());
            lowAgedExecutions += probe->m_waitsAtOrAboveAgingUs.load();
        }
    }
    const DecodeSchedulerStats stats{scheduler.stats()};
    for (const auto& probe : probes)
        probe->m_strand->close();

    EXPECT_GT(highExecutions, 0U);
    EXPECT_GT(normalExecutions, 0U);
    EXPECT_GT(lowExecutions, 0U);
    EXPECT_GT(static_cast<double>(highExecutions), static_cast<double>(lowExecutions) * kHighToLowMinimumRatio)
        << "high=" << highExecutions << " normal=" << normalExecutions << " low=" << lowExecutions
        << " lowAged=" << lowAgedExecutions << " maxLowWaitUs=" << maxLowWaitUs
        << " p95=" << stats.swQueueWaitP95Ms;
    EXPECT_GT(lowAgedExecutions, 0U) << "No low-priority quantum waited past the aging threshold";
    EXPECT_LE(maxLowWaitUs, kMaxAllowedLowWaitUs.count()) << "Low-priority starvation detected";
    EXPECT_GT(stats.swQueueWaitP95Ms, 0.0);
}

TEST(DecodeSchedulerTest, WorkerCanShutDownOwnScheduler)
{
    std::promise<void> returned{};
    DecodeScheduler scheduler{kHardwareWorkerCount, kSoftwareWorkerCount};
    auto strand{std::make_shared<DecodeStrand>([&] {
        scheduler.shutdown();
        returned.set_value();
    })};
    ASSERT_TRUE(strand->notifyControlWorkAvailable(scheduler, DecodeDomain::SoftwareCompute));
    EXPECT_EQ(returned.get_future().wait_for(kCompletionWaitTimeout), std::future_status::ready);
    strand->close();
    EXPECT_FALSE(scheduler.enqueue(strand, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
}

TEST(DecodeSchedulerTest, CrossWorkerCloseWaitsForTargetQuantum)
{
    std::promise<void> entered{};
    std::promise<void> release{};
    std::promise<void> closing{};
    std::promise<void> finished{};
    std::future<void> done{finished.get_future()};
    DecodeScheduler scheduler{kHardwareWorkerCount, kSoftwareWorkerCount};
    auto target{std::make_shared<DecodeStrand>([&] {
        entered.set_value();
        release.get_future().wait_for(kCloseWaitTimeout);
    })};
    auto closer{std::make_shared<DecodeStrand>([&, target] {
        closing.set_value();
        target->close();
        finished.set_value();
    })};
    ASSERT_TRUE(target->notifyControlWorkAvailable(scheduler, DecodeDomain::SoftwareCompute));
    ASSERT_EQ(entered.get_future().wait_for(kStartWaitTimeout), std::future_status::ready);
    ASSERT_TRUE(closer->notifyControlWorkAvailable(scheduler, DecodeDomain::SoftwareCompute));
    ASSERT_EQ(closing.get_future().wait_for(kStartWaitTimeout), std::future_status::ready);
    EXPECT_EQ(done.wait_for(kCloseWaitMinimum), std::future_status::timeout);
    release.set_value();
    EXPECT_EQ(done.wait_for(kCloseWaitTimeout), std::future_status::ready);
    closer->close();
}

TEST(DecodeSchedulerTest, CloseWaitsForInFlightQuantumSafelyWithoutDeadlock)
{
    std::mutex mutex{};
    std::condition_variable condition{};
    std::atomic<int> executions{0};
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    int64_t quantumFinishedUs{0};
    int64_t closeStartedUs{0};
    int64_t closeReturnedUs{0};
    DecodeScheduler scheduler{kSingleWorker, kSoftwareWorkerCount};

    auto strand{std::make_shared<DecodeStrand>()};
    const std::weak_ptr<DecodeStrand> weakStrand{strand};
    strand->setQuantum([&, weakStrand] {
        executions.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard lock{mutex};
            started.store(true, std::memory_order_release);
            condition.notify_all();
        }
        std::this_thread::sleep_for(kInFlightQuantumDuration);
        quantumFinishedUs = nowMicroseconds();
        finished.store(true, std::memory_order_release);
        if (const std::shared_ptr<DecodeStrand> self{weakStrand.lock()})
            self->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal);
        {
            std::lock_guard lock{mutex};
            condition.notify_all();
        }
    });
    ASSERT_TRUE(strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
    ASSERT_TRUE(waitFor(mutex, condition, kStartWaitTimeout, [&] { return started.load(); }));

    std::atomic<bool> closeDone{false};
    std::thread closer([&] {
        closeStartedUs = nowMicroseconds();
        strand->close();
        closeReturnedUs = nowMicroseconds();
        {
            std::lock_guard lock{mutex};
            closeDone.store(true, std::memory_order_release);
            condition.notify_all();
        }
    });
    const bool closed{waitFor(mutex, condition, kCloseWaitTimeout, [&] { return closeDone.load(); })};
    EXPECT_TRUE(closed) << "close() did not return while quantum was in flight";
    closer.join();
    EXPECT_TRUE(finished.load()) << "close() returned before the in-flight quantum finished";
    EXPECT_GE(closeReturnedUs, quantumFinishedUs);
    EXPECT_GE(closeReturnedUs - closeStartedUs, kCloseWaitMinimum.count() * 1000);
    EXPECT_EQ(executions.load(), 1);
    EXPECT_EQ(strand->state(), DecodeStrandState::Idle);

    EXPECT_FALSE(strand->notifyWorkAvailable(scheduler, DecodeDomain::SoftwareCompute, DecodePriority::Normal));
    std::this_thread::sleep_for(kAfterCloseObservation);
    EXPECT_EQ(executions.load(), 1) << "Strand executed another quantum after close()";
}

TEST(DecodeSchedulerTest, RunningStrandRequeuesAtNewPriorityAheadOfOrBehindNormal)
{
    constexpr DecodeDomain kDomain{DecodeDomain::SoftwareCompute};
    constexpr std::size_t kExpectedPicks{2U};
    for (const DecodePriority initial : {DecodePriority::Low, DecodePriority::High})
    {
        const DecodePriority updated{initial == DecodePriority::Low ? DecodePriority::High : DecodePriority::Low};
        SCOPED_TRACE(static_cast<int>(initial));
        std::mutex mutex{};
        std::condition_variable condition{};
        bool parked{false};
        bool release{false};
        bool rescheduled{false};
        std::vector<DecodePriority> picks{};
        auto blocker{std::make_shared<DecodeStrand>()};
        auto normal{std::make_shared<DecodeStrand>()};
        auto changing{std::make_shared<DecodeStrand>()};
        DecodeScheduler scheduler{kHardwareWorkerCount, kSoftwareWorkerCount};

        // Park one of the two workers so both candidates compete for the same next pick.
        blocker->setQuantum([&] {
            std::unique_lock lock{mutex};
            parked = true;
            condition.notify_all();
            condition.wait(lock, [&] { return release; });
        });
        const auto record = [&](DecodePriority priority) {
            std::lock_guard lock{mutex};
            picks.push_back(priority);
            condition.notify_all();
        };
        normal->setQuantum([&] { record(DecodePriority::Normal); });
        changing->setQuantum([&] {
            if (rescheduled)
            {
                record(changing->effectivePriority());
                return;
            }
            rescheduled = true;
            EXPECT_EQ(changing->state(), DecodeStrandState::Running);
            EXPECT_TRUE(normal->notifyWorkAvailable(scheduler, kDomain, DecodePriority::Normal));
            EXPECT_TRUE(changing->notifyWorkAvailable(scheduler, kDomain, initial));
            EXPECT_EQ(changing->state(), DecodeStrandState::RunningAndRescheduled);
            changing->setPriority(updated);
        });

        EXPECT_TRUE(blocker->notifyWorkAvailable(scheduler, kDomain, DecodePriority::Normal));
        EXPECT_TRUE(waitFor(mutex, condition, kStartWaitTimeout, [&] { return parked; }));
        EXPECT_TRUE(changing->notifyWorkAvailable(scheduler, kDomain, initial));
        EXPECT_TRUE(waitFor(mutex, condition, kCompletionWaitTimeout, [&] { return picks.size() == kExpectedPicks; }));
        {
            std::lock_guard lock{mutex};
            release = true;
            condition.notify_all();
        }
        scheduler.shutdown();
        ASSERT_EQ(picks.size(), kExpectedPicks);
        EXPECT_EQ(picks.front(), updated == DecodePriority::High ? updated : DecodePriority::Normal);
        EXPECT_EQ(picks.back(), updated == DecodePriority::Low ? updated : DecodePriority::Normal);
    }
}
} // namespace
