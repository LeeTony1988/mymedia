#include "resource_monitor.h"
#if defined(_WIN32)
#include "hw_device_context.h"
#include <libavutil/hwcontext_d3d11va.h>
#endif
#include "integration/stage_b_media.h"
#include "stage_c_test_helpers.h"
#include "ffmpeg_file_source.h"
#include <gtest/gtest.h>
#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace
{
using namespace mymedia;
using namespace mymedia::engine;
using Clock = std::chrono::steady_clock;

constexpr uint64_t kMiB{1024ULL * 1024ULL};
constexpr uint64_t kTiB{1024ULL * 1024ULL * 1024ULL * 1024ULL};
constexpr uint64_t kZeroBudget{};
constexpr uint64_t kSoftBudget{100U};
constexpr uint64_t kHardBudget{200U};
constexpr uint64_t kRamBelowSoft{99U};
constexpr uint64_t kRamAtSoft{100U};
constexpr uint64_t kRamAboveSoft{101U};
constexpr uint64_t kRamAtHard{200U};
constexpr uint64_t kRamAboveHard{201U};
constexpr uint64_t kVramBudget{100U};
constexpr uint64_t kVramBelowModerate{79U};
constexpr uint64_t kVramAtModerate{80U};
constexpr uint64_t kVramBelowCritical{94U};
constexpr uint64_t kVramAtCritical{95U};
constexpr uint64_t kVramAboveBudget{101U};
constexpr std::size_t kOneRoute{1U};
constexpr std::size_t kTwoRoutes{2U};
constexpr std::size_t kFiveRoutes{5U};
constexpr std::size_t kNineRoutes{9U};
constexpr std::size_t kSixteenRoutes{16U};
constexpr std::size_t kSixtyFourRoutes{64U};
constexpr std::size_t kEightRoutes{8U};
constexpr std::size_t kThirtyTwoRoutes{32U};
constexpr std::size_t kVisibleBudgetRoutes{4U};
constexpr std::size_t kPacketProbeCount{128U};
constexpr std::size_t kStressPacketLimit{24U};
constexpr std::size_t kQueueRecoveryMinimum{96U};
constexpr std::size_t kQueuePushCount{100U};
constexpr std::size_t kQueueProbeCount{40U};
constexpr std::size_t kFourSessions{4U};
constexpr std::size_t kThreeSessions{3U};
constexpr std::size_t kTwoHwSlots{2U};
constexpr std::chrono::milliseconds kTwoHundredMilliseconds{200};
constexpr std::chrono::milliseconds kOneSecond{1000};
constexpr std::chrono::milliseconds kLagWindow{1300};
constexpr std::chrono::milliseconds kWarmup{1500};
constexpr std::chrono::milliseconds kFocusPromotionWindow{3000};
constexpr std::chrono::milliseconds kShortPlayback{200};
constexpr double kFirstPts{0.0};
constexpr double kPacketDurationSec{0.02};
constexpr double kRecoveryLagMs{39.9};
constexpr double kModerateLagMs{250.0};
constexpr std::size_t kSmallPacketBytes{64U};
constexpr std::size_t kEightRoutePacketLimit{96U};
constexpr std::size_t kSixteenRoutePacketLimit{48U};
constexpr std::size_t kMinimumClampedValue{1U};
constexpr std::size_t kThreeRouteProbe{3U};
constexpr std::size_t kSeventeenRoutes{17U};
constexpr int64_t kThreeSecondsUs{3 * base::kMicrosecondsPerSecond};
constexpr int64_t kTwoSecondsUs{2 * base::kMicrosecondsPerSecond};
constexpr int64_t kOnePointFiveSecondsUs{1500000};
constexpr int64_t kEightHundredMillisecondsUs{800000};
constexpr int64_t kZeroDurationUs{};
constexpr uint64_t kOneByte{1U};
constexpr uint64_t kTenTiB{10U * kTiB};
constexpr uint64_t kTwentyTiB{20U * kTiB};
constexpr double kLagThresholdMs{200.0};
constexpr double kRecoveryThresholdMs{40.0};
constexpr double kInitialPacketsEndSec{0.5};
constexpr double kRecoveryStartSec{2.0};
constexpr double kEightRoutesStartSec{3.0};
constexpr double kSeekNearEndSec{7.8};

struct CapturedClip
{
    MediaInfo m_info{};
    std::vector<MediaPacket> m_packets{};
};

CapturedClip captureClip(const std::string& path)
{
    CapturedClip result{};
    FFmpegFileSource source{};
    if (!source.open(path).ok())
        return result;
    result.m_info = source.mediaInfo();
    tests::CaptureSink sink{};
    if (!source.attachSink(&sink, kInitialEpoch).ok())
        return result;
    bool reachedEof{false};
    while (!reachedEof)
    {
        if (!source.pullBatch(kFileDemuxBatchSize, kInitialEpoch, reachedEof).ok())
            break;
    }
    source.detachSink();
    result.m_packets = std::move(sink.m_packets);
    return result;
}

std::shared_ptr<tests::MockPushSource> makePushSource(const MediaInfo& info)
{
    return std::make_shared<tests::MockPushSource>(info, true, false);
}

TEST(ResourceMonitorTest, StaticBudgetTablesMatchDesignSpec)
{
    const base::PacketQueueLimits four{ResourceMonitor::packetQueueLimits(kVisibleBudgetRoutes)};
    EXPECT_EQ(four.maxItems, kPacketProbeCount);
    EXPECT_EQ(four.maxBytes, 16U * base::kBytesPerMiB);
    EXPECT_EQ(four.maxDurationUs, kThreeSecondsUs);

    const base::PacketQueueLimits eight{ResourceMonitor::packetQueueLimits(kEightRoutes)};
    EXPECT_EQ(eight.maxItems, kEightRoutePacketLimit);
    EXPECT_EQ(eight.maxBytes, 8U * base::kBytesPerMiB);
    EXPECT_EQ(eight.maxDurationUs, kTwoSecondsUs);

    const base::PacketQueueLimits sixteen{ResourceMonitor::packetQueueLimits(kSixteenRoutes)};
    EXPECT_EQ(sixteen.maxItems, kSixteenRoutePacketLimit);
    EXPECT_EQ(sixteen.maxBytes, 4U * base::kBytesPerMiB);
    EXPECT_EQ(sixteen.maxDurationUs, kOnePointFiveSecondsUs);

    const base::PacketQueueLimits stress{ResourceMonitor::packetQueueLimits(kThirtyTwoRoutes)};
    EXPECT_EQ(stress.maxItems, kStressPacketLimit);
    EXPECT_EQ(stress.maxBytes, base::kBytesPerMiB);
    EXPECT_EQ(stress.maxDurationUs, kEightHundredMillisecondsUs);

    constexpr std::size_t kSmallRing{6U};
    constexpr std::size_t kMediumRing{4U};
    constexpr std::size_t kLargeRing{3U};
    constexpr std::size_t kStressRing{2U};
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kOneRoute), kSmallRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kVisibleBudgetRoutes), kSmallRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kFiveRoutes), kMediumRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kEightRoutes), kMediumRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kNineRoutes), kLargeRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kSixteenRoutes), kLargeRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kSeventeenRoutes), kStressRing);
    EXPECT_EQ(ResourceMonitor::frameRingDepth(kSixtyFourRoutes), kStressRing);

    constexpr int kHardwareThreadCount{1};
    constexpr int kSingleRouteThreadCount{4};
    constexpr int kMultiRouteThreadCount{2};
    for (const std::size_t routes : {kOneRoute, kVisibleBudgetRoutes, kEightRoutes, kSixteenRoutes, kSixtyFourRoutes})
        EXPECT_EQ(ResourceMonitor::codecThreadCount(routes, true), kHardwareThreadCount);
    EXPECT_EQ(ResourceMonitor::codecThreadCount(kOneRoute, false), kSingleRouteThreadCount);
    for (const std::size_t routes : {kTwoRoutes, kVisibleBudgetRoutes, kFiveRoutes, kEightRoutes})
        EXPECT_EQ(ResourceMonitor::codecThreadCount(routes, false), kMultiRouteThreadCount);
    for (const std::size_t routes : {kNineRoutes, kSixteenRoutes, kThirtyTwoRoutes})
        EXPECT_EQ(ResourceMonitor::codecThreadCount(routes, false), kHardwareThreadCount);

    const base::PacketQueueLimits critical{ResourceMonitor::criticalPacketQueueLimits({kThreeRouteProbe, kThreeRouteProbe, kThreeRouteProbe})};
    EXPECT_EQ(critical.maxItems, kMinimumClampedValue);
    EXPECT_EQ(critical.maxBytes, kMinimumClampedValue);
    EXPECT_EQ(critical.maxDurationUs, kMinimumClampedValue);
    const base::PacketQueueLimits halved{ResourceMonitor::criticalPacketQueueLimits({kPacketProbeCount, 16U * base::kBytesPerMiB, 3000000})};
    EXPECT_EQ(halved.maxItems, 64U);
    EXPECT_EQ(halved.maxBytes, 8U * base::kBytesPerMiB);
    EXPECT_EQ(halved.maxDurationUs, kOnePointFiveSecondsUs);
    const base::PacketQueueLimits zeroDuration{ResourceMonitor::criticalPacketQueueLimits({kPacketProbeCount, 16U * base::kBytesPerMiB, kZeroDurationUs})};
    EXPECT_EQ(zeroDuration.maxDurationUs, kZeroDurationUs);
}

