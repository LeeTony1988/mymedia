#include "integration/scoped_test_file.h"
#include <mymedia/engine/engine_runtime.h>
#include "stage_c_test_helpers.h"
#include "integration/stage_b_media.h"
#if defined(MYMEDIA_TEST_PROTOCOL) && defined(_WIN32)
#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#include <mymedia/protocol/protocol_source_factory.h>
#include <future>
#endif
#include <gtest/gtest.h>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace mymedia::tests
{
namespace
{
void checkFfmpegPacket(const std::string& url)
{
    constexpr std::size_t kOnePacket{1};
    CaptureSink sink{};
    std::shared_ptr<engine::IMediaSource> source{};
    const base::Status opened{engine::createFfmpegStreamSourceFactory()->createSource(url, source)};
    ASSERT_TRUE(opened.ok()) << opened.message;
    ASSERT_NE(source, nullptr);
    EXPECT_TRUE(source->mediaInfo().hasVideo());
    EXPECT_TRUE(source->mediaInfo().hasAudio());
    ASSERT_TRUE(source->attachSink(&sink, engine::kInitialEpoch).ok());
    bool eof{};
    const base::Status read{source->pullBatch(kOnePacket, engine::kInitialEpoch, eof)};
    source->detachSink();
    ASSERT_TRUE(read.ok()) << read.message;
    ASSERT_FALSE(sink.m_packets.empty());
    const engine::MediaPacket& packet{sink.m_packets.front()};
    EXPECT_TRUE(packet.mediaType == engine::MediaType::Video || packet.mediaType == engine::MediaType::Audio);
    EXPECT_GT(packet.size, 0U);
    EXPECT_NE(packet.data, nullptr);
}
} // namespace

TEST(SourceManagerTest, TC_ENG_01_LocalFactoryRejectsNetworkProtocols)
{
    const auto factory{engine::createLocalFileSourceFactory()};
    for (const char* url : {"http://127.0.0.1:18080/live.flv", "rtmp://127.0.0.1:1935/live/test",
             "rtsp://127.0.0.1:8554/stream"})
    {
        SCOPED_TRACE(url);
        std::shared_ptr<engine::IMediaSource> source{};
        EXPECT_FALSE(factory->createSource(url, source).ok());
        EXPECT_FALSE(source);
    }
#if defined(MYMEDIA_TEST_PROTOCOL) && defined(_WIN32)
    // A closed port alone would also fail with a permissive whitelist.
    HttpFlvLoopbackServer server{stage_c::liveFlv(), stage_c::kWaitLimit};
    ASSERT_TRUE(server.start());
    std::shared_ptr<engine::IMediaSource> source{};
    EXPECT_FALSE(factory->createSource(stage_c::liveUrl(server.port()), source).ok());
    EXPECT_EQ(server.acceptedConnections(), 0U);
#endif
}

TEST(SourceManagerTest, TC_ENG_02_FfmpegReadsLocalPacket)
{
    checkFfmpegPacket(stage_b::samplePath());
}

TEST(SourceManagerTest, TC_ENG_04_LocalFileIsSeekable)
{
    std::shared_ptr<engine::IMediaSource> source{};
    ASSERT_TRUE(engine::createFfmpegStreamSourceFactory()->createSource(stage_b::samplePath(), source).ok());
    ASSERT_NE(source, nullptr);
    EXPECT_FALSE(source->capabilities().isLive);
    EXPECT_TRUE(source->capabilities().seekable);
}

#if defined(MYMEDIA_TEST_PROTOCOL) && defined(_WIN32)
TEST(SourceManagerTest, TC_ENG_06_FfmpegReadsLivePacket)
{
    HttpFlvLoopbackServer server{stage_c::liveFlv(), stage_c::kWaitLimit};
    ASSERT_TRUE(server.start());
    checkFfmpegPacket(stage_c::liveUrl(server.port()));
}

TEST(SourceManagerTest, TC_ENG_03_InterruptsBlockedOpen)
{
    constexpr std::chrono::milliseconds kBeforeCancel{150};
    constexpr std::chrono::milliseconds kCancelLimit{1500};
    HttpFlvLoopbackServer server{{}, stage_c::kWaitLimit, HttpFlvLoopbackServer::Ending::Silent};
    ASSERT_TRUE(server.start());
    auto cancelled{std::make_shared<std::atomic<bool>>(false)};
    std::future<base::Status> result{std::async(std::launch::async, [cancelled, url = stage_c::liveUrl(server.port())] {
        std::shared_ptr<engine::IMediaSource> source{};
        return engine::createFfmpegStreamSourceFactory()->createSource(url, source, cancelled);
    })};
    const auto deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (!server.acceptedConnections() && stage_c::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    ASSERT_EQ(server.acceptedConnections(), 1U);
    ASSERT_EQ(result.wait_for(kBeforeCancel), std::future_status::timeout);
    const auto start{stage_c::Clock::now()};
    cancelled->store(true, std::memory_order_release);
    const std::future_status state{result.wait_for(kCancelLimit)};
    const auto elapsed{stage_c::Clock::now() - start};
    std::cout << "Blocked open cancellation: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
    if (state != std::future_status::ready)
        server.stop();
    ASSERT_EQ(state, std::future_status::ready);
    EXPECT_LT(elapsed, kCancelLimit);
    const base::Status status{result.get()};
    EXPECT_EQ(status.code, base::ErrorCode::Aborted) << status.message;
}

TEST(SourceManagerTest, TC_ENG_07_DurationlessStreamIsLive)
{
    HttpFlvLoopbackServer server{stage_c::liveFlv(), stage_c::kWaitLimit};
    ASSERT_TRUE(server.start());
    std::shared_ptr<engine::IMediaSource> source{};
    const base::Status opened{engine::createFfmpegStreamSourceFactory()->createSource(
        stage_c::liveUrl(server.port()), source)};
    ASSERT_TRUE(opened.ok()) << opened.message;
    ASSERT_NE(source, nullptr);
    EXPECT_LE(source->mediaInfo().durationSec, 0.0);
    EXPECT_TRUE(source->capabilities().isLive);
    EXPECT_FALSE(source->capabilities().seekable);
}

TEST(SourceManagerTest, TC_ENG_05_ProtocolAndFfmpegUseIndependentUpstreams)
{
    constexpr std::size_t kIndependentConnections{2};
    HttpFlvLoopbackServer server{stage_c::liveFlv(), stage_c::kWaitLimit};
    ASSERT_TRUE(server.start());
    const std::string url{stage_c::liveUrl(server.port())};
    engine::SourceManager asio{std::make_shared<protocol::ProtocolSourceFactory>()};
    engine::SourceManager ffmpeg{engine::createFfmpegStreamSourceFactory()};
    std::shared_ptr<engine::IMediaSource> first{};
    std::shared_ptr<engine::IMediaSource> second{};
    const base::Status opened{asio.acquireSource(url, first)};
    ASSERT_TRUE(opened.ok()) << opened.message;
    EXPECT_EQ(asio.stats().totalUpstreamOpens, 1U);
    EXPECT_EQ(ffmpeg.stats().totalUpstreamOpens, 0U);
    const base::Status other{ffmpeg.acquireSource(url, second)};
    ASSERT_TRUE(other.ok()) << other.message;
    EXPECT_NE(first, second);
    EXPECT_EQ(server.acceptedConnections(), kIndependentConnections);
    EXPECT_EQ(asio.stats().totalUpstreamOpens, 1U);
    EXPECT_EQ(ffmpeg.stats().totalUpstreamOpens, 1U);
    EXPECT_EQ(asio.stats().activeLiveSubscribers, 1U);
    second.reset();
    EXPECT_EQ(asio.stats().activeLiveSubscribers, 1U);
}
#endif

TEST(SourceManagerTest, RedactUrlForLogMasksCredentialsAndSensitiveQueryParams)
{
    const std::string url{"rtmp://admin:supersecret@10.0.0.1:1935/live/ch1?token=abc123&sig=deadbeef&view=hd&key=xyz&password=p1&secret=s1&auth=tok#frag"};
    const std::string redacted{engine::redactUrlForLog(url)};
    EXPECT_EQ(redacted.find("rtmp://"), 0U);
    EXPECT_NE(redacted.find("10.0.0.1:1935/live/ch1"), std::string::npos);
    EXPECT_EQ(redacted.find("view=hd"), std::string::npos);
    for (const std::string secret : {"admin:supersecret", "abc123", "deadbeef", "xyz", "p1", "s1", "tok#frag"})
        EXPECT_EQ(redacted.find(secret), std::string::npos) << redacted;
    EXPECT_EQ(redacted.find("#frag"), std::string::npos);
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
    const ScopedTestFile file{"manager.mp4"};
    const std::filesystem::path output{file.path()};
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
    ASSERT_TRUE(std::filesystem::remove(output));
    view.reset();

    auto vodFactory{std::make_shared<CountingFactory>(false)};
    engine::SourceManager vodManager{vodFactory};
    EXPECT_EQ(vodManager.startLiveRecording("file:///tmp/sample.mp4", output.string(), rejected).code,
              base::ErrorCode::NotSupported);
}

TEST(SourceManagerTest, RecordingStopsWithBoundRuntimeAndCannotEscapeItsShutdown)
{
    auto runtime{std::make_shared<engine::EngineRuntime>()};
    engine::SourceManager manager{std::make_shared<CountingFactory>(true)};
    manager.bindRuntime(runtime);
    const ScopedTestFile file{"runtime-managed.mp4"};
    const std::string url{"rtmp://127.0.0.1:1935/live/cam1"};
    std::shared_ptr<engine::StreamRecorder> recorder{};
    ASSERT_TRUE(manager.startLiveRecording(url, file.path(), recorder).ok());
    runtime->shutdown();
    EXPECT_FALSE(recorder->isRunning());
    EXPECT_EQ(manager.startLiveRecording(url, file.path(), recorder).code, base::ErrorCode::Aborted);
    EXPECT_FALSE(recorder);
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
