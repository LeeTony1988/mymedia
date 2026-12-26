#include <gtest/gtest.h>
#include <mymedia/base/bounded_queue.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using mymedia::base::BoundedQueue;
using namespace std::chrono_literals;

constexpr std::chrono::milliseconds kBlockWaitTimeout{20};
constexpr std::chrono::milliseconds kWorkerWaitTimeout{500};
constexpr std::size_t kSingleItemCapacity{1};
constexpr std::size_t kTwoItemCapacity{2};
constexpr std::size_t kFlushStressCapacity{4};
constexpr std::size_t kFlushStressCycles{30};
constexpr std::size_t kFlushStressWorkerCount{4};
constexpr std::size_t kConcurrentEofRounds{100};
constexpr std::size_t kFinalEpochItemCount{2};
constexpr std::size_t kEmptyQueueSize{0};
constexpr int kFirstTestValue{1};
constexpr int kSecondTestValue{2};
constexpr int kThirdTestValue{3};

struct FlushStressSynchronizer
{
    void arriveAndWait(std::size_t round)
    {
        std::unique_lock lock{m_mutex};
        m_condition.wait(lock, [this, round] { return m_stopped || m_round == round; });
        if (m_stopped)
            return;
        ++m_arrived;
        m_condition.notify_all();
        m_condition.wait(lock, [this, round] { return m_stopped || m_releasedRound > round; });
    }

    bool waitForArrivals(std::size_t round, std::size_t expected, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock{m_mutex};
        return m_condition.wait_for(lock, timeout, [this, round, expected] {
            return m_stopped || (m_round == round && m_arrived >= expected);
        });
    }

    void release(std::size_t round)
    {
        std::lock_guard lock{m_mutex};
        m_releasedRound = round + 1;
        m_round = round + 1;
        m_arrived = 0;
        m_condition.notify_all();
    }

    void stop()
    {
        std::lock_guard lock{m_mutex};
        m_stopped = true;
        m_condition.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::size_t m_round{0};
    std::size_t m_arrived{0};
    std::size_t m_releasedRound{0};
    bool m_stopped{false};
};

struct FlushStressItem
{
    uint64_t epoch{0};
    int seq{0};
};

struct LiveTrackedItem
{
    LiveTrackedItem() = default;

    LiveTrackedItem(std::shared_ptr<std::atomic<int>> liveCount, int itemValue)
        : m_liveCount{std::move(liveCount)}, value{itemValue}
    {
        ++(*m_liveCount);
    }

    LiveTrackedItem(const LiveTrackedItem&) = delete;
    LiveTrackedItem& operator=(const LiveTrackedItem&) = delete;
    LiveTrackedItem(LiveTrackedItem&&) noexcept = default;
    LiveTrackedItem& operator=(LiveTrackedItem&&) noexcept = default;

    ~LiveTrackedItem()
    {
        if (m_liveCount)
            --(*m_liveCount);
    }

