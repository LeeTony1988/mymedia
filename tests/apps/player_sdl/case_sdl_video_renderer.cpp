#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include "sdl_video_renderer.h"

namespace
{
using namespace mymedia;

constexpr int kTitleTestWidth{96};
constexpr int kTitleTestHeight{64};
constexpr int kRgb24BytesPerPixel{3};
constexpr uint64_t kZeroRenderedFrames{0};
constexpr uint64_t kExpectedSingleRenderedFrame{1};
constexpr const char* kTitleBeforeOpen{"MyMedia [Idle] 00:00 / 00:00"};
constexpr const char* kTitleAfterOpen{"MyMedia [Paused] 00:05 / 01:30"};

class SdlVideoRendererTest : public testing::Test
{
protected:
    void SetUp() override
    {
        SDL_SetMainReady();
        SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
        ASSERT_EQ(SDL_Init(SDL_INIT_VIDEO), 0) << SDL_GetError();
    }

    void TearDown() override
    {
        SDL_Quit();
    }
};

TEST_F(SdlVideoRendererTest, ReplacesUnreadFrameAndRendersNativeAndConvertedTextures)
{
    SdlVideoRenderer renderer{};
    ASSERT_TRUE(renderer.open(96, 64).ok());
    std::array<uint8_t, 96 * 64 * 3> pixels{};
    engine::VideoFrame rgb{};
    rgb.format = engine::PixelFormat::Rgb24;
    rgb.width = 96;
    rgb.height = 64;
    rgb.data[0] = pixels.data();
    rgb.linesize[0] = 96 * 3;
    renderer.onVideoFrame(rgb);
    engine::VideoConverter converter{};
    engine::VideoFrame nv12{};
    ASSERT_TRUE(converter.convert(rgb, engine::PixelFormat::Nv12, nv12).ok());
    std::weak_ptr<void> replaced{nv12.owner};
    renderer.onVideoFrame(std::move(nv12));
    EXPECT_FALSE(replaced.expired());
    renderer.onVideoFrame(rgb);
    EXPECT_TRUE(replaced.expired());
    ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();
    ASSERT_TRUE(renderer.renderLatest().ok());
    ASSERT_TRUE(renderer.renderLatest(true).ok());
    EXPECT_EQ(renderer.renderedFrames(), 1u);
    for (engine::PixelFormat format : {engine::PixelFormat::Nv12, engine::PixelFormat::Yuv420p})
    {
        engine::VideoFrame frame{};
        ASSERT_TRUE(converter.convert(rgb, format, frame).ok());
        renderer.onVideoFrame(std::move(frame));
        ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();
    }
    EXPECT_EQ(renderer.renderedFrames(), 3u);
}

TEST_F(SdlVideoRendererTest, SetWindowTitleIsSafeBeforeAndAfterOpen)
{
    SdlVideoRenderer renderer{};
    // 验证在 open() 之前调用 setWindowTitle() 不会崩溃。
    renderer.setWindowTitle(kTitleBeforeOpen);
    EXPECT_EQ(renderer.renderedFrames(), kZeroRenderedFrames);

    ASSERT_TRUE(renderer.open(kTitleTestWidth, kTitleTestHeight).ok()) << SDL_GetError();
    renderer.setWindowTitle(kTitleAfterOpen);

    std::array<uint8_t, kTitleTestWidth * kTitleTestHeight * kRgb24BytesPerPixel> pixels{};
    engine::VideoFrame rgb{};
    rgb.format = engine::PixelFormat::Rgb24;
    rgb.width = kTitleTestWidth;
    rgb.height = kTitleTestHeight;
    rgb.data[0] = pixels.data();
    rgb.linesize[0] = kTitleTestWidth * kRgb24BytesPerPixel;
    renderer.onVideoFrame(rgb);

    ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();
    EXPECT_EQ(renderer.renderedFrames(), kExpectedSingleRenderedFrame);
}
} // namespace
