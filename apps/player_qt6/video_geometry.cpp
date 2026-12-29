#include "video_geometry.h"
#include <algorithm>

namespace VideoGeometry
{
namespace
{
using mymedia::engine::ColorRange;
using mymedia::engine::ColorSpace;
constexpr double kFullScale{255.0};
constexpr double kLumaBlack{16.0};
constexpr double kChromaCenter{128.0};
constexpr double kLumaRange{219.0};
constexpr double kChromaRange{224.0};
constexpr double kLumaGain{kFullScale / kLumaRange};
constexpr double kChromaGain{2.0 * kFullScale / kChromaRange};
constexpr double kBt709Red{0.2126};
constexpr double kBt709Blue{0.0722};
constexpr double kBt601Red{0.299};
constexpr double kBt601Blue{0.114};
constexpr double kBt2020Red{0.2627};
constexpr double kBt2020Blue{0.0593};
constexpr double kFullChromaGain{2.0};
constexpr double kHalf{0.5};
constexpr Vector4 kFullRect{1.0F, 1.0F, 0.0F, 0.0F};

constexpr Vector4 row(double u, double v, bool full)
{
    const double gain{full ? 1.0 : kLumaGain};
    const double black{full ? 0.0 : kLumaBlack};
    const double offset{-(gain * black + (u + v) * kChromaCenter) / kFullScale};
    return {static_cast<float>(gain), static_cast<float>(u), static_cast<float>(v), static_cast<float>(offset)};
}
} // namespace

void buildColorRows(int width, int height, VideoUniforms& uniforms, ColorSpace space, ColorRange range)
{
    const ColorSpace matrix{resolveColorSpace(space, width, height)};
    const bool full{range == ColorRange::Full};
    const double kr{matrix == ColorSpace::Bt2020 ? kBt2020Red : matrix == ColorSpace::Bt709 ? kBt709Red : kBt601Red};
    const double kb{matrix == ColorSpace::Bt2020 ? kBt2020Blue : matrix == ColorSpace::Bt709 ? kBt709Blue : kBt601Blue};
    const double kg{1.0 - kr - kb};
    const double gain{full ? kFullChromaGain : kChromaGain};
    const double redV{gain * (1.0 - kr)};
    const double blueU{gain * (1.0 - kb)};
    uniforms.colorRow0 = row(0.0, redV, full);
    uniforms.colorRow1 = row(-kb * blueU / kg, -kr * redV / kg, full);
    uniforms.colorRow2 = row(blueU, 0.0, full);
}

QMatrix4x4 yuvMatrix(bool bt709)
{
    VideoUniforms uniforms{};
    buildColorRows(0, 0, uniforms, bt709 ? ColorSpace::Bt709 : ColorSpace::Bt601);
    QMatrix4x4 matrix{};
    const auto setRow{[&matrix](int index, const Vector4& values) {
        matrix.setRow(index, QVector4D{values[0], values[1], values[2], values[3]});
    }};
    setRow(0, uniforms.colorRow0);
    setRow(1, uniforms.colorRow1);
    setRow(2, uniforms.colorRow2);
    return matrix;
}

Vector4 letterboxNdc(int viewportWidth, int viewportHeight, int videoWidth, int videoHeight)
{
    if (viewportWidth <= 0 || viewportHeight <= 0 || videoWidth <= 0 || videoHeight <= 0)
        return kFullRect;
    const double aspectRatio{double(videoWidth) * viewportHeight / (double(videoHeight) * viewportWidth)};
    return {static_cast<float>(std::min(1.0, aspectRatio)), static_cast<float>(std::min(1.0, 1.0 / aspectRatio)), 0.0F, 0.0F};
}

QRectF letterbox(const QSize& viewport, const QSize& video)
{
    if (viewport.isEmpty() || video.isEmpty())
        return {};
    const double scale{std::min(double(viewport.width()) / video.width(), double(viewport.height()) / video.height())};
    const double width{video.width() * scale};
    const double height{video.height() * scale};
    return {(viewport.width() - width) * kHalf, (viewport.height() - height) * kHalf, width, height};
}
} // namespace VideoGeometry
