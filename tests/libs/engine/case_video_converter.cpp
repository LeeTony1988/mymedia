#include <gtest/gtest.h>
#include <mymedia/engine/audio_frame.h>
#include <mymedia/engine/video_converter.h>
#include <mymedia/engine/video_frame.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{
using mymedia::base::ErrorCode;
using mymedia::base::Status;
using mymedia::engine::AudioFrame;
using mymedia::engine::AudioSpec;
using mymedia::engine::PixelFormat;
using mymedia::engine::SampleFormat;
using mymedia::engine::VideoConverter;
using mymedia::engine::VideoFrame;

constexpr int kEpochFrameWidth{64};
constexpr int kEpochFrameHeight{48};
constexpr mymedia::engine::StreamEpoch kSourceEpoch{mymedia::engine::kInitialEpoch + 7};
constexpr double kSourcePtsSec{1.25};
constexpr double kSourceDurationSec{0.04};
constexpr int kColorWidth{34};
constexpr int kColorHeight{24};
constexpr int kSourcePaddingRows{1};
constexpr int kRgbBytesPerPixel{3};
constexpr int kBgraBytesPerPixel{4};
constexpr int kBgraAlphaIndex{3};
constexpr uint8_t kRed{220};
constexpr uint8_t kGreen{90};
constexpr uint8_t kBlue{30};
constexpr uint8_t kOpaqueAlpha{255};
constexpr int kYuvTolerance{12};
constexpr std::array<uint8_t, kRgbBytesPerPixel> kSolidRgb{kRed, kGreen, kBlue};
constexpr std::array<uint8_t, kBgraBytesPerPixel> kSolidBgra{kBlue, kGreen, kRed, kOpaqueAlpha};

class FrameHolder
{
public:
    FrameHolder(PixelFormat format, int width, int height)
        : m_format{format}, m_width{width}, m_height{height}
    {
        populate();
    }

    VideoFrame& frame()
    {
        return m_frame;
    }

    const VideoFrame& frame() const
    {
        return m_frame;
    }

private:
    void populate()
    {
        std::size_t totalBytes{0};
        switch (m_format)
        {
        case PixelFormat::Rgb24:
            m_frame.linesize[0] = m_width * kRgbBytesPerPixel;
            totalBytes = static_cast<std::size_t>(m_frame.linesize[0]) * static_cast<std::size_t>(m_height);
            break;
        case PixelFormat::Bgra32:
            m_frame.linesize[0] = m_width * kBgraBytesPerPixel;
            totalBytes = static_cast<std::size_t>(m_frame.linesize[0]) * static_cast<std::size_t>(m_height);
            break;
        case PixelFormat::Yuv420p:
            m_frame.linesize[0] = m_width;
            m_frame.linesize[1] = m_width / 2;
            m_frame.linesize[2] = m_width / 2;
            totalBytes = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) + static_cast<std::size_t>(m_width / 2) * static_cast<std::size_t>(m_height / 2) * 2u;
            break;
        case PixelFormat::Nv12:
            m_frame.linesize[0] = m_width;
            m_frame.linesize[1] = m_width;
            totalBytes = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) + static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height / 2);
            break;
        default:
            return;
        }

        m_storage.assign(totalBytes, 0);
        for (std::size_t i{0}; i < m_storage.size(); ++i)
            m_storage[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xffu);

        m_frame.width = m_width;
        m_frame.height = m_height;
        m_frame.format = m_format;
        m_frame.nativeFormat = -1;
        m_frame.data[0] = m_storage.data();
        if (m_format == PixelFormat::Yuv420p)
        {
            const std::size_t yBytes{static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height)};
            const std::size_t uvBytes{static_cast<std::size_t>(m_width / 2) * static_cast<std::size_t>(m_height / 2)};
            m_frame.data[1] = m_storage.data() + yBytes;
            m_frame.data[2] = m_storage.data() + yBytes + uvBytes;
        }
        else if (m_format == PixelFormat::Nv12)
        {
            const std::size_t yBytes{static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height)};
            m_frame.data[1] = m_storage.data() + yBytes;
        }
    }

    PixelFormat m_format{PixelFormat::Unknown};
    int m_width{0};
    int m_height{0};
    std::vector<uint8_t> m_storage{};
    VideoFrame m_frame{};
};

