#include "scoped_test_file.h"
#include "stage_c_media.h"
#include "libs/engine/stage_c_test_helpers.h"
#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include <array>
#include <atomic>
#include "stage_c_loopback_servers.h"
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/source_manager.h>
#include <mymedia/protocol/io_context_pool.h>
#include <mymedia/protocol/protocol_source_factory.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace mymedia::tests
{
#if defined(_WIN32) || defined(__unix__)
namespace
{
constexpr std::size_t kFanoutSoftwareWorkers{4U};
constexpr std::size_t kFanoutIoWorkers{2U};
constexpr std::size_t kFanoutThreadLimit{28U};

class RejectingSink final : public engine::IMediaPacketSink
{
public:
    bool onPacket(engine::MediaPacket) noexcept override { return false; }
    void onConfigTransition(const engine::MediaInfo&, uint64_t) noexcept override {}
    void onEndOfStream(engine::StreamEpoch) noexcept override {}
    void onSourceError(const base::Status& error, engine::StreamEpoch) noexcept override
    {
        m_error = error;
        m_errors += 1;
    }
    base::Status m_error{};
    std::atomic<std::size_t> m_errors{};
};

bool generateFlv(const std::string& path)
{
#ifdef MYMEDIA_FFMPEG_EXECUTABLE
    const std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE
        "\" -nostdin -y -v error -f lavfi -i \"testsrc2=size=320x180:rate=25\""
        " -f lavfi -i \"sine=frequency=440:sample_rate=48000\" -t 1"
        " -c:v libx264 -preset ultrafast -pix_fmt yuv420p -bf 0 -g 15"
        " -c:a aac -ac 2 -f flv \"" + path + "\""};
#ifdef _WIN32
    const std::string wrapped{"\"" + command + "\""};
    return std::system(wrapped.c_str()) == 0;
#else
    return std::system(command.c_str()) == 0;
#endif
#else
    (void)path;
    return false;
#endif
}

bool pollSession(const std::shared_ptr<engine::PlaybackSession>& session, std::chrono::milliseconds duration,
                 uint64_t& frames)
{
    const auto end{std::chrono::steady_clock::now() + duration};
    while (std::chrono::steady_clock::now() < end)
    {
        const engine::PolledVideoFrame frame{session->pollDueFrame(
            std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count())};
        if (frame.result == engine::FramePollResult::FrameReady)
            ++frames;
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
    return frames > 0;
}
} // namespace

TEST(StageCLiveFanoutTest, HttpFlvLoopbackEndToEndSingleFlight16And64FanoutWithRealDecode)
{
    const ScopedTestFile clipFile{"stage-c-live-fanout-source.flv"};
    const std::string& clipPath{clipFile.path()};
    ASSERT_TRUE(generateFlv(clipPath));
    std::ifstream input{clipPath, std::ios::binary};
    ASSERT_TRUE(input.good());
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    input.close();
    ASSERT_GT(bytes.size(), 100U);
    HttpFlvLoopbackServer server{bytes, std::chrono::seconds{10}};
    // Deliver the first configuration only after the entire grid is playing.
    // This lets every decoder use the same 64-route thread budget.
    server.holdMedia();
    ASSERT_TRUE(server.start());
    const std::string url{"http://127.0.0.1:" + std::to_string(server.port()) + "/live/ch1.flv?token=secret123"};
    const std::size_t baselineThreads{processThreadCount()};

    engine::EngineRuntimeConfig runtimeConfig{};
    runtimeConfig.hwDecodePreference = engine::HwDecodePreference::Disabled;
    runtimeConfig.swDecodeWorkers = kFanoutSoftwareWorkers;
    auto runtime{std::make_shared<engine::EngineRuntime>(runtimeConfig)};
    auto pool{std::make_shared<protocol::IoContextPool>(kFanoutIoWorkers, runtime)};
    ASSERT_TRUE(pool->start().ok());
    auto factory{std::make_shared<protocol::ProtocolSourceFactory>(pool)};
    engine::SourceManager sourceManager{factory};
    constexpr std::size_t kFanout{64};
    std::vector<std::shared_ptr<engine::IMediaSource>> sources{};
    std::vector<std::shared_ptr<engine::PlaybackSession>> sessions{};
    sources.reserve(kFanout);
    sessions.reserve(kFanout);
    for (std::size_t index{}; index < kFanout; ++index)
    {
        std::shared_ptr<engine::IMediaSource> source{};
        ASSERT_TRUE(sourceManager.acquireSource(url, source).ok());
        ASSERT_NE(source, nullptr);
        const std::shared_ptr<engine::PlaybackSession> session{runtime->createSession()};
        ASSERT_NE(session, nullptr);
        session->setPriority(index == 0 ? engine::DecodePriority::High : engine::DecodePriority::Low);
        session->setDecodeTierPolicy(index == 0 ? engine::DecodeTierPolicy::LockFull
                                                : engine::DecodeTierPolicy::LockKeyFrameOnly);
        ASSERT_TRUE(session->openWithSource(source).ok());
        sources.push_back(std::move(source));
        sessions.push_back(session);
    }
    for (const std::shared_ptr<engine::PlaybackSession>& session : sessions)
        ASSERT_TRUE(session->start().ok());
    ASSERT_EQ(runtime->visibleSessionCount(), kFanout);
    server.allowMedia();

    uint64_t focusFrames{};
    std::vector<uint64_t> frameCounts(kFanout);
    std::size_t peakThreads{baselineThreads};
    const auto end{std::chrono::steady_clock::now() + std::chrono::milliseconds{4000}};
    while (std::chrono::steady_clock::now() < end)
    {
        peakThreads = std::max(peakThreads, processThreadCount());
        for (std::size_t index{}; index < sessions.size(); ++index)
        {
            const engine::PolledVideoFrame frame{sessions[index]->pollDueFrame(
                std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count())};
            if (frame.result == engine::FramePollResult::FrameReady)
            {
                ++frameCounts[index];
                if (!index)
                {
                    ++focusFrames;
                    EXPECT_EQ(frame.frame.width, 320);
                    EXPECT_EQ(frame.frame.height, 180);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
    const engine::SourceManagerStats fanoutStats{sourceManager.stats()};
    const uint64_t focusDecodedFrames{sessions.front()->stats().decodedVideoFrames};
    const std::size_t advanced{static_cast<std::size_t>(std::count_if(
        frameCounts.begin(), frameCounts.end(), [](uint64_t count) { return count > 0; }))};
    const double saving{(static_cast<double>(kFanout - 1) / static_cast<double>(kFanout)) * 100.0};
    std::cout << "[StageC HTTP-FLV] accepted=" << server.acceptedConnections()
              << " upstreamOpens=" << fanoutStats.totalUpstreamOpens << " savingPercent=" << saving
              << " ioThreads=" << pool->threadCount() << " focusDecodedFrames=" << focusDecodedFrames
              << " focusPresentedFrames=" << focusFrames << " sessionsWithFrames=" << advanced << " baselineThreads=" << baselineThreads
              << " peakThreads=" << peakThreads << " threadDelta=" << (peakThreads - baselineThreads) << '\n';
    EXPECT_EQ(server.acceptedConnections(), 1U);
    EXPECT_EQ(fanoutStats.totalUpstreamOpens, 1U);
    EXPECT_EQ(pool->threadCount(), kFanoutIoWorkers);
    EXPECT_LE(peakThreads, kFanoutThreadLimit);
    EXPECT_GE(focusDecodedFrames, 15U);
    EXPECT_EQ(advanced, kFanout);

    for (const std::shared_ptr<engine::PlaybackSession>& session : sessions)
        session->close();
    sessions.clear();
    sources.clear();
    EXPECT_EQ(sourceManager.stats().activeLiveHubs, 0U);
    EXPECT_EQ(sourceManager.stats().activeLiveSubscribers, 0U);
    runtime->shutdown();
    EXPECT_FALSE(pool->isRunning());
    const engine::EngineRuntimeStats stopped{runtime->stats()};
    EXPECT_EQ(stopped.activeThreads, 0U);
    EXPECT_EQ(stopped.idleThreads, 0U);
    EXPECT_EQ(stopped.reclaimingThreads, 0U);
    server.stop();
}

TEST(StageCLiveFanoutTest, RtmpStopInterruptsAllIncompleteHandshakesAndAllowsRestart)
{
    constexpr std::size_t kClients{3};
    constexpr std::chrono::milliseconds kShutdownLimit{500};
#ifdef _WIN32
    struct ClientRuntime
    {
        WSADATA m_data{};
        bool m_started{WSAStartup(MAKEWORD(2, 2), &m_data) == 0};
        ~ClientRuntime()
        {
            if (m_started)
                WSACleanup();
        }
    } clientRuntime{};
    ASSERT_TRUE(clientRuntime.m_started);
#endif
    RtmpLoopbackServer server{{}};
    ASSERT_TRUE(server.start());
    struct Client
    {
        SOCKET m_socket{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        ~Client()
        {
            if (m_socket == kInvalidSocket)
                return;
#ifdef _WIN32
            ::closesocket(m_socket);
#else
            ::close(m_socket);
#endif
        }
    };
    std::array<Client, kClients> clients{};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(server.port());
    for (const Client& client : clients)
    {
        ASSERT_NE(client.m_socket, kInvalidSocket);
        ASSERT_EQ(::connect(client.m_socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    }
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (server.acceptedConnections() < kClients && stage_c::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    ASSERT_EQ(server.acceptedConnections(), kClients);
    const stage_c::Clock::time_point start{stage_c::Clock::now()};
    server.stop();
    EXPECT_LT(stage_c::Clock::now() - start, kShutdownLimit);
    server.stop();
    ASSERT_TRUE(server.start());
    EXPECT_EQ(server.acceptedConnections(), 0U);
}

TEST(StageCLiveFanoutTest, RtmpAndRtspLoopbackClientsDeliverRealDecodableVideoPackets)
{
    const ScopedTestFile clipFile{"stage-c-live-fanout-source.flv"};
    const std::string& clipPath{clipFile.path()};
    ASSERT_TRUE(generateFlv(clipPath));
    std::ifstream input{clipPath, std::ios::binary};
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    input.close();
    RtmpLoopbackServer rtmp{bytes};
    ASSERT_TRUE(rtmp.start());
    auto pool{std::make_shared<protocol::IoContextPool>(2)};
    auto factory{std::make_shared<protocol::ProtocolSourceFactory>(pool)};
    engine::SourceManager manager{factory};
    std::shared_ptr<engine::IMediaSource> source{};
    const std::string url{"rtmp://127.0.0.1:" + std::to_string(rtmp.port()) + "/live/ch1"};
    ASSERT_TRUE(manager.acquireSource(url, source).ok());
    engine::EngineRuntimeConfig config{};
    config.hwDecodePreference = engine::HwDecodePreference::Disabled;
    config.swDecodeWorkers = 2;
    engine::EngineRuntime runtime{config};
    const std::shared_ptr<engine::PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->openWithSource(source).ok());
    ASSERT_TRUE(session->start().ok());
    uint64_t decoded{};
    int decodedWidth{};
    int decodedHeight{};
    const auto pollEnd{std::chrono::steady_clock::now() + std::chrono::seconds{3}};
    while (std::chrono::steady_clock::now() < pollEnd)
    {
        const engine::PolledVideoFrame frame{session->pollDueFrame(
            std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count())};
        if (frame.result == engine::FramePollResult::FrameReady)
        {
            ++decoded;
            decodedWidth = frame.frame.width;
            decodedHeight = frame.frame.height;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
    const engine::PlaybackSessionStats stats{session->stats()};
    std::cout << "[StageC RTMP] status=" << session->status().message
              << " sourceVideoCodec=" << session->mediaInfo().video.codec << '\n';
    std::cout << "[StageC RTMP] accepted=" << rtmp.acceptedConnections()
              << " presentedFrames=" << decoded << " decodedFrames=" << stats.decodedVideoFrames << '\n';
    EXPECT_GE(stats.decodedVideoFrames, 5U);
    EXPECT_EQ(decodedWidth, 320);
    EXPECT_EQ(decodedHeight, 180);
    session->close();
    source.reset();
    runtime.shutdown();
    rtmp.stop();

    RtspLoopbackServer rtsp{bytes};
    ASSERT_TRUE(rtsp.start());
    auto rtspPool{std::make_shared<protocol::IoContextPool>(2)};
    auto rtspFactory{std::make_shared<protocol::ProtocolSourceFactory>(rtspPool)};
    engine::SourceManager rtspManager{rtspFactory};
    std::shared_ptr<engine::IMediaSource> rtspSource{};
    const std::string rtspUrl{"rtsp://127.0.0.1:" + std::to_string(rtsp.port()) + "/live/ch1"};
    ASSERT_TRUE(rtspManager.acquireSource(rtspUrl, rtspSource).ok());
    engine::EngineRuntime rtspRuntime{config};
    const std::shared_ptr<engine::PlaybackSession> rtspSession{rtspRuntime.createSession()};
    ASSERT_TRUE(rtspSession->openWithSource(rtspSource).ok());
    ASSERT_TRUE(rtspSession->start().ok());
    uint64_t rtspDecoded{};
    int rtspWidth{};
    int rtspHeight{};
    const auto rtspEnd{std::chrono::steady_clock::now() + std::chrono::seconds{3}};
    while (std::chrono::steady_clock::now() < rtspEnd)
    {
        const engine::PolledVideoFrame frame{rtspSession->pollDueFrame(
            std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count())};
        if (frame.result == engine::FramePollResult::FrameReady)
        {
            ++rtspDecoded;
            rtspWidth = frame.frame.width;
            rtspHeight = frame.frame.height;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{16});
    }
    std::cout << "[StageC RTSP] accepted=" << rtsp.acceptedConnections()
              << " presentedFrames=" << rtspDecoded << " decodedFrames=" << rtspSession->stats().decodedVideoFrames
              << " status=" << rtspSession->status().message << " codec=" << rtspSession->mediaInfo().video.codec << '\n';
    EXPECT_GE(rtspDecoded, 5U);
    EXPECT_EQ(rtspWidth, 320);
    EXPECT_EQ(rtspHeight, 180);
    rtspSession->close();
    rtspSource.reset();
    rtspRuntime.shutdown();
    rtsp.stop();
}

TEST(StageCLiveFanoutTest, RtspInBandSpsReconnectSuppressesDegradedConfigAndPreservesRecorder)
{
    constexpr std::size_t kFirstPlay{1};
    constexpr std::size_t kResumedPlay{2};
    constexpr uint64_t kFirstGopPackets{stage_c::kGopFrames};
    constexpr double kSecondGopSec{double{stage_c::kGopFrames} / stage_c::kFps};
    RtspLoopbackServer server{stage_c::flv(), RtspLoopbackServer::Parameters::InBand};
    ASSERT_TRUE(server.start());
    const std::string url{"rtsp://127.0.0.1:" + std::to_string(server.port()) + "/live/in-band"};
    auto client{std::make_shared<protocol::RtspClientSource>(url)};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(client).ok());
    engine::EngineRuntimeConfig config{};
    config.hwDecodePreference = engine::HwDecodePreference::Disabled;
    engine::EngineRuntime runtime{config};
    const std::shared_ptr<engine::PlaybackSession> preview{runtime.createSession()};
    ASSERT_NE(preview, nullptr);
    ASSERT_TRUE(preview->openWithSource(hub.subscribe()).ok());
    ASSERT_TRUE(preview->start().ok());
    const ScopedTestFile outputFile{"in-band.mp4"};
    const std::string& output{outputFile.path()};
    engine::StreamRecorder recorder{};
    ASSERT_TRUE(recorder.start(hub, output).ok());
    const auto waitFor{[](const auto& ready) {
        const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
        while (!ready() && stage_c::Clock::now() < deadline)
            std::this_thread::sleep_for(stage_c::kPollDelay);
        return ready();
    }};
    ASSERT_TRUE(waitFor([&] { return server.playRequests() >= kFirstPlay; }));
    ASSERT_TRUE(client->mediaInfo().video.extradata.empty());
    ASSERT_EQ(client->mediaInfo().video.width, 0);
    server.allowMedia();
    ASSERT_TRUE(waitFor([&] { return recorder.stats().writtenPackets >= kFirstGopPackets; }))
        << recorder.stats().lastError.message;
    const uint64_t before{recorder.stats().writtenPackets};
    const uint64_t epoch{hub.stats().configEpoch};
    const uint64_t timeline{preview->stats().streamEpoch};
    const engine::MediaInfo complete{client->mediaInfo()};
    ASSERT_EQ(complete.video.width, stage_c::kWidth);
    ASSERT_EQ(complete.video.height, stage_c::kHeight);
    ASSERT_FALSE(complete.video.extradata.empty());
    ASSERT_TRUE(waitFor([&] { return preview->stats().decodedVideoFrames > 0; })) << preview->status().message;

    // PLAY proves that the client processed DESCRIBE. RTP remains gated, so a
    // transient loss of the first connection's parameter sets cannot be hidden.
    server.disconnectFirst();
    ASSERT_TRUE(waitFor([&] { return server.playRequests() >= kResumedPlay; })) << client->stats().lastError.message;
    ASSERT_GE(server.acceptedConnections(), kResumedPlay);
    EXPECT_EQ(client->stats().reconnectCount, 1U);
    EXPECT_EQ(hub.stats().configEpoch, epoch);
    EXPECT_TRUE(client->mediaInfo().sameStreamConfiguration(complete));
    EXPECT_EQ(recorder.stats().state, engine::RecorderState::Recording) << recorder.stats().lastError.message;
    EXPECT_EQ(recorder.stats().writtenPackets, before);
    server.allowMedia();
    ASSERT_TRUE(waitFor([&] { return recorder.stats().writtenPackets >= before + kFirstGopPackets; }))
        << recorder.stats().lastError.message;
    EXPECT_EQ(hub.stats().configEpoch, epoch);
    EXPECT_GT(preview->stats().streamEpoch, timeline);
    EXPECT_FALSE(std::filesystem::exists(output));
    const base::Status stopped{recorder.stop()};
    ASSERT_TRUE(stopped.ok()) << stopped.message;
    EXPECT_EQ(recorder.stats().state, engine::RecorderState::Stopped);
    ASSERT_TRUE(std::filesystem::exists(output));
    preview->close();
    hub.stop();
    server.stop();

    const std::shared_ptr<engine::PlaybackSession> replay{runtime.createSession()};
    ASSERT_NE(replay, nullptr);
    ASSERT_TRUE(replay->open(output).ok()) << replay->status().message;
    ASSERT_TRUE(replay->start().ok());
    bool firstGop{};
    bool secondGop{};
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (!secondGop && stage_c::Clock::now() < deadline)
    {
        const double now{std::chrono::duration<double>{stage_c::Clock::now().time_since_epoch()}.count()};
        const engine::PolledVideoFrame frame{replay->pollDueFrame(now)};
        if (frame.result == engine::FramePollResult::FrameReady)
        {
            EXPECT_EQ(frame.frame.width, stage_c::kWidth);
            EXPECT_EQ(frame.frame.height, stage_c::kHeight);
            firstGop |= frame.frame.ptsSec < kSecondGopSec;
            secondGop |= frame.frame.ptsSec >= kSecondGopSec;
        }
        std::this_thread::sleep_for(stage_c::kPollDelay);
    }
    EXPECT_TRUE(firstGop);
    EXPECT_TRUE(secondGop) << replay->status().message;
    std::cout << "[StageC RTSP in-band] accepted=" << server.acceptedConnections()
              << " epoch=" << epoch << " writtenBefore=" << before
              << " writtenAfter=" << recorder.stats().writtenPackets
              << " replayedBothGops=" << (firstGop && secondGop) << '\n';
    replay->close();
}

TEST(StageCLiveFanoutTest, DisconnectReconnectAndSlowRecorderIsolationZeroStall)
{
    const ScopedTestFile clipFile{"stage-c-live-fanout-source.flv"};
    const std::string& clipPath{clipFile.path()};
    ASSERT_TRUE(generateFlv(clipPath));
    std::ifstream input{clipPath, std::ios::binary};
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    input.close();
    HttpFlvLoopbackServer flaky{bytes, std::chrono::milliseconds{300}};
    ASSERT_TRUE(flaky.start());
    protocol::ReconnectPolicy policy{};
    policy.enabled = true;
    policy.initialDelayMs = 100;
    policy.maxDelayMs = 400;
    auto pool{std::make_shared<protocol::IoContextPool>(2)};
    class ObservedFactory final : public engine::IMediaSourceFactory
    {
    public:
        ObservedFactory(std::shared_ptr<protocol::IoContextPool> io, protocol::ReconnectPolicy options)
            : m_factory{std::move(io), options} {}
        base::Status createSource(const std::string& address, std::shared_ptr<engine::IMediaSource>& out) override
        {
            const base::Status result{m_factory.createSource(address, out)};
            m_client = std::dynamic_pointer_cast<protocol::HttpFlvClientSource>(out);
            return result;
        }
        protocol::ProtocolSourceFactory m_factory;
        std::weak_ptr<protocol::HttpFlvClientSource> m_client{};
    };
    auto factory{std::make_shared<ObservedFactory>(pool, policy)};
    engine::SourceManager manager{factory};
    std::shared_ptr<engine::IMediaSource> source{};
    const std::string url{"http://127.0.0.1:" + std::to_string(flaky.port()) + "/live/ch_flaky.flv"};
    ASSERT_TRUE(manager.acquireSource(url, source).ok());
    engine::SubscriberOptions slowOptions{};
    slowOptions.slowPolicy = engine::SlowConsumerPolicy::ErrorAndDetach;
    slowOptions.maxQueuePackets = 1;
    RejectingSink slowSink{};
    std::shared_ptr<engine::IMediaSource> slowSource{};
    ASSERT_TRUE(manager.acquireSource(url, slowSource, slowOptions).ok());
    ASSERT_TRUE(slowSource->attachSink(&slowSink, engine::kInitialEpoch).ok());
    engine::EngineRuntimeConfig config{};
    config.hwDecodePreference = engine::HwDecodePreference::Disabled;
    config.swDecodeWorkers = 2;
    engine::EngineRuntime runtime{config};
    const std::shared_ptr<engine::PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->openWithSource(source).ok());
    ASSERT_TRUE(session->start().ok());
    const ScopedTestFile recordingFile{"recorded.flv"};
    const std::string& recordingPath{recordingFile.path()};
    std::shared_ptr<engine::StreamRecorder> recorder{};
    const base::Status recordingStatus{manager.startLiveRecording(url, recordingPath, recorder)};
    ASSERT_TRUE(recordingStatus.ok()) << recordingStatus.message;
    uint64_t decoded{};
    pollSession(session, std::chrono::seconds{3}, decoded);
    const std::shared_ptr<protocol::HttpFlvClientSource> client{factory->m_client.lock()};
    ASSERT_NE(client, nullptr);
    const protocol::ProtocolClientStats clientStats{client->stats()};
    std::cout << "[StageC reconnect] accepted=" << flaky.acceptedConnections()
              << " reconnectCount=" << clientStats.reconnectCount << " presentedFrames=" << decoded
              << " decodedFrames=" << session->stats().decodedVideoFrames << '\n';
    EXPECT_GE(flaky.acceptedConnections(), 2U);
    EXPECT_GE(clientStats.reconnectCount, 1U);
    EXPECT_GE(session->stats().decodedVideoFrames, 5U);
    EXPECT_EQ(slowSink.m_errors.load(), 1U);
    slowSource.reset();
    ASSERT_TRUE(recorder->stop().ok()) << recorder->stats().lastError.message;
    EXPECT_EQ(recorder->stats().state, engine::RecorderState::Stopped);
    EXPECT_GT(recorder->stats().writtenPackets, 0U);
    EXPECT_GT(recorder->stats().writtenBytes, 0U);
    EXPECT_TRUE(std::filesystem::exists(recordingPath));
    const std::shared_ptr<engine::PlaybackSession> playback{runtime.createSession()};
    ASSERT_NE(playback, nullptr);
    ASSERT_TRUE(playback->open(recordingPath).ok());
    ASSERT_TRUE(playback->start().ok());
    constexpr std::chrono::milliseconds kPlaybackWindow{500};
    uint64_t replayed{};
    EXPECT_TRUE(pollSession(playback, kPlaybackWindow, replayed));
    playback->close();
    std::cout << "[StageC live recorder] packets=" << recorder->stats().writtenPackets
              << " bytes=" << recorder->stats().writtenBytes << " slowErrors=" << slowSink.m_errors.load()
              << " replayedFrames=" << replayed
              << " published=" << std::filesystem::exists(recordingPath) << '\n';
    session->close();
    source.reset();
    runtime.shutdown();
    flaky.stop();
}

TEST(StageCLiveFanoutTest, SetAudioAudibleBeforeAsyncLiveConfigActivatesAudioWhenConfigArrives)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    auto source{std::make_shared<MockPushSource>()};
    engine::EngineRuntimeConfig config{};
    config.hwDecodePreference = engine::HwDecodePreference::Disabled;
    engine::EngineRuntime runtime{config};
    engine::AudioRouter* router{runtime.audioRouter()};
    ASSERT_NE(router, nullptr);
    const std::shared_ptr<engine::PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->openWithSource(source).ok());
    ASSERT_FALSE(session->mediaInfo().hasAudio());
    session->setAudioAudible(true);
    ASSERT_TRUE(session->start().ok());
    ASSERT_EQ(session->stats().audioState, engine::AudioActivationState::Dormant);
    ASSERT_EQ(session->audioTrackId(), engine::kInvalidAudioTrackId);

    // Deliver the first configuration only after playback and the audio request.
    source->emitConfig(clip.info, clip.epoch);
    ASSERT_TRUE(session->mediaInfo().hasAudio());
    ASSERT_NE(session->audioTrackId(), engine::kInvalidAudioTrackId);
    router->setFocusTrack(session->audioTrackId());
    constexpr std::size_t kBlockFrames{480};
    std::array<int16_t, kBlockFrames * engine::kDefaultAudioChannels> block{};
    bool audible{};
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    // Queue a GOP before polling. Sleeping between individual interleaved
    // packets can put every audio timestamp behind the running master clock.
    constexpr double kPrerollSec{double{stage_c::kGopFrames} / stage_c::kFps};
    for (const engine::MediaPacket& packet : clip.packets)
    {
        if (packet.dtsSec >= kPrerollSec)
            break;
        source->emit(packet);
    }
    while (!audible && stage_c::Clock::now() < deadline)
    {
        session->pollDueFrame(std::chrono::duration<double>{stage_c::Clock::now().time_since_epoch()}.count());
        router->renderBlockForTest(block.data(), kBlockFrames, 0.0);
        audible = std::any_of(block.begin(), block.end(), [](int16_t sample) { return sample != 0; });
        std::this_thread::sleep_for(stage_c::kPollDelay);
    }
    const engine::PlaybackSessionStats stats{session->stats()};
    std::cout << "[StageC audio] decodedFrames=" << stats.decodedAudioFrames
              << " nonSilentPcm=" << audible << '\n';
    EXPECT_TRUE(audible) << session->status().message;
    EXPECT_GT(stats.decodedAudioFrames, 0U);
    EXPECT_EQ(stats.audioState, engine::AudioActivationState::Active);
    session->close();
    EXPECT_EQ(router->stats().activeTrackCount, 0U);
}

TEST(StageCLiveFanoutTest, HttpFlvGracefulChunkedEosDeliversOnEndOfStreamWithoutInfiniteReconnect)
{
    class TerminalSink final : public engine::IMediaPacketSink
    {
    public:
        bool onPacket(engine::MediaPacket) noexcept override
        {
            ++m_packets;
            return true;
        }
        void onConfigTransition(const engine::MediaInfo&, uint64_t) noexcept override {}
        void onEndOfStream(engine::StreamEpoch epoch) noexcept override
        {
            m_epoch = epoch;
            ++m_ends;
        }
        void onSourceError(const base::Status&, engine::StreamEpoch) noexcept override { ++m_errors; }

        std::atomic<engine::StreamEpoch> m_epoch{engine::kInvalidEpoch};
        std::atomic<std::size_t> m_packets{};
        std::atomic<unsigned> m_ends{};
        std::atomic<unsigned> m_errors{};
    };

    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    // Hold TCP open past the assertion deadline. Only the zero chunk can signal EOS.
    HttpFlvLoopbackServer server{stage_c::flv(), stage_c::kWaitLimit, HttpFlvLoopbackServer::Ending::FinalChunk};
    ASSERT_TRUE(server.start());
    TerminalSink sink{};
    protocol::HttpFlvClientSource client{};
    const std::string url{"http://127.0.0.1:" + std::to_string(server.port()) + "/live/finite.flv"};
    ASSERT_TRUE(client.open(url).ok());
    ASSERT_TRUE(client.attachSink(&sink, engine::kInitialEpoch).ok());
    const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
    while (!sink.m_ends && !sink.m_errors && stage_c::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_c::kPollDelay);
    constexpr std::chrono::milliseconds kRetryWindow{2 * protocol::kDefaultReconnectInitialDelayMs};
    std::this_thread::sleep_for(kRetryWindow);
    const protocol::ProtocolClientStats stats{client.stats()};
    std::cout << "[StageC graceful EOS] accepted=" << server.acceptedConnections()
              << " reconnectCount=" << stats.reconnectCount << " packets=" << sink.m_packets.load()
              << " ends=" << sink.m_ends.load() << " errors=" << sink.m_errors.load() << '\n';
    EXPECT_EQ(sink.m_ends.load(), 1U) << stats.lastError.message;
    EXPECT_EQ(sink.m_epoch.load(), engine::kInitialEpoch);
    EXPECT_EQ(sink.m_errors.load(), 0U);
    EXPECT_EQ(sink.m_packets.load(), clip.packets.size());
    EXPECT_EQ(server.acceptedConnections(), 1U);
    EXPECT_EQ(stats.reconnectCount, 0U);
    EXPECT_FALSE(stats.connected);
    client.detachSink();
}
#else
TEST(StageCLiveFanoutTest, RequiresLoopbackSockets)
{
    GTEST_SKIP() << "Stage C loopback requires Winsock or POSIX sockets";
}
#endif
} // namespace mymedia::tests
