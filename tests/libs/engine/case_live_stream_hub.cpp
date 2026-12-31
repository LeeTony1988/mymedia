#include "integration/scoped_test_file.h"
#include "stage_c_test_helpers.h"
#include <mymedia/engine/live_stream_hub.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/stream_recorder.h>
#ifdef MYMEDIA_TEST_PROTOCOL
#include "integration/stage_c_media.h"
#endif
#include <stdexcept>
#include <iostream>
#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

namespace mymedia::tests
{
namespace
{
#ifdef MYMEDIA_TEST_PROTOCOL
bool decodeOneFrame(const std::string& path, int& width, int& height)
{
    engine::EngineRuntimeConfig config{};
    config.hwDecodePreference = engine::HwDecodePreference::Disabled;
    engine::EngineRuntime runtime{config};
    const std::shared_ptr<engine::PlaybackSession> session{runtime.createSession()};
    if (!session || !session->open(path).ok() || !session->start().ok())
        return false;
    const auto end{std::chrono::steady_clock::now() + std::chrono::seconds{4}};
    bool decoded{};
    while (std::chrono::steady_clock::now() < end && !decoded)
    {
        const engine::PolledVideoFrame frame{session->pollDueFrame(
            std::chrono::duration<double>{std::chrono::steady_clock::now().time_since_epoch()}.count())};
        if (frame.result == engine::FramePollResult::FrameReady)
        {
            width = frame.frame.width;
            height = frame.frame.height;
            decoded = width > 0 && height > 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    session->close();
    runtime.shutdown();
    return decoded;
}

#endif

engine::MediaInfo videoInfo()
{
    engine::MediaInfo info{};
    info.video.streamIndex = 0;
    info.video.codec = "h264";
    info.video.width = 320;
    info.video.height = 180;
    return info;
}
}

TEST(LiveStreamHubTest, EarlyPacketCannotPublishOrMaskNewConfiguration)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(engine::kInitialEpoch);
    const std::shared_ptr<engine::IMediaSource> subscription{hub.subscribe()};
    CaptureSink sink{};
    ASSERT_TRUE(subscription->attachSink(&sink, engine::kInitialEpoch).ok());
    const uint64_t next{engine::kInitialEpoch + 1U};
    source->emit(makeTestPacket(sizeof(uint64_t), true, next));
    EXPECT_EQ(hub.stats().configEpoch, engine::kInitialEpoch);
    EXPECT_EQ(sink.m_epochs.size(), 1U);
    EXPECT_TRUE(sink.m_packets.empty());
    engine::MediaInfo changed{videoInfo()};
    changed.video.width *= 2;
    source->emitConfig(changed, next);
    ASSERT_EQ(sink.m_epochs.back(), next);
    EXPECT_EQ(sink.m_infos.back().video.width, changed.video.width);
    source->emit(makeTestPacket(sizeof(uint64_t), true, next));
    ASSERT_EQ(sink.m_packets.size(), 1U);
    EXPECT_EQ(sink.m_packets.back().configEpoch, next);
    hub.stop();
}

TEST(LiveStreamHubTest, GopCacheBoundedAndInstantKeyframeReplay)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveHubOptions options{};
    options.maxGopPackets = 3;
    options.maxGopBytes = 30;
    engine::LiveStreamHub hub{options};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    source->emit(makeTestPacket(8, true, 1, 1.0));
    source->emit(makeTestPacket(8, false, 1, 1.04));
    source->emit(makeTestPacket(8, false, 1, 1.08));
    source->emit(makeTestPacket(8, true, 1, 2.0));
    source->emit(makeTestPacket(8, false, 1, 2.04));
    source->emit(makeTestPacket(8, false, 1, 2.08));

    const engine::LiveHubStats bounded{hub.stats()};
    EXPECT_LE(bounded.gopPackets, options.maxGopPackets);
    EXPECT_LE(bounded.gopBytes, options.maxGopBytes);

