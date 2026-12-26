#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include "sdl_video_renderer.h"

namespace
{
using namespace mymedia;

constexpr int kTitleTestWidth{96};
constexpr int kTitleTestHeight{64};
constexpr int kReopenWidth{128};
constexpr int kReopenHeight{80};
constexpr int kRgb24BytesPerPixel{3};
constexpr int kYuvChromaWidth{48};
constexpr int kYuvChromaHeight{32};
constexpr int kNv12ChromaPitch{96};
constexpr int kOversizedFrameDimension{1000000};
constexpr uint64_t kZeroRenderedFrames{0};
constexpr uint64_t kExpectedSingleRenderedFrame{1};
constexpr uint64_t kExpectedReopenedRenderedFrames{2};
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
TEST_F(SdlVideoRendererTest, RejectsInvalidDimensionsAndReopensCleanly)
{
    SdlVideoRenderer renderer{};
    EXPECT_EQ(renderer.open(0, kTitleTestHeight).code, base::ErrorCode::InvalidArgument);
    EXPECT_EQ(renderer.open(kTitleTestWidth, -1).code, base::ErrorCode::InvalidArgument);

    ASSERT_TRUE(renderer.open(kTitleTestWidth, kTitleTestHeight).ok()) << SDL_GetError();
    std::array<uint8_t, kTitleTestWidth * kTitleTestHeight * kRgb24BytesPerPixel> firstPixels{};
    engine::VideoFrame firstFrame{};
    firstFrame.format = engine::PixelFormat::Rgb24;
    firstFrame.width = kTitleTestWidth;
    firstFrame.height = kTitleTestHeight;
    firstFrame.data[0] = firstPixels.data();
    firstFrame.linesize[0] = kTitleTestWidth * kRgb24BytesPerPixel;
    renderer.onVideoFrame(firstFrame);
    ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();

    ASSERT_TRUE(renderer.open(kReopenWidth, kReopenHeight).ok()) << SDL_GetError();
    std::array<uint8_t, kReopenWidth * kReopenHeight * kRgb24BytesPerPixel> secondPixels{};
    engine::VideoFrame secondFrame{};
    secondFrame.format = engine::PixelFormat::Rgb24;
    secondFrame.width = kReopenWidth;
    secondFrame.height = kReopenHeight;
    secondFrame.data[0] = secondPixels.data();
    secondFrame.linesize[0] = kReopenWidth * kRgb24BytesPerPixel;
    renderer.onVideoFrame(secondFrame);
    ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();
    EXPECT_EQ(renderer.renderedFrames(), kExpectedReopenedRenderedFrames);
}

TEST_F(SdlVideoRendererTest, RejectsInvalidDirectYuvAndNv12Planes)
{
    SdlVideoRenderer renderer{};
    ASSERT_TRUE(renderer.open(kTitleTestWidth, kTitleTestHeight).ok()) << SDL_GetError();
    const uint8_t planeByte{0};

    engine::VideoFrame missingYuvPlane{};
    missingYuvPlane.format = engine::PixelFormat::Yuv420p;
    missingYuvPlane.width = kTitleTestWidth;
    missingYuvPlane.height = kTitleTestHeight;
    missingYuvPlane.data[0] = &planeByte;
    missingYuvPlane.data[1] = &planeByte;
    missingYuvPlane.linesize[0] = kTitleTestWidth;
    missingYuvPlane.linesize[1] = kYuvChromaWidth;
    missingYuvPlane.linesize[2] = kYuvChromaWidth;
    renderer.onVideoFrame(missingYuvPlane);
    EXPECT_EQ(renderer.renderLatest().code, base::ErrorCode::InvalidArgument);

    engine::VideoFrame shortYuvChromaPitch{missingYuvPlane};
    shortYuvChromaPitch.data[2] = &planeByte;
    shortYuvChromaPitch.linesize[1] = kYuvChromaWidth - 1;
    renderer.onVideoFrame(shortYuvChromaPitch);
    EXPECT_EQ(renderer.renderLatest().code, base::ErrorCode::InvalidArgument);

    engine::VideoFrame missingNv12Plane{};
    missingNv12Plane.format = engine::PixelFormat::Nv12;
    missingNv12Plane.width = kTitleTestWidth;
    missingNv12Plane.height = kTitleTestHeight;
    missingNv12Plane.data[0] = &planeByte;
    missingNv12Plane.linesize[0] = kTitleTestWidth;
    missingNv12Plane.linesize[1] = kNv12ChromaPitch;
    renderer.onVideoFrame(missingNv12Plane);
    EXPECT_EQ(renderer.renderLatest().code, base::ErrorCode::InvalidArgument);

    engine::VideoFrame shortNv12ChromaPitch{missingNv12Plane};
    shortNv12ChromaPitch.data[1] = &planeByte;
    shortNv12ChromaPitch.linesize[1] = kNv12ChromaPitch - 1;
    renderer.onVideoFrame(shortNv12ChromaPitch);
    EXPECT_EQ(renderer.renderLatest().code, base::ErrorCode::InvalidArgument);
}

TEST_F(SdlVideoRendererTest, FailedTextureRecreationPreservesPreviousValidTexture)
{
    SdlVideoRenderer renderer{};
    ASSERT_TRUE(renderer.open(kTitleTestWidth, kTitleTestHeight).ok()) << SDL_GetError();
    std::array<uint8_t, kTitleTestWidth * kTitleTestHeight> yPlane{};
    std::array<uint8_t, kYuvChromaWidth * kYuvChromaHeight> uPlane{};
    std::array<uint8_t, kYuvChromaWidth * kYuvChromaHeight> vPlane{};
    engine::VideoFrame validFrame{};
    validFrame.format = engine::PixelFormat::Yuv420p;
    validFrame.width = kTitleTestWidth;
    validFrame.height = kTitleTestHeight;
    validFrame.data[0] = yPlane.data();
    validFrame.data[1] = uPlane.data();
    validFrame.data[2] = vPlane.data();
    validFrame.linesize[0] = kTitleTestWidth;
    validFrame.linesize[1] = kYuvChromaWidth;
    validFrame.linesize[2] = kYuvChromaWidth;
    renderer.onVideoFrame(validFrame);
    ASSERT_TRUE(renderer.renderLatest().ok()) << SDL_GetError();
    ASSERT_EQ(renderer.renderedFrames(), kExpectedSingleRenderedFrame);

    const uint8_t dummyPlane{0};
    engine::VideoFrame oversizedFrame{};
    oversizedFrame.format = engine::PixelFormat::Yuv420p;
    oversizedFrame.width = kOversizedFrameDimension;
    oversizedFrame.height = kOversizedFrameDimension;
    oversizedFrame.data[0] = &dummyPlane;
    oversizedFrame.data[1] = &dummyPlane;
    oversizedFrame.data[2] = &dummyPlane;
    oversizedFrame.linesize[0] = kOversizedFrameDimension;
    oversizedFrame.linesize[1] = (kOversizedFrameDimension + 1) / 2;
    oversizedFrame.linesize[2] = (kOversizedFrameDimension + 1) / 2;
    renderer.onVideoFrame(oversizedFrame);
    EXPECT_EQ(renderer.renderLatest().code, base::ErrorCode::OpenFailed);
    EXPECT_TRUE(renderer.renderLatest(true).ok()) << SDL_GetError();
}
} // namespace
