#include "thread_manager.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kBaseWorkers{2U};
constexpr std::size_t kMaxWorkers{6U};
constexpr std::size_t kShrinkMaxWorkers{4U};
constexpr std::size_t kExpandedWorkers{3U};
constexpr std::size_t kFastJobs{3U};
constexpr std::size_t kCancelIterations{100U};
constexpr auto kCompensationDelay{10ms};
constexpr auto kSlowJobDuration{400ms};
constexpr auto kFastDeadline{150ms};
constexpr auto kKeepAlive{80ms};
constexpr auto kWaitLimit{1000ms};
constexpr auto kSafetyRelease{3000ms};
constexpr auto kShutdownLimit{1500ms};
constexpr auto kUncooperativeWait{600ms};
constexpr auto kShortShutdown{100ms};
constexpr auto kReturnLimit{350ms};
constexpr auto kPollInterval{1ms};
constexpr auto kRoleExitDuration{80ms};
constexpr auto kMinimumObservedRoleWait{60ms};

class Gate
{
public:
    void arriveAndWait(std::chrono::milliseconds timeout = kSafetyRelease)
    {
        std::unique_lock lock{m_mutex};
        ++m_arrived;
        m_changed.notify_all();
        if (!m_changed.wait_for(lock, timeout, [this] { return m_released; }))
            m_expired = true;
    }

    bool waitFor(std::size_t count, std::chrono::milliseconds timeout = kWaitLimit)
    {
        std::unique_lock lock{m_mutex};
        return m_changed.wait_for(lock, timeout, [this, count] { return m_arrived >= count; });
    }

    void release()
    {
        std::lock_guard lock{m_mutex};
        m_released = true;
        m_changed.notify_all();
    }

    bool expired() const { return m_expired.load(); }

private:
    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::size_t m_arrived{};
    bool m_released{};
    std::atomic<bool> m_expired{};
};

template<class Predicate>
bool waitUntil(Predicate ready, std::chrono::milliseconds timeout = kWaitLimit)
{
    const Clock::time_point deadline{Clock::now() + timeout};
    while (!ready())
    {
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(kPollInterval);
    }
    return true;
}

TEST(ThreadManagerTest, RoleIdentityAndFixedGroupLazyStart)
{
    ThreadManager threads{};
    EXPECT_EQ(ThreadManager::currentRole(), ThreadRole::None);
    EXPECT_FALSE(ThreadManager::isEngineWorkerThread());
    EXPECT_FALSE(threads.ownsCurrentThread());
    FixedGroupConfig config{};
    config.lazy = true;
    for (const ThreadRole role : {ThreadRole::DecodeSw, ThreadRole::Control})
    {
        ASSERT_TRUE(threads.configureFixed(role, config));
        const ThreadRoleStats before{threads.stats().forRole(role)};
        EXPECT_EQ(before.active, 0U);
        EXPECT_EQ(before.idle, 0U);
        EXPECT_EQ(before.peak, 0U);
        auto done{std::make_shared<std::promise<void>>()};
        ASSERT_TRUE(threads.submit(role, [role, &threads, done] {
            EXPECT_EQ(ThreadManager::currentRole(), role);
            EXPECT_TRUE(ThreadManager::isEngineWorkerThread());
            EXPECT_TRUE(threads.ownsCurrentThread());
            done->set_value();
        }));
        ASSERT_EQ(done->get_future().wait_for(kWaitLimit), std::future_status::ready);
        EXPECT_GE(threads.stats().forRole(role).peak, kSingleWorker);
    }
}

