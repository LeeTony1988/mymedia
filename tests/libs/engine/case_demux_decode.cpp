#include "integration/scoped_test_file.h"
#include <gtest/gtest.h>
#include <mymedia/engine/video_converter.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <type_traits>
#include "audio_decoder.h"
#include "demuxer.h"
#include "demux_elastic_group.h"
#include <future>
#include "video_decoder.h"
#include "stage_c_test_helpers.h"
#if defined(_WIN32)
#include <d3d11_1.h>
#include <wrl/client.h>
#include <libavutil/hwcontext_d3d11va.h>
#endif

namespace
{
using namespace mymedia;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr double kClipStartSec{0.0};
constexpr double kOverflowTargetSec{1e30};
constexpr double kWarmupSec{0.5};
constexpr double kSeekTargetSec{2.0};
constexpr double kEarliestKeyframeSec{0.9};
constexpr double kLatestKeyframeSec{2.05};
constexpr double kNearEndSec{2.8};
constexpr int kClipVideoFrames{24};
constexpr int kClipAudioSamples{48000};
constexpr int kAacPaddingTolerance{1200};
constexpr int kPcmSampleRate{48000};
constexpr int kPcmChannels{2};
constexpr char kSeekInputs[]{
    "-f lavfi -i testsrc2=size=128x96:rate=24:duration=3 -f lavfi -i sine=frequency=440:sample_rate=44100:duration=3 "};
constexpr char kSeekEncoding[]{" -map 2:v -map 3:a -c:v libx264 -g 24 -sc_threshold 0 -bf 2 -c:a aac "};

struct TrackStats
{
    int m_frames{0};
    int m_samples{0};
    double m_firstPts{engine::kInvalidPts};
    double m_lastPts{engine::kInvalidPts};
};

struct DecodeStats
{
    TrackStats m_video{};
    TrackStats m_audio{};
    double m_firstAudioPacketPts{engine::kInvalidPts};
};

template <typename Frame, typename Decoder>
void decodePacket(Decoder& decoder, const AVPacket* packet, TrackStats& track)
{
    const base::Status sent{decoder.sendPacket(packet)};
    ASSERT_TRUE(sent.ok()) << sent.message;
    for (;;)
    {
        Frame frame{};
        const base::Status received{decoder.receiveFrame(frame)};
        if (received.code == base::ErrorCode::EndOfFile)
        {
            ASSERT_EQ(packet, nullptr) << "Decoder reached EOF before drain";
            EXPECT_FALSE(frame.valid());
            return;
        }
        ASSERT_TRUE(received.ok()) << received.message;
        if (!frame.valid())
        {
            ASSERT_NE(packet, nullptr) << "Decoder requested more input during drain";
            return;
        }
        ASSERT_TRUE(engine::isValidPts(frame.ptsSec));
        if (track.m_frames == 0)
            track.m_firstPts = frame.ptsSec;
        else
            EXPECT_GT(frame.ptsSec, track.m_lastPts);
        track.m_lastPts = frame.ptsSec;
        ++track.m_frames;
        if constexpr (std::is_same_v<Frame, engine::AudioFrame>)
        {
            EXPECT_EQ(frame.spec.sampleRate, kPcmSampleRate);
            EXPECT_EQ(frame.spec.channels, kPcmChannels);
            EXPECT_EQ(frame.spec.format, engine::SampleFormat::S16);
            track.m_samples += frame.sampleCount;
        }
    }
}

void decodeStreams(engine::Demuxer& source, engine::VideoDecoder* video, engine::AudioDecoder& audio, DecodeStats& stats, double stopAtSec = engine::kInvalidPts)
{
    for (;;)
    {
        engine::DemuxPacket packet{};
        const base::Status status{source.readPacket(packet)};
        if (status.code == base::ErrorCode::EndOfFile)
            break;
        ASSERT_TRUE(status.ok()) << status.message;
        ASSERT_TRUE(packet.raw);
        EXPECT_EQ(packet.epoch, engine::kInitialEpoch);
        if (packet.type == engine::MediaType::Video)
        {
            ASSERT_NE(video, nullptr);
            ASSERT_NO_FATAL_FAILURE(decodePacket<engine::VideoFrame>(*video, packet.raw.get(), stats.m_video));
        }
        else
        {
            ASSERT_EQ(packet.type, engine::MediaType::Audio);
            if (!engine::isValidPts(stats.m_firstAudioPacketPts))
                stats.m_firstAudioPacketPts = engine::seconds(packet.raw->pts, source.audioStream()->time_base);
            ASSERT_NO_FATAL_FAILURE(decodePacket<engine::AudioFrame>(audio, packet.raw.get(), stats.m_audio));
        }
        // Leave the reorder queue and resampler populated for a mid-stream seek.
        if (stats.m_audio.m_lastPts >= stopAtSec && (!video || stats.m_video.m_lastPts >= stopAtSec))
            return;
    }
    ASSERT_FALSE(engine::isValidPts(stopAtSec)) << "EOF before warmup completed";
    if (video)
    {
        ASSERT_NO_FATAL_FAILURE(decodePacket<engine::VideoFrame>(*video, nullptr, stats.m_video));
        EXPECT_GT(stats.m_video.m_frames, 0);
    }
    ASSERT_NO_FATAL_FAILURE(decodePacket<engine::AudioFrame>(audio, nullptr, stats.m_audio));
    EXPECT_GT(stats.m_audio.m_frames, 0);
}

base::Status drainVideoPacket(engine::VideoDecoder& decoder, const AVPacket* packet, int& frames)
{
    base::Status status{decoder.sendPacket(packet)};
    if (!status.ok())
        return status;
    for (;;)
    {
        engine::VideoFrame frame{};
        status = decoder.receiveFrame(frame);
        if (!status.ok())
            return status;
        if (!frame.valid())
            return status;
        EXPECT_TRUE(engine::isValidPts(frame.ptsSec));
        ++frames;
    }
}

base::Status decodeAllVideo(engine::Demuxer& source, engine::VideoDecoder& decoder, int& frames)
{
    for (;;)
    {
        engine::DemuxPacket packet{};
        const base::Status readStatus{source.readPacket(packet)};
        if (readStatus.code == base::ErrorCode::EndOfFile)
            break;
        if (!readStatus.ok())
            return readStatus;
        if (packet.type != engine::MediaType::Video)
            continue;
        const base::Status decodeStatus{drainVideoPacket(decoder, packet.raw.get(), frames)};
        if (!decodeStatus.ok())
            return decodeStatus;
    }
    return drainVideoPacket(decoder, nullptr, frames);
}

base::Status drainAudioPacket(engine::AudioDecoder& decoder, const AVPacket* packet, int& frames, int& samples, double& firstPts, const engine::AudioSpec& expected)
{
    base::Status status{decoder.sendPacket(packet)};
    if (!status.ok())
        return status;
    for (;;)
    {
        engine::AudioFrame frame{};
        status = decoder.receiveFrame(frame);
        if (!status.ok())
            return status;
        if (!frame.valid())
            return status;
        EXPECT_EQ(frame.spec.sampleRate, expected.sampleRate);
        EXPECT_EQ(frame.spec.channels, expected.channels);
        EXPECT_EQ(frame.spec.format, expected.format);
        EXPECT_EQ(frame.pcmData.size(), static_cast<std::size_t>(frame.sampleCount) * static_cast<std::size_t>(expected.channels) * 2u);
        EXPECT_TRUE(engine::isValidPts(frame.ptsSec));
        if (frames == 0)
            firstPts = frame.ptsSec;
        ++frames;
        samples += frame.sampleCount;
    }
}

base::Status decodeAllAudio(engine::Demuxer& source, engine::AudioDecoder& decoder, int& frames, int& samples, double& firstPts, const engine::AudioSpec& expected)
{
    for (;;)
    {
        engine::DemuxPacket packet{};
        const base::Status readStatus{source.readPacket(packet)};
        if (readStatus.code == base::ErrorCode::EndOfFile)
            break;
        if (!readStatus.ok())
            return readStatus;
        if (packet.type != engine::MediaType::Audio)
            continue;
        const base::Status decodeStatus{drainAudioPacket(decoder, packet.raw.get(), frames, samples, firstPts, expected)};
        if (!decodeStatus.ok())
            return decodeStatus;
    }
    return drainAudioPacket(decoder, nullptr, frames, samples, firstPts, expected);
}

class DemuxDecodeTest : public testing::Test
{
protected:
    static inline std::string m_clip{};
    static inline std::string m_audioOnly{};
    static inline std::string m_seekClip{};

