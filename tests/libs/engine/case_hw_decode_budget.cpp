#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>

#if defined(AVCODEC_AVCODEC_H) || defined(AVFORMAT_AVFORMAT_H) || defined(AVUTIL_AVUTIL_H) || \
    defined(AVUTIL_FRAME_H) || defined(AVUTIL_HWCONTEXT_H) || defined(AVUTIL_HWCONTEXT_D3D11VA_H) || \
    defined(LIBAVCODEC_VERSION_MAJOR) || defined(LIBAVUTIL_VERSION_MAJOR) || defined(LIBAVFORMAT_VERSION_MAJOR) || \
    defined(__d3d11_h__) || defined(__D3D11_H__) || defined(D3D11_SDK_VERSION) || defined(__ID3D11Device_INTERFACE_DEFINED__) || \
    defined(__dxgi_h__) || defined(__DXGI_H__) || defined(__IDXGIAdapter_INTERFACE_DEFINED__) || defined(DXGI_ERROR_DEVICE_REMOVED)
#error Public engine headers must not expose FFmpeg, D3D11 or DXGI
#endif

#include "integration/stage_b_media.h"
#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
#include "host_d3d11.h"
#endif
#include <cmath>
#include <future>

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
using stage_b::Session;
using stage_b::Clock;
constexpr uint32_t kDpb{16};
constexpr uint32_t kReorder{4};
constexpr uint32_t kDenseDisplay{2};
constexpr uint32_t kDeferredRelease{2};
constexpr uint32_t kMargin{2};
constexpr uint32_t kDefaultPool{26};
constexpr uint32_t kDensePool{26};
constexpr uint32_t kCapacity{64};
constexpr uint32_t kTwoSlots{2};
constexpr uint32_t kSingleSlot{1};
constexpr std::size_t kFourRoutes{4};
constexpr std::size_t kTwoRoutes{2};
constexpr auto kSampleWindow{800ms};
constexpr auto kBeforeHide{200ms};
constexpr auto kUpgradeWindow{1300ms};
constexpr auto kDrainTimeout{std::chrono::seconds{stage_b::kClipSeconds} + 2s};
constexpr double kIdrIntervalSec{static_cast<double>(stage_b::kGopFrames) / stage_b::kFps};
constexpr double kFrameSec{1.0 / stage_b::kFps};
constexpr unsigned kMinimumFrames{5};

TEST(HwDecodeBudgetTest, SurfacePoolFormulaAndPublicHeaderIsolation)
{
    static_assert(computeHwSurfacePoolSize() == kDefaultPool);
    EXPECT_EQ(computeHwSurfacePoolSize(kDpb, kReorder, kDenseDisplay, kDeferredRelease, kMargin), kDensePool);
    EXPECT_EQ(computeHwSurfacePoolSize(kCapacity, kReorder, kDenseDisplay, kDeferredRelease, kMargin), kCapacity);
    EXPECT_EQ(computeHwSurfacePoolSize(std::numeric_limits<uint32_t>::max()), kCapacity);
    EXPECT_EQ(computeCopyOutDpbPoolSize(0U), kMinDecodeDpbPoolSize);
    EXPECT_EQ(computeCopyOutDpbPoolSize(kDpb), kDpb + kDecodeDpbSafetyMargin);
    EXPECT_EQ(computeCopyOutDpbPoolSize(std::numeric_limits<uint32_t>::max()), kCapacity);
}

#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
EngineRuntimeConfig budget(uint32_t slotsAvailable)
{
    EngineRuntimeConfig config{};
    config.maxHwDecodeSessions = slotsAvailable;
    config.hwDecodePreference = HwDecodePreference::Auto;
    return config;
}

void attachHost(HostD3D11Device& host, EngineRuntime& runtime)
{
    std::cout << "[B1] adapter=" << host.adapterName().toStdString() << std::endl;
    runtime.configureHostD3D11Device(host.nativeDevice(), host.nativeContext(), host.adapterLuid());
}

void checkHardware(const Session& route)
{
    const HwDecodeTelemetry hw{route->hwDecodeTelemetry()};
    EXPECT_EQ(hw.state, HwDecodeState::HwActive) << hw.fallbackReason;
    EXPECT_EQ(hw.actualMode, GpuInteropMode::ZeroCopyD3D11);
    EXPECT_GT(hw.hwFramesDecoded, 0U);
}

