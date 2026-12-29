#include "integration/stage_b_media.h"
#include "integration/stage_b_audio.h"
#include <mymedia/base/bounded_packet_queue.h>
#include <algorithm>
#if defined(_WIN32) && defined(MYMEDIA_TEST_QT6)
#include "host_d3d11.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
constexpr std::size_t kRouteCount{16};
constexpr uint32_t kHardwareBudget{8};
constexpr uint32_t kHandoffSlots{1U};
constexpr std::size_t kThreadLimit{28};
constexpr uint64_t kWorkingSetLimit{static_cast<uint64_t>(1.2 * 1024 * mymedia::base::kBytesPerMiB)};
constexpr uint64_t kPriorSuiteFootprint{350ULL * mymedia::base::kBytesPerMiB};
constexpr SIZE_T kTrimWorkingSet{static_cast<SIZE_T>(-1)};
constexpr auto kWarmup{1s};
constexpr auto kHalfWindow{1600ms};
constexpr auto kSamplePeriod{100ms};

std::size_t processThreadCount()
{
    const HANDLE snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)};
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0U;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    std::size_t total{};
    const DWORD pid{GetCurrentProcessId()};
    if (Thread32First(snapshot, &entry))
    {
        do
        {
            if (entry.th32OwnerProcessID == pid)
                ++total;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return total;
}

TEST(StageBStressTest, SixteenRoutesHwBudgetAndAudioRouterSteadyStress)
{
    const HANDLE process{GetCurrentProcess()};
    PROCESS_MEMORY_COUNTERS memory{};
    ASSERT_NE(GetProcessMemoryInfo(process, &memory, sizeof(memory)), FALSE) << GetLastError();
    const SIZE_T entryBytes{memory.WorkingSetSize};
    // Earlier multi-route tests can leave hundreds of MiB resident in this process.
    // Trim once before any device or runtime exists. All peak samples remain absolute.
    if (entryBytes >= kPriorSuiteFootprint)
    {
        ASSERT_NE(SetProcessWorkingSetSize(process, kTrimWorkingSet, kTrimWorkingSet), FALSE) << GetLastError();
        ASSERT_NE(GetProcessMemoryInfo(process, &memory, sizeof(memory)), FALSE) << GetLastError();
    }
    std::cout << "[B4] entryMiB=" << static_cast<double>(entryBytes) / mymedia::base::kBytesPerMiB
              << " preRuntimeMiB=" << static_cast<double>(memory.WorkingSetSize) / mymedia::base::kBytesPerMiB
              << std::endl;
    const std::size_t baseline{processThreadCount()};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    mymedia::audio_sdl::SdlAudioDevice device{};
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    EngineRuntimeConfig config{};
    config.maxHwDecodeSessions = kHardwareBudget;
    config.hwDecodePreference = HwDecodePreference::Auto;
    EngineRuntime runtime{config};
    runtime.configureHostD3D11Device(host.nativeDevice(), host.nativeContext(), host.adapterLuid());
    ASSERT_TRUE(runtime.attachAudioDevice(&device).ok());
    AudioRouter& router{*runtime.audioRouter()};
    router.setMixMode(AudioMixMode::FocusOnly);
    std::array<stage_b::Session, kRouteCount> routes{};
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, routes));
    routes.front()->setPriority(DecodePriority::High);
    routes.front()->setAudioAudible(true);
    ASSERT_TRUE(router.start().ok());
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(routes));

    std::array<unsigned, kRouteCount> presented{};
    std::array<unsigned, kRouteCount> gpu{};
    const auto poll = [&](double now) {
        for (std::size_t index{}; index < routes.size(); ++index)
        {
            const PolledVideoFrame frame{routes[index]->pollDueFrame(now)};
            if (frame.result == FramePollResult::FrameReady)
            {
                ++presented[index];
                if (frame.hasGpuFrame())
                    ++gpu[index];
            }
        }
    };
    stage_b::playFor(kWarmup, poll);
    const AudioRouterStats warm{router.stats()};
    EXPECT_EQ(routes.front()->stats().audioState, AudioActivationState::Active);
    EXPECT_EQ(warm.audibleTrackCount, 1U);
    presented.fill(0U);
    gpu.fill(0U);
    std::size_t peakThreads{};
    uint64_t peakBytes{};
    uint32_t minHw{kHardwareBudget};
    uint32_t maxHw{};
    stage_b::Clock::time_point nextSample{};
    const auto tick = [&](double now) {
        poll(now);
        if (stage_b::Clock::now() < nextSample)
            return;
        nextSample = stage_b::Clock::now() + kSamplePeriod;
        const EngineRuntimeStats stats{runtime.stats()};
        peakBytes = std::max(peakBytes, stats.processWorkingSetBytes);
        peakThreads = std::max(peakThreads, processThreadCount());
        minHw = std::min(minHw, stats.activeHwSessions);
        maxHw = std::max(maxHw, stats.activeHwSessions);
    };
    const stage_b::Clock::time_point start{stage_b::Clock::now()};
    stage_b::playFor(kHalfWindow, tick);
    const std::array<unsigned, kRouteCount> middle{presented};
    ASSERT_EQ(routes.front()->hwDecodeTelemetry().state, HwDecodeState::HwActive);
    ASSERT_EQ(routes.back()->hwDecodeTelemetry().state, HwDecodeState::SwFallbackActive);
    ASSERT_EQ(runtime.stats().activeHwSessions, kHardwareBudget);
    routes.front()->setPriority(DecodePriority::Normal);
    routes.front()->setAudioAudible(false);
    routes.back()->setPriority(DecodePriority::High);
    routes.back()->setAudioAudible(true);
    stage_b::playFor(kHalfWindow, tick);
    const double elapsed{std::chrono::duration<double>{stage_b::Clock::now() - start}.count()};
    const AudioRouterStats end{router.stats()};
    const PlaybackSessionStats focus{routes.back()->stats()};
    std::size_t progressed{};
    std::size_t hardware{};
    std::size_t software{};
    std::cout << "[B4] presented before/after focus";
    for (std::size_t index{}; index < routes.size(); ++index)
    {
        SCOPED_TRACE(index);
        const stage_b::Session& route{routes[index]};
        const HwDecodeTelemetry hw{route->hwDecodeTelemetry()};
        std::cout << " " << middle[index] << "/" << presented[index] - middle[index];
        if (middle[index] && presented[index] > middle[index])
            ++progressed;
        EXPECT_TRUE(route->status().ok()) << route->status().message;
        EXPECT_EQ(route->state(), PlayerState::Playing);
        if (hw.state == HwDecodeState::HwActive)
        {
            ++hardware;
            EXPECT_GT(hw.hwFramesDecoded, 0U);
            EXPECT_GT(gpu[index], 0U);
        }
        else
        {
            ++software;
            EXPECT_EQ(hw.state, HwDecodeState::SwFallbackActive);
            EXPECT_GT(hw.swFramesDecoded, 0U);
            EXPECT_GT(hw.rejectedOverCapacity, 0U);
        }
    }
    std::cout << "\n[B4] adapter=" << host.adapterName().toStdString() << " seconds=" << elapsed
              << " progressed=" << progressed << " HW=" << hardware << " SW=" << software
              << " HWrange=" << minHw << "-" << maxHw << " threadsBase=" << baseline << " peakThreads=" << peakThreads
              << " peakMiB=" << static_cast<double>(peakBytes) / mymedia::base::kBytesPerMiB
              << " callbacks=" << end.callbackCount - warm.callbackCount << " p99_us=" << end.callbackDurationP99Us
              << " warmUnderruns=" << warm.underrunCount << " steadyUnderruns=" << end.underrunCount - warm.underrunCount
              << " focusAudioFrames=" << focus.decodedAudioFrames << " audible=" << end.audibleTrackCount << std::endl;
    EXPECT_EQ(routes.back()->hwDecodeTelemetry().state, HwDecodeState::HwActive);
    EXPECT_GT(gpu.back(), 0U);
    EXPECT_EQ(progressed, kRouteCount);
    EXPECT_EQ(hardware, kHardwareBudget);
    EXPECT_EQ(software, kRouteCount - kHardwareBudget);
    // One slot can be free until the focused decoder reaches its next IDR.
    EXPECT_GE(minHw, kHardwareBudget - kHandoffSlots);
    EXPECT_EQ(runtime.stats().activeHwSessions, kHardwareBudget);
    EXPECT_EQ(maxHw, kHardwareBudget);
    EXPECT_EQ(focus.audioState, AudioActivationState::Active);
    EXPECT_GT(focus.decodedAudioFrames, 0U);
    EXPECT_EQ(end.audibleTrackCount, 1U);
    EXPECT_GT(end.callbackCount, warm.callbackCount);
    EXPECT_LT(end.callbackDurationP99Us, stage_b::kCallbackLimitUs);
    EXPECT_EQ(end.underrunCount, warm.underrunCount);
    EXPECT_GT(peakThreads, 0U);
    EXPECT_LE(peakThreads, kThreadLimit);
    EXPECT_GT(peakBytes, 0U);
    EXPECT_LE(peakBytes, kWorkingSetLimit);
    runtime.shutdown();
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
    EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
}
} // namespace
#endif