    static void SetUpTestSuite()
    {
        const std::string suffix{std::to_string(Clock::now().time_since_epoch().count())};
        m_clip = (fs::path{MYMEDIA_TEST_TEMP_DIR} / ("demux-" + suffix + ".mp4")).string();
        m_audioOnly = (fs::path{MYMEDIA_TEST_TEMP_DIR} / ("demux-audio-" + suffix + ".mp4")).string();
        m_seekClip = (fs::path{MYMEDIA_TEST_TEMP_DIR} / ("demux-seek-" + suffix + ".mp4")).string();
        std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE
                            "\" -nostdin -v error -f lavfi -i testsrc2=size=128x96:rate=24:duration=1 -f lavfi -i sine=frequency=440:sample_rate=44100:duration=1 "
            + std::string{kSeekInputs} + "-map 0:v -map 1:a -c:v libx264 -pix_fmt yuv422p -bf 2 -c:a aac \""
            + m_clip +
            "\" "
            "-map 1:a -vn -c:a aac -t 1 \""
            + m_audioOnly + "\"" + kSeekEncoding + "\"" + m_seekClip + "\""};
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        ASSERT_EQ(std::system(command.c_str()), 0);
    }

    static void TearDownTestSuite()
    {
        if (!m_clip.empty())
            fs::remove(m_clip);
        if (!m_audioOnly.empty())
            fs::remove(m_audioOnly);
        if (!m_seekClip.empty())
            fs::remove(m_seekClip);
    }
};

TEST_F(DemuxDecodeTest, DeviceLockBalancesLeakedTransferCallbackBeforeCrossThreadClose)
{
    constexpr std::chrono::seconds kCompletionDeadline{3};
    constexpr int kTransferFailure{AVERROR(ENOMEM)};
    auto device{std::make_shared<engine::HwDeviceContext>(1U)};
    engine::Demuxer demux{};
    ASSERT_TRUE(demux.open(m_seekClip).ok());
    engine::VideoDecoder decoder{};
    ASSERT_TRUE(decoder.open(demux.videoStream(), demux.mediaInfo().video.fps, 0, device,
                             engine::HwDecodePreference::Auto).ok());
    const auto failTransfer{[&] {
        engine::HwDeviceContext::DeviceLock scope{device.get()};
        device->lockDevice(); // FFmpeg staging creation failed before its unlock callback.
        return kTransferFailure;
    }};
    {
        engine::HwDeviceContext::DeviceLock outer{device.get()};
        const std::size_t before{device->lockDepth()};
        EXPECT_EQ(failTransfer(), kTransferFailure);
        EXPECT_EQ(device->lockDepth(), before);
    }
    // Repair on test failure before starting the cross-thread probe, so a
    // regression fails immediately rather than hanging the test process.
    const std::size_t leaked{device->lockDepth()};
    for (std::size_t index{}; index < leaked; ++index)
        device->unlockDevice();
    ASSERT_EQ(leaked, 0U);
    std::future<void> closing{std::async(std::launch::async, [&] {
        engine::HwDeviceContext::DeviceLock next{device.get()};
        decoder.close();
    })};
    EXPECT_EQ(closing.wait_for(kCompletionDeadline), std::future_status::ready);
    closing.get();
    EXPECT_EQ(device->lockDepth(), 0U);
}

TEST_F(DemuxDecodeTest, LocalLongGopResumesBetweenFutureKeyFramesOnPromotion)
{
    using namespace engine;
    constexpr std::chrono::seconds kDecodeDeadline{3};
    constexpr std::chrono::milliseconds kPollInterval{5};
    constexpr std::chrono::milliseconds kResumeWindow{750};
    constexpr uint64_t kMinimumProgress{5U};
    constexpr uint64_t kQueuedKeys{2U};
    constexpr char kInput[]{" -nostdin -v error -f lavfi -i testsrc2=size=128x96:rate=30:duration=25"
                            " -c:v libx264 -preset veryfast -g 250 -sc_threshold 0 "};
    const mymedia::tests::ScopedTestFile fileGuard{"demux-seek.sparse.mp4"};
    const std::string& path{fileGuard.path()};
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\"" + std::string{kInput} + "\"" + path + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    ASSERT_EQ(std::system(command.c_str()), 0);
    for (const HwDecodePreference preference : {HwDecodePreference::Disabled, HwDecodePreference::Auto})
    {
        SCOPED_TRACE(static_cast<int>(preference));
        EngineRuntime runtime{};
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        session->setHwDecodePreference(preference);
        ASSERT_TRUE(session->open(path).ok());
        session->setDecodeTierPolicy(DecodeTierPolicy::LockKeyFrameOnly);
        ASSERT_TRUE(session->start().ok());
        const Clock::time_point deadline{Clock::now() + kDecodeDeadline};
        while (session->stats().decodedVideoFrames < kQueuedKeys && Clock::now() < deadline)
            std::this_thread::sleep_for(kPollInterval);
        ASSERT_GE(session->stats().decodedVideoFrames, kQueuedKeys);
        const auto poll{[&] {
            return session->pollDueFrame(std::chrono::duration<double>{Clock::now().time_since_epoch()}.count());
        }};
        // KeyFrameOnly has already queued future key pictures. Promotion to
        // DropNonRef must reposition from the running clock instead of waiting
        // for the next future key frame (more than a GOP away).
        session->setDecodeTierPolicy(DecodeTierPolicy::LockNonRef);
        const Clock::time_point resumeDeadline{Clock::now() + kResumeWindow};
        uint64_t frames{};
        while (Clock::now() < resumeDeadline && frames < kMinimumProgress)
        {
            if (poll().result == FramePollResult::FrameReady)
                ++frames;
            std::this_thread::sleep_for(kPollInterval);
        }
        const PlaybackSessionStats stats{session->stats()};
        EXPECT_EQ(stats.decodeTier, DecodeTier::DropNonRef);
        EXPECT_GE(frames, kMinimumProgress) << "decoded=" << stats.decodedVideoFrames
            << " clock=" << stats.masterClockSec << " packets=" << stats.queuedPacketItems;
    }
}