TEST(HwDecodeBudgetTest, PausingAfterPlayingSeekDoesNotPinAnUnpolledGpuFrame)
{
    constexpr double kPlayingTargetSec{2.0};
    constexpr double kPausedTargetSec{3.0};
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    EngineRuntime runtime{budget(kSingleSlot)};
    ASSERT_NO_FATAL_FAILURE(attachHost(host, runtime));
    const Session session{runtime.createSession()};
    ASSERT_TRUE(session);
    ASSERT_TRUE(session->open(stage_b::samplePath()).ok());
    ASSERT_TRUE(session->start().ok());
    const Clock::time_point deadline{Clock::now() + kUpgradeWindow};
    while (!session->stats().presentedVideoFrames && Clock::now() < deadline)
    {
        session->pollDueFrame(stage_b::nowSec());
        std::this_thread::sleep_for(stage_b::kPollInterval);
    }
    ASSERT_GT(session->stats().presentedVideoFrames, 0U);
    checkHardware(session);
    ASSERT_TRUE(session->seek(kPlayingTargetSec).ok());
    ASSERT_TRUE(session->pause().ok());
    // No UI poll consumes an in-flight playing seek once pause has won.
    std::this_thread::sleep_for(kBeforeHide);
    EXPECT_EQ(runtime.outstandingLeases(), 0U);
    EXPECT_EQ(session->pollDueFrame(stage_b::nowSec()).result, FramePollResult::NoChange);

    ASSERT_TRUE(session->seek(kPausedTargetSec).ok());
    const StreamEpoch epoch{session->stats().streamEpoch};
    const Clock::time_point landingDeadline{Clock::now() + kUpgradeWindow};
    PolledVideoFrame frame{};
    while (!frame.hasGpuFrame() && Clock::now() < landingDeadline)
    {
        frame = session->pollDueFrame(stage_b::nowSec());
        std::this_thread::sleep_for(stage_b::kPollInterval);
    }
    ASSERT_TRUE(frame.hasGpuFrame());
    EXPECT_EQ(frame.frame.epoch, epoch);
    EXPECT_NEAR(frame.frame.ptsSec, kPausedTargetSec, kFrameSec);
    frame = {};
    EXPECT_EQ(runtime.outstandingLeases(), 0U);
}

TEST(HwDecodeBudgetTest, HwBudgetCapsActiveSessionsAndFallsBackCleanlyToSw)
{
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    EngineRuntime runtime{budget(kTwoSlots)};
    ASSERT_NO_FATAL_FAILURE(attachHost(host, runtime));
    std::array<Session, kFourRoutes> routes{};
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, routes));
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(routes));
    std::array<unsigned, kFourRoutes> presented{};
    std::array<PolledVideoFrame, kTwoSlots> held{};
    const auto poll = [&](double now) {
        for (std::size_t index{}; index < routes.size(); ++index)
        {
            PolledVideoFrame frame{routes[index]->pollDueFrame(now)};
            if (frame.result != FramePollResult::FrameReady)
                continue;
            ++presented[index];
            if (index < held.size() && frame.hasGpuFrame())
                held[index] = std::move(frame);
        }
    };
    stage_b::playFor(kSampleWindow, poll);
    std::cout << "[B1] activeHW=" << runtime.stats().activeHwSessions << std::endl;
    EXPECT_EQ(runtime.stats().activeHwSessions, kTwoSlots);
    for (std::size_t index{}; index < routes.size(); ++index)
    {
        SCOPED_TRACE(index);
        const Session& route{routes[index]};
        const HwDecodeTelemetry hw{route->hwDecodeTelemetry()};
        std::cout << "[B1] route=" << index << " presented=" << presented[index] << " hw=" << hw.hwFramesDecoded
                  << " sw=" << hw.swFramesDecoded << " peak=" << hw.peakActiveHwSessions
                  << " rejected=" << hw.rejectedOverCapacity << " leases=" << hw.outstandingLeases
                  << " reason=" << hw.fallbackReason << std::endl;
        EXPECT_TRUE(route->status().ok()) << route->status().message;
        EXPECT_GE(presented[index], kMinimumFrames);
        if (index < held.size())
        {
            checkHardware(route);
            EXPECT_EQ(hw.peakActiveHwSessions, kTwoSlots);
            EXPECT_TRUE(held[index].hasGpuFrame());
            EXPECT_GT(hw.outstandingLeases, 0U);
        }
        else
        {
            EXPECT_EQ(hw.state, HwDecodeState::SwFallbackActive);
            EXPECT_GE(hw.rejectedOverCapacity, 1U);
            EXPECT_GT(hw.swFramesDecoded, 0U);
        }
    }

    // The device counts queued surfaces too. Drain every decoder before releasing the last two client leases.
    const Clock::time_point deadline{Clock::now() + kDrainTimeout};
    while ((held.front().hasGpuFrame() || held.back().hasGpuFrame()) && Clock::now() < deadline)
    {
        if (routes.front()->isFinished() && routes[1]->isFinished())
            break;
        poll(stage_b::nowSec());
        std::this_thread::sleep_for(stage_b::kPollInterval);
    }
    const uint32_t before{routes.front()->hwDecodeTelemetry().outstandingLeases};
    held.front() = {};
    const uint32_t remaining{routes[1]->hwDecodeTelemetry().outstandingLeases};
    held.back() = {};
    const uint32_t after{routes.front()->hwDecodeTelemetry().outstandingLeases};
    std::cout << "[B1] leases=" << before << " -> " << remaining << " -> " << after << std::endl;
    EXPECT_EQ(before, kTwoSlots);
    EXPECT_EQ(remaining, kSingleSlot);
    EXPECT_EQ(after, 0U);
}

