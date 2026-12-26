#include <gtest/gtest.h>
#include <mymedia/base/bounded_queue.h>
#include <future>
#include <memory>

namespace
{
using mymedia::base::BoundedQueue;
using namespace std::chrono_literals;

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
} // namespace
