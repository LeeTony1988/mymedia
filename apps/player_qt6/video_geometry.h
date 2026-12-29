#ifndef MYMEDIA_PLAYER_QT6_VIDEO_GEOMETRY_H
#define MYMEDIA_PLAYER_QT6_VIDEO_GEOMETRY_H

#include <mymedia/engine/video_frame.h>
#include <QMatrix4x4>
#include <QRectF>
#include <QSize>
#include <array>
#include <cstddef>

namespace VideoGeometry
{
using Vector4 = std::array<float, 4>;
inline constexpr std::size_t kStd140Alignment{16U};
struct alignas(kStd140Alignment) VideoUniforms
{
    Vector4 colorRow0{};
    Vector4 colorRow1{};
    Vector4 colorRow2{};
    Vector4 rect{};
    Vector4 uvBounds{1.0F, 1.0F, 1.0F, 1.0F};
    // Array slice, last visible chroma texel center (x, y), reserved.
    Vector4 sliceParams{0.0F, 1.0F, 1.0F, 0.0F};
};
inline constexpr std::size_t kUniformByteSize{6U * kStd140Alignment};
static_assert(alignof(VideoUniforms) == kStd140Alignment);
static_assert(offsetof(VideoUniforms, uvBounds) == 4U * kStd140Alignment);
static_assert(offsetof(VideoUniforms, sliceParams) == 5U * kStd140Alignment);
static_assert(sizeof(VideoUniforms) == kUniformByteSize);

QSize chromaSize(const QSize& size);
void buildTextureBounds(const QSize& visible, const QSize& coded, float slice, VideoUniforms& uniforms);
void buildColorRows(int width, int height, VideoUniforms& uniforms,
    mymedia::engine::ColorSpace space = mymedia::engine::ColorSpace::Unspecified,
    mymedia::engine::ColorRange range = mymedia::engine::ColorRange::Unspecified,
    mymedia::engine::NativePixelFormat format = mymedia::engine::NativePixelFormat::Nv12);
Vector4 letterboxNdc(int viewportWidth, int viewportHeight, int videoWidth, int videoHeight);
QMatrix4x4 yuvMatrix(bool bt709);
QRectF letterbox(const QSize& viewport, const QSize& video);
} // namespace VideoGeometry
#endif
