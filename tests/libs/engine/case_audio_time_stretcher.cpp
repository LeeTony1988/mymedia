#include "audio_time_stretcher.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace
{
using namespace mymedia::engine;
using mymedia::base::ErrorCode;
using mymedia::base::Status;

constexpr AudioSpec kSpec{48000, 2, SampleFormat::S16};
constexpr int kSeconds{2};
constexpr int kInputSamples{kSeconds * kSpec.sampleRate};
constexpr int kBlock{1024};
constexpr double kToneHz{440.0};
constexpr double kPitchToleranceHz{30.0};
constexpr double kRadiansPerCycle{6.283185307179586};
constexpr double kAmplitude{16000.0};
constexpr double kSlow{0.5};
constexpr double kFast{2.0};
constexpr double kIntermediate{1.5};
constexpr double kPtsToleranceSec{1e-6};
constexpr double kEndToleranceSec{0.15};
constexpr double kRatioTolerance{0.05};
constexpr double kExtremeTolerance{0.10};

AudioFrame sineBlock(int offset, double anchor)
{
    AudioFrame frame{};
    frame.spec = kSpec;
    frame.sampleCount = std::min(kBlock, kInputSamples - offset);
    frame.ptsSec = anchor + static_cast<double>(offset) / kSpec.sampleRate;
    frame.pcmData.resize(static_cast<std::size_t>(frame.sampleCount) * kSpec.channels * sizeof(int16_t));
    for (int i{}; i < frame.sampleCount; ++i)
    {
        const double phase{kRadiansPerCycle * kToneHz * (offset + i) / kSpec.sampleRate};
        const int16_t sample{static_cast<int16_t>(std::lround(kAmplitude * std::sin(phase)))};
        for (int channel{}; channel < kSpec.channels; ++channel)
            std::memcpy(frame.pcmData.data() + (i * kSpec.channels + channel) * sizeof(sample), &sample, sizeof(sample));
    }
    return frame;
}

TEST(AudioTimeStretcherTest, PlaybackSpeedAts01BitExactBypass)
{
    AudioTimeStretcher stretcher{};
    ASSERT_TRUE(stretcher.configure(kSpec, kDefaultPlaybackRate).ok());
    ASSERT_TRUE(stretcher.isBypassed());
    constexpr int kFrames{4};
    for (int i{}; i < kFrames; ++i)
    {
        const AudioFrame input{sineBlock(i * kBlock, 0.0)};
        ASSERT_TRUE(stretcher.pushFrame(&input).ok());
    }
    ASSERT_TRUE(stretcher.pushFrame(nullptr).ok());
    AudioFrame output{};
    for (int i{}; i < kFrames; ++i)
    {
        const AudioFrame input{sineBlock(i * kBlock, 0.0)};
        ASSERT_TRUE(stretcher.receiveFrame(output).ok());
        ASSERT_TRUE(output.valid());
        EXPECT_EQ(output.sampleCount, input.sampleCount);
        EXPECT_EQ(output.ptsSec, input.ptsSec);
        EXPECT_EQ(output.pcmData, input.pcmData);
        EXPECT_EQ(output.playbackRate, kDefaultPlaybackRate);
    }
    EXPECT_EQ(stretcher.receiveFrame(output).code, ErrorCode::EndOfFile);
    EXPECT_FALSE(output.valid());
}

void processTone(AudioTimeStretcher& stretcher, double rate, double anchor, std::vector<int16_t>& left)
{
    const Status configured{stretcher.configure(kSpec, rate)};
    ASSERT_TRUE(configured.ok()) << configured.message;
    ASSERT_FALSE(stretcher.isBypassed());
    ASSERT_EQ(stretcher.rate(), rate);
    double nextPts{anchor};
    double previousPts{kInvalidPts};
    constexpr std::size_t kOutputLimit{static_cast<std::size_t>(kInputSamples / kMinPlaybackRate * (1 + kExtremeTolerance))};
    for (int offset{};; offset += kBlock)
    {
        const bool draining{offset >= kInputSamples};
        const AudioFrame input{draining ? AudioFrame{} : sineBlock(offset, anchor)};
        ASSERT_TRUE(stretcher.pushFrame(draining ? nullptr : &input).ok());
        for (;;)
        {
            AudioFrame out{};
            const Status received{stretcher.receiveFrame(out)};
            if (received.code == ErrorCode::EndOfFile)
            {
                ASSERT_TRUE(draining);
                ASSERT_FALSE(left.empty());
                EXPECT_NEAR(nextPts, anchor + kSeconds, kEndToleranceSec);
                std::cout << "[ATS] rate=" << rate << " samples=" << left.size() << " end=" << nextPts << '\n';
                return;
            }
            ASSERT_TRUE(received.ok()) << received.message;
            if (!out.valid())
            {
                ASSERT_FALSE(draining);
                ASSERT_EQ(out.sampleCount, 0);
                ASSERT_TRUE(out.pcmData.empty());
                break;
            }
            ASSERT_EQ(out.spec.sampleRate, kSpec.sampleRate);
            ASSERT_EQ(out.spec.channels, kSpec.channels);
            ASSERT_EQ(out.spec.format, kSpec.format);
            ASSERT_EQ(out.playbackRate, rate);
            ASSERT_NEAR(out.ptsSec, nextPts, kPtsToleranceSec);
            if (isValidPts(previousPts))
                ASSERT_GT(out.ptsSec, previousPts);
            previousPts = out.ptsSec;
            nextPts = out.ptsSec + static_cast<double>(out.sampleCount) / kSpec.sampleRate * rate;
            ASSERT_LE(left.size() + out.sampleCount, kOutputLimit);
            for (int i{}; i < out.sampleCount; ++i)
            {
                int16_t sample{};
                std::memcpy(&sample, out.pcmData.data() + i * kSpec.channels * sizeof(sample), sizeof(sample));
                left.push_back(sample);
            }
        }
    }
}

TEST(AudioTimeStretcherTest, PlaybackSpeedAts02SampleRatiosAndMediaPts)
{
    constexpr double kRates[]{kSlow, kIntermediate, kFast, 0.25, 0.75, 1.25, 3.0, 4.0, 16.0};
    for (double rate : kRates)
    {
        SCOPED_TRACE(rate);
        AudioTimeStretcher stretcher{};
        std::vector<int16_t> samples{};
        ASSERT_NO_FATAL_FAILURE(processTone(stretcher, rate, 0.0, samples));
        const double expected{kInputSamples / rate};
        const double tolerance{rate == kMaxPlaybackRate ? kExtremeTolerance : kRatioTolerance};
        EXPECT_NEAR(static_cast<double>(samples.size()), expected, expected * tolerance);
    }
}

TEST(AudioTimeStretcherTest, PlaybackSpeedAts03PreservesPitch)
{
    constexpr double kRates[]{kSlow, kFast};
    for (double rate : kRates)
    {
        AudioTimeStretcher stretcher{};
        std::vector<int16_t> samples{};
        ASSERT_NO_FATAL_FAILURE(processTone(stretcher, rate, 0.0, samples));
        std::size_t risingCrossings{};
        for (std::size_t i{1}; i < samples.size(); ++i)
            if (samples[i - 1] <= 0 && samples[i] > 0)
                ++risingCrossings;
        const double pitch{static_cast<double>(risingCrossings) * kSpec.sampleRate / samples.size()};
        std::cout << "[ATS] rate=" << rate << " pitchHz=" << pitch << '\n';
        EXPECT_NEAR(pitch, kToneHz, kPitchToleranceHz);
    }
}

TEST(AudioTimeStretcherTest, PlaybackSpeedAts04ValidationFlushAndReconfigure)
{
    constexpr double kInvalidRates[]{0.0, -0.5, kMinPlaybackRate - 0.01, kMaxPlaybackRate + 0.01,
                                     std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()};
    constexpr AudioSpec kInvalidSpecs[]{{0, kSpec.channels}, {kSpec.sampleRate, 0},
                                        {kSpec.sampleRate, kSpec.channels, SampleFormat::Unknown}};
    AudioTimeStretcher stretcher{};
    for (double rate : kInvalidRates)
        EXPECT_EQ(stretcher.configure(kSpec, rate).code, ErrorCode::InvalidArgument);
    for (const AudioSpec& spec : kInvalidSpecs)
        EXPECT_EQ(stretcher.configure(spec, kFast).code, ErrorCode::InvalidArgument);

    constexpr int kWarmupBlocks{8};
    constexpr double kNewAnchorSec{50.0};
    ASSERT_TRUE(stretcher.configure(kSpec, kIntermediate).ok());
    for (int i{}; i < kWarmupBlocks; ++i)
    {
        const AudioFrame input{sineBlock(i * kBlock, 0.0)};
        ASSERT_TRUE(stretcher.pushFrame(&input).ok());
    }
    AudioFrame oldFrame{};
    ASSERT_TRUE(stretcher.receiveFrame(oldFrame).ok());
    ASSERT_TRUE(oldFrame.valid());
    stretcher.flush();
    EXPECT_EQ(stretcher.rate(), kIntermediate);
    ASSERT_TRUE(stretcher.receiveFrame(oldFrame).ok());
    EXPECT_FALSE(oldFrame.valid());
    std::vector<int16_t> resumed{};
    std::vector<int16_t> clean{};
    AudioTimeStretcher reference{};
    ASSERT_NO_FATAL_FAILURE(processTone(stretcher, kSlow, kNewAnchorSec, resumed));
    ASSERT_NO_FATAL_FAILURE(processTone(reference, kSlow, kNewAnchorSec, clean));
    EXPECT_EQ(resumed, clean);

    constexpr int kIterations{32};
    const AudioFrame frame{sineBlock(0, 0.0)};
    for (int i{}; i < kIterations; ++i)
    {
        AudioTimeStretcher cycle{};
        ASSERT_TRUE(cycle.configure(kSpec, kFast).ok());
        ASSERT_TRUE(cycle.pushFrame(&frame).ok());
        cycle.flush();
        ASSERT_TRUE(cycle.configure(kSpec, kSlow).ok());
        ASSERT_TRUE(cycle.pushFrame(&frame).ok());
    }
}
} // namespace