TEST(ResourceMonitorTest, MemoryPressureEvaluationAndDxgiVramSampling)
{
    ResourceMonitor monitor{kSoftBudget, kHardBudget};
    EXPECT_EQ(monitor.evaluateMemoryPressure(kRamBelowSoft, 0U, 0U), MemoryPressureLevel::None);
    EXPECT_EQ(monitor.evaluateMemoryPressure(kRamAtSoft, 0U, 0U), MemoryPressureLevel::None);
    EXPECT_EQ(monitor.evaluateMemoryPressure(kRamAboveSoft, 0U, 0U), MemoryPressureLevel::Moderate);
    EXPECT_EQ(monitor.evaluateMemoryPressure(kRamAtHard, 0U, 0U), MemoryPressureLevel::Moderate);
    EXPECT_EQ(monitor.evaluateMemoryPressure(kRamAboveHard, 0U, 0U), MemoryPressureLevel::Critical);
    EXPECT_EQ(monitor.evaluateMemoryPressure(0U, kVramBelowModerate, kVramBudget), MemoryPressureLevel::None);
    EXPECT_EQ(monitor.evaluateMemoryPressure(0U, kVramAtModerate, kVramBudget), MemoryPressureLevel::Moderate);
    EXPECT_EQ(monitor.evaluateMemoryPressure(0U, kVramBelowCritical, kVramBudget), MemoryPressureLevel::Moderate);
    EXPECT_EQ(monitor.evaluateMemoryPressure(0U, kVramAtCritical, kVramBudget), MemoryPressureLevel::Critical);
    EXPECT_EQ(monitor.evaluateMemoryPressure(0U, kVramAboveBudget, kVramBudget), MemoryPressureLevel::Critical);
    EXPECT_EQ(monitor.evaluateMemoryPressure(150U, kVramBudget, kZeroBudget), MemoryPressureLevel::Moderate);
    EXPECT_EQ(monitor.evaluateMemoryPressure(250U, kVramBudget, kZeroBudget), MemoryPressureLevel::Critical);
    ResourceMonitor unlimited{kZeroBudget, kZeroBudget};
    EXPECT_EQ(unlimited.evaluateMemoryPressure(kRamAboveHard, kVramAtModerate, kVramBudget), MemoryPressureLevel::Moderate);
    EXPECT_EQ(unlimited.evaluateMemoryPressure(kRamAboveHard, kVramAtCritical, kVramBudget), MemoryPressureLevel::Critical);

    const ResourceMonitor large{kTenTiB, kTwentyTiB};
    EXPECT_EQ(large.evaluateMemoryPressure(kTenTiB, 79U * kTiB, 100U * kTiB), MemoryPressureLevel::None);
    EXPECT_EQ(large.evaluateMemoryPressure(kTenTiB, 80U * kTiB, 100U * kTiB), MemoryPressureLevel::Moderate);
    EXPECT_EQ(large.evaluateMemoryPressure(kTwentyTiB + kOneByte, 0U, kZeroBudget), MemoryPressureLevel::Critical);

    const SystemResourceSample first{monitor.sampleSystem()};
    const SystemResourceSample second{monitor.sampleSystem()};
    std::cout << "workingSetBytes=" << first.processWorkingSetBytes
              << " vramUsageBytes=" << first.vramUsageBytes
              << " vramBudgetBytes=" << first.vramBudgetBytes
              << " processCpuPercent=" << first.processCpuPercent
              << " memoryPressure=" << static_cast<int>(first.memoryPressure) << '\n';
    EXPECT_GT(first.processWorkingSetBytes, 0U);
#ifdef _WIN32
    if (first.vramBudgetBytes > 0U)
    {
        EXPECT_EQ(second.processWorkingSetBytes, first.processWorkingSetBytes);
        EXPECT_EQ(second.vramUsageBytes, first.vramUsageBytes);
        EXPECT_EQ(second.vramBudgetBytes, first.vramBudgetBytes);
    }
#endif
}