TEST_F(DemuxDecodeTest, SparseTwoSecondGopRecoversFromKeyFrameOnlyWhilePacketsArriveInRealTime)
{
    using namespace engine;
    constexpr std::chrono::milliseconds kPollInterval{5};
    constexpr std::chrono::seconds kRecoveryLimit{8};
    constexpr std::chrono::milliseconds kStableWindow{300};
    constexpr double kGopSeconds{2.0};
    constexpr uint64_t kKeysThroughRelease{2U};
    constexpr char kVideoInput[]{" -nostdin -v error -f lavfi -i testsrc2=size=320x192:rate=30:duration=11"
                                 " -c:v libx264 -preset ultrafast -g 60 -bf 0 -sc_threshold 0 "};
    const mymedia::tests::ScopedTestFile fileGuard{"demux-seek.long-gop.mp4"};
    const std::string& path{fileGuard.path()};
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\"" + std::string{kVideoInput} + "\"" + path + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    ASSERT_EQ(std::system(command.c_str()), 0);
    tests::CaptureSink packets{};
    MediaInfo info{};
    {
        FFmpegFileSource file{};
        ASSERT_TRUE(file.open(path).ok());
        info = file.mediaInfo();
        ASSERT_TRUE(file.attachSink(&packets, kInitialEpoch).ok());
        bool eof{};
        while (!eof)
            ASSERT_TRUE(file.pullBatch(kFileDemuxBatchSize, kInitialEpoch, eof).ok());
        file.detachSink();
    }
    ASSERT_FALSE(packets.m_packets.empty());
    const auto secondKey{std::find_if(packets.m_packets.begin() + 1, packets.m_packets.end(),
        [](const MediaPacket& packet) { return packet.isKeyFrame; })};
    ASSERT_NE(secondKey, packets.m_packets.end());
    ASSERT_GE(secondKey->ptsSec - packets.m_packets.front().ptsSec, kGopSeconds);
    auto source{std::make_shared<tests::MockPushSource>(info, false)};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->openWithSource(source).ok());
    session->setDecodeTierPolicy(DecodeTierPolicy::LockKeyFrameOnly);
    ASSERT_TRUE(session->start().ok());
    ASSERT_EQ(session->stats().decodeTier, DecodeTier::KeyFrameOnly);
    const Clock::time_point start{Clock::now()};
    const auto releaseAt{start + std::chrono::duration<double>{kGopSeconds}};
    bool released{};
    PlaybackSessionStats atRelease{};
    Clock::time_point recovered{};
    std::size_t index{};
    while (Clock::now() < releaseAt + kRecoveryLimit)
    {
        const Clock::time_point now{Clock::now()};
        const double elapsed{std::chrono::duration<double>{now - start}.count()};
        while (index < packets.m_packets.size() && packets.m_packets[index].ptsSec <= elapsed)
            source->emit(packets.m_packets[index++]);
        session->pollDueFrame(std::chrono::duration<double>{now.time_since_epoch()}.count());
        if (!released && now >= releaseAt)
        {
            atRelease = session->stats();
            ASSERT_EQ(atRelease.decodeTier, DecodeTier::KeyFrameOnly);
            session->setDecodeTierPolicy(DecodeTierPolicy::Auto);
            released = true;
        }
        const DecodeTier tier{session->stats().decodeTier};
        if (released)
        {
            ASSERT_EQ(tier, DecodeTier::Full);
            if (recovered == Clock::time_point{})
                recovered = now;
            const PlaybackSessionStats progress{session->stats()};
            if (now - recovered >= kStableWindow && progress.decodedVideoFrames > atRelease.decodedVideoFrames
                && progress.presentedVideoFrames > std::max(kKeysThroughRelease, atRelease.decodedVideoFrames))
                break;
        }
        else
            recovered = {};
        std::this_thread::sleep_for(kPollInterval);
    }
    EXPECT_TRUE(released);
    EXPECT_EQ(session->stats().decodeTier, DecodeTier::Full);
    ASSERT_NE(recovered, Clock::time_point{});
    EXPECT_GE(Clock::now() - recovered, kStableWindow);
    const PlaybackSessionStats after{session->stats()};
    EXPECT_GT(after.decodedVideoFrames, atRelease.decodedVideoFrames);
    EXPECT_GT(after.presentedVideoFrames, atRelease.presentedVideoFrames);
    EXPECT_GT(after.presentedVideoFrames, std::max(kKeysThroughRelease, atRelease.decodedVideoFrames));
}

TEST_F(DemuxDecodeTest, VisibleMutedAudioFileParksUntilAudible)
{
    constexpr std::chrono::milliseconds kParkWindow{100};
    constexpr std::chrono::milliseconds kProbe{5};
    constexpr std::chrono::seconds kTimeout{3};
    engine::EngineRuntime runtime{};
    const std::shared_ptr<engine::PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(m_audioOnly).ok());
    ASSERT_TRUE(session->start().ok());
    std::this_thread::sleep_for(kParkWindow);
    EXPECT_EQ(session->state(), engine::PlayerState::Playing);
    EXPECT_EQ(session->stats().queuedPacketItems, 0U);
    EXPECT_EQ(session->stats().decodedAudioFrames, 0U);
    ASSERT_TRUE(session->seek(kWarmupSec).ok());
    const engine::StreamEpoch parked{session->stats().streamEpoch};
    session->setAudioAudible(true);
    const Clock::time_point deadline{Clock::now() + kTimeout};
    while (!session->stats().decodedAudioFrames && Clock::now() < deadline)
        std::this_thread::sleep_for(kProbe);
    EXPECT_GT(session->stats().streamEpoch, parked);
    EXPECT_GT(session->stats().decodedAudioFrames, 0U);
    EXPECT_EQ(session->stats().audioState, engine::AudioActivationState::Active);
}

TEST_F(DemuxDecodeTest, MissingAudioTimestampsAdvanceFromSeekAnchor)
{
    engine::Demuxer source{};
    engine::AudioDecoder decoder{};
    ASSERT_TRUE(source.open(m_audioOnly).ok());
    ASSERT_TRUE(decoder.open(source.audioStream()).ok());
    decoder.setFallbackPts(kSeekTargetSec);
    double expected{kSeekTargetSec};
    constexpr int kRequiredFrames{4};
    int received{};
    while (received < kRequiredFrames)
    {
        engine::DemuxPacket packet{};
        ASSERT_TRUE(source.readPacket(packet).ok());
        packet.raw->pts = AV_NOPTS_VALUE;
        packet.raw->dts = AV_NOPTS_VALUE;
        ASSERT_TRUE(decoder.sendPacket(packet.raw.get()).ok());
        engine::AudioFrame frame{};
        ASSERT_TRUE(decoder.receiveFrame(frame).ok());
        if (!frame.valid())
            continue;
        EXPECT_DOUBLE_EQ(frame.ptsSec, expected);
        expected += static_cast<double>(frame.sampleCount) / frame.spec.sampleRate;
        ++received;
    }
}

TEST_F(DemuxDecodeTest, FileCallbackMayQuerySeekDetachAndStopItsOwnPool)
{
    constexpr std::chrono::seconds kDeadline{3};
    constexpr engine::StreamEpoch kSeekEpoch{engine::kInitialEpoch + 1U};
    struct Sink final : engine::IMediaPacketSink
    {
        bool onPacket(engine::MediaPacket) noexcept override
        {
            EXPECT_NE(m_source->videoStream(), nullptr);
            EXPECT_NE(m_source->audioStream(), nullptr);
            EXPECT_TRUE(m_source->requestSeek(kWarmupSec, engine::SeekMode::Accurate, kSeekEpoch).ok());
            m_source->detachSink();
            m_demuxGroup.shutdown();
            m_done.set_value();
            return true;
        }
        void onConfigTransition(const engine::MediaInfo&, uint64_t) noexcept override {}
        void onEndOfStream(engine::StreamEpoch) noexcept override {}
        void onSourceError(const base::Status&, engine::StreamEpoch) noexcept override {}
        std::shared_ptr<engine::FFmpegFileSource> m_source{std::make_shared<engine::FFmpegFileSource>()};
        std::promise<void> m_done{};
        engine::ThreadManager m_threads{};
        engine::DemuxElasticGroup m_demuxGroup{m_threads};
    } sink{};
    ASSERT_TRUE(sink.m_source->open(m_clip).ok());
    ASSERT_TRUE(sink.m_source->attachSink(&sink, engine::kInitialEpoch).ok());
    ASSERT_TRUE(sink.m_demuxGroup.addSource(sink.m_source));
    ASSERT_EQ(sink.m_done.get_future().wait_for(kDeadline), std::future_status::ready);
    const Clock::time_point deadline{Clock::now() + kDeadline};
    while (sink.m_source->currentEpoch() != kSeekEpoch && Clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(sink.m_source->currentEpoch(), kSeekEpoch);
}

TEST_F(DemuxDecodeTest, VideoConverterConvertsNativeDecoder422Output)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::VideoDecoder decoder{};
    engine::VideoConverter converter{};
    ASSERT_TRUE(decoder.open(source.videoStream(), source.mediaInfo().video.fps).ok());
    engine::VideoFrame frame{};
    while (!frame.valid())
    {
        engine::DemuxPacket packet{};
        ASSERT_TRUE(source.readPacket(packet).ok());
        if (packet.type != engine::MediaType::Video)
            continue;
        ASSERT_TRUE(decoder.sendPacket(packet.raw.get()).ok());
        ASSERT_TRUE(decoder.receiveFrame(frame).ok());
    }
    engine::VideoFrame converted{};
    ASSERT_TRUE(converter.convert(frame, engine::PixelFormat::Yuv420p, converted).ok());
    EXPECT_EQ(converted.format, engine::PixelFormat::Yuv420p);
    EXPECT_EQ(frame.nativeFormat, AV_PIX_FMT_YUV422P);
    EXPECT_EQ(converted.nativeFormat, AV_PIX_FMT_YUV420P);
}

