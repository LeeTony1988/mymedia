#include <gtest/gtest.h>
#include <mymedia/engine/video_converter.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <type_traits>
#include "audio_decoder.h"
#include "demuxer.h"
#include "video_decoder.h"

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