    auto subscription{hub.subscribe()};
    ASSERT_NE(subscription, nullptr);
    CaptureSink sink{};
    ASSERT_TRUE(subscription->attachSink(&sink, engine::kInitialEpoch).ok());
    ASSERT_FALSE(sink.m_packets.empty());
    EXPECT_TRUE(sink.m_packets.front().isKeyFrame);
    EXPECT_DOUBLE_EQ(sink.m_packets.front().ptsSec, 2.0);
    EXPECT_EQ(sink.m_epochs.back(), 1U);
    hub.stop();
}

TEST(LiveStreamHubTest, SlowPreviewDropToNextKeyFrameDoesNotStallFastSubscribers)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    auto fast{hub.subscribe()};
    engine::SubscriberOptions slowOptions{};
    slowOptions.slowPolicy = engine::SlowConsumerPolicy::DropToNextKeyFrame;
    slowOptions.maxQueuePackets = 1;
    auto slow{hub.subscribe(slowOptions)};
    ASSERT_NE(fast, nullptr);
    ASSERT_NE(slow, nullptr);
    CaptureSink fastSink{};
    CaptureSink slowSink{false};
    ASSERT_TRUE(fast->attachSink(&fastSink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(slow->attachSink(&slowSink, engine::kInitialEpoch).ok());
    constexpr std::size_t kPacketsPerGop{4};
    for (std::size_t gop{}; gop < 4; ++gop)
    {
        for (std::size_t index{}; index < kPacketsPerGop; ++index)
            source->emit(makeTestPacket(12, index == 0, 1, static_cast<double>(gop) + index * 0.04));
    }
    EXPECT_EQ(fastSink.m_packets.size(), 4U * kPacketsPerGop);
    EXPECT_GT(hub.stats().packetsDroppedSlowPreview, 0U);
    ASSERT_FALSE(slowSink.m_packets.empty());
    EXPECT_TRUE(slowSink.m_packets.back().isKeyFrame);
    hub.stop();
}

TEST(LiveStreamHubTest, SlowRecorderErrorAndDetachIsolatesPreviewSubscribers)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    auto fast{hub.subscribe()};
    engine::SubscriberOptions recorderOptions{};
    recorderOptions.slowPolicy = engine::SlowConsumerPolicy::ErrorAndDetach;
    recorderOptions.maxQueuePackets = 1;
    auto recorder{hub.subscribe(recorderOptions)};
    ASSERT_NE(fast, nullptr);
    ASSERT_NE(recorder, nullptr);
    CaptureSink fastSink{};
    CaptureSink recorderSink{false};
    ASSERT_TRUE(fast->attachSink(&fastSink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(recorder->attachSink(&recorderSink, engine::kInitialEpoch).ok());
    source->emit(makeTestPacket(10, true));
    source->emit(makeTestPacket(10, false, 1, 0.04));
    source->emit(makeTestPacket(10, false, 1, 0.08));
    EXPECT_GE(hub.stats().slowRecordersDetached, 1U);
    EXPECT_EQ(hub.stats().subscriberCount, 1U);
    EXPECT_EQ(recorderSink.m_errors, 1U);
    EXPECT_EQ(fastSink.m_packets.size(), 3U);
    hub.stop();
}

TEST(LiveStreamHubTest, ConfigEpochTransitionUpdatesGopAndNotifiesSubscribers)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    auto first{hub.subscribe()};
    CaptureSink firstSink{};
    ASSERT_TRUE(first->attachSink(&firstSink, engine::kInitialEpoch).ok());
    source->emit(makeTestPacket(8, true, 1));
    engine::MediaInfo updated{videoInfo()};
    updated.video.width = 640;
    updated.video.height = 360;
    source->emitConfig(updated, 2);
    source->emit(makeTestPacket(8, true, 2, 1.0));
    auto second{hub.subscribe()};
    CaptureSink secondSink{};
    ASSERT_TRUE(second->attachSink(&secondSink, engine::kInitialEpoch).ok());
    ASSERT_FALSE(firstSink.m_epochs.empty());
    EXPECT_EQ(firstSink.m_epochs.back(), 2U);
    ASSERT_FALSE(firstSink.m_infos.empty());
    EXPECT_EQ(firstSink.m_infos.back().video.width, 640);
    EXPECT_EQ(firstSink.m_infos.back().video.height, 360);
    ASSERT_FALSE(secondSink.m_packets.empty());
    ASSERT_FALSE(secondSink.m_infos.empty());
    EXPECT_EQ(secondSink.m_infos.back().video.width, 640);
    EXPECT_EQ(secondSink.m_infos.back().video.height, 360);
    EXPECT_EQ(secondSink.m_packets.front().configEpoch, 2U);
    EXPECT_TRUE(secondSink.m_packets.front().isKeyFrame);
    EXPECT_EQ(hub.stats().configEpoch, 2U);
    hub.stop();
}

TEST(LiveStreamHubTest, DetachSinkImmediatelyDecrementsSubscriberCount)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(engine::kInitialEpoch);
    CaptureSink detached{};
    CaptureSink remaining{};
    const std::shared_ptr<engine::IMediaSource> first{hub.subscribe()};
    const std::shared_ptr<engine::IMediaSource> second{hub.subscribe()};
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_TRUE(first->attachSink(&detached, engine::kInitialEpoch).ok());
    ASSERT_TRUE(second->attachSink(&remaining, engine::kInitialEpoch).ok());
    ASSERT_EQ(hub.stats().subscriberCount, 2U);
    first->detachSink();
    EXPECT_EQ(hub.stats().subscriberCount, 1U);
    constexpr std::size_t kPacketBytes{8};
    source->emit(makeTestPacket(kPacketBytes, true));
    EXPECT_TRUE(detached.m_packets.empty());
    EXPECT_EQ(remaining.m_packets.size(), 1U);
    first->detachSink();
    EXPECT_EQ(hub.stats().subscriberCount, 1U);
    second->detachSink();
    EXPECT_EQ(hub.stats().subscriberCount, 0U);
}

#ifdef MYMEDIA_TEST_PROTOCOL
TEST(StreamRecorderTest, StreamRecorderTransmuxesRealMediaAndPublishesPlayableMp4AndFlv)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const engine::MediaInfo& parsedInfo{clip.info};
    const std::vector<engine::MediaPacket>& packets{clip.packets};
    ASSERT_TRUE(parsedInfo.hasVideo());
    ASSERT_TRUE(parsedInfo.hasAudio());
    ASSERT_FALSE(packets.empty());