TEST(ThreadManagerTest, ElasticGroupCompensatesMayBlockAndWillBlock)
{
    ThreadManager threads{{kBaseWorkers, kMaxWorkers, kCompensationDelay}};
    auto slow{std::make_shared<Gate>()};
    for (std::size_t index{}; index < kBaseWorkers; ++index)
        ASSERT_TRUE(threads.submit(ThreadRole::Demux, [slow] {
            ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock};
            slow->arriveAndWait(kSlowJobDuration);
        }));
    ASSERT_TRUE(slow->waitFor(kBaseWorkers));
    auto completed{std::make_shared<std::atomic<std::size_t>>(0U)};
    const Clock::time_point start{Clock::now()};
    for (std::size_t index{}; index < kFastJobs; ++index)
        ASSERT_TRUE(threads.submit(ThreadRole::Demux, [completed] { ++*completed; }));
    const bool finished{waitUntil([&] { return completed->load() == kFastJobs; }, kFastDeadline)};
    const Clock::duration elapsed{Clock::now() - start};
    const ThreadRoleStats expanded{threads.stats().forRole(ThreadRole::Demux)};
    slow->release();
    std::cout << "MayBlock fast jobs ms=" << std::chrono::duration<double, std::milli>{elapsed}.count()
              << " peak=" << expanded.peak << '\n';
    EXPECT_TRUE(finished);
    EXPECT_LT(elapsed, kFastDeadline);
    EXPECT_FALSE(slow->expired());
    EXPECT_GE(expanded.peak, kExpandedWorkers);

    // Queue the backlog before entering WillBlock. Its constructor must grow
    // the group synchronously even when MayBlock's deadline is far away.
    ThreadManager immediate{{kSingleWorker, kBaseWorkers, kSlowJobDuration}};
    auto enter{std::make_shared<Gate>()};
    auto hold{std::make_shared<Gate>()};
    auto fast{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(immediate.submit(ThreadRole::Demux, [enter, hold, &immediate] {
        enter->arriveAndWait();
        ThreadManager::ScopedBlockingCall blocking{BlockingType::WillBlock};
        EXPECT_EQ(immediate.stats().forRole(ThreadRole::Demux).peak, kBaseWorkers);
        hold->arriveAndWait(kSlowJobDuration);
    }));
    ASSERT_TRUE(enter->waitFor(kSingleWorker));
    ASSERT_TRUE(immediate.submit(ThreadRole::Demux, [fast] { fast->set_value(); }));
    EXPECT_EQ(immediate.stats().forRole(ThreadRole::Demux).peak, kSingleWorker);
    enter->release();
    EXPECT_EQ(fast->get_future().wait_for(kFastDeadline), std::future_status::ready);
    hold->release();
    EXPECT_TRUE(immediate.shutdownAll(kShutdownLimit));
    EXPECT_FALSE(hold->expired());
}

TEST(ThreadManagerTest, ElasticGroupIdleKeepAliveShrinksToMin)
{
    ThreadManager threads{{kSingleWorker, kShrinkMaxWorkers, kCompensationDelay, kKeepAlive}};
    auto gate{std::make_shared<Gate>()};
    for (std::size_t index{}; index < kExpandedWorkers; ++index)
        ASSERT_TRUE(threads.submit(ThreadRole::Demux, [gate] {
            ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock};
            gate->arriveAndWait();
        }));
    ASSERT_TRUE(gate->waitFor(kExpandedWorkers));
    EXPECT_GE(threads.stats().forRole(ThreadRole::Demux).active, kExpandedWorkers);
    gate->release();
    ASSERT_TRUE(waitUntil([&] {
        const ThreadRoleStats stats{threads.stats().forRole(ThreadRole::Demux)};
        return stats.active == 0U && stats.active + stats.idle <= kSingleWorker;
    }));
    const ThreadRoleStats idle{threads.stats().forRole(ThreadRole::Demux)};
    EXPECT_EQ(idle.idle, kSingleWorker);
    EXPECT_EQ(idle.reclaiming, 0U);
    EXPECT_FALSE(gate->expired());
}