TEST(HwDecodeBudgetTest, HiddenPaneReleasesHwSlotAndFallbackRouteUpgradesOnNextIdr)
{
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    EngineRuntime runtime{budget(kSingleSlot)};
    ASSERT_NO_FATAL_FAILURE(attachHost(host, runtime));
    std::array<Session, kTwoRoutes> routes{};
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, routes));
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(routes));
    const Session& first{routes.front()};
    const Session& second{routes.back()};
    double lastPts{kInvalidPts};
    stage_b::playFor(kBeforeHide, [&](double now) {
        first->pollDueFrame(now);
        const PolledVideoFrame frame{second->pollDueFrame(now)};
        if (frame.result == FramePollResult::FrameReady)
            lastPts = frame.frame.ptsSec;
    });
    checkHardware(first);
    EXPECT_EQ(runtime.stats().activeHwSessions, kSingleSlot);
    EXPECT_EQ(second->hwDecodeTelemetry().state, HwDecodeState::SwFallbackActive);
    EXPECT_GT(second->hwDecodeTelemetry().swFramesDecoded, 0U);
    EXPECT_TRUE(std::isfinite(lastPts));
    // Hold the Control queue behind a bounded barrier to distinguish asynchronous
    // retirement from a synchronous hide that happens to complete quickly.
    struct RetirementBarrier
    {
        std::promise<void> m_entered{};
        std::shared_future<void> m_release{};
        ~RetirementBarrier()
        {
            m_entered.set_value();
            m_release.wait_for(kUpgradeWindow);
        }
    };
    std::promise<void> release{};
    auto barrier{std::make_shared<RetirementBarrier>()};
    barrier->m_release = release.get_future().share();
    std::future<void> entered{barrier->m_entered.get_future()};
    runtime.retireVideoBuffer(std::move(barrier));
    ASSERT_EQ(entered.wait_for(kUpgradeWindow), std::future_status::ready);
    ASSERT_GT(first->hwDecodeTelemetry().outstandingLeases, 0U);
    const Clock::time_point hideStart{Clock::now()};
    first->setVisible(false);
    const Clock::duration hideElapsed{Clock::now() - hideStart};
    EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
    EXPECT_FALSE(first->stats().visible);
    EXPECT_LT(hideElapsed, kBeforeHide);
    EXPECT_FALSE(runtime.drainRetiredVideoBuffers(0ms));
    const uint32_t pending{first->hwDecodeTelemetry().outstandingLeases};
    EXPECT_GT(pending, 0U);
    release.set_value();
    ASSERT_TRUE(runtime.drainRetiredVideoBuffers(kDefaultRetirementDrainTimeoutMs));
    EXPECT_EQ(first->hwDecodeTelemetry().outstandingLeases, 0U);
    std::cout << "[B1] hideUs=" << std::chrono::duration_cast<std::chrono::microseconds>(hideElapsed).count()
              << " pending=" << pending << std::endl;
    std::cout << "[B1] hidden leases=" << first->hwDecodeTelemetry().outstandingLeases
              << " slots=" << runtime.stats().activeHwSessions << " lastSW=" << lastPts << std::endl;
    second->setPriority(DecodePriority::High);
    const double nextIdr{(std::floor(lastPts / kIdrIntervalSec) + 1.0) * kIdrIntervalSec};
    double firstGpuPts{kInvalidPts};
    double maxGap{};
    unsigned presented{};
    stage_b::playFor(kUpgradeWindow, [&](double now) {
        const PolledVideoFrame frame{second->pollDueFrame(now)};
        if (frame.result != FramePollResult::FrameReady)
            return;
        ++presented;
        const double pts{frame.frame.ptsSec};
        EXPECT_GT(pts, lastPts);
        maxGap = std::max(maxGap, pts - lastPts);
        lastPts = pts;
        if (!std::isfinite(firstGpuPts) && frame.hasGpuFrame())
            firstGpuPts = pts;
    });
    std::cout << "[B1] nextIDR=" << nextIdr << " firstGPU=" << firstGpuPts << " lastPTS=" << lastPts
              << " frames=" << presented << " maxGap=" << maxGap << " slots=" << runtime.stats().activeHwSessions << std::endl;
    EXPECT_GE(presented, kMinimumFrames);
    EXPECT_GT(lastPts, nextIdr);
    EXPECT_LT(maxGap, kIdrIntervalSec);
    EXPECT_NEAR(firstGpuPts, nextIdr, kFrameSec);
    EXPECT_TRUE(first->status().ok()) << first->status().message;
    EXPECT_TRUE(second->status().ok()) << second->status().message;
    checkHardware(second);
    EXPECT_EQ(runtime.stats().activeHwSessions, kSingleSlot);
}

