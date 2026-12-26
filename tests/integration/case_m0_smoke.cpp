#include <SDL2/SDL.h>
#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

TEST(M0SmokeTest, FfmpegLibrariesLinkedAndUsable)
{
    EXPECT_GT(avutil_version(), 0u);
    EXPECT_GT(avcodec_version(), 0u);
    EXPECT_GT(avformat_version(), 0u);
    EXPECT_GT(swscale_version(), 0u);
    EXPECT_GT(swresample_version(), 0u);
    EXPECT_NE(av_version_info(), nullptr);
}

TEST(M0SmokeTest, Sdl2VersionMatchesCompiledHeaders)
{
    SDL_version compiled{};
    SDL_version linked{};
    SDL_VERSION(&compiled);
    SDL_GetVersion(&linked);

    EXPECT_EQ(linked.major, compiled.major);
    EXPECT_EQ(linked.minor, compiled.minor);
    EXPECT_GE(linked.patch, compiled.patch);
}

TEST(M0SmokeTest, SpdlogCanFormatAndLog)
{
    spdlog::info("M0 GoogleTest smoke check: FFmpeg={} SDL={}.{}",
        av_version_info(),
        SDL_MAJOR_VERSION,
        SDL_MINOR_VERSION);
    SUCCEED();
}
