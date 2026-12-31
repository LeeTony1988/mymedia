#include <SDL2/SDL.h>
#include <type_traits>
#include <gtest/gtest.h>
#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <mymedia/base/status.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using mymedia::audio_sdl::SdlAudioOutput;
using mymedia::engine::AudioActivationState;
using mymedia::engine::DecodePriority;
using mymedia::engine::DecodeTier;
using mymedia::engine::EngineRuntime;
using mymedia::engine::EngineRuntimeConfig;
using mymedia::engine::FramePollResult;
using mymedia::engine::PlaybackSession;
using mymedia::engine::PlaybackSessionStats;
using mymedia::engine::PlayerState;
using mymedia::engine::PolledVideoFrame;
using mymedia::engine::SeekMode;
using mymedia::engine::StreamEpoch;
using mymedia::engine::kInitialEpoch;
using mymedia::engine::kInvalidEpoch;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr int kClipWidth{320};
constexpr int kClipHeight{180};
constexpr int kClipFps{30};
constexpr int kClipGopFrames{15};
constexpr int kAudioSampleRate{44100};
constexpr int kAudioFrequency{440};
constexpr int kSeekClipDurationSec{3};
constexpr int kLongClipDurationSec{8};
constexpr char kSeekClipName[]{"epoch_fence_seek.mp4"};
constexpr char kLongClipName[]{"epoch_fence_long.mp4"};

constexpr std::size_t kTinyDemuxWorkers{2U};
constexpr std::size_t kTinyHwWorkers{2U};
constexpr std::size_t kTinySwWorkers{2U};
constexpr std::size_t kSeekSessionCount{16U};
constexpr std::chrono::milliseconds kSeekWindow{1500ms};
constexpr std::chrono::milliseconds kSeekInterval{20ms};
constexpr std::chrono::milliseconds kPollTickInterval{16ms};
constexpr std::chrono::milliseconds kOpenTimeoutBudget{15000ms};
constexpr std::chrono::milliseconds kCloseTimeoutBudget{5000ms};
constexpr std::size_t kMinimumSeeksPerRoute{8U};
constexpr std::size_t kMinimumAlternatingCount{4U};
constexpr double kSeekMinTargetSec{0.15};
constexpr double kSeekMaxTargetSec{2.6};
constexpr double kSettleTimeoutSec{5.0};
constexpr uint32_t kRandomSeedBase{0x5EED0000U};
constexpr double kMillisecondsPerSecond{1000.0};

constexpr std::size_t kStablePresentedTarget{5U};
constexpr std::size_t kResumePresentedTarget{5U};
constexpr std::chrono::milliseconds kStablePollTimeout{5000ms};
constexpr std::chrono::milliseconds kHiddenObservation{400ms};
constexpr std::chrono::milliseconds kHiddenSettle{20ms};
constexpr std::chrono::milliseconds kResumePollTimeout{8000ms};

constexpr std::chrono::milliseconds kDormantObservation{600ms};
constexpr std::chrono::milliseconds kAudioActivationTimeout{5000ms};
constexpr std::size_t kMinDormantPresentedFrames{5U};
constexpr int kSdlAudioInitSuccess{0};

std::string buildClipCommand(const fs::path& output, int durationSec)
{
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\" -nostdin -v error -y -f lavfi -i \"testsrc2=size="
        + std::to_string(kClipWidth) + "x" + std::to_string(kClipHeight) + ":rate=" + std::to_string(kClipFps)
        + ":duration=" + std::to_string(durationSec) + "\" -f lavfi -i \"sine=frequency=" + std::to_string(kAudioFrequency)
        + ":sample_rate=" + std::to_string(kAudioSampleRate) + ":duration=" + std::to_string(durationSec)
        + "\" -map 0:v -map 1:a -c:v libx264 -preset ultrafast -g " + std::to_string(kClipGopFrames)
        + " -bf 0 -pix_fmt yuv420p -c:a aac \"" + output.string() + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    return command;
}

double steadyNowSeconds()
{
    return std::chrono::duration<double>{Clock::now().time_since_epoch()}.count();
}

class EpochFenceTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        m_directory = fs::path{MYMEDIA_TEST_TEMP_DIR} / ("epoch-fence-" + std::to_string(Clock::now().time_since_epoch().count()));
        ASSERT_TRUE(fs::create_directory(m_directory));
        m_seekClip = (m_directory / kSeekClipName).string();
        m_longClip = (m_directory / kLongClipName).string();
        ASSERT_EQ(std::system(buildClipCommand(m_seekClip, kSeekClipDurationSec).c_str()), 0);
        ASSERT_EQ(std::system(buildClipCommand(m_longClip, kLongClipDurationSec).c_str()), 0);
    }

    static void TearDownTestSuite()
    {
        std::error_code error{};
        if (!m_seekClip.empty())
            fs::remove(m_seekClip, error);
        if (!m_longClip.empty())
            fs::remove(m_longClip, error);
        if (!m_directory.empty())
            fs::remove(m_directory, error);
    }

    struct RouteProgress
    {
        std::atomic<StreamEpoch> m_completedEpoch{kInvalidEpoch};
        std::atomic<std::size_t> m_seekCount{0U};
        std::atomic<std::size_t> m_accurateCount{0U};
        std::atomic<std::size_t> m_keyFrameCount{0U};
    };

    struct SdlAudioGuard
    {
        bool m_initialized{false};

        SdlAudioGuard()
        {
            SDL_SetMainReady();
            SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
            m_initialized = SDL_Init(SDL_INIT_AUDIO) == kSdlAudioInitSuccess;
        }

        ~SdlAudioGuard()
        {
            if (m_initialized)
                SDL_Quit();
        }

        SdlAudioGuard(const SdlAudioGuard&) = delete;
        SdlAudioGuard& operator=(const SdlAudioGuard&) = delete;
    };

    static inline fs::path m_directory{};
    static inline std::string m_seekClip{};
    static inline std::string m_longClip{};
};

