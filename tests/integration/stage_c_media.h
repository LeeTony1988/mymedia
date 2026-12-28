#ifndef MYMEDIA_TESTS_STAGE_C_MEDIA_H
#define MYMEDIA_TESTS_STAGE_C_MEDIA_H

#include <mymedia/protocol/stream_parsers.h>
#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace mymedia::tests::stage_c
{
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
inline constexpr int kWidth{320};
inline constexpr int kHeight{180};
inline constexpr int kFps{25};
inline constexpr int kGopFrames{15};
inline constexpr int kDurationSec{2};
inline constexpr std::chrono::seconds kWaitLimit{4};
inline constexpr std::chrono::milliseconds kPollDelay{5};

inline std::string pathFor(const std::string& suffix)
{
    return (std::filesystem::path{MYMEDIA_TEST_TEMP_DIR} /
            ("stage-c-" + std::to_string(Clock::now().time_since_epoch().count()) + suffix)).string();
}

inline Bytes generateClip(const std::string& suffix, bool live = false)
{
    // Leave enough media for probing without closing the chunked HTTP stream.
    constexpr int kLiveDurationSec{7};
    constexpr int kLiveWidth{128};
    constexpr int kLiveHeight{72};
    const std::string path{pathFor(suffix)};
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\" -nostdin -y -v error -f lavfi -i \"testsrc2=size="
        + std::to_string(live ? kLiveWidth : kWidth) + "x" + std::to_string(live ? kLiveHeight : kHeight) + ":rate=" + std::to_string(kFps)
        + "\" -f lavfi -i \"sine=sample_rate=" + std::to_string(engine::kDefaultAudioSampleRate)
        + "\" -t " + std::to_string(live ? kLiveDurationSec : kDurationSec) + " -c:v libx264 -preset ultrafast -pix_fmt yuv420p"
        " -bf 0 -sc_threshold 0 -g " + std::to_string(kGopFrames) + " -c:a aac -ac "
        + std::to_string(engine::kDefaultAudioChannels) + (live ? " -flvflags no_duration_filesize" : "") + " \"" + path + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    const int result{std::system(command.c_str())};
    EXPECT_EQ(result, EXIT_SUCCESS) << command;
    std::ifstream input{path, std::ios::binary};
    Bytes bytes{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    input.close();
    std::error_code error{};
    std::filesystem::remove(path, error);
    EXPECT_FALSE(error) << error.message();
    return bytes;
}

inline const Bytes& liveFlv()
{
    static const Bytes bytes{generateClip(".flv", true)};
    return bytes;
}

inline std::string liveUrl(uint16_t port)
{
    return "http://127.0.0.1:" + std::to_string(port) + "/live.flv?token=secret";
}

inline const Bytes& flv()
{
    static const Bytes bytes{generateClip(".flv")};
    return bytes;
}

inline const Bytes& transportStream()
{
    static const Bytes bytes{generateClip(".ts")};
    return bytes;
}

struct Clip
{
    engine::MediaInfo info{};
    std::vector<engine::MediaPacket> packets{};
    uint64_t epoch{};
};

inline void loadClip(Clip& clip)
{
    const Bytes& bytes{flv()};
    ASSERT_FALSE(bytes.empty());
    protocol::FlvStreamParser parser{{{}, [&clip](engine::MediaPacket packet) {
        clip.packets.push_back(std::move(packet));
    }}};
    ASSERT_TRUE(parser.feed(bytes.data(), bytes.size()).ok());
    clip.info = parser.mediaInfo();
    clip.epoch = parser.configEpoch();
    ASSERT_TRUE(clip.info.hasVideo());
    ASSERT_TRUE(clip.info.hasAudio());
    ASSERT_FALSE(clip.packets.empty());
    ASSERT_EQ(clip.info.video.width, kWidth);
    ASSERT_EQ(clip.info.video.height, kHeight);
}
} // namespace mymedia::tests::stage_c

#endif // MYMEDIA_TESTS_STAGE_C_MEDIA_H