TEST(VideoConverterTest, VideoFrameValidatesRequiredFields)
{
    VideoFrame frame{};
    EXPECT_FALSE(frame.valid());

    uint8_t pixel{0};
    frame.width = 16;
    frame.height = 16;
    frame.format = PixelFormat::Rgb24;
    EXPECT_FALSE(frame.valid());
    frame.data[0] = &pixel;
    EXPECT_TRUE(frame.valid());

    frame.width = 0;
    EXPECT_FALSE(frame.valid());
    frame.width = -1;
    EXPECT_FALSE(frame.valid());
    frame.width = 16;
    frame.height = 0;
    EXPECT_FALSE(frame.valid());
    frame.height = -1;
    EXPECT_FALSE(frame.valid());
    frame.height = 16;
    frame.format = PixelFormat::Unknown;
    EXPECT_FALSE(frame.valid());
    frame.format = PixelFormat::Rgb24;
    EXPECT_TRUE(frame.valid());
    frame.data[0] = nullptr;
    EXPECT_FALSE(frame.valid());
    frame.data[0] = &pixel;
    EXPECT_TRUE(frame.valid());
}

TEST(VideoConverterTest, AudioFrameValidatesPcmLayout)
{
    AudioFrame frame{};
    EXPECT_FALSE(frame.valid());

    frame.spec = AudioSpec{48000, 2, SampleFormat::S16};
    frame.sampleCount = 100;
    frame.pcmData.assign(static_cast<std::size_t>(frame.sampleCount) * 2u * 2u, 0);
    EXPECT_TRUE(frame.valid());

    frame.sampleCount = 0;
    EXPECT_FALSE(frame.valid());
    frame.sampleCount = -1;
    EXPECT_FALSE(frame.valid());
    frame.sampleCount = 100;

    frame.spec.channels = 0;
    EXPECT_FALSE(frame.valid());
    frame.spec.channels = -1;
    EXPECT_FALSE(frame.valid());
    frame.spec.channels = 2;

    frame.spec.sampleRate = 0;
    EXPECT_FALSE(frame.valid());
    frame.spec.sampleRate = -1;
    EXPECT_FALSE(frame.valid());
    frame.spec.sampleRate = 48000;
    frame.spec.format = SampleFormat::Unknown;
    EXPECT_FALSE(frame.valid());
    frame.spec.format = SampleFormat::S16;
    EXPECT_TRUE(frame.valid());

    frame.pcmData.resize(401);
    EXPECT_FALSE(frame.valid());
    frame.pcmData.resize(400);
    EXPECT_TRUE(frame.valid());
    frame.pcmData.resize(399);
    EXPECT_FALSE(frame.valid());
    frame.pcmData.resize(400);
    EXPECT_TRUE(frame.valid());
}

