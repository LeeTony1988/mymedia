#include "stage_c_test_helpers.h"
#include <gtest/gtest.h>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace mymedia::tests
{
TEST(SourceManagerTest, RedactUrlForLogMasksCredentialsAndSensitiveQueryParams)
{
    const std::string url{"rtmp://admin:supersecret@10.0.0.1:1935/live/ch1?token=abc123&sig=deadbeef&view=hd&key=xyz&password=p1&secret=s1&auth=tok#frag"};
    const std::string redacted{engine::redactUrlForLog(url)};
    EXPECT_EQ(redacted.find("rtmp://"), 0U);
    EXPECT_NE(redacted.find("10.0.0.1:1935/live/ch1"), std::string::npos);
    EXPECT_NE(redacted.find("view=hd"), std::string::npos);
    for (const std::string secret : {"admin:supersecret", "abc123", "deadbeef", "xyz", "p1", "s1", "tok#frag"})
        EXPECT_EQ(redacted.find(secret), std::string::npos) << redacted;
}

TEST(SourceManagerTest, SingleFlightMergesConcurrentLiveOpensIntoOneUpstream)
{
    auto factory{std::make_shared<CountingFactory>(true)};
    engine::SourceManager manager{factory};
    constexpr std::size_t kWorkers{16};
    std::mutex gateMutex{};
    std::condition_variable gateReady{};
    std::condition_variable gateOpen{};
    std::size_t ready{};
    bool open{};
    std::vector<std::thread> threads{};
    std::vector<std::shared_ptr<engine::IMediaSource>> leases(kWorkers);
    std::vector<base::Status> statuses(kWorkers);
    for (std::size_t index{}; index < kWorkers; ++index)
    {
        threads.emplace_back([&, index]
        {
            {
                std::unique_lock lock{gateMutex};
                ++ready;
                gateReady.notify_one();
                gateOpen.wait(lock, [&open] { return open; });
            }
            statuses[index] = manager.acquireSource("RTMP://127.0.0.1:1935/live/cam1", leases[index]);
        });
    }
    {
        std::unique_lock lock{gateMutex};
        gateReady.wait(lock, [&ready] { return ready == kWorkers; });
        open = true;
    }
    gateOpen.notify_all();
    for (std::thread& thread : threads)
        thread.join();
    for (const base::Status& status : statuses)
        ASSERT_TRUE(status.ok()) << status.message;
    const engine::SourceManagerStats stats{manager.stats()};
    EXPECT_EQ(factory->m_count.load(), 1U);
    EXPECT_EQ(stats.totalUpstreamOpens, 1U);
    EXPECT_EQ(stats.totalLiveReuses, 15U);
    EXPECT_GE(stats.mergedWaiters, 1U);
    EXPECT_EQ(stats.activeLiveHubs, 1U);
    EXPECT_EQ(stats.activeLiveSubscribers, kWorkers);

    for (std::size_t index{}; index + 1 < leases.size(); ++index)
        leases[index].reset();
    EXPECT_EQ(manager.stats().activeLiveHubs, 1U);
    EXPECT_EQ(manager.stats().activeLiveSubscribers, 1U);
    leases.back().reset();
    EXPECT_EQ(manager.stats().activeLiveHubs, 0U);
    EXPECT_EQ(manager.stats().activeLiveSubscribers, 0U);
}

TEST(SourceManagerTest, VodSourcesStayIsolatedPerSessionWithoutHubSharing)
{
    auto factory{std::make_shared<CountingFactory>(false)};
    engine::SourceManager manager{factory};
    std::shared_ptr<engine::IMediaSource> first{};
    std::shared_ptr<engine::IMediaSource> second{};
    ASSERT_TRUE(manager.acquireSource("file:///tmp/sample.mp4", first).ok());
    ASSERT_TRUE(manager.acquireSource("file:///tmp/sample.mp4", second).ok());
    EXPECT_NE(first, second);
    EXPECT_EQ(factory->m_count.load(), 2U);
    const engine::SourceManagerStats stats{manager.stats()};
    EXPECT_EQ(stats.totalUpstreamOpens, 2U);
    EXPECT_EQ(stats.activeLiveHubs, 0U);
    EXPECT_EQ(stats.activeLiveSubscribers, 0U);
}

TEST(SourceManagerTest, StartLiveRecordingSharesLiveHubAndRejectsVodOrExistingPath)
{
    auto liveFactory{std::make_shared<CountingFactory>(true)};
    engine::SourceManager manager{liveFactory};
    std::shared_ptr<engine::IMediaSource> view{};
    ASSERT_TRUE(manager.acquireSource("rtmp://127.0.0.1:1935/live/cam1", view).ok());
    const std::filesystem::path output{std::filesystem::temp_directory_path() / "mymedia-stage-c-manager.mp4"};
    std::error_code error{};
    std::filesystem::remove(output, error);
    std::shared_ptr<engine::StreamRecorder> recorder{};
    ASSERT_TRUE(manager.startLiveRecording("rtmp://127.0.0.1:1935/live/cam1", output.string(), recorder).ok());
    EXPECT_EQ(liveFactory->m_count.load(), 1U);
    EXPECT_EQ(manager.stats().activeLiveHubs, 1U);
    ASSERT_NE(recorder, nullptr);
    recorder->cancel();
    EXPECT_FALSE(std::filesystem::exists(output));

    std::ofstream{output.string()} << "occupied";
    std::shared_ptr<engine::StreamRecorder> rejected{};
    EXPECT_FALSE(manager.startLiveRecording("rtmp://127.0.0.1:1935/live/cam1", output.string(), rejected).ok());
    std::filesystem::remove(output, error);
    view.reset();

    auto vodFactory{std::make_shared<CountingFactory>(false)};
    engine::SourceManager vodManager{vodFactory};
    EXPECT_EQ(vodManager.startLiveRecording("file:///tmp/sample.mp4", output.string(), rejected).code,
              base::ErrorCode::NotSupported);
}

TEST(SourceManagerTest, ReopensLiveUrlAfterFinishedHubEvenWhileOldLeaseAlive)
{
    class Factory final : public engine::IMediaSourceFactory
    {
    public:
        base::Status createSource(const std::string&, std::shared_ptr<engine::IMediaSource>& out) override
        {
            m_current = std::make_shared<MockPushSource>();
            out = m_current;
            return base::Status::Ok();
        }
        std::shared_ptr<MockPushSource> m_current{};
    };

    constexpr char kUrl[]{"rtmp://127.0.0.1:1935/live/reopen"};
    constexpr std::size_t kKeyBytes{16};
    auto factory{std::make_shared<Factory>()};
    engine::SourceManager manager{factory};
    CaptureSink previous{};
    CaptureSink fresh{};
    std::shared_ptr<engine::IMediaSource> first{};
    std::shared_ptr<engine::IMediaSource> second{};
    ASSERT_TRUE(manager.acquireSource(kUrl, first).ok());
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(first->attachSink(&previous, engine::kInitialEpoch).ok());
    ASSERT_EQ(manager.stats().totalUpstreamOpens, 1U);
    const std::shared_ptr<MockPushSource> original{factory->m_current};
    original->end();
    EXPECT_TRUE(previous.m_ended);
    EXPECT_EQ(manager.stats().activeLiveHubs, 0U);

    const base::Status status{manager.acquireSource(kUrl, second)};
    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_NE(second, nullptr);
    EXPECT_NE(first, second);
    ASSERT_NE(original, factory->m_current);
    EXPECT_EQ(manager.stats().totalUpstreamOpens, 2U);
    EXPECT_EQ(manager.stats().activeLiveHubs, 1U);
    ASSERT_TRUE(second->attachSink(&fresh, engine::kInitialEpoch).ok());
    factory->m_current->emitConfig(engine::kInitialEpoch);
    factory->m_current->emit(makeTestPacket(kKeyBytes, true));
    ASSERT_EQ(fresh.m_packets.size(), 1U);
    EXPECT_TRUE(fresh.m_packets.front().isKeyFrame);
    EXPECT_TRUE(previous.m_packets.empty());
    first.reset();
    EXPECT_EQ(manager.stats().activeLiveHubs, 1U);
    second.reset();
    EXPECT_EQ(manager.stats().activeLiveHubs, 0U);
}
} // namespace mymedia::tests