TEST(ResourceMonitorTest, CriticalMemoryPressureRejectsCreateSessionAndTightensActiveQueues)
{
    EngineRuntimeConfig criticalConfig{};
    criticalConfig.softMemoryBudgetBytes = kOneByte;
    criticalConfig.hardMemoryBudgetBytes = kOneByte;
    EngineRuntime criticalRuntime{criticalConfig};
    const EngineRuntimeStats criticalStats{criticalRuntime.stats()};
    EXPECT_EQ(criticalStats.memoryPressure, MemoryPressureLevel::Critical);
    EXPECT_EQ(criticalRuntime.createSession(), nullptr);

    EngineRuntimeConfig normalConfig{};
    normalConfig.maxStreams = kVisibleBudgetRoutes;
    EngineRuntime normalRuntime{normalConfig};
    const std::shared_ptr<PlaybackSession> session{normalRuntime.createSession()};
    ASSERT_NE(session, nullptr);
    EXPECT_EQ(normalRuntime.stats().memoryPressure, MemoryPressureLevel::None);
    const base::Status opened{session->open(stage_b::samplePath())};
    ASSERT_TRUE(opened.ok()) << opened.message;
    ASSERT_TRUE(session->start().ok());
    stage_b::playFor(kShortPlayback, [&session](double now) { session->pollDueFrame(now); });
    const EngineRuntimeStats stats{normalRuntime.stats()};
    std::cout << "normalWorkingSetBytes=" << stats.processWorkingSetBytes
              << " memoryPressure=" << static_cast<int>(stats.memoryPressure) << '\n';
    EXPECT_GT(stats.processWorkingSetBytes, 0U);
    EXPECT_NE(stats.memoryPressure, MemoryPressureLevel::Critical);
}