    int value{0};

private:
    std::shared_ptr<std::atomic<int>> m_liveCount;
};

TEST(BoundedQueueTest, EofDrainsInOrderAndResetReopens)
{
    EXPECT_THROW(BoundedQueue<int>(0), std::invalid_argument);
    BoundedQueue<std::unique_ptr<int>> queue(2);
    ASSERT_TRUE(queue.push(std::make_unique<int>(1)));
    ASSERT_TRUE(queue.push(std::make_unique<int>(2)));
    queue.setEof();
    EXPECT_EQ(queue.size(), 2u);
    EXPECT_TRUE(queue.isEof());
    EXPECT_FALSE(queue.push(nullptr));
    std::unique_ptr<int> item;
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(*item, 1);
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(*item, 2);
    EXPECT_FALSE(queue.pop(item));
    queue.reset();
    EXPECT_FALSE(queue.isEof());
    EXPECT_TRUE(queue.push(nullptr));
    queue.clear();
    EXPECT_EQ(queue.size(), 0u);
}

TEST(BoundedQueueTest, AbortInterruptsBlockedProducerAndConsumer)
{
    BoundedQueue<int> full(1), empty(1);
    ASSERT_TRUE(full.push(1));
    auto writer{std::async(std::launch::async, [&] { return full.push(2); })};
    auto reader{std::async(std::launch::async, [&] {int item;return empty.pop(item); })};
    EXPECT_EQ(writer.wait_for(20ms), std::future_status::timeout);
    EXPECT_EQ(reader.wait_for(20ms), std::future_status::timeout);
    full.abort();
    empty.abort();
    EXPECT_FALSE(writer.get());
    EXPECT_FALSE(reader.get());
    int value;
    EXPECT_FALSE(full.pop(value));
    EXPECT_TRUE(full.isAborted());
    full.reset();
    EXPECT_FALSE(full.isAborted());
    EXPECT_TRUE(full.push(3));
    ASSERT_TRUE(full.pop(value));
    EXPECT_EQ(value, 3);
}

TEST(BoundedQueueTest, EofUnblocksFullProducerAndEmptyConsumer)
{
    BoundedQueue<int> full(1), empty(1);
    ASSERT_TRUE(full.push(1));
    auto writer{std::async(std::launch::async, [&] { return full.push(2); })};
    auto reader{std::async(std::launch::async, [&] {int item;return empty.pop(item); })};
    full.setEof();
    empty.setEof();
    EXPECT_FALSE(reader.get());
    EXPECT_FALSE(writer.get());
    int value;
    EXPECT_TRUE(full.pop(value));
    EXPECT_EQ(value, 1);
}

TEST(BoundedQueueTest, BeginFlushClearsItemsAndBlocksOperations)
{
    BoundedQueue<int> queue(kTwoItemCapacity);
    ASSERT_TRUE(queue.push(kFirstTestValue));
    ASSERT_TRUE(queue.push(kSecondTestValue));
    queue.setEof();

    queue.beginFlush();

    EXPECT_TRUE(queue.isFlushing());
    EXPECT_FALSE(queue.isEof());
    EXPECT_EQ(queue.size(), kEmptyQueueSize);
    EXPECT_FALSE(queue.push(kThirdTestValue));
    int item{};
    EXPECT_FALSE(queue.pop(item));
}

TEST(BoundedQueueTest, BeginFlushInterruptsBlockedProducerAndConsumer)
{
    BoundedQueue<int> full(kSingleItemCapacity), empty(kSingleItemCapacity);
    ASSERT_TRUE(full.push(kFirstTestValue));
    std::future<bool> writer{
        std::async(std::launch::async, [&full] { return full.push(kSecondTestValue); })};
    std::future<bool> reader{std::async(std::launch::async, [&empty] {
        int item{};
        return empty.pop(item);
    })};
    EXPECT_EQ(writer.wait_for(kBlockWaitTimeout), std::future_status::timeout);
    EXPECT_EQ(reader.wait_for(kBlockWaitTimeout), std::future_status::timeout);

    full.beginFlush();
    empty.beginFlush();

    EXPECT_FALSE(writer.get());
    EXPECT_FALSE(reader.get());
    EXPECT_TRUE(full.isFlushing());
    EXPECT_TRUE(empty.isFlushing());
}

TEST(BoundedQueueTest, EndFlushAllowsRepeatedCyclesAndEofDraining)
{
    BoundedQueue<int> queue(kTwoItemCapacity);
    ASSERT_TRUE(queue.push(kFirstTestValue));
    queue.beginFlush();
    queue.setEof();
    EXPECT_FALSE(queue.isEof());
    queue.endFlush();
    EXPECT_FALSE(queue.isFlushing());
    ASSERT_TRUE(queue.push(kSecondTestValue));
    queue.endFlush();
    queue.setEof();
    int item{};
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kSecondTestValue);
    EXPECT_FALSE(queue.pop(item));