    for (const std::string& extension : {std::string{".mp4"}, std::string{".flv"}})
    {
        const ScopedTestFile file{"transmux" + extension};
        const std::string& outputPath{file.path()};
        auto source{std::make_shared<MockPushSource>(parsedInfo)};
        engine::LiveStreamHub hub{};
        ASSERT_TRUE(hub.start(source).ok());
        source->emitConfig(parsedInfo, clip.epoch);
        engine::StreamRecorder recorder{};
        ASSERT_TRUE(recorder.start(hub, outputPath).ok());
        for (const engine::MediaPacket& packet : packets)
            source->emit(packet);
        source->end();
        ASSERT_TRUE(recorder.stop().ok()) << recorder.stats().lastError.message;
        const engine::StreamRecorderStats stats{recorder.stats()};
        EXPECT_EQ(stats.state, engine::RecorderState::Stopped);
        EXPECT_GT(stats.writtenPackets, 0U);
        EXPECT_GT(stats.writtenBytes, 0U);
        EXPECT_TRUE(std::filesystem::exists(outputPath));
        EXPECT_FALSE(std::filesystem::exists(outputPath + ".tmp"));
        EXPECT_FALSE(file.hasPartialFile());
        int width{};
        int height{};
        EXPECT_TRUE(decodeOneFrame(outputPath, width, height));
        EXPECT_EQ(width, 320);
        EXPECT_EQ(height, 180);
        std::cout << "[StageC recorder] container=" << extension << " packets=" << stats.writtenPackets
                  << " bytes=" << stats.writtenBytes << " decoded=" << width << 'x' << height << '\n';
        hub.stop();
    }
}

namespace
{
class RecorderRun
{
public:
    ScopedTestFile m_file{"recording.mp4"};
    const std::string& m_output{m_file.path()};

    void begin()
    {
        ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(m_clip));
        ASSERT_TRUE(m_hub.start(m_source).ok());
        m_source->emitConfig(m_clip.info, m_clip.epoch);
        ASSERT_TRUE(m_recorder.start(m_hub, m_output).ok());
        for (const engine::MediaPacket& packet : m_clip.packets)
            m_source->emit(packet);
        const stage_c::Clock::time_point deadline{stage_c::Clock::now() + stage_c::kWaitLimit};
        while (!m_recorder.stats().writtenPackets && m_recorder.isRunning() && stage_c::Clock::now() < deadline)
            std::this_thread::sleep_for(stage_c::kPollDelay);
        ASSERT_GT(m_recorder.stats().writtenPackets, 0U) << m_recorder.stats().lastError.message;
        ASSERT_TRUE(m_recorder.isRunning());
        EXPECT_FALSE(std::filesystem::exists(m_output));
        EXPECT_TRUE(m_file.hasPartialFile());
    }

    stage_c::Clip m_clip{};
    std::shared_ptr<MockPushSource> m_source{std::make_shared<MockPushSource>()};
    engine::LiveStreamHub m_hub{};
    engine::StreamRecorder m_recorder{};
};
} // namespace

TEST(StreamRecorderTest, StreamRecorderCancelAfterWritingPacketsNeverPublishesPartialFile)
{
    RecorderRun run{};
    ASSERT_NO_FATAL_FAILURE(run.begin());
    run.m_recorder.cancel();
    const engine::StreamRecorderStats stats{run.m_recorder.stats()};
    EXPECT_EQ(stats.state, engine::RecorderState::Error);
    EXPECT_EQ(stats.lastError.code, base::ErrorCode::Aborted);
    EXPECT_FALSE(std::filesystem::exists(run.m_output));
    EXPECT_FALSE(run.m_file.hasPartialFile());
    std::cout << "[StageC cancel] writtenBeforeAbort=" << stats.writtenPackets << '\n';
}

