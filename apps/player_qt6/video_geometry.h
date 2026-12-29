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
struct VideoUniforms
{
    Vector4 colorRow0{};
    Vector4 colorRow1{};
    Vector4 colorRow2{};
    Vector4 rect{};
};
inline constexpr std::size_t kUniformByteSize{4U * sizeof(Vector4)};
static_assert(sizeof(VideoUniforms) == kUniformByteSize);

void buildColorRows(int width, int height, VideoUniforms& uniforms,
    mymedia::engine::ColorSpace space = mymedia::engine::ColorSpace::Unspecified,
    mymedia::engine::ColorRange range = mymedia::engine::ColorRange::Unspecified);
Vector4 letterboxNdc(int viewportWidth, int viewportHeight, int videoWidth, int videoHeight);
QMatrix4x4 yuvMatrix(bool bt709);
QRectF letterbox(const QSize& viewport, const QSize& video);
} // namespace VideoGeometry
#endif