TEST_F(DemuxDecodeTest, RawFramesRetainNativeFormatAndAudioDrains)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    const engine::MediaInfo& info{source.mediaInfo()};
    ASSERT_TRUE(info.hasAudio() && info.hasVideo());
    EXPECT_EQ(info.audio.sampleRate, 44100);
    EXPECT_EQ(info.audio.channels, 1);
    EXPECT_EQ(info.video.width, 128);
    EXPECT_EQ(info.video.height, 96);
    EXPECT_NEAR(info.durationSec, 1, 0.05);
    engine::VideoDecoder video{};
    engine::AudioDecoder audio{};
    ASSERT_TRUE(video.open(source.videoStream(), info.video.fps).ok());
    ASSERT_TRUE(audio.open(source.audioStream()).ok());
    engine::VideoFrame retained{};
    int videos{0}, samples{0};
    double lastPts{-1};
    auto decodeVideo{[&](const AVPacket* packet) {
        ASSERT_TRUE(video.sendPacket(packet).ok());
        for (;;)
        {
            engine::VideoFrame frame{};
            const base::Status status{video.receiveFrame(frame)};
            if (status.code == base::ErrorCode::EndOfFile)
            {
                EXPECT_EQ(packet, nullptr);
                return;
            }
            ASSERT_TRUE(status.ok()) << status.message;
            if (!frame.valid())
            {
                EXPECT_NE(packet, nullptr);
                return;
            }
            EXPECT_EQ(frame.format, engine::PixelFormat::Other);
            EXPECT_EQ(frame.nativeFormat, AV_PIX_FMT_YUV422P);
            EXPECT_TRUE(frame.owner);
            EXPECT_NEAR(frame.ptsSec, videos / 24.0, 0.001);
            ++videos;
            if (!retained.valid())
                retained = frame;
        }
    }};
    auto decodeAudio{[&](const AVPacket* packet) {
        ASSERT_TRUE(audio.sendPacket(packet).ok());
        for (;;)
        {
            engine::AudioFrame frame{};
            const base::Status status{audio.receiveFrame(frame)};
            if (status.code == base::ErrorCode::EndOfFile)
            {
                EXPECT_EQ(packet, nullptr);
                return;
            }
            ASSERT_TRUE(status.ok()) << status.message;
            if (!frame.valid())
            {
                EXPECT_NE(packet, nullptr);
                return;
            }
            EXPECT_EQ(frame.spec.format, engine::SampleFormat::S16);
            EXPECT_EQ(frame.spec.sampleRate, 48000);
            EXPECT_EQ(frame.spec.channels, 2);
            EXPECT_EQ(frame.pcmData.size(), frame.sampleCount * 4u);
            EXPECT_GT(frame.ptsSec, lastPts);
            lastPts = frame.ptsSec;
            samples += frame.sampleCount;
        }
    }};
    for (;;)
    {
        engine::DemuxPacket packet{};
        const base::Status status{source.readPacket(packet)};
        if (status.code == base::ErrorCode::EndOfFile)
            break;
        ASSERT_TRUE(status.ok()) << status.message;
        ASSERT_TRUE(packet.raw);
        const AVStream* stream{source.stream(packet.raw->stream_index)};
        ASSERT_NE(stream, nullptr);
        EXPECT_GT(packet.raw->size, 0);
        EXPECT_TRUE(engine::isValidPts(engine::seconds(packet.raw->pts, stream->time_base)));
        EXPECT_TRUE(engine::isValidPts(engine::seconds(packet.raw->dts, stream->time_base)));
        EXPECT_GT(engine::seconds(packet.raw->duration, stream->time_base), 0);
        if (packet.type == engine::MediaType::Video)
        {
            EXPECT_EQ(stream, source.videoStream());
            decodeVideo(packet.raw.get());
        }
        else
        {
            EXPECT_EQ(packet.type, engine::MediaType::Audio);
            EXPECT_EQ(stream, source.audioStream());
            decodeAudio(packet.raw.get());
        }
        ASSERT_FALSE(HasFatalFailure());
    }
    const int beforeFlush{samples};
    decodeVideo(nullptr);
    decodeAudio(nullptr);
    EXPECT_EQ(videos, 24);
    EXPECT_GT(samples, beforeFlush);
    EXPECT_NEAR(samples, 48000, 1200);
    video.close();
    audio.close();
    source.close();

    engine::VideoConverter converter{};
    for (engine::PixelFormat format : {engine::PixelFormat::Rgb24, engine::PixelFormat::Yuv420p, engine::PixelFormat::Nv12, engine::PixelFormat::Bgra32})
    {
        engine::VideoFrame converted{};
        ASSERT_TRUE(converter.convert(retained, format, converted).ok());
        ASSERT_TRUE(converted.valid());
        EXPECT_EQ(converted.format, format);
        EXPECT_EQ(converted.width, 128);
        EXPECT_EQ(converted.height, 96);
        EXPECT_DOUBLE_EQ(converted.ptsSec, retained.ptsSec);
        EXPECT_DOUBLE_EQ(converted.durationSec, retained.durationSec);
        retained = std::move(converted);
    }
}

