#include <SDL2/SDL.h>
#include <gtest/gtest.h>
#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <mymedia/base/status.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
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
    config.fileDemuxWorkers = kTinyDemuxWorkers;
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
                const mymedia::base::Status openStatus{sessions[index]->open(m_seekClip, nullptr, nullptr)};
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

    EngineRuntime runtime{};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    SdlAudioOutput audioOutput{};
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
    EngineRuntime runtime{};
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
    CloseObserver observer{};
    EngineRuntime runtime{};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(session->open(m_longClip, nullptr, &observer).ok());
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
                std::unique_lock lock{observer.m_mutex};
                ++ready;
                observer.m_condition.notify_all();
                observer.m_condition.wait(lock, [&] { return start; });
            }
            session->close();
            std::lock_guard lock{observer.m_mutex};
            EXPECT_TRUE(observer.m_finished);
            EXPECT_EQ(session->state(), PlayerState::Stopped);
            ++returned;
            observer.m_condition.notify_all();
        });
    }
    {
        std::unique_lock lock{observer.m_mutex};
        EXPECT_TRUE(observer.m_condition.wait_for(lock, kCloseTimeoutBudget, [&] { return ready == kCallers; }));
        start = true;
        observer.m_condition.notify_all();
        EXPECT_TRUE(observer.m_condition.wait_for(lock, kCloseTimeoutBudget, [&] { return observer.m_stops > 0U; }));
        EXPECT_FALSE(observer.m_condition.wait_for(lock, kEarlyReturnProbe, [&] { return returned > 0U; }));
        observer.m_release = true;
        observer.m_condition.notify_all();
    }
    for (std::thread& caller : callers)
        caller.join();
    EXPECT_LT(Clock::now() - begin, kCloseTimeoutBudget);
    EXPECT_EQ(observer.m_stops, 1U);
    EXPECT_EQ(returned, kCallers);
    const mymedia::engine::EngineRuntimeStats closed{runtime.stats()};
    EXPECT_EQ(closed.activeSessions, 0U);
    EXPECT_EQ(closed.visibleSessions, 0U);
    EXPECT_EQ(session->stats().queuedPacketItems, 0U);
    session.reset();
    EXPECT_EQ(runtime.stats().activeSessions, 0U);
    runtime.shutdown();
}
} // namespace