TEST(ThreadManagerTest, ReclaimingStuckWorkerDoesNotBlockFastReap)
{
    ThreadManager threads{{kBaseWorkers, kMaxWorkers, kCompensationDelay}};
    auto stuck{std::make_shared<Gate>()};
    auto cancel{std::make_shared<std::atomic<bool>>(false)};
    ASSERT_TRUE(threads.submit(ThreadRole::Demux, [stuck, cancel] {
        ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, cancel};
        stuck->arriveAndWait();
    }, cancel));
    ASSERT_TRUE(stuck->waitFor(kSingleWorker));
    cancel->store(true);
    ASSERT_TRUE(waitUntil([&] { return threads.reclaimingCount() >= kSingleWorker; }));

    // Observe each second cancellation enter and leave reclamation while
    // the first worker is still stuck. A successful submit alone is insufficient.
    for (std::size_t index{}; index < kFastJobs; ++index)
    {
        auto gate{std::make_shared<Gate>()};
        auto flag{std::make_shared<std::atomic<bool>>(false)};
        auto done{std::make_shared<std::promise<void>>()};
        ASSERT_TRUE(threads.submit(ThreadRole::Demux, [gate, flag, done] {
            ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, flag};
            gate->arriveAndWait();
            done->set_value();
        }, flag));
        ASSERT_TRUE(gate->waitFor(kSingleWorker, kFastDeadline));
        flag->store(true);
        ASSERT_TRUE(waitUntil([&] { return threads.reclaimingCount() == kBaseWorkers; }, kFastDeadline));
        gate->release();
        ASSERT_EQ(done->get_future().wait_for(kFastDeadline), std::future_status::ready);
        ASSERT_TRUE(waitUntil([&] { return threads.reclaimingCount() == kSingleWorker; }, kFastDeadline));
        EXPECT_FALSE(stuck->expired());
    }
    stuck->release();
    EXPECT_TRUE(waitUntil([&] { return threads.reclaimingCount() == 0U; }));
    EXPECT_TRUE(threads.shutdownAll(kShutdownLimit));
}

TEST(ThreadManagerTest, DedicatedLeaseBudgetAndHotReuse)
{
    ThreadManager threads{{}, kSingleWorker};
    auto gate{std::make_shared<Gate>()};
    ThreadId firstId{};
    ThreadId secondId{};
    ThreadManager::DedicatedLease first{threads.acquireDedicated([gate, &firstId] {
        firstId = std::this_thread::get_id();
        gate->arriveAndWait();
    })};
    ASSERT_TRUE(first.valid());
    ASSERT_TRUE(gate->waitFor(kSingleWorker));
    EXPECT_FALSE(threads.acquireDedicated([] {}).valid());
    gate->release();
    first.wait();
    ThreadManager::DedicatedLease second{threads.acquireDedicated([&secondId] {
        secondId = std::this_thread::get_id();
    })};
    ASSERT_TRUE(second.valid());
    second.wait();
    EXPECT_FALSE(gate->expired());
    EXPECT_NE(firstId, ThreadId{});
    EXPECT_EQ(secondId, firstId);
    EXPECT_EQ(threads.stats().forRole(ThreadRole::Recorder).peak, kSingleWorker);
}

TEST(ThreadManagerTest, SaturatedDemuxExpiresAndReclaimsQueuedOpens)
{
    ElasticGroupConfig config{kSingleWorker, kSingleWorker};
    config.maxQueuedOpens = kSingleWorker;
    config.openQueueTimeout = kShortShutdown;
    ThreadManager threads{config};
    auto gate{std::make_shared<Gate>()};
    const ThreadManager::GroupHandle demux{threads.group(ThreadRole::Demux)};
    ASSERT_TRUE(demux.submit([gate] { gate->arriveAndWait(); }));
    ASSERT_TRUE(gate->waitFor(kSingleWorker));
    auto cancelled{std::make_shared<std::atomic<bool>>(false)};
    auto held{std::make_shared<int>()};
    const std::weak_ptr<int> lifetime{held};
    ASSERT_TRUE(demux.submitOpen([held] { ADD_FAILURE(); }, cancelled, [] { ADD_FAILURE(); }));
    held.reset();
    EXPECT_FALSE(demux.submitOpen([] {}, {}, {}));
    cancelled->store(true);
    EXPECT_TRUE(waitUntil([&] { return lifetime.expired(); }));
    auto expired{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(demux.submitOpen([] { ADD_FAILURE(); }, {}, [expired] { expired->set_value(); }));
    EXPECT_EQ(expired->get_future().wait_for(kWaitLimit), std::future_status::ready);
    gate->release();
    auto resumed{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(demux.submitOpen([resumed] { resumed->set_value(); }, {}, {}));
    EXPECT_EQ(resumed->get_future().wait_for(kWaitLimit), std::future_status::ready);
}

TEST(ThreadManagerTest, BoundedShutdownTimeoutDoesNotHang)
{
    ThreadManager threads{};
    auto gate{std::make_shared<Gate>()};
    auto cancel{std::make_shared<std::atomic<bool>>(false)};
    ASSERT_TRUE(threads.submit(ThreadRole::Demux, [gate] {
        ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock};
        gate->arriveAndWait(kUncooperativeWait);
    }, cancel));
    ASSERT_TRUE(gate->waitFor(kSingleWorker));
    const Clock::time_point start{Clock::now()};
    const bool stopped{threads.shutdownAll(kShortShutdown)};
    const Clock::duration elapsed{Clock::now() - start};
    gate->release();
    std::cout << "Bounded shutdown ms=" << std::chrono::duration<double, std::milli>{elapsed}.count() << '\n';
    EXPECT_FALSE(stopped);
    EXPECT_LT(elapsed, kReturnLimit);
    EXPECT_TRUE(cancel->load());
    EXPECT_TRUE(threads.shutdownAll(kShutdownLimit));
    EXPECT_FALSE(gate->expired());
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}

TEST(ThreadManagerTest, RapidCancel100IterationsZeroReclaimingLeak)
{
    ThreadManager threads{};
    for (std::size_t index{}; index < kCancelIterations; ++index)
    {
        auto cancel{std::make_shared<std::atomic<bool>>(false)};
        auto entered{std::make_shared<std::promise<void>>()};
        ASSERT_TRUE(threads.submit(ThreadRole::Demux, [cancel, entered] {
            ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, cancel};
            entered->set_value();
            if (!cancel->load())
                std::this_thread::sleep_for(kPollInterval);
        }, cancel));
        ASSERT_EQ(entered->get_future().wait_for(kWaitLimit), std::future_status::ready);
        cancel->store(true);
    }
    EXPECT_TRUE(threads.shutdownAll(kShutdownLimit));
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}

