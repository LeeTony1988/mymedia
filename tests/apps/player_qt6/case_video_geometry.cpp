#include <gtest/gtest.h>
#include <QSize>
#include <utility>
#include "video_geometry.h"

namespace
{
float apply(const VideoGeometry::Vector4& row, float y, float u, float v)
{
    return row[0] * y + row[1] * u + row[2] * v + row[3];
}

TEST(VideoGeometryTest, ComputesLimitedRangeBt709AndBt601Rows)
{
    EXPECT_EQ(sizeof(VideoGeometry::VideoUniforms), 64u);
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