    queue.beginFlush();
    EXPECT_TRUE(queue.isFlushing());
    queue.endFlush();
    ASSERT_TRUE(queue.push(kThirdTestValue));
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kThirdTestValue);
}

TEST(BoundedQueueTest, AbortDuringFlushRemainsAbortedAfterEndFlush)
{
    BoundedQueue<int> queue(kSingleItemCapacity);
    queue.beginFlush();
    queue.abort();
    EXPECT_TRUE(queue.isAborted());
    EXPECT_TRUE(queue.isFlushing());
    queue.endFlush();
    EXPECT_FALSE(queue.isFlushing());
    EXPECT_TRUE(queue.isAborted());
    EXPECT_FALSE(queue.push(kFirstTestValue));
    int item{};
    EXPECT_FALSE(queue.pop(item));
}

TEST(BoundedQueueTest, ResetClearsFlushingState)
{
    BoundedQueue<int> queue(kSingleItemCapacity);
    queue.beginFlush();
    queue.reset();
    EXPECT_FALSE(queue.isFlushing());
    EXPECT_FALSE(queue.isAborted());
    EXPECT_FALSE(queue.isEof());
    ASSERT_TRUE(queue.push(kFirstTestValue));
    int item{};
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kFirstTestValue);
}

TEST(BoundedQueueTest, BeginFlushDestroysOwnedItemsAndPreservesOutParamOnFailedPop)
{
    std::shared_ptr<std::atomic<int>> liveCount{std::make_shared<std::atomic<int>>(0)};
    BoundedQueue<LiveTrackedItem> queue{kTwoItemCapacity};
    ASSERT_TRUE(queue.push(LiveTrackedItem{liveCount, kFirstTestValue}));
    ASSERT_TRUE(queue.push(LiveTrackedItem{liveCount, kSecondTestValue}));
    ASSERT_EQ(liveCount->load(), 2);

    queue.beginFlush();

    EXPECT_EQ(liveCount->load(), 0);
    EXPECT_EQ(queue.size(), kEmptyQueueSize);
    LiveTrackedItem outItem{liveCount, kThirdTestValue};
    EXPECT_EQ(liveCount->load(), 1);
    EXPECT_FALSE(queue.pop(outItem));
    EXPECT_EQ(outItem.value, kThirdTestValue);
    EXPECT_EQ(liveCount->load(), 1);
}

TEST(BoundedQueueTest, ConcurrentSetEofDuringFlushNeverPoisonsNextEpoch)
{
    BoundedQueue<int> queue{kTwoItemCapacity};
    for (std::size_t round{0}; round < kConcurrentEofRounds; ++round)
    {
        std::promise<void> startedPromise;
        std::future<void> started{startedPromise.get_future()};
        std::promise<void> finishedPromise;
        std::future<void> finished{finishedPromise.get_future()};
        std::thread producer{[&queue, &startedPromise, &finishedPromise, round] {
            startedPromise.set_value();
            queue.push(static_cast<int>(round));
            queue.setEof();
            finishedPromise.set_value();
        }};

        const bool startedInTime{
            started.wait_for(kWorkerWaitTimeout) == std::future_status::ready};
        EXPECT_TRUE(startedInTime);
        queue.beginFlush();
        bool finishedInTime{
            finished.wait_for(kWorkerWaitTimeout) == std::future_status::ready};
        if (!finishedInTime)
        {
            queue.abort();
            finishedInTime =
                finished.wait_for(kWorkerWaitTimeout) == std::future_status::ready;
        }
        EXPECT_TRUE(finishedInTime);
        producer.join();

        queue.endFlush();
        EXPECT_FALSE(queue.isFlushing());
        EXPECT_FALSE(queue.isEof());
        EXPECT_EQ(queue.size(), kEmptyQueueSize);
        ASSERT_TRUE(queue.push(static_cast<int>(round)));
        int item{};
        ASSERT_TRUE(queue.pop(item));
        EXPECT_EQ(item, static_cast<int>(round));
        queue.reset();
    }
}