TEST_F(DemuxDecodeTest, DemuxerRejectsInvalidInputsAndResetsOnClose)
{
    engine::Demuxer source{};
    EXPECT_FALSE(source.mediaInfo().hasVideo());
    EXPECT_FALSE(source.mediaInfo().hasAudio());
    EXPECT_EQ(source.videoStream(), nullptr);
    EXPECT_EQ(source.audioStream(), nullptr);
    EXPECT_EQ(source.stream(-1), nullptr);
    EXPECT_EQ(source.stream(999), nullptr);

    engine::DemuxPacket packet{};
    const base::Status unopenedStatus{source.readPacket(packet)};
    EXPECT_EQ(unopenedStatus.code, base::ErrorCode::InvalidArgument) << unopenedStatus.message;
    EXPECT_EQ(packet.raw, nullptr);

    const base::Status emptyStatus{source.open("")};
    EXPECT_EQ(emptyStatus.code, base::ErrorCode::InvalidArgument) << emptyStatus.message;
    EXPECT_FALSE(source.mediaInfo().hasVideo());
    EXPECT_FALSE(source.mediaInfo().hasAudio());
    EXPECT_EQ(source.videoStream(), nullptr);
    EXPECT_EQ(source.audioStream(), nullptr);
    EXPECT_EQ(source.stream(-1), nullptr);
    EXPECT_EQ(source.stream(999), nullptr);

    const fs::path missing{fs::path{MYMEDIA_TEST_TEMP_DIR} / "demux-missing-file.mp4"};
    std::error_code errorCode{};
    fs::remove(missing, errorCode);
    const base::Status missingStatus{source.open(missing.string())};
    EXPECT_EQ(missingStatus.code, base::ErrorCode::OpenFailed) << missingStatus.message;

    const base::Status networkStatus{source.open("http://127.0.0.1/blocked.mp4")};
    EXPECT_EQ(networkStatus.code, base::ErrorCode::OpenFailed) << networkStatus.message;

    ASSERT_TRUE(source.open(m_clip).ok());
    ASSERT_NE(source.videoStream(), nullptr);
    ASSERT_NE(source.audioStream(), nullptr);
    source.close();
    EXPECT_FALSE(source.mediaInfo().hasVideo());
    EXPECT_FALSE(source.mediaInfo().hasAudio());
    EXPECT_EQ(source.videoStream(), nullptr);
    EXPECT_EQ(source.audioStream(), nullptr);
    EXPECT_EQ(source.stream(-1), nullptr);
    EXPECT_EQ(source.stream(999), nullptr);

    engine::DemuxPacket closedPacket{};
    const base::Status closedStatus{source.readPacket(closedPacket)};
    EXPECT_EQ(closedStatus.code, base::ErrorCode::InvalidArgument) << closedStatus.message;
    EXPECT_EQ(closedPacket.raw, nullptr);
}

TEST_F(DemuxDecodeTest, DemuxerOpensAudioOnlyAndResetsAcrossReopen)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    ASSERT_TRUE(source.mediaInfo().hasVideo());
    ASSERT_TRUE(source.mediaInfo().hasAudio());
    ASSERT_NE(source.videoStream(), nullptr);
    ASSERT_NE(source.audioStream(), nullptr);

    const base::Status audioOnlyStatus{source.open(m_audioOnly)};
    ASSERT_TRUE(audioOnlyStatus.ok()) << audioOnlyStatus.message;
    const engine::MediaInfo info{source.mediaInfo()};
    EXPECT_TRUE(info.hasAudio());
    EXPECT_FALSE(info.hasVideo());
    EXPECT_EQ(info.video.streamIndex, -1);
    EXPECT_EQ(info.video.width, 0);
    EXPECT_EQ(info.video.height, 0);
    EXPECT_NE(source.audioStream(), nullptr);
    EXPECT_EQ(source.videoStream(), nullptr);
    EXPECT_EQ(source.audioStream(), source.stream(info.audio.streamIndex));

    source.close();
    EXPECT_FALSE(source.mediaInfo().hasAudio());
    EXPECT_FALSE(source.mediaInfo().hasVideo());
    EXPECT_EQ(source.mediaInfo().audio.streamIndex, -1);
    EXPECT_EQ(source.mediaInfo().video.streamIndex, -1);
    EXPECT_EQ(source.audioStream(), nullptr);
    EXPECT_EQ(source.videoStream(), nullptr);
}

TEST_F(DemuxDecodeTest, VideoDecoderValidatesOpenAndPacketArguments)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());

    engine::VideoDecoder decoder{};
    engine::VideoFrame frame{};
    base::Status status{decoder.sendPacket(nullptr)};
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    status = decoder.receiveFrame(frame);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    status = decoder.open(nullptr);
    EXPECT_EQ(status.code, base::ErrorCode::StreamNotFound) << status.message;
    status = decoder.open(source.audioStream());
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    ASSERT_TRUE(decoder.open(source.videoStream(), source.mediaInfo().video.fps).ok());
    engine::DemuxPacket audioPacket{};
    for (;;)
    {
        const base::Status readStatus{source.readPacket(audioPacket)};
        ASSERT_TRUE(readStatus.ok()) << readStatus.message;
        if (audioPacket.type == engine::MediaType::Audio)
            break;
    }
    ASSERT_NE(audioPacket.raw, nullptr);
    ASSERT_EQ(audioPacket.raw->stream_index, source.audioStream()->index);
    status = decoder.sendPacket(audioPacket.raw.get());
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    decoder.close();
    status = decoder.sendPacket(nullptr);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    frame = {};
    status = decoder.receiveFrame(frame);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    EXPECT_FALSE(frame.valid());
}

TEST_F(DemuxDecodeTest, VideoDecoderFlushesAndRejectsRepeatedFlush)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::VideoDecoder decoder{};
    ASSERT_TRUE(decoder.open(source.videoStream()).ok());

    const base::Status flushStatus{decoder.sendPacket(nullptr)};
    EXPECT_TRUE(flushStatus.ok()) << flushStatus.message;
    engine::VideoFrame frame{};
    const base::Status receiveStatus{decoder.receiveFrame(frame)};
    EXPECT_EQ(receiveStatus.code, base::ErrorCode::EndOfFile) << receiveStatus.message;
    EXPECT_FALSE(frame.valid());
    const base::Status repeatedFlushStatus{decoder.sendPacket(nullptr)};
    EXPECT_EQ(repeatedFlushStatus.code, base::ErrorCode::EndOfFile) << repeatedFlushStatus.message;
}

TEST_F(DemuxDecodeTest, VideoDecoderDecodesWithDefaultFpsAndReusesAfterClose)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::VideoDecoder decoder{};
    ASSERT_TRUE(decoder.open(source.videoStream()).ok());
    int firstFrames{0};
    const base::Status firstStatus{decodeAllVideo(source, decoder, firstFrames)};
    EXPECT_EQ(firstStatus.code, base::ErrorCode::EndOfFile) << firstStatus.message;
    EXPECT_EQ(firstFrames, 24);

    decoder.close();
    source.close();
    ASSERT_TRUE(source.open(m_clip).ok());
    ASSERT_TRUE(decoder.open(source.videoStream()).ok());
    int secondFrames{0};
    const base::Status secondStatus{decodeAllVideo(source, decoder, secondFrames)};
    EXPECT_EQ(secondStatus.code, base::ErrorCode::EndOfFile) << secondStatus.message;
    EXPECT_EQ(secondFrames, firstFrames);
    EXPECT_EQ(secondFrames, 24);
}

TEST_F(DemuxDecodeTest, AudioDecoderValidatesOpenSpecsAndPacketArguments)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());

    engine::AudioDecoder decoder{};
    engine::AudioFrame frame{};
    base::Status status{decoder.sendPacket(nullptr)};
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    status = decoder.receiveFrame(frame);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    status = decoder.open(nullptr);
    EXPECT_EQ(status.code, base::ErrorCode::StreamNotFound) << status.message;
    status = decoder.open(source.videoStream());
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    const engine::AudioSpec zeroRate{0, 2, engine::SampleFormat::S16};
    const engine::AudioSpec zeroChannels{48000, 0, engine::SampleFormat::S16};
    const engine::AudioSpec tooManyChannels{48000, 65, engine::SampleFormat::S16};
    const engine::AudioSpec unknownFormat{48000, 2, engine::SampleFormat::Unknown};
    status = decoder.open(source.audioStream(), zeroRate);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    status = decoder.open(source.audioStream(), zeroChannels);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    status = decoder.open(source.audioStream(), tooManyChannels);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    status = decoder.open(source.audioStream(), unknownFormat);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    ASSERT_TRUE(decoder.open(source.audioStream()).ok());
    engine::DemuxPacket videoPacket{};
    for (;;)
    {
        const base::Status readStatus{source.readPacket(videoPacket)};
        ASSERT_TRUE(readStatus.ok()) << readStatus.message;
        if (videoPacket.type == engine::MediaType::Video)
            break;
    }
    ASSERT_NE(videoPacket.raw, nullptr);
    ASSERT_EQ(videoPacket.raw->stream_index, source.videoStream()->index);
    status = decoder.sendPacket(videoPacket.raw.get());
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;

    decoder.close();
    status = decoder.sendPacket(nullptr);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    frame = {};
    status = decoder.receiveFrame(frame);
    EXPECT_EQ(status.code, base::ErrorCode::InvalidArgument) << status.message;
    EXPECT_FALSE(frame.valid());
}