TEST_F(EpochFenceTest, ConcurrentRandomSeeksOnTinyWorkerPoolNeverDeadlock)
{
    EngineRuntimeConfig config{};
    config.minDemuxWorkers = kTinyDemuxWorkers;
    config.hwDecodeWorkers = kTinyHwWorkers;
    config.swDecodeWorkers = kTinySwWorkers;
    EngineRuntime runtime{config};

    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    sessions.reserve(kSeekSessionCount);
    for (std::size_t index{0}; index < kSeekSessionCount; ++index)
    {
        std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_NE(session, nullptr) << "route=" << index;
        sessions.push_back(std::move(session));
    }

    std::atomic<std::size_t> openFailures{0U};
    std::mutex failureMutex{};
    std::string failureDetail{};
    const auto recordFailure = [&](const std::string& detail) {
        std::lock_guard lock{failureMutex};
        if (failureDetail.empty())
            failureDetail = detail;
    };

    const Clock::time_point openStart{Clock::now()};
    {
        std::vector<std::thread> openThreads{};
        openThreads.reserve(kSeekSessionCount);
        for (std::size_t index{0}; index < kSeekSessionCount; ++index)
        {
            openThreads.emplace_back([&, index] {
                const mymedia::base::Status openStatus{sessions[index]->open(m_longClip, nullptr, nullptr)};
                if (!openStatus.ok())
                {
                    openFailures.fetch_add(1U, std::memory_order_acq_rel);
                    recordFailure("open failed route=" + std::to_string(index) + " " + openStatus.message);
                    return;
                }
                const mymedia::base::Status startStatus{sessions[index]->start()};
                if (!startStatus.ok())
                {
                    openFailures.fetch_add(1U, std::memory_order_acq_rel);
                    recordFailure("start failed route=" + std::to_string(index) + " " + startStatus.message);
                }
            });
        }
        for (std::thread& thread : openThreads)
            thread.join();
    }
    const double openElapsedMs{std::chrono::duration<double, std::milli>(Clock::now() - openStart).count()};
    ASSERT_EQ(openFailures.load(), 0U) << failureDetail;
    EXPECT_LT(openElapsedMs, static_cast<double>(kOpenTimeoutBudget.count()));

    std::unique_ptr<RouteProgress[]> progress{std::make_unique<RouteProgress[]>(kSeekSessionCount)};
    std::atomic<bool> stopSeeking{false};
    std::atomic<std::size_t> seekFailures{0U};
    std::atomic<bool> invariantFailed{false};

    const Clock::time_point seekStart{Clock::now()};
    std::vector<std::thread> seekThreads{};
    seekThreads.reserve(kSeekSessionCount);
    for (std::size_t route{0}; route < kSeekSessionCount; ++route)
    {
        seekThreads.emplace_back([&, route] {
            std::mt19937 rng{kRandomSeedBase + static_cast<uint32_t>(route)};
            std::uniform_real_distribution<double> targetDistribution{kSeekMinTargetSec, kSeekMaxTargetSec};
            std::size_t iteration{0U};
            while (!stopSeeking.load(std::memory_order_acquire))
            {
                const SeekMode mode{iteration % 2U == 0U ? SeekMode::Accurate : SeekMode::KeyFrame};
                const double target{targetDistribution(rng)};
                const mymedia::base::Status status{sessions[route]->seek(target, mode)};
                if (!status.ok())
                {
                    seekFailures.fetch_add(1U, std::memory_order_acq_rel);
                    recordFailure("seek failed route=" + std::to_string(route) + " " + status.message);
                    break;
                }
                progress[route].m_seekCount.fetch_add(1U, std::memory_order_acq_rel);
                if (mode == SeekMode::Accurate)
                    progress[route].m_accurateCount.fetch_add(1U, std::memory_order_acq_rel);
                else
                    progress[route].m_keyFrameCount.fetch_add(1U, std::memory_order_acq_rel);
                const StreamEpoch epoch{sessions[route]->stats().streamEpoch};
                progress[route].m_completedEpoch.store(epoch, std::memory_order_release);
                ++iteration;
                std::this_thread::sleep_for(kSeekInterval);
            }
        });
    }

    std::vector<StreamEpoch> lastEpoch(kSeekSessionCount, kInvalidEpoch);
    std::vector<std::size_t> presented(kSeekSessionCount, 0U);
    const Clock::time_point pollDeadline{seekStart + kSeekWindow};
    Clock::time_point nextTick{Clock::now()};
    std::size_t pollTicks{0U};
    while (Clock::now() < pollDeadline)
    {
        const double nowSec{steadyNowSeconds()};
        for (std::size_t route{0}; route < kSeekSessionCount; ++route)
        {
            const StreamEpoch expectedEpoch{progress[route].m_completedEpoch.load(std::memory_order_acquire)};
            const PolledVideoFrame polled{sessions[route]->pollDueFrame(nowSec)};
            if (polled.result != FramePollResult::FrameReady)
                continue;
            const StreamEpoch frameEpoch{polled.frame.epoch};
            if (frameEpoch < expectedEpoch || frameEpoch < lastEpoch[route])
            {
                invariantFailed.store(true, std::memory_order_release);
                recordFailure("epoch regression route=" + std::to_string(route) + " frameEpoch=" + std::to_string(frameEpoch)
                    + " expected=" + std::to_string(expectedEpoch) + " last=" + std::to_string(lastEpoch[route]));
            }
            if (frameEpoch > lastEpoch[route])
                lastEpoch[route] = frameEpoch;
            ++presented[route];
        }
        ++pollTicks;
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    stopSeeking.store(true, std::memory_order_release);
    for (std::thread& thread : seekThreads)
        thread.join();

    EXPECT_EQ(seekFailures.load(), 0U) << failureDetail;
    EXPECT_TRUE(invariantFailed.load() == false) << failureDetail;
    EXPECT_GT(pollTicks, 0U);
    for (std::size_t route{0}; route < kSeekSessionCount; ++route)
    {
        EXPECT_GE(progress[route].m_seekCount.load(), kMinimumSeeksPerRoute) << "route=" << route;
        EXPECT_GE(progress[route].m_accurateCount.load(), kMinimumAlternatingCount) << "route=" << route;
        EXPECT_GE(progress[route].m_keyFrameCount.load(), kMinimumAlternatingCount) << "route=" << route;
        EXPECT_GT(progress[route].m_completedEpoch.load(), kInitialEpoch) << "route=" << route;
    }

    // After all seeks stop, every route must fully land on its final epoch and never emit older frames.
    std::vector<StreamEpoch> finalEpoch(kSeekSessionCount, kInvalidEpoch);
    std::vector<bool> fresh(kSeekSessionCount, false);
    for (std::size_t route{0}; route < kSeekSessionCount; ++route)
        finalEpoch[route] = sessions[route]->stats().streamEpoch;
    std::size_t freshCount{0U};
    const Clock::time_point settleDeadline{Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>{kSettleTimeoutSec})};
    nextTick = Clock::now();
    while (freshCount < kSeekSessionCount && Clock::now() < settleDeadline)
    {
        const double nowSec{steadyNowSeconds()};
        for (std::size_t route{0}; route < kSeekSessionCount; ++route)
        {
            const StreamEpoch expectedEpoch{progress[route].m_completedEpoch.load(std::memory_order_acquire)};
            const PolledVideoFrame polled{sessions[route]->pollDueFrame(nowSec)};
            if (polled.result != FramePollResult::FrameReady)
                continue;
            const StreamEpoch frameEpoch{polled.frame.epoch};
            if (frameEpoch < expectedEpoch || frameEpoch < lastEpoch[route])
            {
                invariantFailed.store(true, std::memory_order_release);
                recordFailure("settle epoch regression route=" + std::to_string(route) + " frameEpoch=" + std::to_string(frameEpoch)
                    + " expected=" + std::to_string(expectedEpoch) + " last=" + std::to_string(lastEpoch[route]));
            }
            if (frameEpoch > lastEpoch[route])
                lastEpoch[route] = frameEpoch;
            ++presented[route];
            if (frameEpoch == finalEpoch[route] && !fresh[route])
            {
                fresh[route] = true;
                ++freshCount;
            }
        }
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    EXPECT_TRUE(invariantFailed.load() == false) << failureDetail;
    EXPECT_EQ(freshCount, kSeekSessionCount) << failureDetail << " finalEpoch0=" << finalEpoch[0];
    for (std::size_t route{0}; route < kSeekSessionCount; ++route)
    {
        const PlaybackSessionStats stats{sessions[route]->stats()};
        EXPECT_NE(sessions[route]->state(), PlayerState::Error) << "route=" << route << " " << sessions[route]->status().message;
        EXPECT_GE(stats.presentedVideoFrames, presented[route]) << "route=" << route;
    }

    const Clock::time_point closeStart{Clock::now()};
    {
        std::vector<std::thread> closeThreads{};
        closeThreads.reserve(kSeekSessionCount);
        for (std::size_t route{0}; route < kSeekSessionCount; ++route)
            closeThreads.emplace_back([&, route] { sessions[route]->close(); });
        for (std::thread& thread : closeThreads)
            thread.join();
    }
    const double closeElapsedMs{std::chrono::duration<double, std::milli>(Clock::now() - closeStart).count()};
    for (std::size_t route{0}; route < kSeekSessionCount; ++route)
        EXPECT_EQ(sessions[route]->state(), PlayerState::Stopped) << "route=" << route;
    sessions.clear();

    const Clock::time_point shutdownStart{Clock::now()};
    runtime.shutdown();
    const double shutdownElapsedMs{std::chrono::duration<double, std::milli>(Clock::now() - shutdownStart).count()};
    EXPECT_LT(closeElapsedMs, static_cast<double>(kCloseTimeoutBudget.count()));
    EXPECT_LT(shutdownElapsedMs, static_cast<double>(kCloseTimeoutBudget.count()));
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
    EXPECT_EQ(runtime.createSession(), nullptr);

    std::cout << "[EpochFence] openMs=" << openElapsedMs << " closeMs=" << closeElapsedMs
              << " shutdownMs=" << shutdownElapsedMs << " pollTicks=" << pollTicks << std::endl;
}

TEST_F(EpochFenceTest, HiddenPaneSuspendsDecodingAndResumesCleanly)
{
    EngineRuntime runtime{};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    const mymedia::base::Status openStatus{session->open(m_longClip, nullptr, nullptr)};
    ASSERT_TRUE(openStatus.ok()) << openStatus.message;
    ASSERT_TRUE(session->start().ok());

    std::size_t presentedFrames{0U};
    const auto pollFor = [&](std::chrono::milliseconds timeout, std::size_t target) {
        const Clock::time_point deadline{Clock::now() + timeout};
        Clock::time_point nextTick{Clock::now()};
        while (Clock::now() < deadline)
        {
            const PolledVideoFrame polled{session->pollDueFrame(steadyNowSeconds())};
            if (polled.result == FramePollResult::FrameReady)
                ++presentedFrames;
            if (target > 0U && presentedFrames >= target)
                return true;
            if (session->state() == PlayerState::EndOfFile || session->state() == PlayerState::Error)
                return false;
            nextTick += kPollTickInterval;
            std::this_thread::sleep_until(nextTick);
        }
        return target == 0U;
    };

    ASSERT_TRUE(pollFor(kStablePollTimeout, kStablePresentedTarget))
        << "State=" << static_cast<int>(session->state()) << " status=" << session->status().message;
    PlaybackSessionStats beforeHide{session->stats()};
    EXPECT_EQ(session->state(), PlayerState::Playing);
    EXPECT_GT(beforeHide.decodedVideoFrames, 0U);
    EXPECT_GT(beforeHide.presentedVideoFrames, 0U);
    EXPECT_NE(beforeHide.decodeTier, DecodeTier::Suspended);

    session->setVisible(false);
    const PlaybackSessionStats hiddenStart{session->stats()};
    EXPECT_FALSE(hiddenStart.visible);
    EXPECT_EQ(hiddenStart.decodeTier, DecodeTier::Suspended);

    std::this_thread::sleep_for(kHiddenSettle);
    const std::uint64_t decodedAtHide{hiddenStart.decodedVideoFrames};
    const std::size_t presentedAtHide{presentedFrames};
    const Clock::time_point hiddenDeadline{Clock::now() + kHiddenObservation};
    Clock::time_point nextTick{Clock::now()};
    while (Clock::now() < hiddenDeadline)
    {
        const PolledVideoFrame polled{session->pollDueFrame(steadyNowSeconds())};
        if (polled.result == FramePollResult::FrameReady)
            ++presentedFrames;
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    const PlaybackSessionStats hiddenEnd{session->stats()};
    EXPECT_EQ(presentedFrames, presentedAtHide) << "Frames must stop while hidden";
    EXPECT_EQ(hiddenEnd.decodedVideoFrames, decodedAtHide) << "Decoded frame count must not grow while hidden";
    EXPECT_EQ(hiddenEnd.audioState, AudioActivationState::Dormant);
    EXPECT_EQ(hiddenEnd.decodeTier, DecodeTier::Suspended);
    EXPECT_FALSE(hiddenEnd.visible);

    session->setVisible(true);
    PlaybackSessionStats afterShow{session->stats()};
    EXPECT_TRUE(afterShow.visible);
    EXPECT_NE(afterShow.decodeTier, DecodeTier::Suspended);
    EXPECT_EQ(session->state(), PlayerState::Playing);

    const std::size_t targetPresented{presentedFrames + kResumePresentedTarget};
    const bool resumed{pollFor(kResumePollTimeout, targetPresented)};
    const PlaybackSessionStats afterResume{session->stats()};
    EXPECT_TRUE(resumed) << "State=" << static_cast<int>(session->state()) << " decodeTier=" << static_cast<int>(afterResume.decodeTier)
                         << " decoded=" << afterResume.decodedVideoFrames << " presented=" << presentedFrames
                         << " status=" << session->status().message;
    EXPECT_GT(afterResume.decodedVideoFrames, decodedAtHide);
    EXPECT_GT(presentedFrames, presentedAtHide);
    EXPECT_NE(afterResume.decodeTier, DecodeTier::Suspended);
    EXPECT_TRUE(session->status().ok()) << session->status().message;

    session->close();
    runtime.shutdown();
}

TEST_F(EpochFenceTest, OnDemandAudioDormantToActiveActivationWorks)
{
    SdlAudioGuard sdlAudio{};
    ASSERT_TRUE(sdlAudio.m_initialized) << SDL_GetError();

    SdlAudioOutput audioOutput{};
    EngineRuntime runtime{};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    const mymedia::base::Status openStatus{session->open(m_longClip, &audioOutput, nullptr)};
    ASSERT_TRUE(openStatus.ok()) << openStatus.message;
    EXPECT_TRUE(session->mediaInfo().hasVideo());
    EXPECT_TRUE(session->mediaInfo().hasAudio());

    session->setAudioAudible(false);
    ASSERT_TRUE(session->start().ok());

    std::size_t dormantPresented{0U};
    bool firstFrameSeen{false};
    bool firstMasterClockSeen{false};
    double firstPts{0.0};
    double lastPts{0.0};
    double firstMasterClock{0.0};
    double lastMasterClock{0.0};
    bool audioStayedDormant{true};
    bool audioDecodedWhileDormant{false};
    const Clock::time_point dormantDeadline{Clock::now() + kDormantObservation};
    Clock::time_point nextTick{Clock::now()};
    while (Clock::now() < dormantDeadline)
    {
        const PolledVideoFrame polled{session->pollDueFrame(steadyNowSeconds())};
        if (polled.result == FramePollResult::FrameReady)
        {
            ++dormantPresented;
            const double pts{polled.frame.ptsSec};
            if (!firstFrameSeen)
            {
                firstPts = pts;
                lastPts = pts;
                firstFrameSeen = true;
            }
            else
            {
                firstPts = std::min(firstPts, pts);
                lastPts = std::max(lastPts, pts);
            }
        }
        const PlaybackSessionStats stats{session->stats()};
        if (stats.audioState != AudioActivationState::Dormant)
            audioStayedDormant = false;
        if (stats.decodedAudioFrames > 0U)
            audioDecodedWhileDormant = true;
        if (!firstMasterClockSeen)
        {
            firstMasterClock = stats.masterClockSec;
            firstMasterClockSeen = true;
        }
        lastMasterClock = stats.masterClockSec;
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    const PlaybackSessionStats dormantStats{session->stats()};
    EXPECT_TRUE(audioStayedDormant);
    EXPECT_FALSE(audioDecodedWhileDormant);
    EXPECT_EQ(dormantStats.audioState, AudioActivationState::Dormant);
    EXPECT_EQ(dormantStats.decodedAudioFrames, 0U);
    EXPECT_GE(dormantPresented, kMinDormantPresentedFrames);
    ASSERT_TRUE(firstFrameSeen);
    ASSERT_TRUE(firstMasterClockSeen);
    EXPECT_GT(lastPts, firstPts);
    EXPECT_GT(lastMasterClock, firstMasterClock);
    EXPECT_EQ(session->state(), PlayerState::Playing);
    EXPECT_TRUE(session->status().ok()) << session->status().message;

    session->setAudioAudible(true);
    const PlaybackSessionStats activatedStart{session->stats()};
    EXPECT_TRUE(activatedStart.audioState == AudioActivationState::WarmingUp || activatedStart.audioState == AudioActivationState::Active)
        << "audioState=" << static_cast<int>(activatedStart.audioState);

    bool reachedActive{false};
    bool leftDormant{false};
    bool sawError{false};
    const Clock::time_point activationDeadline{Clock::now() + kAudioActivationTimeout};
    nextTick = Clock::now();
    while (Clock::now() < activationDeadline)
    {
        (void)session->pollDueFrame(steadyNowSeconds());
        const PlaybackSessionStats stats{session->stats()};
        if (stats.audioState == AudioActivationState::WarmingUp || stats.audioState == AudioActivationState::Active)
            leftDormant = true;
        if (stats.audioState == AudioActivationState::Active)
            reachedActive = true;
        if (!session->status().ok() || session->state() == PlayerState::Error)
            sawError = true;
        if (stats.decodedAudioFrames > 0U && leftDormant)
            break;
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    const PlaybackSessionStats activatedStats{session->stats()};
    EXPECT_TRUE(leftDormant);
    EXPECT_TRUE(reachedActive);
    EXPECT_GT(activatedStats.decodedAudioFrames, 0U);
    EXPECT_TRUE(activatedStats.audioState == AudioActivationState::WarmingUp || activatedStats.audioState == AudioActivationState::Active)
        << "audioState=" << static_cast<int>(activatedStats.audioState);
    EXPECT_FALSE(sawError) << session->status().message;
    EXPECT_TRUE(session->status().ok()) << session->status().message;
    EXPECT_EQ(session->state(), PlayerState::Playing);

    session->close();
    runtime.shutdown();
}

constexpr double kFramePeriodSec{1.0 / kClipFps};
constexpr double kClockEpsilonSec{0.00001};
constexpr std::chrono::milliseconds kDecodeProbeInterval{2ms};

TEST_F(EpochFenceTest, SyntheticPollTimeFreezesAdvancesAndSkipsBufferedFrames)
{
    constexpr double kSyntheticOrigin{123.0};
    constexpr double kFastForwardSec{1.0};
    constexpr std::chrono::milliseconds kWallClockDelay{120ms};
    constexpr uint64_t kBufferedFrames{5U};
    // This clock test needs five buffered frames plus two retained results.
    EngineRuntimeConfig config{};
    config.enableZeroCopy = false;
    EngineRuntime runtime{config};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->open(m_longClip).ok());
    ASSERT_TRUE(session->start().ok());
    PolledVideoFrame first{session->pollDueFrame(kSyntheticOrigin)};
    const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
    while (session->stats().decodedVideoFrames < kBufferedFrames && Clock::now() < deadline)
        std::this_thread::sleep_for(kDecodeProbeInterval);
    ASSERT_GE(session->stats().decodedVideoFrames, kBufferedFrames);
    if (first.result != FramePollResult::FrameReady)
        first = session->pollDueFrame(kSyntheticOrigin);
    ASSERT_EQ(first.result, FramePollResult::FrameReady);

    // Hold the caller's time fixed across several real frame intervals.
    std::this_thread::sleep_for(kWallClockDelay);
    const PolledVideoFrame frozen{session->pollDueFrame(kSyntheticOrigin)};
    EXPECT_EQ(frozen.result, FramePollResult::NoChange);
    EXPECT_NEAR(frozen.masterClockSec, first.masterClockSec, kClockEpsilonSec);
    EXPECT_EQ(frozen.droppedInPoll, 0U);
    const PolledVideoFrame next{session->pollDueFrame(kSyntheticOrigin + kFramePeriodSec)};
    ASSERT_EQ(next.result, FramePollResult::FrameReady);
    EXPECT_NEAR(next.masterClockSec - first.masterClockSec, kFramePeriodSec, kClockEpsilonSec);
    EXPECT_NEAR(next.frame.ptsSec - first.frame.ptsSec, kFramePeriodSec, kClockEpsilonSec);
    EXPECT_EQ(next.droppedInPoll, 0U);

    const PlaybackSessionStats before{session->stats()};
    const PolledVideoFrame jumped{session->pollDueFrame(kSyntheticOrigin + kFastForwardSec)};
    ASSERT_EQ(jumped.result, FramePollResult::FrameReady);
    EXPECT_NEAR(jumped.masterClockSec - first.masterClockSec, kFastForwardSec, kClockEpsilonSec);
    EXPECT_GT(jumped.droppedInPoll, 0U);
    EXPECT_NEAR(jumped.frame.ptsSec - next.frame.ptsSec,
                static_cast<double>(jumped.droppedInPoll + 1U) * kFramePeriodSec, kClockEpsilonSec);
    const PlaybackSessionStats after{session->stats()};
    EXPECT_EQ(after.droppedVideoFrames - before.droppedVideoFrames, jumped.droppedInPoll);
    EXPECT_EQ(after.presentedVideoFrames - before.presentedVideoFrames, 1U);
}

TEST_F(EpochFenceTest, LocalFileStaysPlayingWhileHiddenAndResumesFiveConsecutiveFrames)
{
    constexpr std::chrono::milliseconds kHiddenDuration{1500ms};
    constexpr std::chrono::milliseconds kResumeBudget{500ms};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->open(m_longClip).ok());
    ASSERT_TRUE(session->start().ok());
    const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
    while (session->stats().presentedVideoFrames < kStablePresentedTarget && Clock::now() < deadline)
    {
        (void)session->pollDueFrame(steadyNowSeconds());
        std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    ASSERT_GE(session->stats().presentedVideoFrames, kStablePresentedTarget);
    session->setVisible(false);
    const PlaybackSessionStats hidden{session->stats()};
    ASSERT_EQ(hidden.decodeTier, DecodeTier::Suspended);
    const Clock::time_point hiddenUntil{Clock::now() + kHiddenDuration};
    while (Clock::now() < hiddenUntil)
    {
        ASSERT_EQ(session->state(), PlayerState::Playing);
        ASSERT_EQ(session->pollDueFrame(steadyNowSeconds()).result, FramePollResult::NoChange);
        std::this_thread::sleep_for(kPollTickInterval);
    }
    const PlaybackSessionStats parked{session->stats()};
    EXPECT_EQ(parked.decodedVideoFrames, hidden.decodedVideoFrames);
    EXPECT_EQ(parked.presentedVideoFrames, hidden.presentedVideoFrames);
    EXPECT_EQ(parked.queuedPacketItems, 0U);
    EXPECT_FALSE(session->isFinished());

    const Clock::time_point start{Clock::now()};
    session->setVisible(true);
    const PlaybackSessionStats restored{session->stats()};
    EXPECT_EQ(restored.decodeTier, DecodeTier::Full);
    EXPECT_GT(restored.streamEpoch, parked.streamEpoch);
    std::size_t frames{0U};
    double lastPts{0.0};
    while (Clock::now() < start + kResumeBudget && frames < kResumePresentedTarget)
    {
        const PolledVideoFrame polled{session->pollDueFrame(steadyNowSeconds())};
        ASSERT_EQ(session->state(), PlayerState::Playing) << session->status().message;
        ASSERT_NE(polled.result, FramePollResult::EndOfStream);
        if (polled.result == FramePollResult::FrameReady)
        {
            EXPECT_EQ(polled.frame.epoch, restored.streamEpoch);
            if (frames > 0U)
                EXPECT_NEAR(polled.frame.ptsSec - lastPts, kFramePeriodSec, kClockEpsilonSec);
            else
                EXPECT_GE(polled.frame.ptsSec, parked.masterClockSec - kFramePeriodSec);
            lastPts = polled.frame.ptsSec;
            ++frames;
        }
        else
            std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    const Clock::duration elapsed{Clock::now() - start};
    std::cout << "[EpochFence] resumedFrames=" << frames << " resumeMs="
              << std::chrono::duration<double, std::milli>{elapsed}.count() << std::endl;
    EXPECT_EQ(frames, kResumePresentedTarget);
    EXPECT_LT(elapsed, kResumeBudget);
    EXPECT_GT(session->stats().decodedVideoFrames, parked.decodedVideoFrames);
}

class OpenRaceObserver final : public mymedia::engine::IPlayerObserver
{
public:
    void onEvent(const mymedia::engine::PlayerEvent& event) noexcept override
    {
        if (event.type != mymedia::engine::PlayerEventType::StateChanged)
            return;
        if (event.state == PlayerState::Stopped)
            m_stopped = true;
        if (event.state == PlayerState::Opened || event.state == PlayerState::Playing)
        {
            if (m_stopped || m_closed)
                m_inverted = true;
            if (event.state == PlayerState::Opened && !m_opened.exchange(true))
                m_openEvent.set_value();
        }
    }

    std::promise<void> m_openEvent{};
    std::atomic<bool> m_opened{};
    std::atomic<bool> m_stopped{};
    std::atomic<bool> m_closed{};
    std::atomic<bool> m_inverted{};
};

TEST_F(EpochFenceTest, ConcurrentCloseBetweenPrepareOpenAndCallNeverReopensClosedSession)
{
    constexpr int kRoundsPerPair{16};
    constexpr int kEarlyRounds{kRoundsPerPair / 2};
    EngineRuntime runtime{};
    std::size_t rounds{};
    std::size_t stopped{};
    std::size_t aborted{};
    for (const bool asyncOpen : {false, true})
    for (const bool asyncClose : {false, true})
    for (int round{}; round < kRoundsPerPair; ++round)
    {
        SCOPED_TRACE(++rounds);
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_TRUE(session);
        auto observer{std::make_shared<OpenRaceObserver>()};
        std::future<void> ready{observer->m_openEvent.get_future()};
        auto open{std::make_shared<std::packaged_task<mymedia::base::Status()>>([session, observer] {
            const mymedia::base::Status status{session->open(m_seekClip, nullptr, observer)};
            if (status.ok())
                session->start();
            return status;
        })};
        std::future<mymedia::base::Status> result{open->get_future()};
        std::future<void> caller{};
        if (asyncOpen)
            ASSERT_TRUE(runtime.submitAsyncOpen(std::make_shared<std::atomic<bool>>(false), [open] { (*open)(); }));
        else
            caller = std::async(std::launch::async, [open] { (*open)(); });
        if (round < kEarlyRounds)
        {
            // A task-entry signal alone permits close before open is even called.
            // Observe admission while the decoders and observer are still being set up.
            const Clock::time_point deadline{Clock::now() + kOpenTimeoutBudget};
            while (session->stats().streamEpoch == kInvalidEpoch && Clock::now() < deadline)
                std::this_thread::yield();
            ASSERT_EQ(session->stats().streamEpoch, kInitialEpoch);
        }
        else
            ASSERT_EQ(ready.wait_for(kOpenTimeoutBudget), std::future_status::ready);
        const Clock::time_point begin{Clock::now()};
        if (asyncClose)
        {
            session->closeAsync();
            ASSERT_TRUE(runtime.drainRetiredVideoBuffers(kCloseTimeoutBudget));
        }
        else
            session->close();
        observer->m_closed = true;
        ASSERT_EQ(result.wait_for(kCloseTimeoutBudget), std::future_status::ready);
        const mymedia::base::Status status{result.get()};
        EXPECT_TRUE(status.ok() || status.code == mymedia::base::ErrorCode::Aborted) << status.message;
        aborted += !status.ok();
        stopped += observer->m_stopped.load();
        EXPECT_LT(Clock::now() - begin, kCloseTimeoutBudget);
        EXPECT_FALSE(observer->m_inverted);
        const PlayerState state{session->state()};
        EXPECT_TRUE(state == PlayerState::Idle || state == PlayerState::Stopped) << static_cast<int>(state);
        if (round >= kEarlyRounds && !asyncClose)
            EXPECT_TRUE(observer->m_stopped);
        EXPECT_EQ(runtime.activeSessionCount(), 0U);
        EXPECT_EQ(runtime.outstandingLeases(), 0U);
    }
    EXPECT_GT(stopped, 0U);
    EXPECT_GT(aborted, 0U);
    const Clock::time_point begin{Clock::now()};
    runtime.shutdown();
    EXPECT_LT(Clock::now() - begin, kCloseTimeoutBudget);
    EXPECT_EQ(runtime.stats().activeThreads, 0U);
    EXPECT_EQ(runtime.outstandingLeases(), 0U);
    std::cout << "[EpochFence] rounds=" << rounds << " aborted=" << aborted << " stoppedCallbacks=" << stopped
              << " shutdownMs=" << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count()
              << std::endl;
}

class CloseObserver final : public mymedia::engine::IPlayerObserver
{
public:
    void onEvent(const mymedia::engine::PlayerEvent& event) noexcept override
    {
        if (event.type != mymedia::engine::PlayerEventType::StateChanged || event.state != PlayerState::Stopped)
            return;
        std::unique_lock lock{m_mutex};
        ++m_stops;
        m_condition.notify_all();
        m_condition.wait_for(lock, kCloseTimeoutBudget, [&] { return m_release; });
        m_finished = true;
    }

    std::mutex m_mutex{};
    std::condition_variable m_condition{};
    std::size_t m_stops{0U};
    bool m_release{false};
    bool m_finished{false};
};

TEST_F(EpochFenceTest, ConcurrentCloseWaitsForSingleStoppedCallbackOnSameSession)
{
    constexpr std::size_t kCallers{8U};
    constexpr std::chrono::milliseconds kEarlyReturnProbe{50ms};
    auto observer{std::make_shared<CloseObserver>()};
    EngineRuntime runtime{};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->open(m_longClip, nullptr, observer).ok());
    ASSERT_TRUE(session->start().ok());
    const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
    while (session->stats().decodedVideoFrames == 0U && Clock::now() < deadline)
        std::this_thread::sleep_for(kDecodeProbeInterval);
    ASSERT_GT(session->stats().decodedVideoFrames, 0U);
    std::size_t ready{0U};
    std::size_t returned{0U};
    bool start{false};
    std::vector<std::thread> callers{};
    const Clock::time_point begin{Clock::now()};
    for (std::size_t index{0U}; index < kCallers; ++index)
    {
        callers.emplace_back([&, session] {
            {
                std::unique_lock lock{observer->m_mutex};
                ++ready;
                observer->m_condition.notify_all();
                observer->m_condition.wait(lock, [&] { return start; });
            }
            session->close();
            std::lock_guard lock{observer->m_mutex};
            EXPECT_TRUE(observer->m_finished);
            EXPECT_EQ(session->state(), PlayerState::Stopped);
            ++returned;
            observer->m_condition.notify_all();
        });
    }
    {
        std::unique_lock lock{observer->m_mutex};
        EXPECT_TRUE(observer->m_condition.wait_for(lock, kCloseTimeoutBudget, [&] { return ready == kCallers; }));
        start = true;
        observer->m_condition.notify_all();
        EXPECT_TRUE(observer->m_condition.wait_for(lock, kCloseTimeoutBudget, [&] { return observer->m_stops > 0U; }));
        EXPECT_FALSE(observer->m_condition.wait_for(lock, kEarlyReturnProbe, [&] { return returned > 0U; }));
        observer->m_release = true;
        observer->m_condition.notify_all();
    }
    for (std::thread& caller : callers)
        caller.join();
    EXPECT_LT(Clock::now() - begin, kCloseTimeoutBudget);
    EXPECT_EQ(observer->m_stops, 1U);
    EXPECT_EQ(returned, kCallers);
    const mymedia::engine::EngineRuntimeStats closed{runtime.stats()};
    EXPECT_EQ(closed.activeSessions, 0U);
    EXPECT_EQ(closed.visibleSessions, 0U);
    EXPECT_EQ(session->stats().queuedPacketItems, 0U);
    session.reset();
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
    runtime.shutdown();
}

namespace session_cases
{
using namespace mymedia::engine;
using mymedia::base::ErrorCode;
using mymedia::base::Status;
constexpr std::chrono::milliseconds kBlockedProbe{40ms};
constexpr int kStreamIndex{0};
constexpr int kPcmLevel{1024};
constexpr std::size_t kFlacFrames{4608U};
constexpr std::size_t kPacketCount{16U};
constexpr double kPacketStartSec{0.5};
constexpr double kPtsTolerance{0.000001};

struct Source final : IMediaSource
{
    Source()
    {
        m_info.audio = {kStreamIndex, kDefaultAudioSampleRate, kDefaultAudioChannels, "pcm_s16le"};
    }

    SourceCapabilities capabilities() const noexcept override
    {
        return {m_deliveryMode, m_live, !m_live, true, m_info.durationSec};
    }
    MediaInfo mediaInfo() const override { return m_info; }
    Status attachSink(IMediaPacketSink* sink, StreamEpoch epoch) override
    {
        m_sink = sink;
        m_epoch = epoch;
        return m_attach ? m_attach() : Status::Ok();
    }
    void detachSink() noexcept override { m_sink = nullptr; }
    Status pullBatch(std::size_t, StreamEpoch, bool&) override { return Status::Ok(); }
    Status requestSeek(double, SeekMode, StreamEpoch epoch) override
    {
        ++m_seeks;
        m_epoch = epoch;
        return Status::Ok();
    }
    Status switchProfile(StreamProfile, StreamEpoch) override
    {
        return Status::Error(ErrorCode::NotSupported, "Rejected profile");
    }
    void setDemandActive(bool) noexcept override {}
    void cancel() noexcept override { if (m_cancel) m_cancel(); }
    void selectVideo()
    {
        m_info.audio = {};
        m_info.video = {kStreamIndex, kClipWidth, kClipHeight, kClipFps, "h264"};
    }

    IMediaPacketSink* m_sink{};
    MediaInfo m_info{};
    StreamEpoch m_epoch{};
    bool m_live{};
    SourceDeliveryMode m_deliveryMode{SourceDeliveryMode::PushAsync};
    unsigned m_seeks{};
    std::function<Status()> m_attach{};
    std::function<void()> m_cancel{};
};

struct Output final : IAudioOutput
{
    Status open(const AudioSpec&, ClockUpdateCallback) override { return m_openStatus; }
    void start() override { if (m_control) m_control(); }
    void setPaused(bool) override { if (m_control) m_control(); }
    void stop() override { ++m_stops; }
    void close() override { ++m_closes; }
    void setVolume(float) override {}
    void setMuted(bool) override {}
    void flush(StreamEpoch) override
    {
        ++m_flushes;
        if (m_flush)
            m_flush();
    }
    bool pushFrame(AudioFrame) override { return true; }
    void setEof(StreamEpoch) override {}
    void abort() override { if (m_abort) m_abort(); }

    std::function<void()> m_abort{};
    Status m_openStatus{};
    std::function<void()> m_control{};
    std::function<void()> m_flush{};
    std::atomic<unsigned> m_stops{};
    std::atomic<unsigned> m_closes{};
    std::atomic<unsigned> m_flushes{};
};

struct Observer final : IPlayerObserver
{
    void onEvent(const PlayerEvent& event) noexcept override
    {
        if (event.type == PlayerEventType::StateChanged && event.state == PlayerState::Stopped)
            ++m_stops;
        if (m_event)
            m_event(event);
    }
    std::function<void(const PlayerEvent&)> m_event{};
    std::atomic<unsigned> m_stops{};
};

TEST_F(EpochFenceTest, CloseDrainsStartPauseResumeAndObserverBeforeStopped)
{
    enum class Operation { Start, Pause, Resume, Observe, AsyncObserve };
    for (Operation op : {Operation::Start, Operation::Pause, Operation::Resume, Operation::Observe, Operation::AsyncObserve})
    {
        SCOPED_TRACE(static_cast<int>(op));
        std::promise<void> entered{};
        std::promise<void> release{};
        std::atomic<bool> inside{};
        const auto block{[&] {
            inside = true;
            entered.set_value();
            release.get_future().wait_for(kCloseTimeoutBudget);
            inside = false;
        }};
        auto observer{std::make_shared<Observer>()};
        auto source{std::make_shared<Source>()};
        Output output{};
        EngineRuntime runtime{};
        std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        ASSERT_TRUE(session->openWithSource(source, &output, observer).ok());
        if (op != Operation::Start)
            ASSERT_TRUE(session->start().ok());
        if (op == Operation::Resume)
            ASSERT_TRUE(session->pause().ok());
        const bool observing{op == Operation::Observe || op == Operation::AsyncObserve};
        if (!observing)
            output.m_control = block;
        observer->m_event = [&](const PlayerEvent& event) {
            if (observing && event.state == PlayerState::Paused)
                block();
            if (event.state == PlayerState::Stopped)
            {
                EXPECT_FALSE(inside.load());
                EXPECT_EQ(output.m_closes.load(), 1U);
            }
        };
        std::future<Status> action{std::async(std::launch::async, [&] {
            if (op == Operation::Start)
                return session->start();
            return op == Operation::Resume ? session->resume() : session->pause();
        })};
        ASSERT_EQ(entered.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
        if (op == Operation::AsyncObserve)
        {
            const std::weak_ptr<PlaybackSession> heldSession{session};
            const std::weak_ptr<Observer> heldObserver{observer};
            // Cancellation must be able to re-enter the session while an
            // observer is still on another thread's callback stack.
            source->m_cancel = [heldSession] {
                if (const std::shared_ptr<PlaybackSession> active{heldSession.lock()})
                    EXPECT_EQ(active->state(), PlayerState::Paused);
            };
            session->closeAsync();
            observer.reset();
            session.reset();
            EXPECT_FALSE(heldSession.expired());
            EXPECT_FALSE(heldObserver.expired());
            EXPECT_EQ(output.m_closes.load(), 0U);
            release.set_value();
            EXPECT_TRUE(action.get().ok());
            runtime.shutdown();
            EXPECT_TRUE(heldSession.expired());
            EXPECT_TRUE(heldObserver.expired());
            EXPECT_EQ(output.m_closes.load(), 1U);
            EXPECT_EQ(runtime.activeSessionCount(), 0U);
            continue;
        }
        std::future<void> closing{std::async(std::launch::async, [&] { session->close(); })};
        EXPECT_EQ(closing.wait_for(kBlockedProbe), std::future_status::timeout);
        EXPECT_EQ(output.m_stops.load(), 0U);
        EXPECT_EQ(output.m_closes.load(), 0U);
        EXPECT_EQ(observer->m_stops.load(), 0U);
        release.set_value();
        closing.get();
        const Status result{action.get()};
        EXPECT_TRUE(result.ok() || (op == Operation::Start && result.code == ErrorCode::Aborted));
        EXPECT_EQ(observer->m_stops.load(), 1U);
        EXPECT_EQ(session->state(), PlayerState::Stopped);
    }
}

TEST_F(EpochFenceTest, DecodeObserverCanShutdownOrReleaseLastRuntime)
{
    for (bool release : {false, true})
    {
        auto observer{std::make_shared<Observer>()};
        std::promise<void> returned{};
        auto runtime{std::make_shared<EngineRuntime>()};
        const std::shared_ptr<PlaybackSession> session{runtime->createSession()};
        auto source{std::make_shared<Source>()};
        const std::thread::id caller{std::this_thread::get_id()};
        observer->m_event = [&](const PlayerEvent& event) {
            if (event.type != PlayerEventType::Error)
                return;
            EXPECT_NE(caller, std::this_thread::get_id());
            if (release)
                runtime.reset();
            else
                runtime->shutdown();
            returned.set_value();
        };
        ASSERT_TRUE(session->openWithSource(source, nullptr, observer).ok());
        ASSERT_TRUE(session->start().ok());
        source->m_sink->onSourceError(Status::Error(ErrorCode::DecodeFailed, "Test error"), kInitialEpoch);
        ASSERT_EQ(returned.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
        session->close();
        EXPECT_EQ(observer->m_stops.load(), 1U);
        EXPECT_EQ(session->state(), PlayerState::Stopped);
    }
}

TEST_F(EpochFenceTest, ShutdownRejectsReopenAndStart)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    ASSERT_TRUE(session->openWithSource(source).ok());
    runtime.shutdown();
    EXPECT_EQ(session->start().code, ErrorCode::Aborted);
    EXPECT_EQ(session->openWithSource(source).code, ErrorCode::Aborted);
    EXPECT_EQ(session->open(m_seekClip).code, ErrorCode::Aborted);
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
    EXPECT_EQ(source->m_sink, nullptr);
}

TEST_F(EpochFenceTest, FailedAttachClosesBorrowedOutputBeforeReturn)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    source->m_attach = [] { return Status::Error(ErrorCode::OpenFailed, "Attach failed"); };
    auto output{std::make_unique<Output>()};
    auto observer{std::make_shared<Observer>()};
    EXPECT_FALSE(session->openWithSource(source, output.get(), observer).ok());
    EXPECT_EQ(output->m_closes.load(), 1U);
    EXPECT_EQ(source->m_sink, nullptr);
    output.reset();
    observer.reset();
    session->close();
    EXPECT_EQ(session->state(), PlayerState::Stopped);
}

TEST_F(EpochFenceTest, UnsupportedPullSourceIsRejectedBeforeAttachmentAndSessionCanReopen)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    source->m_deliveryMode = SourceDeliveryMode::PullBatch;
    source->m_attach = [] { ADD_FAILURE() << "Unexpected attachment"; return Status::Ok(); };
    EXPECT_EQ(session->openWithSource(source).code, ErrorCode::NotSupported);
    EXPECT_EQ(source->m_sink, nullptr);
    source->m_attach = {};
    source->m_deliveryMode = SourceDeliveryMode::PushAsync;
    EXPECT_TRUE(session->openWithSource(source).ok());
}

TEST_F(EpochFenceTest, ReadingRuntimeStatsDoesNotReclaimOpenedPushQueue)
{
    constexpr uint64_t kForceModeratePressureBytes{1U};
    constexpr int kQueries{16};
    EngineRuntimeConfig config{};
    config.softMemoryBudgetBytes = kForceModeratePressureBytes;
    config.hardMemoryBudgetBytes = 0;
    EngineRuntime runtime{config};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    auto source{std::make_shared<Source>()};
    source->selectVideo();
    source->m_live = true;
    ASSERT_TRUE(session->openWithSource(source).ok());
    MediaPacket packet{};
    packet.mediaType = MediaType::Video;
    packet.isKeyFrame = true;
    ASSERT_TRUE(source->m_sink->onPacket(packet));
    ASSERT_EQ(session->stats().queuedPacketItems, 1U);
    for (int query{}; query < kQueries; ++query)
        (void)runtime.stats();
    EXPECT_EQ(session->stats().queuedPacketItems, 1U);
}

TEST_F(EpochFenceTest, OnlyRuntimeFactoryCanConstructSessions)
{
    static_assert(!std::is_constructible_v<PlaybackSession, std::shared_ptr<void>>);
    static_assert(!std::is_constructible_v<PlaybackSession, std::shared_ptr<EngineRuntime>>);
    EngineRuntime runtime{};
    ASSERT_NE(runtime.createSession(), nullptr);
    runtime.shutdown();
    EXPECT_EQ(runtime.createSession(), nullptr);
}

TEST_F(EpochFenceTest, LockedSuspensionParksVisibleVodUntilPromotion)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(m_longClip).ok());
    session->setDecodeTierPolicy(DecodeTierPolicy::LockSuspended);
    ASSERT_TRUE(session->start().ok());
    std::this_thread::sleep_for(kHiddenObservation);
    EXPECT_EQ(session->state(), PlayerState::Playing);
    EXPECT_EQ(session->stats().decodeTier, DecodeTier::Suspended);
    EXPECT_EQ(session->stats().queuedPacketItems, 0U);
    EXPECT_EQ(session->stats().decodedVideoFrames, 0U);
    session->setDecodeTierPolicy(DecodeTierPolicy::LockFull);
    const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
    while (Clock::now() < deadline && !session->stats().presentedVideoFrames)
    {
        session->pollDueFrame(steadyNowSeconds());
        std::this_thread::sleep_for(kPollTickInterval);
    }
    EXPECT_GT(session->stats().presentedVideoFrames, 0U);
    EXPECT_EQ(session->state(), PlayerState::Playing);
}

TEST_F(EpochFenceTest, OpenFailuresReleaseHardwareBudgetImmediately)
{
    Output output{};
    output.m_openStatus = Status::Error(ErrorCode::OpenFailed, "Output unavailable");
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    EXPECT_EQ(session->open(m_seekClip, &output).code, ErrorCode::OpenFailed);
    EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
    EXPECT_FALSE(session->stats().hardwareDecode);
    auto source{std::make_shared<Source>()};
    source->selectVideo();
    source->m_attach = [&] {
        source->m_sink->onConfigTransition(source->m_info, kInitialEpoch);
        return Status::Error(ErrorCode::OpenFailed, "Attach failed");
    };
    EXPECT_EQ(session->openWithSource(source).code, ErrorCode::OpenFailed);
    EXPECT_EQ(session->state(), PlayerState::Error);
    EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
    EXPECT_FALSE(session->stats().hardwareDecode);
}

TEST_F(EpochFenceTest, ParkedSeekCompletesAtRequestedClock)
{
    for (bool video : {false, true})
    {
        auto observer{std::make_shared<Observer>()};
        EngineRuntime runtime{};
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        auto source{std::make_shared<Source>()};
        if (video)
        {
            source->selectVideo();
            session->setVisible(false);
        }
        std::atomic<unsigned> completed{};
        observer->m_event = [&](const PlayerEvent& event) {
            if (event.type == PlayerEventType::SeekCompleted)
            {
                EXPECT_DOUBLE_EQ(event.positionSec, kSeekMaxTargetSec);
                EXPECT_EQ(event.epoch, session->stats().streamEpoch);
                ++completed;
            }
        };
        ASSERT_TRUE(session->openWithSource(source, nullptr, observer).ok());
        ASSERT_TRUE(session->start().ok());
        ASSERT_TRUE(session->pause().ok());
        ASSERT_TRUE(session->seek(kSeekMaxTargetSec).ok());
        EXPECT_DOUBLE_EQ(session->stats().masterClockSec, kSeekMaxTargetSec);
        session->close();
        EXPECT_EQ(completed.load(), 1U);
    }
}

TEST_F(EpochFenceTest, FailedProfileKeepsOldPacketsAndLiveRestoreDoesNotSeek)
{
    Output output{};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    source->selectVideo();
    source->m_live = true;
    ASSERT_TRUE(session->openWithSource(source, &output).ok());
    ASSERT_TRUE(session->start().ok());
    ASSERT_TRUE(session->pause().ok());
    session->setVisible(false);
    session->setVisible(true);
    EXPECT_EQ(source->m_seeks, 0U);
    EXPECT_EQ(session->stats().streamEpoch, kInitialEpoch);
    EXPECT_EQ(session->switchStreamProfile(StreamProfile::SubStream).code, ErrorCode::NotSupported);
    EXPECT_EQ(session->stats().streamEpoch, kInitialEpoch);
    EXPECT_EQ(output.m_flushes.load(), 0U);
    MediaPacket packet{};
    packet.mediaType = MediaType::Video;
    packet.streamEpoch = kInitialEpoch;
    packet.isKeyFrame = true;
    ASSERT_TRUE(source->m_sink->onPacket(packet));
    EXPECT_EQ(session->stats().queuedPacketItems, 1U);
    EXPECT_EQ(session->stats().droppedStalePackets, 0U);
}

TEST_F(EpochFenceTest, AsyncCloseRevokesBeforeBlockingCancelAndShutdownTracksReclamation)
{
    constexpr auto kShutdownUpperBound{2500ms};
    constexpr auto kSafetyRelease{6s};
    std::promise<void> cancelled{};
    std::promise<void> release{};
    const std::shared_future<void> gate{release.get_future()};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    source->m_live = true;
    source->m_cancel = [&] {
        cancelled.set_value();
        gate.wait_for(kSafetyRelease);
    };
    ASSERT_TRUE(session->openWithSource(source).ok());
    ASSERT_TRUE(session->start().ok());
    const Clock::time_point start{Clock::now()};
    session->closeAsync();
    EXPECT_LT(Clock::now() - start, kBlockedProbe);
    EXPECT_EQ(cancelled.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
    EXPECT_FALSE(source->m_sink->onPacket({}));
    runtime.shutdown();
    EXPECT_LT(Clock::now() - start, kShutdownUpperBound);
    EXPECT_EQ(runtime.shutdownState(), ShutdownState::Reclaiming);
    EXPECT_FALSE(runtime.isShutdownComplete());
    release.set_value();
    runtime.shutdown();
    EXPECT_TRUE(runtime.isShutdownComplete());
    EXPECT_EQ(source->m_sink, nullptr);
}

TEST_F(EpochFenceTest, ShutdownCancelsPendingAttachBeforeWaitingForOpen)
{
    std::promise<void> entered{};
    std::promise<void> cancelled{};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    source->m_attach = [&] {
        entered.set_value();
        EXPECT_EQ(cancelled.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
        return Status::Ok();
    };
    source->m_cancel = [&] { cancelled.set_value(); };
    std::future<Status> opening{std::async(std::launch::async, [&] { return session->openWithSource(source); })};
    ASSERT_EQ(entered.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
    runtime.shutdown();
    EXPECT_EQ(opening.get().code, ErrorCode::Aborted);
    EXPECT_EQ(source->m_sink, nullptr);
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
}

TEST_F(EpochFenceTest, ConcurrentOutputControlsWaitForConfigFlush)
{
    Output output{};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    ASSERT_TRUE(session->openWithSource(source, &output).ok());
    ASSERT_TRUE(session->start().ok());
    std::promise<void> entered{};
    std::promise<void> release{};
    std::atomic<bool> first{true};
    std::atomic<unsigned> inFlight{};
    std::atomic<unsigned> overlaps{};
    std::atomic<unsigned> pauses{};
    std::atomic<unsigned> aborts{};
    const auto check{[&] {
        if (inFlight.fetch_add(1U))
            ++overlaps;
        if (first.exchange(false))
        {
            entered.set_value();
            release.get_future().wait_for(kCloseTimeoutBudget);
        }
        --inFlight;
    }};
    output.m_flush = check;
    output.m_control = [&] { ++pauses; check(); };
    output.m_abort = [&] { ++aborts; check(); };
    std::future<void> config{std::async(std::launch::async, [&] {
        source->m_sink->onConfigTransition(source->m_info, kInitialEpoch);
    })};
    ASSERT_EQ(entered.get_future().wait_for(kCloseTimeoutBudget), std::future_status::ready);
    std::future<Status> pause{std::async(std::launch::async, [&] { return session->pause(); })};
    std::future<Status> seek{std::async(std::launch::async, [&] { return session->seek(kSeekMinTargetSec); })};
    EXPECT_EQ(pause.wait_for(kBlockedProbe), std::future_status::timeout);
    EXPECT_EQ(seek.wait_for(kBlockedProbe), std::future_status::timeout);
    EXPECT_EQ(output.m_flushes, 1U);
    EXPECT_EQ(pauses, 0U);
    release.set_value();
    config.get();
    EXPECT_TRUE(pause.get().ok());
    EXPECT_TRUE(seek.get().ok());
    session->close();
    EXPECT_GT(output.m_flushes, 1U);
    EXPECT_GT(pauses, 0U);
    EXPECT_EQ(aborts, 1U);
    EXPECT_EQ(overlaps, 0U);
}

TEST_F(EpochFenceTest, AttachAndConfigFlushAllowCrossThreadControl)
{
    Output output{};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    output.m_flush = [&] {
        std::future<void> control{std::async(std::launch::async, [&] { session->setVisible(false); })};
        EXPECT_EQ(control.wait_for(kCloseTimeoutBudget), std::future_status::ready);
    };
    source->m_attach = [&] {
        std::future<void> config{std::async(std::launch::async, [&] {
            source->m_sink->onConfigTransition(source->m_info, kInitialEpoch);
        })};
        EXPECT_EQ(config.wait_for(kCloseTimeoutBudget), std::future_status::ready);
        EXPECT_EQ(session->openWithSource(std::make_shared<Source>()).code, ErrorCode::Aborted);
        return Status::Ok();
    };
    ASSERT_TRUE(session->openWithSource(source, &output).ok());
    EXPECT_FALSE(session->stats().visible);
    EXPECT_EQ(output.m_flushes.load(), 1U);
    EXPECT_GT(session->stats().streamEpoch, kInitialEpoch);
}

TEST_F(EpochFenceTest, AudioPassesFullVideoQueueWithoutGuiAndClosesDuringRender)
{
    constexpr std::size_t kPeriodFrames{1024U};
    constexpr double kBeyondVideoQueueSec{5.0};
    constexpr std::chrono::milliseconds kRenderInterval{2ms};
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(m_longClip).ok());
    session->setAudioAudible(true);
    ASSERT_TRUE(session->start().ok());
    AudioRouter& router{*runtime.audioRouter()};
    const AudioTrackId track{session->audioTrackId()};
    std::atomic<bool> stop{};
    std::thread render{[&] {
        std::array<int16_t, kPeriodFrames * kDefaultAudioChannels> block{};
        while (!stop.load())
        {
            router.renderBlockForTest(block.data(), kPeriodFrames, 0.0);
            std::this_thread::sleep_for(kRenderInterval);
        }
    }};
    const Clock::time_point deadline{Clock::now() + kAudioActivationTimeout};
    AudioClockSnapshot snapshot{};
    while (Clock::now() < deadline)
    {
        snapshot = router.readTrackClockSnapshot(track);
        if (snapshot.valid && snapshot.ptsSec > kBeyondVideoQueueSec)
            break;
        std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    EXPECT_TRUE(snapshot.valid);
    EXPECT_GT(snapshot.ptsSec, kBeyondVideoQueueSec);
    EXPECT_EQ(session->stats().presentedVideoFrames, 0U);
    session->setAudioAudible(false);
    session->setAudioAudible(true);
    EXPECT_TRUE(session->seek(kSeekMinTargetSec).ok());
    const Clock::time_point begin{Clock::now()};
    session->close();
    stop = true;
    render.join();
    EXPECT_LT(Clock::now() - begin, kCloseTimeoutBudget);
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
    EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
}

TEST_F(EpochFenceTest, ReplayRestartsSameSessionAndResetsCycleOnly)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_TRUE(session->open(m_seekClip).ok());
    ASSERT_TRUE(session->start().ok());
    const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
    while (!session->isFinished() && Clock::now() < deadline)
    {
        session->pollDueFrame(steadyNowSeconds());
        std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    ASSERT_EQ(session->state(), PlayerState::EndOfFile);
    const PlaybackSessionStats before{session->stats()};
    ASSERT_GT(before.presentedVideoFrames, 0U);
    session->setDecodeTierPolicy(DecodeTierPolicy::LockKeyFrameOnly);
    ASSERT_EQ(session->stats().decodeTier, DecodeTier::KeyFrameOnly);
    ASSERT_TRUE(session->replay().ok());
    const PlaybackSessionStats after{session->stats()};
    EXPECT_EQ(after.streamEpoch, before.streamEpoch + 1U);
    EXPECT_EQ(after.decodeTier, DecodeTier::KeyFrameOnly);
    EXPECT_EQ(after.cyclePresentedVideoFrames, 0U);
    EXPECT_EQ(after.presentedVideoFrames, before.presentedVideoFrames);
    EXPECT_EQ(after.decodedVideoFrames, before.decodedVideoFrames + after.cycleDecodedVideoFrames);
    EXPECT_EQ(session->state(), PlayerState::Playing);
    session->setDecodeTierPolicy(DecodeTierPolicy::Auto);
    const Clock::time_point restartDeadline{Clock::now() + kStablePollTimeout};
    PolledVideoFrame first{};
    while (Clock::now() < restartDeadline && first.result != FramePollResult::FrameReady)
    {
        first = session->pollDueFrame(steadyNowSeconds());
        std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    ASSERT_EQ(first.result, FramePollResult::FrameReady);
    EXPECT_EQ(first.frame.epoch, after.streamEpoch);
    ASSERT_TRUE(first.frame.valid());
    if (first.hasGpuFrame())
        EXPECT_EQ(first.gpuFrame.epoch, after.streamEpoch);
}

TEST_F(EpochFenceTest, ReplayRejectsLiveAndArbitratesWithUnmute)
{
    for (const bool live : {false, true})
    {
        EngineRuntime runtime{};
        const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        auto source{std::make_shared<Source>()};
        source->m_live = live;
        ASSERT_TRUE(session->openWithSource(source).ok());
        ASSERT_TRUE(session->start().ok());
        source->m_sink->onEndOfStream(kInitialEpoch);
        const Clock::time_point deadline{Clock::now() + kStablePollTimeout};
        while (!session->isFinished() && Clock::now() < deadline)
            std::this_thread::sleep_for(kDecodeProbeInterval);
        ASSERT_EQ(session->state(), PlayerState::EndOfFile);
        if (live)
        {
            EXPECT_EQ(session->replay().code, ErrorCode::NotSupported);
            EXPECT_EQ(source->m_seeks, 0U);
            continue;
        }
        std::thread activate{[session] { session->setAudioAudible(true); }};
        EXPECT_TRUE(session->replay().ok());
        activate.join();
        EXPECT_EQ(source->m_seeks, 1U);
        EXPECT_EQ(session->stats().streamEpoch, kInitialEpoch + 1U);
        EXPECT_EQ(session->state(), PlayerState::Playing);
        session->close();
        EXPECT_EQ(runtime.audioRouter()->stats().activeTrackCount, 0U);
    }
}

TEST_F(EpochFenceTest, LargePcmPacketsSurviveRingBackpressureWithoutSampleLoss)
{
    EngineRuntime runtime{};
    const std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    auto source{std::make_shared<Source>()};
    ASSERT_TRUE(session->openWithSource(source).ok());
    session->setAudioAudible(true);
    ASSERT_TRUE(session->start().ok());
    auto samples{std::make_shared<std::vector<int16_t>>(kFlacFrames * kDefaultAudioChannels, kPcmLevel)};
    for (std::size_t index{}; index < kPacketCount; ++index)
    {
        MediaPacket packet{};
        packet.mediaType = MediaType::Audio;
        packet.streamEpoch = kInitialEpoch;
        packet.ptsSec = kPacketStartSec + static_cast<double>(index * kFlacFrames) / kDefaultAudioSampleRate;
        packet.owner = samples;
        packet.data = reinterpret_cast<const uint8_t*>(samples->data());
        packet.size = samples->size() * sizeof(int16_t);
        ASSERT_TRUE(source->m_sink->onPacket(packet));
    }
    source->m_sink->onEndOfStream(kInitialEpoch);
    const Clock::time_point deadline{Clock::now() + kAudioActivationTimeout};
    while (session->stats().decodedAudioFrames < kPacketCount / 2U && Clock::now() < deadline)
        std::this_thread::sleep_for(kDecodeProbeInterval);
    const AudioTrackId track{session->audioTrackId()};
    std::size_t rendered{};
    std::vector<int16_t> block(kMaxPcmChunkFrames * kDefaultAudioChannels);
    while (Clock::now() < deadline && !session->isFinished())
    {
        runtime.audioRouter()->renderBlockForTest(block.data(), kMaxPcmChunkFrames, 0.0);
        rendered += std::count_if(block.begin(), block.end(), [](int16_t value) { return value > 0; });
        std::this_thread::sleep_for(kDecodeProbeInterval);
    }
    constexpr std::size_t kSilentFadeStart{kDefaultAudioChannels};
    EXPECT_EQ(rendered + kSilentFadeStart, kPacketCount * kFlacFrames * kDefaultAudioChannels);
    EXPECT_EQ(session->stats().decodedAudioFrames, kPacketCount);
    EXPECT_EQ(session->state(), PlayerState::EndOfFile);
    EXPECT_NEAR(runtime.audioRouter()->readTrackClockSnapshot(track).ptsSec,
                kPacketStartSec + static_cast<double>(kPacketCount * kFlacFrames) / kDefaultAudioSampleRate, kPtsTolerance);
    session->setAudioAudible(false);
    session->setAudioAudible(true);
    EXPECT_EQ(source->m_seeks, 1U);
    EXPECT_EQ(session->state(), PlayerState::Playing);
}
} // namespace session_cases
} // namespace