TEST(BoundedQueueTest, MultiThreadRapidFlushStressNoDeadlockOrStaleLeak)
{
    BoundedQueue<FlushStressItem> queue{kFlushStressCapacity};
    FlushStressSynchronizer synchronizer;
    std::atomic<uint64_t> currentEpoch{0};
    std::atomic<int> sequence{0};
    std::atomic<int> staleItems{0};
    std::atomic<int> workerFailures{0};
    std::vector<std::thread> workers;
    workers.reserve(kFlushStressWorkerCount);

    for (std::size_t producerIndex{0}; producerIndex < 2; ++producerIndex)
    {
        workers.emplace_back([&queue, &synchronizer, &currentEpoch, &sequence, &workerFailures, producerIndex] {
            for (std::size_t round{0}; round < kFlushStressCycles; ++round)
            {
                const uint64_t epoch{currentEpoch.load(std::memory_order_acquire)};
                const int itemSequence{
                    sequence.fetch_add(1, std::memory_order_relaxed)};
                if (!queue.push(FlushStressItem{epoch, itemSequence}) && !queue.isFlushing() && !queue.isAborted())
                    ++workerFailures;
                synchronizer.arriveAndWait(round);
            }
            (void)producerIndex;
        });
    }
    for (std::size_t consumerIndex{0}; consumerIndex < 2; ++consumerIndex)
    {
        workers.emplace_back([&queue, &synchronizer, &currentEpoch, &staleItems, &workerFailures, consumerIndex] {
            for (std::size_t round{0}; round < kFlushStressCycles; ++round)
            {
                const uint64_t epochAtOperationStart{
                    currentEpoch.load(std::memory_order_acquire)};
                FlushStressItem item{};
                if (queue.pop(item) && item.epoch < epochAtOperationStart)
                    ++staleItems;
                synchronizer.arriveAndWait(round);
            }
            (void)consumerIndex;
        });
    }

    bool timedOut{false};
    for (std::size_t round{0}; round < kFlushStressCycles; ++round)
    {
        queue.beginFlush();
        if (!synchronizer.waitForArrivals(round, kFlushStressWorkerCount, kWorkerWaitTimeout))
        {
            timedOut = true;
            synchronizer.stop();
            queue.abort();
            break;
        }
        currentEpoch.fetch_add(1, std::memory_order_release);
        queue.endFlush();
        synchronizer.release(round);
    }
    if (timedOut)
        synchronizer.stop();
    for (std::thread& worker : workers)
        worker.join();

    EXPECT_FALSE(timedOut);
    EXPECT_EQ(workerFailures.load(), 0);
    EXPECT_EQ(staleItems.load(), 0);
    if (!timedOut)
    {
        const uint64_t finalEpoch{currentEpoch.load(std::memory_order_acquire)};
        for (std::size_t index{0}; index < kFinalEpochItemCount; ++index)
            ASSERT_TRUE(queue.push(FlushStressItem{finalEpoch, static_cast<int>(index)}));
        queue.setEof();
        std::size_t drainedItems{0};
        FlushStressItem item{};
        while (queue.pop(item))
        {
            ++drainedItems;
            EXPECT_GE(item.epoch, finalEpoch);
        }
        EXPECT_EQ(drainedItems, kFinalEpochItemCount);
    }
}