TEST_F(DemuxDecodeTest, AudioDecoderFlushesCleanlyWithoutResampler)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::AudioDecoder decoder{};
    ASSERT_TRUE(decoder.open(source.audioStream()).ok());

    const base::Status flushStatus{decoder.sendPacket(nullptr)};
    EXPECT_TRUE(flushStatus.ok()) << flushStatus.message;
    engine::AudioFrame frame{};
    const base::Status receiveStatus{decoder.receiveFrame(frame)};
    EXPECT_EQ(receiveStatus.code, base::ErrorCode::EndOfFile) << receiveStatus.message;
    EXPECT_FALSE(frame.valid());
    const base::Status repeatedReceiveStatus{decoder.receiveFrame(frame)};
    EXPECT_EQ(repeatedReceiveStatus.code, base::ErrorCode::EndOfFile) << repeatedReceiveStatus.message;
    EXPECT_FALSE(frame.valid());
}

TEST_F(DemuxDecodeTest, AudioDecoderResamplesToCustomTargetSpec)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::AudioDecoder decoder{};
    const engine::AudioSpec target{44100, 1, engine::SampleFormat::S16};
    ASSERT_TRUE(decoder.open(source.audioStream(), target).ok());

    int frames{0};
    int samples{0};
    double firstPts{engine::kInvalidPts};
    const base::Status status{decodeAllAudio(source, decoder, frames, samples, firstPts, target)};
    EXPECT_EQ(status.code, base::ErrorCode::EndOfFile) << status.message;
    EXPECT_GT(frames, 0);
    EXPECT_TRUE(engine::isValidPts(firstPts));
    EXPECT_NEAR(static_cast<double>(samples), 44100.0, 2205.0);
}

TEST_F(DemuxDecodeTest, AudioDecoderReusesInstanceAfterClose)
{
    engine::Demuxer source{};
    ASSERT_TRUE(source.open(m_clip).ok());
    engine::AudioDecoder decoder{};
    const engine::AudioSpec target{};
    ASSERT_TRUE(decoder.open(source.audioStream(), target).ok());
    int firstFrames{0};
    int firstSamples{0};
    double firstPts{engine::kInvalidPts};
    const base::Status firstStatus{decodeAllAudio(source, decoder, firstFrames, firstSamples, firstPts, target)};
    EXPECT_EQ(firstStatus.code, base::ErrorCode::EndOfFile) << firstStatus.message;
    EXPECT_GT(firstFrames, 0);
    EXPECT_TRUE(engine::isValidPts(firstPts));
    EXPECT_NEAR(static_cast<double>(firstSamples), 48000.0, 2400.0);

    decoder.close();
    source.close();
    ASSERT_TRUE(source.open(m_clip).ok());
    ASSERT_TRUE(decoder.open(source.audioStream(), target).ok());
    int secondFrames{0};
    int secondSamples{0};
    double secondFirstPts{engine::kInvalidPts};
    const base::Status secondStatus{decodeAllAudio(source, decoder, secondFrames, secondSamples, secondFirstPts, target)};
    EXPECT_EQ(secondStatus.code, base::ErrorCode::EndOfFile) << secondStatus.message;
    EXPECT_EQ(secondFrames, firstFrames);
    EXPECT_EQ(secondSamples, firstSamples);
    EXPECT_TRUE(engine::isValidPts(secondFirstPts));
    EXPECT_NEAR(secondFirstPts, firstPts, 1e-9);
}

TEST_F(DemuxDecodeTest, DemuxerSeekRejectsInvalidStateAndArguments)
{
    engine::Demuxer source{};
    EXPECT_EQ(source.seek(kClipStartSec).code, base::ErrorCode::InvalidArgument);
    ASSERT_TRUE(source.open(m_seekClip).ok());
    EXPECT_EQ(source.seek(engine::kInvalidPts).code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(source.seek(std::numeric_limits<double>::infinity()).code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(source.seek(kOverflowTargetSec).code, base::ErrorCode::InvalidArgument);
}

TEST_F(DemuxDecodeTest, SeekAndFlushVideoAndAudioDecodersProduceCleanPostSeekFrames)
{
    engine::Demuxer source{};
    engine::VideoDecoder video{};
    engine::AudioDecoder audio{};
    ASSERT_TRUE(source.open(m_seekClip).ok());
    ASSERT_TRUE(video.open(source.videoStream(), source.mediaInfo().video.fps).ok());
    ASSERT_TRUE(audio.open(source.audioStream()).ok());
    DecodeStats warmup{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, &video, audio, warmup, kWarmupSec));
    ASSERT_GE(warmup.m_video.m_lastPts, kWarmupSec);
    ASSERT_GE(warmup.m_audio.m_lastPts, kWarmupSec);

    const base::Status seek{source.seek(kSeekTargetSec)};
    ASSERT_TRUE(seek.ok()) << seek.message;
    video.flush();
    audio.flush();
    DecodeStats after{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, &video, audio, after));
    EXPECT_GE(after.m_video.m_firstPts, kEarliestKeyframeSec);
    EXPECT_LE(after.m_video.m_firstPts, kLatestKeyframeSec);
    EXPECT_GE(after.m_video.m_lastPts, kNearEndSec);
    EXPECT_GT(after.m_audio.m_firstPts, warmup.m_audio.m_lastPts);
    // A fresh resampler has no delay to subtract from the first AAC packet PTS.
    EXPECT_DOUBLE_EQ(after.m_audio.m_firstPts, after.m_firstAudioPacketPts);
    EXPECT_GE(after.m_audio.m_lastPts, kNearEndSec);
}

TEST_F(DemuxDecodeTest, FlushAfterFullEofDrainReopensDecodersForSeekBack)
{
    engine::Demuxer source{};
    engine::VideoDecoder video{};
    engine::AudioDecoder audio{};
    ASSERT_TRUE(source.open(m_clip).ok());
    ASSERT_TRUE(video.open(source.videoStream(), source.mediaInfo().video.fps).ok());
    ASSERT_TRUE(audio.open(source.audioStream()).ok());
    DecodeStats first{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, &video, audio, first));
    EXPECT_EQ(first.m_video.m_frames, kClipVideoFrames);
    EXPECT_NEAR(first.m_audio.m_samples, kClipAudioSamples, kAacPaddingTolerance);

    const base::Status seek{source.seek(kClipStartSec)};
    ASSERT_TRUE(seek.ok()) << seek.message;
    video.flush();
    audio.flush();
    DecodeStats replay{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, &video, audio, replay));
    EXPECT_EQ(replay.m_video.m_frames, kClipVideoFrames);
    EXPECT_DOUBLE_EQ(replay.m_video.m_firstPts, first.m_video.m_firstPts);
    EXPECT_NEAR(replay.m_audio.m_samples, kClipAudioSamples, kAacPaddingTolerance);
}

TEST_F(DemuxDecodeTest, AudioOnlySeekAndFlushReplaysCleanly)
{
    engine::Demuxer source{};
    engine::AudioDecoder audio{};
    ASSERT_TRUE(source.open(m_audioOnly).ok());
    ASSERT_FALSE(source.mediaInfo().hasVideo());
    ASSERT_TRUE(audio.open(source.audioStream()).ok());
    DecodeStats first{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, nullptr, audio, first));
    EXPECT_NEAR(first.m_audio.m_samples, kClipAudioSamples, kAacPaddingTolerance);

    const base::Status seek{source.seek(kClipStartSec)};
    ASSERT_TRUE(seek.ok()) << seek.message;
    audio.flush();
    DecodeStats replay{};
    ASSERT_NO_FATAL_FAILURE(decodeStreams(source, nullptr, audio, replay));
    EXPECT_EQ(replay.m_audio.m_samples, first.m_audio.m_samples);
    EXPECT_DOUBLE_EQ(replay.m_audio.m_firstPts, first.m_audio.m_firstPts);
}
} // namespace