TEST(HwDecodeBudgetTest, FocusPriorityChangeDoesNotTearDownExistingHwContext)
{
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    EngineRuntime runtime{budget(kSingleSlot)};
    ASSERT_NO_FATAL_FAILURE(attachHost(host, runtime));
    std::array<Session, kSingleSlot> routes{};
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, routes));
    const Session& route{routes.front()};
    route->setPriority(DecodePriority::Normal);
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(routes));
    stage_b::playFor(kBeforeHide, [&](double now) { route->pollDueFrame(now); });
    checkHardware(route);
    const HwDecodeTelemetry initial{route->hwDecodeTelemetry()};
    const StreamEpoch epoch{route->stats().streamEpoch};
    for (const DecodePriority priority : {DecodePriority::High, DecodePriority::Normal})
    {
        const uint64_t previous{route->hwDecodeTelemetry().hwFramesDecoded};
        route->setPriority(priority);
        bool stayedActive{true};
        unsigned gpuFrames{};
        stage_b::playFor(kSampleWindow, [&](double now) {
            const HwDecodeTelemetry hw{route->hwDecodeTelemetry()};
            stayedActive = stayedActive && hw.state == HwDecodeState::HwActive && hw.hwFramesDecoded >= previous
                           && hw.hwFallbackCount == initial.hwFallbackCount && runtime.stats().activeHwSessions == kSingleSlot;
            if (route->pollDueFrame(now).hasGpuFrame())
                ++gpuFrames;
        });
        std::cout << "[B1] focus GPU frames=" << gpuFrames << " fallbacks=" << route->hwDecodeTelemetry().hwFallbackCount << std::endl;
        EXPECT_TRUE(stayedActive);
        EXPECT_EQ(route->stats().streamEpoch, epoch);
        EXPECT_GT(route->hwDecodeTelemetry().hwFramesDecoded, previous);
        EXPECT_GE(gpuFrames, kMinimumFrames);
        EXPECT_TRUE(route->status().ok()) << route->status().message;
    }
}
#endif
} // namespace