TEST(StreamRecorderTest, StreamRecorderToleratesEquivalentConfigTransition)
{
    RecorderRun run{};
    ASSERT_NO_FATAL_FAILURE(run.begin());
    const uint64_t nextEpoch{run.m_clip.epoch + 1};
    run.m_source->emitConfig(run.m_clip.info, nextEpoch);
    ASSERT_EQ(run.m_hub.stats().configEpoch, nextEpoch);
    const double shift{run.m_clip.packets.back().dtsSec + run.m_clip.packets.back().durationSec};
    for (engine::MediaPacket packet : run.m_clip.packets)
    {
        packet.configEpoch = nextEpoch;
        packet.dtsSec += shift;
        packet.ptsSec += shift;
        run.m_source->emit(std::move(packet));
    }
    ASSERT_TRUE(run.m_recorder.stop().ok()) << run.m_recorder.stats().lastError.message;
    const engine::StreamRecorderStats stats{run.m_recorder.stats()};
    EXPECT_EQ(stats.state, engine::RecorderState::Stopped);
    EXPECT_GT(stats.writtenPackets, run.m_clip.packets.size());
    ASSERT_TRUE(std::filesystem::exists(run.m_output));
    EXPECT_FALSE(run.m_file.hasPartialFile());
    int width{};
    int height{};
    EXPECT_TRUE(decodeOneFrame(run.m_output, width, height));
    EXPECT_EQ(width, stage_c::kWidth);
    EXPECT_EQ(height, stage_c::kHeight);
    std::cout << "[StageC equivalent config] packets=" << stats.writtenPackets
              << " decoded=" << width << 'x' << height << '\n';
}
#endif

TEST(StreamRecorderTest, PartialAttachmentFailureAndExceptionRevokeOnlyAttemptedSink)
{
    const ScopedTestFile file{"partial.mp4"};
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::StreamRecorder recorder{};
    for (const bool throws : {false, true})
    {
        source->m_afterAttach = [throws] {
            if (throws)
                throw std::runtime_error{"Partial attachment"};
            return base::Status::Error(base::ErrorCode::OpenFailed, "Partial attachment");
        };
        const std::size_t before{source->detachCount()};
        EXPECT_FALSE(recorder.start(source, file.path()).ok());
        EXPECT_EQ(source->detachCount(), before + 1U);
        EXPECT_FALSE(file.hasPartialFile());
    }
    source->m_afterAttach = {};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    const std::shared_ptr<engine::IMediaSource> view{hub.subscribe()};
    CaptureSink first{};
    ASSERT_TRUE(view->attachSink(&first, engine::kInitialEpoch).ok());
    EXPECT_FALSE(recorder.start(view, file.path()).ok());
    EXPECT_EQ(hub.stats().subscriberCount, 1U);
    view->detachSink();
}

TEST(LiveStreamHubTest, DiscontinuityDropsPreviousGopUntilNextKeyWithoutChangingConfig)
{
    constexpr std::size_t kPacketBytes{16U};
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(engine::kInitialEpoch);
    source->emit(makeTestPacket(kPacketBytes, true));
    EXPECT_EQ(hub.stats().gopPackets, 1U);
    source->discontinuity();
    source->emit(makeTestPacket(kPacketBytes, false));
    EXPECT_EQ(hub.stats().gopPackets, 0U);
    EXPECT_EQ(hub.stats().configEpoch, engine::kInitialEpoch);
    source->emit(makeTestPacket(kPacketBytes, true));
    EXPECT_EQ(hub.stats().gopPackets, 1U);
}

TEST(StreamRecorderTest, StreamRecorderZeroPacketCancelLeavesNoPublishedOrTemporaryFile)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    const ScopedTestFile file{"empty.mp4"};
    const std::filesystem::path output{file.path()};
    engine::StreamRecorder recorder{};
    ASSERT_TRUE(recorder.start(hub, output.string()).ok());
    recorder.cancel();
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_FALSE(std::filesystem::exists(output.string() + ".tmp"));
    EXPECT_FALSE(file.hasPartialFile());
    EXPECT_EQ(recorder.stats().state, engine::RecorderState::Error);
    hub.stop();
}

TEST(StreamRecorderTest, ExistingOutputPathIsRejectedWhileRecording)
{
    auto source{std::make_shared<MockPushSource>(videoInfo())};
    engine::LiveStreamHub hub{};
    ASSERT_TRUE(hub.start(source).ok());
    source->emitConfig(1);
    const ScopedTestFile file{"existing.mp4"};
    const std::filesystem::path output{file.path()};
    std::ofstream{output.string()} << "occupied";
    engine::StreamRecorder recorder{};
    const base::Status first{recorder.start(hub, output.string())};
    EXPECT_FALSE(first.ok());
    hub.stop();
}
}