#if defined(_WIN32)
namespace
{
using namespace mymedia::engine;
using Microsoft::WRL::ComPtr;
constexpr UINT kTextureWidth{128};
constexpr UINT kTextureHeight{96};
constexpr UINT kVisibleHeight{80};
constexpr UINT kArraySlices{2U};
constexpr UINT kSourceSlice{kArraySlices - 1U};
constexpr uint32_t kSessionBudget{1U};
constexpr DWORD kNoWait{0U};

ID3D11Device* nativeDevice(const AVBufferRefPtr& ref)
{
    const AVHWDeviceContext* context{reinterpret_cast<const AVHWDeviceContext*>(ref->data)};
    return static_cast<AVD3D11VADeviceContext*>(context->hwctx)->device;
}

TEST(D3D11SharedFrameRingTest, Main10UsesPlanarThenProcessorThenSoftwareConversion)
{
    {
        auto probe{std::make_shared<HwDeviceContext>(kSessionBudget)};
        Status deviceStatus{};
        if (!probe->createDevice({}, deviceStatus))
            GTEST_SKIP() << deviceStatus.message;
    }
    constexpr std::chrono::seconds kTimeout{5};
    constexpr std::chrono::milliseconds kPollInterval{2};
    constexpr char kMain10Input[]{" -nostdin -v error -init_hw_device d3d12va=hw -filter_hw_device hw"
        " -f lavfi -i testsrc2=size=320x192:rate=60000/1001:duration=0.3"
        " -vf format=p010le,hwupload -c:v hevc_d3d12va -profile:v main10 "};
    const fs::path path{fs::path{MYMEDIA_TEST_TEMP_DIR} /
        ("main10-" + std::to_string(Clock::now().time_since_epoch().count()) + ".mp4")};
    struct Cleanup
    {
        const fs::path& m_path;
        ~Cleanup()
        {
            std::error_code error{};
            fs::remove(m_path, error);
        }
    } cleanup{path};
    const std::string command{"\"\"" MYMEDIA_FFMPEG_EXECUTABLE "\"" + std::string{kMain10Input} + "\"" + path.string() + "\"\""};
    if (std::system(command.c_str()) != 0)
        GTEST_SKIP() << "Main10 encoder unavailable";
    for (const HwOutputPath mode : {HwOutputPath::SharedP010, HwOutputPath::VideoProcessorBgra8, HwOutputPath::CpuReadback})
    {
        SCOPED_TRACE(static_cast<int>(mode));
        EngineRuntimeConfig config{};
        config.enableSharedP010 = mode == HwOutputPath::SharedP010;
        config.enableSharedTextures = mode != HwOutputPath::CpuReadback;
        EngineRuntime runtime{config};
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_TRUE(session->open(path.string()).ok());
        ASSERT_TRUE(session->start().ok());
        const Clock::time_point deadline{Clock::now() + kTimeout};
        while (Clock::now() < deadline && !session->isFinished())
        {
            const double now{std::chrono::duration<double>{Clock::now().time_since_epoch()}.count()};
            const PolledVideoFrame frame{session->pollDueFrame(now)};
            if (frame.result == FramePollResult::FrameReady)
            {
                ASSERT_TRUE(frame.frame.valid());
                if (mode == HwOutputPath::CpuReadback)
                    EXPECT_EQ(frame.frame.format, PixelFormat::Yuv420p);
                else
                    EXPECT_TRUE(frame.hasGpuFrame());
            }
            std::this_thread::sleep_for(kPollInterval);
        }
        const HwDecodeTelemetry hw{session->hwDecodeTelemetry()};
        ASSERT_EQ(session->state(), PlayerState::EndOfFile) << session->status().message;
        EXPECT_NE(hw.adapterLuid, 0U);
        EXPECT_EQ(hw.activeOutputPath, mode) << hw.fallbackReason;
        EXPECT_GT(hw.hwFramesDecoded, 0U);
        EXPECT_EQ(hw.cpuReadbackFrames, mode == HwOutputPath::CpuReadback ? hw.hwFramesDecoded : 0U);
        EXPECT_EQ(hw.vpBlitFrames, mode == HwOutputPath::VideoProcessorBgra8 ? hw.hwFramesDecoded : 0U);
        EXPECT_EQ(hw.outstandingLeases, 0U);
    }

    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(path.string()).ok());
    ASSERT_TRUE(session->start().ok());
    bool failedPlanar{};
    bool failedProcessor{};
    bool receivedCpu{};
    const Clock::time_point deadline{Clock::now() + kTimeout};
    while (Clock::now() < deadline && !session->isFinished())
    {
        const double now{std::chrono::duration<double>{Clock::now().time_since_epoch()}.count()};
        const PolledVideoFrame frame{session->pollDueFrame(now)};
        if (frame.result == FramePollResult::FrameReady)
        {
            if (frame.hasGpuFrame())
            {
                EXPECT_FALSE(failedProcessor);
                EXPECT_EQ(frame.gpuFrame.sharedFormat, failedPlanar ? SharedPixelFormat::Bgra8 : SharedPixelFormat::P010);
                failedProcessor = failedPlanar;
                failedPlanar = true;
                frame.gpuFrame.slotLease->finishConsumption(E_FAIL);
            }
            else
            {
                EXPECT_TRUE(failedProcessor);
                EXPECT_EQ(frame.frame.format, PixelFormat::Yuv420p);
                receivedCpu = true;
            }
        }
        std::this_thread::sleep_for(kPollInterval);
    }
    EXPECT_TRUE(failedPlanar && failedProcessor && receivedCpu);
    const HwDecodeTelemetry hw{session->hwDecodeTelemetry()};
    EXPECT_EQ(hw.activeOutputPath, HwOutputPath::CpuReadback);
    EXPECT_GT(hw.vpBlitFrames, 0U);
    EXPECT_GT(hw.cpuReadbackFrames, 0U);
    EXPECT_EQ(hw.sharedDeviceErrors, 2U);
}

TEST_F(DemuxDecodeTest, SharedLeasePinsHandlesAcrossReplayCloseAndShutdown)
{
    {
        auto probe{std::make_shared<HwDeviceContext>(kSessionBudget)};
        Status deviceStatus{};
        if (!probe->createDevice({}, deviceStatus))
            GTEST_SKIP() << deviceStatus.message;
    }
    constexpr std::chrono::seconds kTimeout{5};
    constexpr std::chrono::milliseconds kPollInterval{5};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(m_seekClip).ok());
    ASSERT_TRUE(session->start().ok());
    GpuVideoFrame retained{};
    const Clock::time_point deadline{Clock::now() + kTimeout};
    while (Clock::now() < deadline && !session->isFinished())
    {
        const double now{std::chrono::duration<double>{Clock::now().time_since_epoch()}.count()};
        const PolledVideoFrame polled{session->pollDueFrame(now)};
        if (!retained.slotLease && polled.hasGpuFrame())
            retained = polled.gpuFrame;
        std::this_thread::sleep_for(kPollInterval);
    }
    ASSERT_EQ(session->state(), PlayerState::EndOfFile);
    ASSERT_TRUE(retained.valid());
    HANDLE handle{retained.sharedRing->sharedHandle(retained.slotIndex)};
    std::weak_ptr<const SharedFrameRingHandle> weak{retained.sharedRing};
    ASSERT_TRUE(session->replay().ok());
    EXPECT_FALSE(retained.valid());
    retained.sharedRing.reset();
    session->close();
    runtime.shutdown();
    EXPECT_FALSE(weak.expired());
    DWORD flags{};
    EXPECT_TRUE(GetHandleInformation(handle, &flags));
    EXPECT_EQ(session->hwDecodeTelemetry().outstandingLeases, 1U);
    retained.slotLease.reset();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(session->hwDecodeTelemetry().outstandingLeases, 0U);
    EXPECT_FALSE(GetHandleInformation(handle, &flags));
}