TEST(VideoConverterTest, ConvertsAcrossFormatChainPreservingMetadata)
{
    FrameHolder holder{PixelFormat::Rgb24, 64, 48};
    holder.frame().ptsSec = 1.25;
    holder.frame().durationSec = 0.04;
    VideoFrame current{holder.frame()};
    VideoConverter converter{};
    const std::vector<PixelFormat> chain{PixelFormat::Yuv420p, PixelFormat::Nv12, PixelFormat::Bgra32, PixelFormat::Rgb24};
    for (PixelFormat format : chain)
    {
        VideoFrame converted{};
        const Status status{converter.convert(current, format, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        ASSERT_TRUE(converted.valid());
        EXPECT_EQ(converted.width, 64);
        EXPECT_EQ(converted.height, 48);
        EXPECT_EQ(converted.format, format);
        EXPECT_DOUBLE_EQ(converted.ptsSec, 1.25);
        EXPECT_DOUBLE_EQ(converted.durationSec, 0.04);
        current = std::move(converted);
    }
    EXPECT_EQ(current.format, PixelFormat::Rgb24);
}

TEST(VideoConverterTest, PreservesSolidColorPixelsAcrossRgbYuvAndBgraConversions)
{
    // Allow vectorized reads past the final source row.
    std::array<uint8_t, kColorWidth*(kColorHeight + kSourcePaddingRows) * kRgbBytesPerPixel> pixels{};
    for (std::size_t offset{}; offset < pixels.size(); offset += kSolidRgb.size())
        std::copy(kSolidRgb.begin(), kSolidRgb.end(), pixels.data() + offset);
    VideoFrame source{};
    source.width = kColorWidth;
    source.height = kColorHeight;
    source.format = PixelFormat::Rgb24;
    source.linesize[0] = kColorWidth * kRgbBytesPerPixel;
    source.data[0] = pixels.data();

    VideoConverter converter{};
    for (const PixelFormat intermediate : {PixelFormat::Yuv420p, PixelFormat::Nv12})
    {
        SCOPED_TRACE(testing::PrintToString(intermediate));
        VideoFrame yuv{};
        const Status toYuv{converter.convert(source, intermediate, yuv)};
        ASSERT_TRUE(toYuv.ok()) << toYuv.message;
        ASSERT_TRUE(yuv.valid());
        ASSERT_EQ(yuv.format, intermediate);

        const bool bgra{intermediate == PixelFormat::Nv12};
        const PixelFormat target{bgra ? PixelFormat::Bgra32 : PixelFormat::Rgb24};
        const int bytesPerPixel{bgra ? kBgraBytesPerPixel : kRgbBytesPerPixel};
        const uint8_t* expected{bgra ? kSolidBgra.data() : kSolidRgb.data()};
        VideoFrame output{};
        const Status fromYuv{converter.convert(yuv, target, output)};
        ASSERT_TRUE(fromYuv.ok()) << fromYuv.message;
        ASSERT_TRUE(output.valid());
        ASSERT_EQ(output.format, target);
        ASSERT_EQ(output.width, kColorWidth);
        ASSERT_EQ(output.height, kColorHeight);
        ASSERT_GE(output.linesize[0], kColorWidth * bytesPerPixel);
        for (int y{}; y < output.height; ++y)
        {
            const uint8_t* row{output.data[0] + y * output.linesize[0]};
            for (int x{}; x < output.width; ++x)
            {
                const uint8_t* pixel{row + x * bytesPerPixel};
                for (int channel{}; channel < kRgbBytesPerPixel; ++channel)
                {
                    ASSERT_NEAR(pixel[channel], expected[channel], kYuvTolerance)
                        << "Pixel (" << x << ", " << y << "), channel " << channel;
                }
                if (bgra)
                {
                    ASSERT_EQ(pixel[kBgraAlphaIndex], kSolidBgra[kBgraAlphaIndex]) << "Pixel (" << x << ", " << y << ")";
                }
            }
        }
    }
}

TEST(VideoConverterTest, PassthroughAndSelfConversionRemainValid)
{
    FrameHolder holder{PixelFormat::Rgb24, 32, 24};
    holder.frame().ptsSec = 0.5;
    holder.frame().durationSec = 0.02;
    VideoConverter converter{};
    VideoFrame passthrough{};
    const Status directStatus{converter.convert(holder.frame(), PixelFormat::Rgb24, passthrough)};
    ASSERT_TRUE(directStatus.ok()) << directStatus.message;
    EXPECT_TRUE(passthrough.valid());
    EXPECT_EQ(passthrough.format, PixelFormat::Rgb24);
    EXPECT_EQ(passthrough.width, 32);
    EXPECT_EQ(passthrough.height, 24);
    EXPECT_DOUBLE_EQ(passthrough.ptsSec, 0.5);
    EXPECT_DOUBLE_EQ(passthrough.durationSec, 0.02);

    VideoFrame self{holder.frame()};
    const Status selfStatus{converter.convert(self, self.format, self)};
    ASSERT_TRUE(selfStatus.ok()) << selfStatus.message;
    EXPECT_TRUE(self.valid());
    EXPECT_EQ(self.format, PixelFormat::Rgb24);
    EXPECT_EQ(self.width, 32);
    EXPECT_EQ(self.height, 24);
    EXPECT_DOUBLE_EQ(self.ptsSec, 0.5);
    EXPECT_DOUBLE_EQ(self.durationSec, 0.02);
}

TEST(VideoConverterTest, PreservesEpochAcrossPassThroughConversionAndInPlaceAliasing)
{
    FrameHolder holder{PixelFormat::Rgb24, kEpochFrameWidth, kEpochFrameHeight};
    VideoFrame& frame{holder.frame()};
    frame.epoch = kSourceEpoch;
    frame.ptsSec = kSourcePtsSec;
    frame.durationSec = kSourceDurationSec;
    ASSERT_TRUE(frame.valid());

    VideoConverter converter{};
    VideoFrame current{};
    const Status directStatus{converter.convert(frame, PixelFormat::Rgb24, current)};
    ASSERT_TRUE(directStatus.ok()) << directStatus.message;
    ASSERT_TRUE(current.valid());
    ASSERT_EQ(current.format, PixelFormat::Rgb24);
    EXPECT_EQ(current.epoch, frame.epoch);
    EXPECT_EQ(current.ptsSec, frame.ptsSec);
    EXPECT_EQ(current.durationSec, frame.durationSec);

    for (PixelFormat format : {PixelFormat::Yuv420p, PixelFormat::Nv12, PixelFormat::Bgra32})
    {
        SCOPED_TRACE(testing::PrintToString(format));
        VideoFrame converted{};
        const Status status{converter.convert(current, format, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        ASSERT_TRUE(converted.valid());
        ASSERT_EQ(converted.format, format);
        EXPECT_EQ(converted.epoch, kSourceEpoch);
        EXPECT_EQ(converted.ptsSec, kSourcePtsSec);
        EXPECT_EQ(converted.durationSec, kSourceDurationSec);
        current = std::move(converted);
    }

    const Status aliasStatus{converter.convert(frame, PixelFormat::Yuv420p, frame)};
    ASSERT_TRUE(aliasStatus.ok()) << aliasStatus.message;
    ASSERT_TRUE(frame.valid());
    EXPECT_EQ(frame.format, PixelFormat::Yuv420p);
    EXPECT_EQ(frame.epoch, kSourceEpoch);
    EXPECT_EQ(frame.ptsSec, kSourcePtsSec);
    EXPECT_EQ(frame.durationSec, kSourceDurationSec);
}

TEST(VideoConverterTest, ReusesConverterAcrossResolutionAndFormatChanges)
{
    VideoConverter converter{};
    {
        FrameHolder holder{PixelFormat::Rgb24, 64, 48};
        holder.frame().ptsSec = 0.1;
        holder.frame().durationSec = 0.04;
        VideoFrame converted{};
        const Status status{converter.convert(holder.frame(), PixelFormat::Yuv420p, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        EXPECT_TRUE(converted.valid());
        EXPECT_EQ(converted.width, 64);
        EXPECT_EQ(converted.height, 48);
        EXPECT_EQ(converted.format, PixelFormat::Yuv420p);
        EXPECT_DOUBLE_EQ(converted.ptsSec, 0.1);
        EXPECT_DOUBLE_EQ(converted.durationSec, 0.04);
    }
    {
        FrameHolder holder{PixelFormat::Rgb24, 96, 64};
        holder.frame().ptsSec = 0.2;
        holder.frame().durationSec = 0.04;
        VideoFrame converted{};
        const Status status{converter.convert(holder.frame(), PixelFormat::Bgra32, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        EXPECT_TRUE(converted.valid());
        EXPECT_EQ(converted.width, 96);
        EXPECT_EQ(converted.height, 64);
        EXPECT_EQ(converted.format, PixelFormat::Bgra32);
        EXPECT_DOUBLE_EQ(converted.ptsSec, 0.2);
        EXPECT_DOUBLE_EQ(converted.durationSec, 0.04);
    }
    {
        FrameHolder holder{PixelFormat::Bgra32, 64, 48};
        holder.frame().ptsSec = 0.3;
        holder.frame().durationSec = 0.04;
        VideoFrame converted{};
        const Status status{converter.convert(holder.frame(), PixelFormat::Nv12, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        EXPECT_TRUE(converted.valid());
        EXPECT_EQ(converted.width, 64);
        EXPECT_EQ(converted.height, 48);
        EXPECT_EQ(converted.format, PixelFormat::Nv12);
        EXPECT_DOUBLE_EQ(converted.ptsSec, 0.3);
        EXPECT_DOUBLE_EQ(converted.durationSec, 0.04);
    }
    {
        FrameHolder holder{PixelFormat::Nv12, 96, 64};
        holder.frame().ptsSec = 0.4;
        holder.frame().durationSec = 0.04;
        VideoFrame converted{};
        const Status status{converter.convert(holder.frame(), PixelFormat::Yuv420p, converted)};
        ASSERT_TRUE(status.ok()) << status.message;
        EXPECT_TRUE(converted.valid());
        EXPECT_EQ(converted.width, 96);
        EXPECT_EQ(converted.height, 64);
        EXPECT_EQ(converted.format, PixelFormat::Yuv420p);
        EXPECT_DOUBLE_EQ(converted.ptsSec, 0.4);
        EXPECT_DOUBLE_EQ(converted.durationSec, 0.04);
    }
}

TEST(VideoConverterTest, RejectsInvalidInputsAndFormats)
{
    VideoConverter converter{};
    FrameHolder validHolder{PixelFormat::Rgb24, 64, 48};
    VideoFrame output{};

    const Status invalidSource{converter.convert(VideoFrame{}, PixelFormat::Yuv420p, output)};
    EXPECT_EQ(invalidSource.code, ErrorCode::NotSupported) << invalidSource.message;

    const Status unknownTarget{converter.convert(validHolder.frame(), PixelFormat::Unknown, output)};
    EXPECT_EQ(unknownTarget.code, ErrorCode::NotSupported) << unknownTarget.message;

    VideoFrame otherTarget{};
    otherTarget.nativeFormat = -1;
    const Status otherTargetStatus{converter.convert(validHolder.frame(), PixelFormat::Other, otherTarget)};
    EXPECT_EQ(otherTargetStatus.code, ErrorCode::NotSupported) << otherTargetStatus.message;

    FrameHolder smallLinesize{PixelFormat::Rgb24, 64, 48};
    smallLinesize.frame().linesize[0] = 64 * 3 - 1;
    const Status linesizeStatus{converter.convert(smallLinesize.frame(), PixelFormat::Yuv420p, output)};
    EXPECT_EQ(linesizeStatus.code, ErrorCode::InvalidArgument) << linesizeStatus.message;

    FrameHolder missingUv{PixelFormat::Nv12, 64, 48};
    missingUv.frame().data[1] = nullptr;
    ASSERT_TRUE(missingUv.frame().valid());
    const Status missingUvStatus{converter.convert(missingUv.frame(), PixelFormat::Rgb24, output)};
    EXPECT_EQ(missingUvStatus.code, ErrorCode::InvalidArgument) << missingUvStatus.message;
}
} // namespace