TEST(ResourceMonitorTest, LocalLagRescueDegradesOnlyAfterOneSecondAndRecoversImmediately)
{
    LocalLagRescue rescue{};
    const Clock::time_point start{Clock::now()};
    EXPECT_EQ(rescue.update(kModerateLagMs, start), DecodeTier::Full);
    EXPECT_EQ(rescue.update(kModerateLagMs, start + std::chrono::milliseconds{999}), DecodeTier::Full);
    EXPECT_EQ(rescue.update(180.0, start + kOneSecond), DecodeTier::Full);
    EXPECT_EQ(rescue.update(kModerateLagMs, start + std::chrono::milliseconds{1001}), DecodeTier::Full);
    EXPECT_EQ(rescue.update(kModerateLagMs, start + std::chrono::milliseconds{2000}), DecodeTier::Full);
    EXPECT_EQ(rescue.update(kModerateLagMs, start + std::chrono::milliseconds{2001}), DecodeTier::DropNonRef);
    EXPECT_EQ(rescue.update(150.0, start + std::chrono::milliseconds{2002}), DecodeTier::DropNonRef);
    EXPECT_EQ(rescue.update(kRecoveryThresholdMs, start + std::chrono::milliseconds{2003}), DecodeTier::DropNonRef);
    EXPECT_EQ(rescue.update(kRecoveryLagMs, start + std::chrono::milliseconds{2004}), DecodeTier::Full);
    EXPECT_EQ(rescue.update(std::numeric_limits<double>::quiet_NaN(), start + std::chrono::milliseconds{2005}), DecodeTier::Full);
    EXPECT_EQ(rescue.update(std::numeric_limits<double>::infinity(), start + std::chrono::milliseconds{2006}), DecodeTier::Full);
}