TEST(D3D11SharedFrameRingTest, IndependentDevicesRoundTripPlanarAndProcessorOutput)
{
    auto decode{std::make_shared<HwDeviceContext>(kSessionBudget)};
    auto render{std::make_shared<HwDeviceContext>(kSessionBudget)};
    Status status{};
    AVBufferRefPtr first{decode->createDevice({}, status)};
    if (!first)
        GTEST_SKIP() << status.message;
    ID3D11Device* producer{nativeDevice(first)};
    const std::optional<uint64_t> luid{HwDeviceContext::adapterLuid(producer)};
    ASSERT_TRUE(luid);
    AVBufferRefPtr second{render->createDevice(luid, status)};
    ASSERT_TRUE(second) << status.message;
    ID3D11Device* consumer{nativeDevice(second)};
    ASSERT_NE(producer, consumer);
    EXPECT_EQ(HwDeviceContext::adapterLuid(consumer), luid);
    EXPECT_EQ(decode->deviceLuid(), *luid);
    EXPECT_EQ(render->deviceLuid(), *luid);
    constexpr uint64_t kMissingLuid{std::numeric_limits<uint64_t>::max()};
    EXPECT_FALSE(render->createDevice(kMissingLuid, status));
    EXPECT_FALSE(status.ok());
    ComPtr<ID3D11Device1> device{};
    ASSERT_EQ(consumer->QueryInterface(IID_PPV_ARGS(device.GetAddressOf())), S_OK);
    ComPtr<ID3D11DeviceContext> context{};
    consumer->GetImmediateContext(context.GetAddressOf());
    for (const SharedPixelFormat format : {SharedPixelFormat::Nv12, SharedPixelFormat::P010, SharedPixelFormat::Bgra8})
    {
        SCOPED_TRACE(static_cast<int>(format));
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = kTextureWidth;
        desc.Height = kTextureHeight;
        desc.MipLevels = desc.SampleDesc.Count = 1U;
        desc.ArraySize = kArraySlices;
        desc.BindFlags = D3D11_BIND_DECODER;
        desc.Format = format == SharedPixelFormat::Nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_P010;
        ComPtr<ID3D11Texture2D> texture{};
        ASSERT_EQ(producer->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()), S_OK);
        AVFrame source{};
        source.width = kTextureWidth;
        source.height = kVisibleHeight;
        source.format = AV_PIX_FMT_D3D11;
        source.data[0] = reinterpret_cast<uint8_t*>(texture.Get());
        source.data[1] = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(kSourceSlice));
        D3D11SharedFrameRing ring{};
        HwDecodeTelemetry telemetry{};
        GpuVideoFrame frame{};
        const auto publish{[&] {
            return ring.publish(decode, source, format != SharedPixelFormat::Bgra8, frame, telemetry);
        }};
        ASSERT_TRUE(publish());
        ASSERT_EQ(frame.kind, GpuFrameKind::SharedRingSlot);
        EXPECT_EQ(frame.sharedFormat, format);
        EXPECT_EQ(frame.sharedRing->adapterLuid(), *luid);
        EXPECT_EQ(frame.sharedRing->slotCount(), kSharedSlotCount);
        EXPECT_EQ(frame.sharedRing->sharedHandle(kSharedSlotCount), nullptr);
        EXPECT_TRUE(frame.valid());
        ++frame.ringGeneration;
        EXPECT_FALSE(frame.valid());
        --frame.ringGeneration;
        const uint64_t initial{frame.ringGeneration};
        HANDLE handle{frame.sharedRing->sharedHandle(frame.slotIndex)};
        ComPtr<ID3D11Texture2D> opened{};
        ASSERT_EQ(device->OpenSharedResource1(handle, IID_PPV_ARGS(opened.GetAddressOf())), S_OK);
        ComPtr<IDXGIKeyedMutex> mutex{};
        ASSERT_EQ(opened.As(&mutex), S_OK);
        opened->GetDesc(&desc);
        EXPECT_EQ(desc.Width, kTextureWidth);
        EXPECT_EQ(desc.Height, kVisibleHeight);
        EXPECT_EQ(desc.ArraySize, 1U);
        desc.MiscFlags = 0U;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> local{};
        ASSERT_EQ(device->CreateTexture2D(&desc, nullptr, local.GetAddressOf()), S_OK);
        EXPECT_EQ(mutex->AcquireSync(kProducerKey, kNoWait), WAIT_TIMEOUT);
        ASSERT_EQ(mutex->AcquireSync(kConsumerKey, kAcquireTimeoutMs), S_OK);
        context->CopyResource(local.Get(), opened.Get());
        ASSERT_EQ(mutex->ReleaseSync(kProducerKey), S_OK);
        context->Flush();
        frame.slotLease->finishConsumption(S_OK);
        frame = {};
        // Hold only slot zero on the other device. On wraparound the
        // producer must skip it and publish into a different free slot.
        ASSERT_EQ(mutex->AcquireSync(kProducerKey, kAcquireTimeoutMs), S_OK);
        for (uint32_t i{}; i < kSharedSlotCount; ++i)
        {
            ASSERT_TRUE(publish());
            EXPECT_NE(frame.sharedRing->sharedHandle(frame.slotIndex), handle);
            EXPECT_EQ(frame.ringGeneration, initial);
        }
        ASSERT_EQ(mutex->ReleaseSync(kProducerKey), S_OK);
        context->Flush();
        ring.sample(telemetry);
        EXPECT_EQ(telemetry.keyedMutexTimeouts, 1U);
        const uint64_t skippedTimeouts{telemetry.keyedMutexTimeouts};
        // Fill and recycle the entire ring, including two unconsumed frames.
        for (uint32_t i{}; i <= kSharedSlotCount; ++i)
        {
            ASSERT_TRUE(publish());
            EXPECT_EQ(frame.ringGeneration, initial);
        }
        EXPECT_EQ(decode->outstandingLeases(), 1U);
        frame.slotLease->finishConsumption(WAIT_TIMEOUT);
        EXPECT_FALSE(frame.valid());
        ASSERT_TRUE(publish());
        EXPECT_GT(frame.ringGeneration, initial);
        const uint64_t replacement{frame.ringGeneration};
        // Driver abandonment is injected through the consumer HRESULT contract.
        frame.slotLease->finishConsumption(WAIT_ABANDONED);
        ASSERT_TRUE(publish());
        EXPECT_GT(frame.ringGeneration, replacement);
        ring.sample(telemetry);
        EXPECT_EQ(telemetry.keyedMutexTimeouts, skippedTimeouts + 1U);
        EXPECT_EQ(telemetry.keyedMutexAbandoned, 1U);
        if (format == SharedPixelFormat::Bgra8)
            EXPECT_EQ(telemetry.vpBlitFrames, telemetry.sharedRingFrames);
        HANDLE last{frame.sharedRing->sharedHandle(frame.slotIndex)};
        ring.reset();
        EXPECT_FALSE(frame.valid());
        DWORD flags{};
        EXPECT_TRUE(GetHandleInformation(last, &flags));
        frame = {};
        EXPECT_FALSE(GetHandleInformation(last, &flags));
        EXPECT_EQ(decode->outstandingLeases(), 0U);
    }
}
} // namespace
#endif
