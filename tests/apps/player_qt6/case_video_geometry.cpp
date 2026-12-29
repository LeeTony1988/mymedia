#include <gtest/gtest.h>
#include <mymedia/engine/video_converter.h>
#include <QSize>
#include <utility>
#include "video_geometry.h"

namespace
{
float apply(const VideoGeometry::Vector4& row, float y, float u, float v)
{
    return row[0] * y + row[1] * u + row[2] * v + row[3];
}

TEST(VideoGeometryTest, CropsEachPlaneAtItsLastVisibleTexelCenter)
{
    constexpr float kSlice{7.0F};
    constexpr float kHalfTexel{0.5F};
    const QSize coded{1376, 1088};
    const QSize codedChroma{688, 544};
    const QSize visibleChroma{683, 540};
    for (const QSize visible : {QSize{1366, 1080}, QSize{1365, 1079}})
    {
        VideoGeometry::VideoUniforms uniforms{};
        VideoGeometry::buildTextureBounds(visible, coded, kSlice, uniforms);
        const auto& [scaleX, scaleY, lumaX, lumaY]{uniforms.uvBounds};
        const auto& [slice, chromaX, chromaY, reserved]{uniforms.sliceParams};
        EXPECT_FLOAT_EQ(scaleX * coded.width(), visible.width());
        EXPECT_FLOAT_EQ(scaleY * coded.height(), visible.height());
        EXPECT_FLOAT_EQ(lumaX * coded.width(), visible.width() - kHalfTexel);
        EXPECT_FLOAT_EQ(lumaY * coded.height(), visible.height() - kHalfTexel);
        EXPECT_FLOAT_EQ(chromaX * codedChroma.width(), visibleChroma.width() - kHalfTexel);
        EXPECT_FLOAT_EQ(chromaY * codedChroma.height(), visibleChroma.height() - kHalfTexel);
        EXPECT_FLOAT_EQ(slice, kSlice);
        EXPECT_FLOAT_EQ(reserved, 0.0F);
    }
}

TEST(VideoGeometryTest, ComputesLimitedRangeBt709AndBt601Rows)
{
    constexpr std::size_t kStd140Bytes{96U};
    EXPECT_EQ(sizeof(VideoGeometry::VideoUniforms), kStd140Bytes);
    const VideoGeometry::VideoUniforms defaults{};
    EXPECT_EQ(defaults.uvBounds, VideoGeometry::Vector4({1.0F, 1.0F, 1.0F, 1.0F}));
    EXPECT_EQ(defaults.sliceParams, VideoGeometry::Vector4({0.0F, 1.0F, 1.0F, 0.0F}));
    for (const auto [width, height] : {std::pair{1920, 1080}, std::pair{640, 480}})
    {
        VideoGeometry::VideoUniforms uniforms{};
        VideoGeometry::buildColorRows(width, height, uniforms);
        const float blackY{16.0F / 255.0F};
        const float whiteY{235.0F / 255.0F};
        const float chroma{128.0F / 255.0F};
        EXPECT_NEAR(apply(uniforms.colorRow0, blackY, chroma, chroma), 0.0F, 0.01F);
        EXPECT_NEAR(apply(uniforms.colorRow1, blackY, chroma, chroma), 0.0F, 0.01F);
        EXPECT_NEAR(apply(uniforms.colorRow2, blackY, chroma, chroma), 0.0F, 0.01F);
        EXPECT_NEAR(apply(uniforms.colorRow0, whiteY, chroma, chroma), 1.0F, 0.01F);
        EXPECT_NEAR(apply(uniforms.colorRow1, whiteY, chroma, chroma), 1.0F, 0.01F);
        EXPECT_NEAR(apply(uniforms.colorRow2, whiteY, chroma, chroma), 1.0F, 0.01F);
        const float grayY{126.0F / 255.0F};
        const float grayR{apply(uniforms.colorRow0, grayY, chroma, chroma)};
        const float grayG{apply(uniforms.colorRow1, grayY, chroma, chroma)};
        const float grayB{apply(uniforms.colorRow2, grayY, chroma, chroma)};
        EXPECT_NEAR(grayR, grayG, 0.01F);
        EXPECT_NEAR(grayG, grayB, 0.01F);
        EXPECT_NEAR(grayR, 0.5F, 0.02F);
        EXPECT_GT(uniforms.colorRow2[1], 1.9F);
        EXPECT_GT(apply(uniforms.colorRow2, grayY, 235.0F / 255.0F, chroma), apply(uniforms.colorRow0, grayY, 235.0F / 255.0F, chroma));
        EXPECT_GT(apply(uniforms.colorRow2, grayY, 235.0F / 255.0F, chroma), apply(uniforms.colorRow1, grayY, 235.0F / 255.0F, chroma));
        EXPECT_GT(uniforms.colorRow0[2], 1.5F);
        EXPECT_GT(apply(uniforms.colorRow0, grayY, chroma, 235.0F / 255.0F), apply(uniforms.colorRow1, grayY, chroma, 235.0F / 255.0F));
        EXPECT_GT(apply(uniforms.colorRow0, grayY, chroma, 235.0F / 255.0F), apply(uniforms.colorRow2, grayY, chroma, 235.0F / 255.0F));
    }
}

TEST(VideoGeometryTest, ExplicitMatrixOverridesDimensionsAndFullRangePreservesEndpoints)
{
    using mymedia::engine::ColorRange;
    using mymedia::engine::ColorSpace;
    constexpr float kTolerance{0.00001F};
    constexpr float kNeutral{128.0F / 255.0F};
    constexpr float kTenBitNeutral{512.0F / 1023.0F};
    constexpr float kTenBitBlack{64.0F / 1023.0F};
    constexpr float kTenBitWhite{940.0F / 1023.0F};
    constexpr float kRed601{1.402F};
    constexpr float kRed709{1.5748F};
    constexpr float kRed2020{1.4746F};
    constexpr float kLimitedChromaScale{255.0F / 224.0F};
    constexpr int kHdWidth{1920};
    constexpr int kSdWidth{640};
    constexpr int kHeight{480};
    for (const auto& [space, red] : {std::pair{ColorSpace::Bt601, kRed601},
             std::pair{ColorSpace::Bt709, kRed709}, std::pair{ColorSpace::Bt2020, kRed2020}})
    {
        const int width{space == ColorSpace::Bt601 ? kHdWidth : kSdWidth};
        VideoGeometry::VideoUniforms rows{};
        VideoGeometry::buildColorRows(width, kHeight, rows, space, ColorRange::Full);
        for (const VideoGeometry::Vector4& row : {rows.colorRow0, rows.colorRow1, rows.colorRow2})
        {
            EXPECT_NEAR(apply(row, 0.0F, kNeutral, kNeutral), 0.0F, kTolerance);
            EXPECT_NEAR(apply(row, 1.0F, kNeutral, kNeutral), 1.0F, kTolerance);
        }
        EXPECT_NEAR(rows.colorRow0[2], red, kTolerance);
        VideoGeometry::buildColorRows(width, kHeight, rows, space, ColorRange::Limited);
        EXPECT_NEAR(rows.colorRow0[2], red * kLimitedChromaScale, kTolerance);
        for (const ColorRange range : {ColorRange::Limited, ColorRange::Full})
        {
            VideoGeometry::buildColorRows(width, kHeight, rows, space, range, mymedia::engine::NativePixelFormat::P010);
            const float black{range == ColorRange::Full ? 0.0F : kTenBitBlack};
            const float white{range == ColorRange::Full ? 1.0F : kTenBitWhite};
            for (const VideoGeometry::Vector4& row : {rows.colorRow0, rows.colorRow1, rows.colorRow2})
            {
                EXPECT_NEAR(apply(row, black, kTenBitNeutral, kTenBitNeutral), 0.0F, kTolerance);
                EXPECT_NEAR(apply(row, white, kTenBitNeutral, kTenBitNeutral), 1.0F, kTolerance);
            }
        }
    }
}

TEST(VideoGeometryTest, ConverterReconfiguresMatrixAndRangeWithoutResizing)
{
    using namespace mymedia::engine;
    constexpr int kWidth{32};
    constexpr int kHeight{16};
    constexpr int kRgbBytes{3};
    constexpr int kStride{kWidth * kRgbBytes};
    constexpr uint8_t kRed{255};
    constexpr int kBt601LimitedRedY{81};
    constexpr int kBt709FullRedY{54};
    constexpr int kTolerance{1};
    std::array<uint8_t, kStride * kHeight> pixels{};
    for (std::size_t index{}; index < pixels.size(); index += kRgbBytes)
        pixels[index] = kRed;
    VideoFrame input{};
    input.width = kWidth;
    input.height = kHeight;
    input.format = PixelFormat::Rgb24;
    input.linesize.front() = kStride;
    input.data.front() = pixels.data();
    VideoConverter converter{};
    VideoFrame output{};
    input.colorSpace = ColorSpace::Bt601;
    input.colorRange = ColorRange::Limited;
    ASSERT_TRUE(converter.convert(input, PixelFormat::Yuv420p, output).ok());
    EXPECT_EQ(output.colorSpace, input.colorSpace);
    EXPECT_EQ(output.colorRange, input.colorRange);
    EXPECT_NEAR(output.data.front()[0], kBt601LimitedRedY, kTolerance);
    input.colorSpace = ColorSpace::Bt709;
    input.colorRange = ColorRange::Full;
    ASSERT_TRUE(converter.convert(input, PixelFormat::Yuv420p, output).ok());
    EXPECT_EQ(output.colorSpace, input.colorSpace);
    EXPECT_EQ(output.colorRange, input.colorRange);
    EXPECT_NEAR(output.data.front()[0], kBt709FullRedY, kTolerance);
}

TEST(VideoGeometryTest, ComputesLetterboxNdcAndPixelRect)
{
    const VideoGeometry::Vector4 wideInFourThree{VideoGeometry::letterboxNdc(800, 600, 1600, 900)};
    EXPECT_NEAR(wideInFourThree[0], 1.0F, 0.001F);
    EXPECT_NEAR(wideInFourThree[1], 0.75F, 0.001F);
    const VideoGeometry::Vector4 tallInWide{VideoGeometry::letterboxNdc(1600, 900, 900, 1600)};
    EXPECT_NEAR(tallInWide[1], 1.0F, 0.001F);
    EXPECT_LT(tallInWide[0], 1.0F);
    const VideoGeometry::Vector4 equal{VideoGeometry::letterboxNdc(800, 600, 4, 3)};
    EXPECT_FLOAT_EQ(equal[0], 1.0F);
    EXPECT_FLOAT_EQ(equal[1], 1.0F);
    EXPECT_FLOAT_EQ(equal[2], 0.0F);
    EXPECT_FLOAT_EQ(equal[3], 0.0F);
    EXPECT_EQ(VideoGeometry::letterboxNdc(0, 600, 4, 3), VideoGeometry::Vector4({1.0F, 1.0F, 0.0F, 0.0F}));
    EXPECT_TRUE(VideoGeometry::letterbox(QSize{0, 600}, QSize{4, 3}).isEmpty());
    const QRectF pixels{VideoGeometry::letterbox(QSize{800, 600}, QSize{1600, 900})};
    EXPECT_NEAR(pixels.x(), 0.0, 0.001);
    EXPECT_NEAR(pixels.y(), 75.0, 0.001);
    EXPECT_NEAR(pixels.width(), 800.0, 0.001);
    EXPECT_NEAR(pixels.height(), 450.0, 0.001);
}
} // namespace