TEST(ResourceMonitorTest, SingleHeavyRouteNeverTriggersCrossRouteDegradation)
{
    EngineRuntimeConfig config{};
    config.maxStreams = kEightRoutes;
#if defined(_WIN32)
    // Poll native frames as a GPU consumer would. Serial readbacks on the
    // shared device can starve every route and mask the isolated source lag.
    HwDeviceContext host{static_cast<uint32_t>(kEightRoutes)};
    base::Status status{};
    AVBufferRefPtr device{host.createDevice({}, status)};
#endif
    EngineRuntime runtime{config};
#if defined(_WIN32)
    if (device)
    {
        AVHWDeviceContext* hw{reinterpret_cast<AVHWDeviceContext*>(device->data)};
        AVD3D11VADeviceContext* d3d{static_cast<AVD3D11VADeviceContext*>(hw->hwctx)};
        runtime.configureHostD3D11Device(d3d->device, d3d->device_context, host.deviceLuid());
    }
#endif
    const CapturedClip clip{captureClip(stage_b::samplePath())};
    ASSERT_FALSE(clip.m_packets.empty());
    const std::shared_ptr<tests::MockPushSource> heavySource{makePushSource(clip.m_info)};
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    sessions.reserve(kEightRoutes);
    for (std::size_t index{}; index < kEightRoutes; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_NE(session, nullptr);
        if (index == 0U)
            ASSERT_TRUE(session->openWithSource(heavySource).ok());
        else
            ASSERT_TRUE(session->open(stage_b::samplePath()).ok());
        session->setDecodeTierPolicy(DecodeTierPolicy::Auto);
        ASSERT_TRUE(session->start().ok());
        sessions.push_back(session);
    }
    std::size_t packetIndex{};
    while (packetIndex < clip.m_packets.size() && clip.m_packets[packetIndex].ptsSec <= kInitialPacketsEndSec)
        heavySource->emit(clip.m_packets[packetIndex++]);
    stage_b::playFor(std::chrono::milliseconds{500}, [&sessions](double now) {
        for (std::size_t index{1U}; index < sessions.size(); ++index)
            sessions[index]->pollDueFrame(now);
        sessions.front()->pollDueFrame(now);
    });
    const PlaybackSessionStats primed{sessions.front()->stats()};
    ASSERT_GT(primed.presentedVideoFrames, 0U);
    stage_b::playFor(kLagWindow, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    const EngineRuntimeStats degraded{runtime.stats()};
    const PlaybackSessionStats lagged{sessions.front()->stats()};
    std::cout << "zeroConnectDegradedSessionCount=" << degraded.degradedSessionCount
              << " laggedTier=" << static_cast<int>(lagged.decodeTier)
              << " clockLagMs=" << lagged.clockLagMs << '\n';
    EXPECT_EQ(degraded.visibleSessions, kEightRoutes);
    EXPECT_GT(lagged.clockLagMs, kLagThresholdMs);
    EXPECT_EQ(lagged.decodeTier, DecodeTier::DropNonRef);
    EXPECT_EQ(degraded.degradedSessionCount, 1U);
    for (std::size_t index{1U}; index < sessions.size(); ++index)
        EXPECT_EQ(sessions[index]->stats().decodeTier, DecodeTier::Full);
    while (packetIndex < clip.m_packets.size())
        heavySource->emit(clip.m_packets[packetIndex++]);
    const Clock::time_point recoveryDeadline{Clock::now() + kOneSecond};
    while (Clock::now() < recoveryDeadline)
    {
        const double now{stage_b::nowSec()};
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
        if (sessions.front()->stats().clockLagMs < kRecoveryThresholdMs)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    const PlaybackSessionStats recovered{sessions.front()->stats()};
    EXPECT_LT(recovered.clockLagMs, kRecoveryThresholdMs);
    EXPECT_EQ(recovered.decodeTier, DecodeTier::Full);
    EXPECT_EQ(runtime.stats().degradedSessionCount, 0U);
}

TEST(ResourceMonitorTest, HidingSessionsRestoresVisibleBudgetToFourRouteTier)
{
    EngineRuntimeConfig config{};
    config.maxStreams = kThirtyTwoRoutes;
    EngineRuntime runtime{config};
    const CapturedClip clip{captureClip(stage_b::samplePath())};
    ASSERT_FALSE(clip.m_packets.empty());
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    std::vector<std::shared_ptr<tests::MockPushSource>> sources{};
    sessions.reserve(kThirtyTwoRoutes);
    sources.reserve(kThirtyTwoRoutes);
    for (std::size_t index{}; index < kThirtyTwoRoutes; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_NE(session, nullptr);
        const std::shared_ptr<tests::MockPushSource> source{makePushSource(clip.m_info)};
        ASSERT_TRUE(session->openWithSource(source).ok());
        if (index == 0U)
            session->setDecodeTierPolicy(DecodeTierPolicy::LockSuspended);
        ASSERT_TRUE(session->start().ok());
        sessions.push_back(session);
        sources.push_back(source);
    }
    const EngineRuntimeStats before{runtime.stats()};
    ASSERT_EQ(before.visibleSessions, kThirtyTwoRoutes);
    for (std::size_t index{}; index < kQueueProbeCount; ++index)
    {
        MediaPacket packet{tests::makeTestPacket(kSmallPacketBytes, index == 0U, 1U, static_cast<double>(index) * kPacketDurationSec)};
        packet.durationSec = kPacketDurationSec;
        sources.front()->emit(std::move(packet));
    }
    const PlaybackSessionStats largeBudget{sessions.front()->stats()};
    std::cout << "queueItemsAt32Routes=" << largeBudget.queuedPacketItems
              << " droppedAt32Routes=" << largeBudget.droppedOverflowPackets << '\n';
    EXPECT_LE(largeBudget.queuedPacketItems, kStressPacketLimit);
    EXPECT_GT(largeBudget.droppedOverflowPackets, 0U);
    for (std::size_t index{kVisibleBudgetRoutes}; index < sessions.size(); ++index)
        sessions[index]->setVisible(false);
    const EngineRuntimeStats hidden{runtime.stats()};
    std::cout << "visibleAfterHide=" << hidden.visibleSessions << '\n';
    ASSERT_EQ(hidden.visibleSessions, kVisibleBudgetRoutes);
    for (std::size_t index{}; index < kQueuePushCount; ++index)
    {
        MediaPacket packet{tests::makeTestPacket(kSmallPacketBytes, index == 0U, 1U, kRecoveryStartSec + static_cast<double>(index) * kPacketDurationSec)};
        packet.durationSec = kPacketDurationSec;
        sources.front()->emit(std::move(packet));
    }
    const PlaybackSessionStats recoveredBudget{sessions.front()->stats()};
    std::cout << "queueItemsAfterImmediateRefresh=" << recoveredBudget.queuedPacketItems
              << " queueBytesAfterImmediateRefresh=" << recoveredBudget.queuedPacketBytes << '\n';
    EXPECT_EQ(runtime.stats().visibleSessions, kVisibleBudgetRoutes);
    EXPECT_GE(recoveredBudget.queuedPacketItems, kQueueRecoveryMinimum);
    EXPECT_LE(recoveredBudget.queuedPacketItems, kPacketProbeCount);
}

TEST(ResourceMonitorTest, FocusHardwareSlotPriorityPreemptsNonFocusAtNextIdr)
{
    EngineRuntimeConfig config{};
    config.maxHwDecodeSessions = static_cast<uint32_t>(kTwoHwSlots);
    config.enableZeroCopy = false;
    config.hwDecodePreference = HwDecodePreference::Auto;
    EngineRuntime runtime{config};
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    sessions.reserve(kFourSessions);
    for (std::size_t index{}; index < kFourSessions; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_NE(session, nullptr);
        ASSERT_TRUE(session->open(stage_b::samplePath()).ok());
        session->setPriority(index == 0U ? DecodePriority::High : DecodePriority::Normal);
        ASSERT_TRUE(session->start().ok());
        sessions.push_back(session);
    }
    stage_b::playFor(kWarmup, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    const EngineRuntimeStats initial{runtime.stats()};
    std::cout << "activeHwSessions=" << initial.activeHwSessions << '\n';
    if (initial.activeHwSessions == 0U)
    {
        GTEST_SKIP() << "No hardware decoder is available";
    }
    ASSERT_EQ(initial.activeHwSessions, static_cast<uint32_t>(kTwoHwSlots));
    std::optional<std::size_t> swIndex{};
    for (std::size_t index{}; index < sessions.size(); ++index)
    {
        const HwDecodeTelemetry telemetry{sessions[index]->hwDecodeTelemetry()};
        if (telemetry.state == HwDecodeState::SwFallbackActive && telemetry.rejectedOverCapacity > 0U)
        {
            swIndex = index;
            break;
        }
    }
    ASSERT_TRUE(swIndex.has_value());
    for (const std::shared_ptr<PlaybackSession>& session : sessions)
        session->setPriority(DecodePriority::Normal);
    sessions[*swIndex]->setPriority(DecodePriority::High);
    stage_b::playFor(kFocusPromotionWindow, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    const EngineRuntimeStats finalStats{runtime.stats()};
    EXPECT_EQ(finalStats.activeHwSessions, static_cast<uint32_t>(kTwoHwSlots));
    EXPECT_EQ(sessions[*swIndex]->hwDecodeTelemetry().state, HwDecodeState::HwActive);
    for (const std::shared_ptr<PlaybackSession>& session : sessions)
        EXPECT_TRUE(session->status().ok()) << session->status().message;
}

TEST(ResourceMonitorTest, PausedAndOpenedSessionsDoNotInflateVisiblePlayingBudget)
{
    EngineRuntimeConfig config{};
    config.maxStreams = kEightRoutes;
    EngineRuntime runtime{config};
    const CapturedClip clip{captureClip(stage_b::samplePath())};
    ASSERT_FALSE(clip.m_packets.empty());
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    std::vector<std::shared_ptr<tests::MockPushSource>> sources{};
    sessions.reserve(kEightRoutes);
    sources.reserve(kEightRoutes);
    for (std::size_t index{}; index < kEightRoutes; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        const std::shared_ptr<tests::MockPushSource> source{makePushSource(clip.m_info)};
        ASSERT_NE(session, nullptr);
        ASSERT_TRUE(session->openWithSource(source).ok());
        ASSERT_TRUE(session->start().ok());
        session->setDecodeTierPolicy(DecodeTierPolicy::LockSuspended);
        sessions.push_back(session);
        sources.push_back(source);
        if (index == 0U)
            break;
    }
    ASSERT_EQ(runtime.stats().visibleSessions, kOneRoute);
    for (std::size_t index{}; index < kPacketProbeCount; ++index)
    {
        MediaPacket packet{tests::makeTestPacket(kSmallPacketBytes, index == 0U, 1U, static_cast<double>(index) * kPacketDurationSec)};
        packet.durationSec = kPacketDurationSec;
        sources.front()->emit(std::move(packet));
    }
    const PlaybackSessionStats oneRoute{sessions.front()->stats()};
    std::cout << "playingOneRouteQueueItems=" << oneRoute.queuedPacketItems << '\n';
    EXPECT_EQ(oneRoute.queuedPacketItems, kPacketProbeCount);

    for (std::size_t index{1U}; index < kEightRoutes; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        const std::shared_ptr<tests::MockPushSource> source{makePushSource(clip.m_info)};
        ASSERT_NE(session, nullptr);
        ASSERT_TRUE(session->openWithSource(source).ok());
        ASSERT_TRUE(session->start().ok());
        session->setDecodeTierPolicy(DecodeTierPolicy::LockSuspended);
        sessions.push_back(session);
        sources.push_back(source);
    }
    ASSERT_EQ(runtime.stats().visibleSessions, kEightRoutes);
    for (std::size_t index{}; index < kQueueProbeCount; ++index)
    {
        MediaPacket packet{tests::makeTestPacket(kSmallPacketBytes, index == 0U, 1U, kEightRoutesStartSec + static_cast<double>(index) * kPacketDurationSec)};
        packet.durationSec = kPacketDurationSec;
        sources.front()->emit(std::move(packet));
    }
    const PlaybackSessionStats eightRoutes{sessions.front()->stats()};
    std::cout << "playingEightRoutesQueueItems=" << eightRoutes.queuedPacketItems << '\n';
    EXPECT_LE(eightRoutes.queuedPacketItems, kEightRoutePacketLimit);
    EXPECT_GT(eightRoutes.droppedOverflowPackets, 0U);
}

TEST(ResourceMonitorTest, VideoEofWithActiveAudioDoesNotTriggerLocalLagRescue)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->open(stage_b::samplePath()).ok());
    session->setDecodeTierPolicy(DecodeTierPolicy::Auto);
    ASSERT_TRUE(session->start().ok());
    ASSERT_TRUE(session->seek(kSeekNearEndSec).ok());
    stage_b::playFor(kLagWindow, [&session](double now) { session->pollDueFrame(now); });
    const PlaybackSessionStats stats{session->stats()};
    const EngineRuntimeStats runtimeStats{runtime.stats()};
    std::cout << "videoEofTailTier=" << static_cast<int>(stats.decodeTier)
              << " degradedSessionCount=" << runtimeStats.degradedSessionCount << '\n';
    EXPECT_EQ(stats.decodeTier, DecodeTier::Full);
    EXPECT_EQ(runtimeStats.degradedSessionCount, 0U);
}

TEST(ResourceMonitorTest, PausedFocusDoesNotStealHwSlotAndIdleHolderYieldsToPlayingFocus)
{
    EngineRuntimeConfig config{};
    config.maxHwDecodeSessions = static_cast<uint32_t>(kTwoHwSlots);
    config.enableZeroCopy = false;
    config.hwDecodePreference = HwDecodePreference::Auto;
    EngineRuntime runtime{config};
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    sessions.reserve(kThreeSessions);
    for (std::size_t index{}; index < kThreeSessions; ++index)
    {
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_NE(session, nullptr);
        ASSERT_TRUE(session->open(stage_b::samplePath()).ok());
        session->setPriority(DecodePriority::Normal);
        ASSERT_TRUE(session->start().ok());
        sessions.push_back(session);
    }
    stage_b::playFor(kWarmup, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    const EngineRuntimeStats initial{runtime.stats()};
    if (initial.activeHwSessions == 0U)
        GTEST_SKIP() << "No hardware decoder is available";
    ASSERT_EQ(initial.activeHwSessions, static_cast<uint32_t>(kTwoHwSlots));
    std::optional<std::size_t> swIndex{};
    for (std::size_t index{}; index < sessions.size(); ++index)
    {
        const HwDecodeTelemetry telemetry{sessions[index]->hwDecodeTelemetry()};
        if (telemetry.state == HwDecodeState::SwFallbackActive && telemetry.rejectedOverCapacity > 0U)
        {
            swIndex = index;
            break;
        }
    }
    ASSERT_TRUE(swIndex.has_value());
    sessions[*swIndex]->setPriority(DecodePriority::High);
    ASSERT_TRUE(sessions[*swIndex]->pause().ok());
    stage_b::playFor(kWarmup, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    EXPECT_EQ(runtime.stats().activeHwSessions, static_cast<uint32_t>(kTwoHwSlots));
    EXPECT_EQ(sessions[*swIndex]->hwDecodeTelemetry().state, HwDecodeState::SwFallbackActive);
    for (std::size_t index{}; index < sessions.size(); ++index)
    {
        if (index != *swIndex)
        {
            ASSERT_TRUE(sessions[index]->pause().ok());
            break;
        }
    }
    ASSERT_TRUE(sessions[*swIndex]->resume().ok());
    stage_b::playFor(kFocusPromotionWindow, [&sessions](double now) {
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            session->pollDueFrame(now);
    });
    EXPECT_EQ(runtime.stats().activeHwSessions, static_cast<uint32_t>(kTwoHwSlots));
    EXPECT_EQ(sessions[*swIndex]->hwDecodeTelemetry().state, HwDecodeState::HwActive);

    const std::shared_ptr<PlaybackSession> keySession{runtime.createSession()};
    ASSERT_NE(keySession, nullptr);
    ASSERT_TRUE(keySession->open(stage_b::samplePath()).ok());
    keySession->setDecodeTierPolicy(DecodeTierPolicy::LockKeyFrameOnly);
    ASSERT_TRUE(keySession->start().ok());
    ASSERT_TRUE(keySession->pause().ok());
    keySession->setDecodeTierPolicy(DecodeTierPolicy::Auto);
    ASSERT_TRUE(keySession->resume().ok());
    stage_b::playFor(kShortPlayback, [&keySession](double now) { keySession->pollDueFrame(now); });
    EXPECT_EQ(keySession->stats().decodeTier, DecodeTier::Full);
    EXPECT_TRUE(keySession->stats().presentedVideoFrames > 0U);
}

} // namespace