TEST(BoundedQueueTest, RedundantFlushCallsAreIdempotentAndSafe)
{
    BoundedQueue<int> queue{kTwoItemCapacity};
    ASSERT_TRUE(queue.push(kFirstTestValue));
    queue.endFlush();
    EXPECT_EQ(queue.size(), 1u);
    queue.setEof();
    EXPECT_TRUE(queue.isEof());
    queue.endFlush();
    EXPECT_TRUE(queue.isEof());
    EXPECT_EQ(queue.size(), 1u);

    queue.beginFlush();
    queue.beginFlush();
    EXPECT_TRUE(queue.isFlushing());
    EXPECT_EQ(queue.size(), kEmptyQueueSize);
    queue.endFlush();
    EXPECT_FALSE(queue.isFlushing());
    ASSERT_TRUE(queue.push(kSecondTestValue));
    queue.setEof();
    queue.endFlush();
    EXPECT_FALSE(queue.isFlushing());
    EXPECT_TRUE(queue.isEof());
    int item{};
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kSecondTestValue);
}

TEST(BoundedQueueTest, BeginFlushMidEofDrainDiscardsRemainderAndReopensAfterEndFlush)
{
    BoundedQueue<int> queue{kFlushStressCapacity};
    ASSERT_TRUE(queue.push(kFirstTestValue));
    ASSERT_TRUE(queue.push(kSecondTestValue));
    ASSERT_TRUE(queue.push(kThirdTestValue));
    queue.setEof();
    int item{};
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kFirstTestValue);

    queue.beginFlush();
    EXPECT_EQ(queue.size(), kEmptyQueueSize);
    EXPECT_FALSE(queue.isEof());
    EXPECT_TRUE(queue.isFlushing());
    EXPECT_FALSE(queue.pop(item));

    queue.endFlush();
    ASSERT_TRUE(queue.push(kSecondTestValue));
    ASSERT_TRUE(queue.pop(item));
    EXPECT_EQ(item, kSecondTestValue);
}

TEST(BoundedQueueTest, AbortDuringFlushOverridesEndFlushUntilReset)
{
    std::shared_ptr<BoundedQueue<int>> full{std::make_shared<BoundedQueue<int>>(
        kSingleItemCapacity)};
    std::shared_ptr<BoundedQueue<int>> empty{std::make_shared<BoundedQueue<int>>(
        kSingleItemCapacity)};
    ASSERT_TRUE(full->push(kFirstTestValue));

    std::promise<bool> writerPromise;
    std::future<bool> writerResult{writerPromise.get_future()};
    std::thread writer{[full, promise = std::move(writerPromise)]() mutable {
        promise.set_value(full->push(kSecondTestValue));
    }};
    std::promise<bool> readerPromise;
    std::future<bool> readerResult{readerPromise.get_future()};
    std::thread reader{[empty, promise = std::move(readerPromise)]() mutable {
        int item{};
        promise.set_value(empty->pop(item));
    }};
    EXPECT_EQ(writerResult.wait_for(kBlockWaitTimeout), std::future_status::timeout);
    EXPECT_EQ(readerResult.wait_for(kBlockWaitTimeout), std::future_status::timeout);

    full->beginFlush();
    empty->beginFlush();
    full->abort();
    empty->abort();

    const bool writerUnblocked{
        writerResult.wait_for(kWorkerWaitTimeout) == std::future_status::ready};
    const bool readerUnblocked{
        readerResult.wait_for(kWorkerWaitTimeout) == std::future_status::ready};
    EXPECT_TRUE(writerUnblocked);
    EXPECT_TRUE(readerUnblocked);
    if (writerUnblocked)
        EXPECT_FALSE(writerResult.get());
    if (readerUnblocked)
        EXPECT_FALSE(readerResult.get());
    writer.join();
    reader.join();

    full->endFlush();
    empty->endFlush();
    EXPECT_FALSE(full->isFlushing());
    EXPECT_FALSE(empty->isFlushing());
    EXPECT_TRUE(full->isAborted());
    EXPECT_TRUE(empty->isAborted());
    EXPECT_FALSE(full->push(kThirdTestValue));
    int item{};
    EXPECT_FALSE(empty->pop(item));
    full->reset();
    empty->reset();
    EXPECT_TRUE(full->push(kThirdTestValue));
    EXPECT_TRUE(full->pop(item));
}
} // namespace