TEST(ThreadManagerTest, ShutdownGroupWaitsForRoleExitAndRecorderPoolSharing)
{
    ThreadManager threads{};
    auto entered{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(threads.submit(ThreadRole::Demux, [entered] {
        entered->set_value();
        std::this_thread::sleep_for(kRoleExitDuration);
    }));
    ASSERT_EQ(entered->get_future().wait_for(kWaitLimit), std::future_status::ready);

    const Clock::time_point start{Clock::now()};
    const bool stopped{threads.shutdownGroup(ThreadRole::Demux, kShutdownLimit)};
    const Clock::duration elapsed{Clock::now() - start};
    const ThreadRoleStats roleStats{threads.stats().forRole(ThreadRole::Demux)};
    EXPECT_TRUE(stopped);
    EXPECT_GE(elapsed, kMinimumObservedRoleWait);
    EXPECT_EQ(roleStats.active, 0U);
    EXPECT_EQ(roleStats.idle, 0U);

    {
        StreamRecorder standalone{};
        EXPECT_EQ(standalone.stats().state, RecorderState::Idle);
        EXPECT_FALSE(standalone.isRunning());
    }
    EXPECT_EQ(threads.reclaimingCount(), 0U);

    EngineRuntimeConfig config{};
    config.maxStreams = kSingleWorker;
    config.minDemuxWorkers = kSingleWorker;
    config.hwDecodeWorkers = 0U;
    config.swDecodeWorkers = 0U;
    EngineRuntime runtime{config};
    const std::shared_ptr<StreamRecorder> recorder{runtime.createRecorder()};
    ASSERT_TRUE(recorder);
    EXPECT_EQ(recorder->stats().state, RecorderState::Idle);
    runtime.shutdown();
    const EngineRuntimeStats runtimeStats{runtime.stats()};
    EXPECT_EQ(runtimeStats.activeThreads, 0U);
    EXPECT_EQ(runtimeStats.idleThreads, 0U);
    EXPECT_EQ(runtimeStats.reclaimingThreads, 0U);
}

TEST(ThreadManagerTest, ControlGroupIsolatesJobExceptionAndContinues)
{
    ThreadManager threads{};
    FixedGroupConfig config{};
    config.lazy = true;
    ASSERT_TRUE(threads.configureFixed(ThreadRole::Control, config));
    auto completed{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(threads.submit(ThreadRole::Control, [] {
        throw std::runtime_error{"control job failure"};
    }));
    ASSERT_TRUE(threads.submit(ThreadRole::Control, [completed] { completed->set_value(); }));
    EXPECT_EQ(completed->get_future().wait_for(kWaitLimit), std::future_status::ready);
    EXPECT_TRUE(threads.shutdownAll(kShutdownLimit));
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}
} // namespace
