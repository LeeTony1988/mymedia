#include "integration/stage_c_media.h"
#include <mymedia/protocol/protocol_types.h>
#include <mymedia/protocol/stream_parsers.h>
#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/rtmp_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace mymedia::tests
{
namespace
{
using Bytes = std::vector<uint8_t>;

void append24(Bytes& bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>(value >> 16));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void append32(Bytes& bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>(value >> 24));
    bytes.push_back(static_cast<uint8_t>(value >> 16));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void appendTag(Bytes& bytes, uint8_t type, uint32_t timestamp, const Bytes& payload)
{
    bytes.push_back(type);
    append24(bytes, static_cast<uint32_t>(payload.size()));
    append24(bytes, timestamp & 0x00ffffffU);
    bytes.push_back(static_cast<uint8_t>(timestamp >> 24));
    append24(bytes, 0);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    append32(bytes, static_cast<uint32_t>(payload.size() + 11));
}

Bytes makeFlv()
{
    Bytes result{'F', 'L', 'V', 1, 5};
    append32(result, 9);
    append32(result, 0);
    const Bytes avcc{1, 0x42, 0, 0x1e, 0xff, 0xe1, 0, 2, 0x67, 0x42, 1,
                     0, 2, 0x68, 0xce};
    Bytes videoConfig{0x17, 0, 0, 0, 0};
    videoConfig.insert(videoConfig.end(), avcc.begin(), avcc.end());
    appendTag(result, 9, 0, videoConfig);
    appendTag(result, 8, 0, {0xaf, 0, 0x11, 0x90});
    appendTag(result, 9, 1000, {0x17, 1, 0, 0, 66, 0, 0, 0, 2, 0x65, 0x88});
    appendTag(result, 9, 1000, {0x27, 1, 0xff, 0xff, 0xdf, 0, 0, 0, 2, 0x41, 0x9a});
    appendTag(result, 8, 1020, {0xaf, 1, 0x11, 0x22, 0x33});
    return result;
}

Bytes makeRtp(uint16_t sequence, uint32_t timestamp, uint8_t payloadType, const Bytes& payload,
              bool marker = true)
{
    Bytes packet(12, 0);
    packet[0] = 0x80;
    packet[1] = static_cast<uint8_t>(payloadType | (marker ? 0x80 : 0));
    packet[2] = static_cast<uint8_t>(sequence >> 8);
    packet[3] = static_cast<uint8_t>(sequence);
    packet[4] = static_cast<uint8_t>(timestamp >> 24);
    packet[5] = static_cast<uint8_t>(timestamp >> 16);
    packet[6] = static_cast<uint8_t>(timestamp >> 8);
    packet[7] = static_cast<uint8_t>(timestamp);
    packet[11] = 1;
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

std::string base64Encode(const std::vector<uint8_t>& bytes)
{
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result{};
    for (std::size_t index{}; index < bytes.size(); index += 3)
    {
        const uint32_t value{static_cast<uint32_t>(bytes[index]) << 16
            | (index + 1 < bytes.size() ? static_cast<uint32_t>(bytes[index + 1]) << 8 : 0)
            | (index + 2 < bytes.size() ? bytes[index + 2] : 0)};
        result.push_back(kAlphabet[(value >> 18) & 63]);
        result.push_back(kAlphabet[(value >> 12) & 63]);
        result.push_back(index + 1 < bytes.size() ? kAlphabet[(value >> 6) & 63] : '=');
        result.push_back(index + 2 < bytes.size() ? kAlphabet[value & 63] : '=');
    }
    return result;
}
} // namespace

TEST(ProtocolParsersTest, PublicHeadersContainZeroThirdPartyLeakage)
{
#ifdef MYMEDIA_TEST_SOURCE_ROOT
    const std::filesystem::path root{MYMEDIA_TEST_SOURCE_ROOT};
    const std::vector<std::string> forbidden{
        "#include <boost/", "#include <winsock", "#include <windows.h", "#include <libav"};
    for (const std::filesystem::path& directory : {
             root / "libs/protocol/include/mymedia/protocol",
             root / "libs/engine/include/mymedia/engine"})
    {
        ASSERT_TRUE(std::filesystem::exists(directory));
        for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
        {
            if (!entry.is_regular_file())
                continue;
            std::ifstream input{entry.path()};
            const std::string text{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
            for (const std::string& pattern : forbidden)
                EXPECT_EQ(text.find(pattern), std::string::npos) << entry.path().string();
            if (directory == root / "libs/engine/include/mymedia/engine")
                EXPECT_EQ(text.find("#include <mymedia/protocol/"), std::string::npos);
        }
    }
#else
    GTEST_SKIP() << "Source root was not supplied by the build";
#endif
}

TEST(ProtocolParsersTest, UrlParserParsesAllProtocolsAndRejectsMalformed)
{
    protocol::ParsedUrl parsed{};
    ASSERT_TRUE(protocol::parseProtocolUrl(
                    "http://user:pass@127.0.0.1:8080/live/ch1.flv?token=123", parsed)
                    .ok());
    EXPECT_EQ(parsed.protocol, protocol::ProtocolType::HttpFlv);
    EXPECT_EQ(parsed.userInfo, "user:pass");
    EXPECT_EQ(parsed.port, 8080);
    ASSERT_TRUE(protocol::parseProtocolUrl("rtmp://127.0.0.1/live/stream1?k=v", parsed).ok());
    EXPECT_EQ(parsed.port, 1935);
    EXPECT_EQ(parsed.rtmpApp, "live");
    EXPECT_EQ(parsed.rtmpStream, "stream1?k=v");
    ASSERT_TRUE(protocol::parseProtocolUrl("rtsp://[::1]:8554/stream0", parsed).ok());
    EXPECT_EQ(parsed.host, "::1");
    EXPECT_EQ(parsed.port, 8554);
    ASSERT_TRUE(protocol::parseProtocolUrl("rtsp://127.0.0.1/cam", parsed).ok());
    EXPECT_EQ(parsed.port, 554);
    for (const std::string& malformed : {"", "rtmp://", "rtmp:/bad", "ftp://host/x", "rtsp://[bad/x"})
        EXPECT_FALSE(protocol::parseProtocolUrl(malformed, parsed).ok());
}

TEST(ProtocolParsersTest, FlvParserFragmentedByteByByteWithNegativeCtsSignExtensionAndAac)
{
    std::vector<engine::MediaPacket> packets{};
    std::vector<std::pair<engine::MediaInfo, uint64_t>> configs{};
    protocol::FlvStreamParser parser{{
        [&configs](const engine::MediaInfo& info, uint64_t epoch) { configs.emplace_back(info, epoch); },
        [&packets](engine::MediaPacket packet) { packets.push_back(std::move(packet)); }}};
    const Bytes data{makeFlv()};
    for (const uint8_t byte : data)
        ASSERT_TRUE(parser.feed(&byte, 1).ok());
    ASSERT_GE(configs.size(), 2U);
    EXPECT_EQ(configs.front().first.video.codec, "h264");
    EXPECT_EQ(configs.back().first.audio.codec, "aac");
    EXPECT_EQ(configs.back().first.audio.sampleRate, 48000);
    EXPECT_EQ(configs.back().first.audio.channels, 2);
    ASSERT_GE(packets.size(), 3U);
    EXPECT_TRUE(packets[0].isKeyFrame);
    EXPECT_NE(packets[0].owner, nullptr);
    EXPECT_NEAR(packets[1].ptsSec - packets[1].dtsSec, -0.033, 1e-9);
    EXPECT_LT(packets[1].ptsSec, packets[1].dtsSec);
    EXPECT_EQ(packets[2].mediaType, engine::MediaType::Audio);
    parser.reset();
    const Bytes corrupt{'X', 'L', 'V', 1, 5};
    EXPECT_FALSE(parser.feed(corrupt.data(), corrupt.size()).ok());
}

TEST(ProtocolParsersTest, Amf0AndRtmpChunkAssemblerRoundTripFragmentedAndMalformed)
{
    const protocol::Amf0Value command{protocol::Amf0Value::makeObject({
        {"name", protocol::Amf0Value::makeString("connect")},
        {"tx", protocol::Amf0Value::makeNumber(1.0)},
        {"props", protocol::Amf0Value::makeObject({
                     {"app", protocol::Amf0Value::makeString("live")},
                     {"fpad", protocol::Amf0Value::makeBoolean(false)}})}})};
    Bytes encoded{};
    ASSERT_TRUE(protocol::Amf0Codec::encode({command}, encoded).ok());
    std::vector<protocol::Amf0Value> decoded{};
    ASSERT_TRUE(protocol::Amf0Codec::decode(encoded.data(), encoded.size(), decoded).ok());
    ASSERT_EQ(decoded.size(), 1U);
    ASSERT_NE(decoded[0].find("props"), nullptr);
    EXPECT_EQ(decoded[0].find("props")->find("app")->string, "live");
    EXPECT_FALSE(protocol::Amf0Codec::decode(encoded.data(), encoded.size() - 1, decoded).ok());

    protocol::RtmpMessage message{};
    message.csid = 3;
    message.timestamp = 0xFFFFFFU + 12U;
    message.messageTypeId = 9;
    message.messageStreamId = 7;
    message.payload.resize(512);
    for (std::size_t index{}; index < message.payload.size(); ++index)
        message.payload[index] = static_cast<uint8_t>(index);
    Bytes chunks{};
    ASSERT_TRUE(protocol::encodeChunkedMessage(message, 128, chunks).ok());
    std::vector<protocol::RtmpMessage> output{};
    protocol::RtmpChunkAssembler assembler{
        [&output](protocol::RtmpMessage result) { output.push_back(std::move(result)); }};
    assembler.setInChunkSize(128);
    for (const uint8_t byte : chunks)
        ASSERT_TRUE(assembler.feed(&byte, 1).ok());
    ASSERT_EQ(output.size(), 1U);
    EXPECT_EQ(output[0].timestamp, message.timestamp);
    EXPECT_EQ(output[0].payload, message.payload);
}

TEST(ProtocolParsersTest, RtmpChunkAssemblerHandlesFmt0AbsoluteThenFmt3AndExtendedTimestamps)
{
    constexpr uint8_t kCsid{4};
    constexpr uint8_t kFmt0{kCsid};
    constexpr uint8_t kFmt1{0x40U | kCsid};
    constexpr uint8_t kFmt3{0xc0U | kCsid};
    constexpr uint8_t kVideoMessage{9};
    constexpr uint8_t kMessageStreamId{1};
    constexpr uint32_t kPayloadBytes{1};
    constexpr uint32_t kExtendedMarker{0x00ffffffU};
    constexpr uint32_t kNoTimestampField{};
    constexpr uint32_t kAbsoluteMs{3'600'000};
    constexpr uint32_t kDeltaMs{40};
    constexpr uint32_t kExtendedAbsoluteMs{0x01000000U};
    constexpr uint32_t kNextAbsoluteMs{0x01000040U};
    constexpr uint32_t kExtendedDeltaMs{0x01000010U};
    constexpr uint32_t kNextDeltaMs{0x01000020U};

    struct MessageCase
    {
        uint8_t header;
        uint32_t wireTime;
        uint8_t payload;
        uint32_t expectedTimestamp;
    };
    constexpr MessageCase kMessages[]{
        {kFmt0, kAbsoluteMs, 'A', kAbsoluteMs},
        {kFmt3, kNoTimestampField, 'B', kAbsoluteMs},
        {kFmt1, kDeltaMs, 'C', kAbsoluteMs + kDeltaMs},
        {kFmt3, kNoTimestampField, 'D', kAbsoluteMs + kDeltaMs + kDeltaMs},
        {kFmt0, kExtendedAbsoluteMs, 'E', kExtendedAbsoluteMs},
        {kFmt3, kNextAbsoluteMs, 'F', kNextAbsoluteMs},
        {kFmt1, kExtendedDeltaMs, 'G', kNextAbsoluteMs + kExtendedDeltaMs},
        {kFmt3, kNextDeltaMs, 'H', kNextAbsoluteMs + kExtendedDeltaMs + kNextDeltaMs}};

    // Each one-byte payload completes its message before the next basic header.
    Bytes wire{};
    for (const MessageCase& message : kMessages)
    {
        wire.push_back(message.header);
        if (message.header != kFmt3)
        {
            append24(wire, std::min(message.wireTime, kExtendedMarker));
            append24(wire, kPayloadBytes);
            wire.push_back(kVideoMessage);
            if (message.header == kFmt0)
                wire.insert(wire.end(), {kMessageStreamId, 0, 0, 0}); // Little-endian stream ID.
        }
        if (message.wireTime >= kExtendedMarker)
            append32(wire, message.wireTime);
        wire.push_back(message.payload);
    }

    std::vector<protocol::RtmpMessage> output{};
    protocol::RtmpChunkAssembler assembler{
        [&output](protocol::RtmpMessage message) { output.push_back(std::move(message)); }};
    ASSERT_TRUE(assembler.feed(wire.data(), wire.size()).ok());
    ASSERT_EQ(output.size(), std::size(kMessages));
    for (std::size_t index{}; index < output.size(); ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(output[index].csid, kCsid);
        EXPECT_EQ(output[index].messageStreamId, kMessageStreamId);
        EXPECT_EQ(output[index].messageTypeId, kVideoMessage);
        EXPECT_EQ(output[index].payload, Bytes{kMessages[index].payload});
        EXPECT_EQ(output[index].timestamp, kMessages[index].expectedTimestamp);
    }
}

TEST(ProtocolParsersTest, RtpDepacketizerHandlesH264SingleStapAFuADropRecoveryAacAndWrap)
{
    protocol::RtspTrackInfo videoTrack{};
    videoTrack.mediaType = engine::MediaType::Video;
    videoTrack.payloadType = 96;
    videoTrack.codec = "h264";
    videoTrack.clockRate = 90000;
    std::vector<engine::MediaPacket> videoPackets{};
    protocol::RtpDepacketizer video{
        videoTrack,
        {{}, [&videoPackets](engine::MediaPacket packet) { videoPackets.push_back(std::move(packet)); }}};
    ASSERT_TRUE(video.feed(makeRtp(1, 0xFFFFFF00U, 96, {0x65, 0x88, 0x99}).data(), 15).ok());
    const Bytes stap{24, 0, 2, 0x41, 0x01, 0, 2, 0x61, 0x02};
    const Bytes stapPacket{makeRtp(2, 1000, 96, stap)};
    ASSERT_TRUE(video.feed(stapPacket.data(), stapPacket.size()).ok());
    const Bytes start{0x7c, 0x85, 0x11, 0x22};
    const Bytes middle{0x7c, 0x05, 0x33, 0x44};
    const Bytes end{0x7c, 0x45, 0x55, 0x66};
    const Bytes startPacket{makeRtp(3, 2000, 96, start, false)};
    const Bytes middlePacket{makeRtp(4, 2000, 96, middle, false)};
    const Bytes endPacket{makeRtp(5, 2000, 96, end)};
    ASSERT_TRUE(video.feed(startPacket.data(), startPacket.size()).ok());
    ASSERT_TRUE(video.feed(middlePacket.data(), middlePacket.size()).ok());
    ASSERT_TRUE(video.feed(endPacket.data(), endPacket.size()).ok());
    const Bytes droppedStart{makeRtp(10, 3000, 96, start, false)};
    const Bytes droppedEnd{makeRtp(12, 3000, 96, end)};
    ASSERT_TRUE(video.feed(droppedStart.data(), droppedStart.size()).ok());
    ASSERT_TRUE(video.feed(droppedEnd.data(), droppedEnd.size()).ok());
    const Bytes nonReferencePacket{makeRtp(13, 4000, 96, {0x01, 0x02})};
    ASSERT_TRUE(video.feed(nonReferencePacket.data(), nonReferencePacket.size()).ok());
    ASSERT_GE(videoPackets.size(), 4U);
    EXPECT_TRUE(videoPackets.front().isKeyFrame);
    EXPECT_FALSE(videoPackets.back().isKeyFrame);
    EXPECT_TRUE(videoPackets.back().isDiscardable);
    EXPECT_GT(videoPackets.back().ptsSec, videoPackets.front().ptsSec);

    protocol::RtspTrackInfo audioTrack{};
    audioTrack.mediaType = engine::MediaType::Audio;
    audioTrack.payloadType = 97;
    audioTrack.codec = "aac";
    audioTrack.clockRate = 48000;
    audioTrack.channels = 2;
    audioTrack.sizeLength = 13;
    audioTrack.indexLength = 3;
    std::vector<engine::MediaPacket> audioPackets{};
    protocol::RtpDepacketizer audio{
        audioTrack,
        {{}, [&audioPackets](engine::MediaPacket packet) { audioPackets.push_back(std::move(packet)); }}};
    const Bytes au{0, 16, 0, 16, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const Bytes auPacket{makeRtp(1, 100, 97, au)};
    ASSERT_TRUE(audio.feed(auPacket.data(), auPacket.size()).ok());
    ASSERT_EQ(audioPackets.size(), 1U);
    EXPECT_EQ(audioPackets.front().mediaType, engine::MediaType::Audio);
}

TEST(ProtocolParsersTest, MpegTsDemuxerResyncsAndDemuxesRealFfmpegH264AacTs)
{
    const Bytes& media{stage_c::transportStream()};
    ASSERT_FALSE(media.empty());
    ASSERT_GT(media.size(), protocol::kTsPacketSize);
    Bytes inputWithGarbage(17, 0x7f);
    inputWithGarbage.insert(inputWithGarbage.end(), media.begin(), media.end());
    std::vector<engine::MediaPacket> packets{};
    std::vector<std::pair<engine::MediaInfo, uint64_t>> configs{};
    protocol::MpegTsDemuxer demuxer{{
        [&configs](const engine::MediaInfo& info, uint64_t epoch) { configs.emplace_back(info, epoch); },
        [&packets](engine::MediaPacket packet) { packets.push_back(std::move(packet)); }}};
    for (std::size_t offset{}; offset < inputWithGarbage.size(); offset += 37U)
    {
        const std::size_t count{std::min<std::size_t>(37U, inputWithGarbage.size() - offset)};
        ASSERT_TRUE(demuxer.feed(inputWithGarbage.data() + offset, count).ok());
    }
    ASSERT_TRUE(demuxer.flush().ok());
    const engine::MediaInfo info{demuxer.mediaInfo()};
    EXPECT_TRUE(info.hasVideo());
    EXPECT_TRUE(info.hasAudio());
    EXPECT_EQ(info.video.codec, "h264");
    EXPECT_EQ(info.audio.codec, "aac");
    ASSERT_FALSE(packets.empty());
    double lastDtsVideo{-1.0};
    double lastDtsAudio{-1.0};
    for (const engine::MediaPacket& packet : packets)
    {
        EXPECT_TRUE(packet.owner != nullptr);
        if (engine::isValidPts(packet.dtsSec))
        {
            double& lastDts{packet.mediaType == engine::MediaType::Video ? lastDtsVideo : lastDtsAudio};
            EXPECT_GE(packet.dtsSec + 0.001, lastDts);
            lastDts = std::max(lastDts, packet.dtsSec);
        }
    }
}

TEST(ProtocolParsersTest, SpsParserPopulatesRealDimensionsInFlvRtspAndMpegTs)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    const Bytes& avcc{clip.info.video.extradata};
    constexpr std::size_t kFirstSpsOffset{8};
    constexpr std::size_t kLengthBytes{sizeof(uint16_t)};
    ASSERT_GE(avcc.size(), kFirstSpsOffset);
    const auto lengthAt{[&avcc](std::size_t pos) -> std::size_t {
        return (avcc[pos] << 8) | avcc[pos + 1];
    }};
    const std::size_t spsEnd{kFirstSpsOffset + lengthAt(kFirstSpsOffset - kLengthBytes)};
    const std::size_t ppsOffset{spsEnd + 1 + kLengthBytes};
    ASSERT_LE(ppsOffset, avcc.size());
    ASSERT_EQ(avcc[spsEnd], 1U);
    const std::size_t ppsEnd{ppsOffset + lengthAt(ppsOffset - kLengthBytes)};
    ASSERT_LE(ppsEnd, avcc.size());
    const std::string sps{base64Encode({avcc.begin() + kFirstSpsOffset, avcc.begin() + spsEnd})};
    const std::string pps{base64Encode({avcc.begin() + ppsOffset, avcc.begin() + ppsEnd})};
    const std::string description{
        "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=" + sps + "," + pps + "\r\n"};
    protocol::RtspSdpInfo sdp{};
    ASSERT_TRUE(protocol::RtspSdpParser::parse(description, sdp).ok());
    EXPECT_EQ(sdp.mediaInfo.video.width, stage_c::kWidth);
    EXPECT_EQ(sdp.mediaInfo.video.height, stage_c::kHeight);

    const Bytes& tsBytes{stage_c::transportStream()};
    ASSERT_FALSE(tsBytes.empty());
    protocol::MpegTsDemuxer ts{};
    ASSERT_TRUE(ts.feed(tsBytes.data(), tsBytes.size()).ok());
    ASSERT_TRUE(ts.flush().ok());
    EXPECT_EQ(ts.mediaInfo().video.width, stage_c::kWidth);
    EXPECT_EQ(ts.mediaInfo().video.height, stage_c::kHeight);
}

TEST(ProtocolParsersTest, H264SpsPreservesValidDimensionsWhenOptionalVuiIsTruncated)
{
    constexpr uint8_t kVideoTag{9};
    constexpr uint32_t kConfigTimestampMs{};
    constexpr int kWidth{320};
    constexpr int kHeight{180};
    constexpr double kFullFps{25.0};
    constexpr double kUnknownFps{0.0};
    // Baseline SPS, 20x12 macroblocks cropped by 12 lines. Both VUI and timing
    // flags are set, with num_units_in_tick = 1 and time_scale = 50.
    constexpr uint8_t kSps[]{
        0x67, 0x42, 0xc0, 0x1e, 0xda, 0x05, 0x06, 0x7e, 0x78, 0x40,
        0x00, 0x00, 0x03, 0x00, 0x40, 0x00, 0x00, 0x0c, 0xa1};
    constexpr std::size_t kTruncatedSpsBytes{15}; // Only six bits of time_scale remain.

    const auto checkConfig{[&](std::size_t spsBytes, double expectedFps) {
        SCOPED_TRACE(spsBytes);
        Bytes payload{
            0x17, 0, 0, 0, 0,                     // FLV AVC sequence header
            1, 0x42, 0xc0, 0x1e, 0xff, 0xe1,      // avcC with one SPS
            0, static_cast<uint8_t>(spsBytes)};
        payload.insert(payload.end(), kSps, kSps + spsBytes);
        payload.insert(payload.end(), {1, 0, 4, 0x68, 0xce, 0x3c, 0x80}); // One PPS.

        protocol::FlvStreamParser parser{};
        ASSERT_TRUE(parser.feedTagPayload(kVideoTag, kConfigTimestampMs, payload.data(), payload.size()).ok());
        const engine::VideoStreamInfo video{parser.mediaInfo().video};
        EXPECT_EQ(video.width, kWidth);
        EXPECT_EQ(video.height, kHeight);
        EXPECT_DOUBLE_EQ(video.fps, expectedFps);
    }};
    checkConfig(std::size(kSps), kFullFps);
    checkConfig(kTruncatedSpsBytes, kUnknownFps);
}

TEST(ProtocolParsersTest, FlvParserDeduplicatesRepeatedIdenticalSequenceHeaders)
{
    stage_c::Clip clip{};
    ASSERT_NO_FATAL_FAILURE(stage_c::loadClip(clip));
    std::vector<uint64_t> epochs{};
    protocol::FlvStreamParser parser{{
        [&epochs](const engine::MediaInfo&, uint64_t epoch) { epochs.push_back(epoch); }, {}}};
    constexpr uint8_t kVideoTag{9};
    constexpr uint8_t kAudioTag{8};
    constexpr uint32_t kRepeatMs{20};
    Bytes video{0x17, 0, 0, 0, 0};
    Bytes audio{0xaf, 0};
    video.insert(video.end(), clip.info.video.extradata.begin(), clip.info.video.extradata.end());
    audio.insert(audio.end(), clip.info.audio.extradata.begin(), clip.info.audio.extradata.end());
    ASSERT_TRUE(parser.feedTagPayload(kVideoTag, 0, video.data(), video.size()).ok());
    ASSERT_TRUE(parser.feedTagPayload(kAudioTag, 0, audio.data(), audio.size()).ok());
    ASSERT_EQ(epochs, (std::vector<uint64_t>{1, 2}));
    const uint64_t original{parser.configEpoch()};
    ASSERT_EQ(original, epochs.back());
    ASSERT_TRUE(parser.feedTagPayload(kVideoTag, kRepeatMs, video.data(), video.size()).ok());
    EXPECT_EQ(parser.configEpoch(), original);
    ASSERT_TRUE(parser.feedTagPayload(kAudioTag, kRepeatMs, audio.data(), audio.size()).ok());
    EXPECT_EQ(parser.configEpoch(), original);
    EXPECT_EQ(epochs, (std::vector<uint64_t>{1, 2}));
}

TEST(ProtocolParsersTest, Amf0DecoderHandlesStrictArrayUndefinedDateAndTypedObject)
{
    const Bytes metadata{
        0x08, 0, 0, 0, 1, 0, 9, 'k', 'e', 'y', 'f', 'r', 'a', 'm', 'e', 's',
        0x0a, 0, 0, 0, 2, // Strict array containing undefined and a date
        0x06, 0x0b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 9};
    const Bytes typed{0x10, 0, 3, 'f', 'o', 'o', 0, 3, 'v', 'a', 'l', 2, 0, 1, 'x', 0, 0, 9};
    const Bytes reference{0x07, 0, 0};
    Bytes bytes{metadata};
    bytes.insert(bytes.end(), typed.begin(), typed.end());
    bytes.insert(bytes.end(), reference.begin(), reference.end());
    std::vector<protocol::Amf0Value> decoded{};
    const base::Status status{protocol::Amf0Codec::decode(bytes.data(), bytes.size(), decoded)};
    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_EQ(decoded.size(), 3U);
    const protocol::Amf0Value* frames{decoded.front().find("keyframes")};
    ASSERT_NE(frames, nullptr);
    EXPECT_EQ(frames->object.size(), 2U);
    ASSERT_NE(decoded[1].find("val"), nullptr);
    EXPECT_EQ(decoded[1].find("val")->string, "x");
    EXPECT_FALSE(protocol::Amf0Codec::decode(bytes.data(), bytes.size() - 1, decoded).ok());
    for (const Bytes& value : {metadata, typed, reference})
        for (std::size_t length{1}; length < value.size(); ++length)
            EXPECT_FALSE(protocol::Amf0Codec::decode(value.data(), length, decoded).ok())
                << "marker=" << int{value.front()} << " length=" << length;
}

TEST(ProtocolParsersTest, DefaultClientsShareSingleDefaultIoContextPool)
{
    const std::shared_ptr<protocol::IoContextPool> first{protocol::IoContextPool::sharedDefault()};
    const std::shared_ptr<protocol::IoContextPool> second{protocol::IoContextPool::sharedDefault()};
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first, second);
    ASSERT_TRUE(first->start().ok());
    const long owners{first.use_count()};
    constexpr std::size_t kClientsPerProtocol{4};
    constexpr long kProtocols{3};
    {
        std::array<protocol::HttpFlvClientSource, kClientsPerProtocol> http;
        std::array<protocol::RtmpClientSource, kClientsPerProtocol> rtmp;
        std::array<protocol::RtspClientSource, kClientsPerProtocol> rtsp;
        // A private pool per client would leave the shared pool's owner count unchanged.
        EXPECT_EQ(first.use_count(), owners + kProtocols * kClientsPerProtocol);
        EXPECT_EQ(first->threadCount(), 2U);
    }
    EXPECT_EQ(first.use_count(), owners);
    first->stop();
}
} // namespace mymedia::tests
