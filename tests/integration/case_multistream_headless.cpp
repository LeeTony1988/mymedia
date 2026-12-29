#include <gtest/gtest.h>
#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/media_packet.h>
#include <mymedia/engine/media_source.h>
#include <mymedia/engine/playback_session.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <dirent.h>
#endif

#if defined(AVCODEC_AVCODEC_H) || defined(AVFORMAT_AVFORMAT_H) || defined(AVUTIL_AVUTIL_H) || defined(SWSCALE_SWSCALE_H) || defined(SWRESAMPLE_SWRESAMPLE_H)
#error "Public headers must compile without leaking FFmpeg headers"
#endif

namespace
{
using namespace std::chrono_literals;
using mymedia::base::PacketQueueLimits;
using mymedia::base::Status;
using mymedia::engine::DecodePriority;
using mymedia::engine::DecodeTierPolicy;
using mymedia::engine::EngineRuntime;
using mymedia::engine::EngineRuntimeConfig;
using mymedia::engine::EngineRuntimeStats;
using mymedia::engine::FramePollResult;
using mymedia::engine::IMediaPacketSink;
using mymedia::engine::IMediaSource;
using mymedia::engine::MediaInfo;
using mymedia::engine::MediaPacket;
using mymedia::engine::MediaType;
using mymedia::engine::PlaybackSession;
using mymedia::engine::PlaybackSessionStats;
using mymedia::engine::PlayerState;
using mymedia::engine::PolledVideoFrame;
using mymedia::engine::SeekMode;
using mymedia::engine::SourceCapabilities;
using mymedia::engine::SourceDeliveryMode;
using mymedia::engine::StreamEpoch;
using mymedia::engine::StreamProfile;
using mymedia::engine::kInitialEpoch;
using mymedia::engine::kInvalidEpoch;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr int kClipWidth{480};
constexpr int kClipHeight{270};
constexpr int kClipFps{30};
constexpr int kClipDurationSec{4};
constexpr int kClipGopFrames{15};
constexpr int kAudioSampleRate{44100};
constexpr int kAudioFrequency{440};
constexpr char kClipName[]{"multistream_headless.mp4"};
constexpr double kMillisecondsPerSecond{1000.0};
constexpr int kFfmpegSuccessExitCode{0};

constexpr int kMockWidth{320};
constexpr int kMockHeight{240};
constexpr double kMockFps{30.0};
constexpr double kMockDurationSec{10.0};
constexpr std::size_t kMockPacketSize{64U};
constexpr char kMockVideoCodec[]{"h264"};
constexpr double kMockSeekTargetSec{2.0};
constexpr std::size_t kMockStalePackets{2U};
constexpr std::size_t kMockMinWorkerCount{2U};
constexpr std::size_t kMockSwWorkerCount{2U};

constexpr std::size_t kHeadlessRouteTotal{64U};
constexpr std::size_t kSmallStageCount{4U};
constexpr std::chrono::milliseconds kSmallStageDuration{600ms};
constexpr std::chrono::milliseconds kFocusStageDuration{1800ms};
constexpr std::chrono::milliseconds kFocusMinimumDuration{1500ms};
constexpr std::chrono::milliseconds kPollTickInterval{16ms};
constexpr std::size_t kFocusMinimumPresentedFrames{30U};
constexpr double kFocusMinimumFps{15.0};
constexpr std::size_t kMaxThreadBudget{28U};
constexpr std::chrono::milliseconds kSampleInterval{200ms};
constexpr std::chrono::milliseconds kThreadReclaimSettle{50ms};
constexpr std::size_t kExpectedZeroSessions{0U};
constexpr int kFocusWidth{1920};
constexpr int kFocusHeight{1080};
constexpr std::chrono::seconds kSteadyWindow{30s};
constexpr std::chrono::seconds kWarmup{1s};
constexpr std::chrono::seconds kEofMargin{3s};
constexpr int kLongClipSeconds{static_cast<int>((kWarmup + kSteadyWindow + kEofMargin).count())};
constexpr double kSteadyFpsTarget{29.5};
constexpr uint64_t kWorkingSetTargetBytes{22ULL * 1024ULL * mymedia::base::kBytesPerMiB / 10ULL}; // 2.2 GiB

std::size_t countProcessThreads()
{
#ifdef _WIN32
    const DWORD processId{GetCurrentProcessId()};
    const HANDLE snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)};
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0U;
    THREADENTRY32 entry{};
    entry.dwSize = static_cast<DWORD>(sizeof(entry));
    std::size_t count{0U};
    if (Thread32First(snapshot, &entry) != 0)
    {
        do
        {
            if (entry.th32OwnerProcessID == processId)
                ++count;
        } while (Thread32Next(snapshot, &entry) != 0);
    }
    CloseHandle(snapshot);
    return count;
#elif defined(__linux__)
    DIR* directory{opendir("/proc/self/task")};
    if (!directory)
        return 0U;
    std::size_t count{0U};
    while (const dirent* entry{readdir(directory)})
    {
        if (entry->d_name[0] != '.')
            ++count;
    }
    closedir(directory);
    return count;
#else
    return 0U;
#endif
}

double steadyNowSeconds()
{
    return std::chrono::duration<double>{Clock::now().time_since_epoch()}.count();
}

std::string buildClipCommand(const fs::path& output, int width, int height, int durationSec)
{
    std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\" -nostdin -v error -y -f lavfi -i \"testsrc2=size="
        + std::to_string(width) + "x" + std::to_string(height) + ":rate=" + std::to_string(kClipFps)
        + ":duration=" + std::to_string(durationSec) + "\" -f lavfi -i \"sine=frequency=" + std::to_string(kAudioFrequency)
        + ":sample_rate=" + std::to_string(kAudioSampleRate) + ":duration=" + std::to_string(durationSec)
        + "\" -map 0:v -map 1:a -c:v libx264 -preset ultrafast -g " + std::to_string(kClipGopFrames)
        + " -bf 0 -pix_fmt yuv420p -c:a aac \"" + output.string() + "\""};
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    return command;
}

class TempClip
{
public:
    explicit TempClip(int width = kClipWidth, int height = kClipHeight, int durationSec = kClipDurationSec)
    {
        std::error_code error{};
        m_directory = fs::path{MYMEDIA_TEST_TEMP_DIR} / ("multistream-" + std::to_string(Clock::now().time_since_epoch().count()));
        m_ready = fs::create_directory(m_directory, error);
        if (!m_ready)
            return;
        m_path = m_directory / kClipName;
        m_pathString = m_path.string();
        m_ready = std::system(buildClipCommand(m_path, width, height, durationSec).c_str()) == kFfmpegSuccessExitCode;
    }

    ~TempClip()
    {
        std::error_code error{};
        if (!m_path.empty())
            fs::remove(m_path, error);
        if (!m_directory.empty())
            fs::remove(m_directory, error);
    }

    TempClip(const TempClip&) = delete;
    TempClip& operator=(const TempClip&) = delete;

    bool ready() const
    {
        return m_ready;
    }

    const std::string& path() const
    {
        return m_pathString;
    }

private:
    fs::path m_directory{};
    fs::path m_path{};
    std::string m_pathString{};
    bool m_ready{false};
};

class MockPushSource final : public IMediaSource
{
public:
    SourceCapabilities capabilities() const noexcept override
    {
        SourceCapabilities capabilities{};
        capabilities.deliveryMode = SourceDeliveryMode::PushAsync;
        capabilities.isLive = false;
        capabilities.seekable = true;
        capabilities.supportsSubStream = true;
        capabilities.durationSec = kMockDurationSec;
        return capabilities;
    }

    MediaInfo mediaInfo() const override
    {
        MediaInfo info{};
        info.video.streamIndex = 0;
        info.video.width = kMockWidth;
        info.video.height = kMockHeight;
        info.video.fps = kMockFps;
        info.video.codec = kMockVideoCodec;
        info.durationSec = kMockDurationSec;
        return info;
    }

    Status attachSink(IMediaPacketSink* sink, StreamEpoch initialEpoch) override
    {
        m_sink = sink;
        ++m_attachCount;
        m_attachedEpoch = initialEpoch;
        return Status::Ok();
    }

    void detachSink() noexcept override
    {
        m_sink = nullptr;
        ++m_detachCount;
    }

    Status pullBatch(std::size_t, StreamEpoch, bool& reachedEof) override
    {
        reachedEof = false;
        ++m_pullCount;
        return Status::Ok();
    }

    Status requestSeek(double targetSec, SeekMode mode, StreamEpoch newEpoch) override
    {
        ++m_seekCount;
        m_lastSeekTargetSec = targetSec;
        m_lastSeekMode = mode;
        m_lastSeekEpoch = newEpoch;
        return Status::Ok();
    }

    Status switchProfile(StreamProfile profile, StreamEpoch newEpoch) override
    {
        ++m_switchCount;
        m_lastProfile = profile;
        m_lastSwitchEpoch = newEpoch;
        return Status::Ok();
    }

    void setDemandActive(bool) noexcept override
    {
        ++m_demandCount;
    }

    void cancel() noexcept override
    {
        ++m_cancelCount;
    }

    bool pushPacket(const MediaPacket& packet) const
    {
        return m_sink ? m_sink->onPacket(packet) : false;
    }

    IMediaPacketSink* sink() const
    {
        return m_sink;
    }

    int attachCount() const
    {
        return m_attachCount;
    }

    int detachCount() const
    {
        return m_detachCount;
    }

    int cancelCount() const
    {
        return m_cancelCount;
    }

    int seekCount() const
    {
        return m_seekCount;
    }

    int switchCount() const
    {
        return m_switchCount;
    }

    StreamEpoch attachedEpoch() const
    {
        return m_attachedEpoch;
    }

    double lastSeekTargetSec() const
    {
        return m_lastSeekTargetSec;
    }

    SeekMode lastSeekMode() const
    {
        return m_lastSeekMode;
    }

    StreamEpoch lastSeekEpoch() const
    {
        return m_lastSeekEpoch;
    }

    StreamEpoch lastSwitchEpoch() const
    {
        return m_lastSwitchEpoch;
    }

    StreamProfile lastProfile() const
    {
        return m_lastProfile;
    }

private:
    IMediaPacketSink* m_sink{nullptr};
    int m_attachCount{0};
    int m_detachCount{0};
    int m_cancelCount{0};
    int m_seekCount{0};
    int m_switchCount{0};
    int m_pullCount{0};
    int m_demandCount{0};
    StreamEpoch m_attachedEpoch{kInvalidEpoch};
    double m_lastSeekTargetSec{0.0};
    SeekMode m_lastSeekMode{SeekMode::Accurate};
    StreamEpoch m_lastSeekEpoch{kInvalidEpoch};
    StreamProfile m_lastProfile{StreamProfile::Primary};
    StreamEpoch m_lastSwitchEpoch{kInvalidEpoch};
};

struct StageOutcome
{
    std::size_t m_routeCount{0U};
    std::size_t m_failures{0U};
    std::string m_failureDetail{};
    std::size_t m_routesWithProgress{0U};
    std::size_t m_presentedTotal{0U};
    std::size_t m_pollTicks{0U};
    std::size_t m_minRoutePresented{0U};
    std::size_t m_focusPresented{0U};
    double m_focusFps{0.0};
    std::uint64_t m_peakWorkingSetBytes{0U};
    std::size_t m_steadyThreads{0U};
    std::size_t m_runtimeActiveSessions{0U};
    std::size_t m_runtimeVisibleSessions{0U};
    std::uint64_t m_runtimeWorkingSetBytes{0U};
    double m_openMs{0.0};
    double m_pollMs{0.0};
    double m_closeMs{0.0};
};

void recordStageFailure(StageOutcome& outcome, const std::string& detail)
{
    if (outcome.m_failures == 0U)
        outcome.m_failureDetail = detail;
    ++outcome.m_failures;
}

StageOutcome runStage(EngineRuntime& runtime, const std::string& clip, std::size_t routeCount,
                      std::chrono::milliseconds duration, bool focusMode, bool sampleThreads,
                      const std::string& focusClip = {}, std::chrono::milliseconds warmup = 0ms)
{
    StageOutcome outcome{};
    outcome.m_routeCount = routeCount;
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    sessions.reserve(routeCount);
    for (std::size_t index{0}; index < routeCount; ++index)
    {
        std::shared_ptr<PlaybackSession> session{runtime.createSession()};
        if (!session)
        {
            recordStageFailure(outcome, "createSession returned null index=" + std::to_string(index));
            return outcome;
        }
        sessions.push_back(std::move(session));
    }
    if (focusMode && !sessions.empty())
    {
        sessions[0]->setPriority(DecodePriority::High);
        sessions[0]->setDecodeTierPolicy(DecodeTierPolicy::LockFull);
        for (std::size_t index{1}; index < sessions.size(); ++index)
            sessions[index]->setPriority(index % 2U == 0U ? DecodePriority::Normal : DecodePriority::Low);
    }

    std::vector<std::string> openErrors(routeCount);
    std::atomic<std::size_t> openFailures{0U};
    const Clock::time_point openStart{Clock::now()};
    {
        std::vector<std::thread> openThreads{};
        openThreads.reserve(routeCount);
        for (std::size_t index{0}; index < routeCount; ++index)
        {
            openThreads.emplace_back([&, index] {
                const std::string& input{index == 0U && !focusClip.empty() ? focusClip : clip};
                const Status openStatus{sessions[index]->open(input, nullptr, nullptr)};
                if (!openStatus.ok())
                {
                    openErrors[index] = "open: " + openStatus.message;
                    openFailures.fetch_add(1U, std::memory_order_acq_rel);
                    return;
                }
                const Status startStatus{sessions[index]->start()};
                if (!startStatus.ok())
                {
                    openErrors[index] = "start: " + startStatus.message;
                    openFailures.fetch_add(1U, std::memory_order_acq_rel);
                }
            });
        }
        for (std::thread& thread : openThreads)
            thread.join();
    }
    outcome.m_openMs = std::chrono::duration<double, std::milli>(Clock::now() - openStart).count();
    if (openFailures.load() > 0U)
    {
        for (std::size_t index{0}; index < routeCount; ++index)
        {
            if (!openErrors[index].empty())
            {
                recordStageFailure(outcome, "route=" + std::to_string(index) + " " + openErrors[index]);
                break;
            }
        }
        for (const auto& session : sessions)
            session->close();
        return outcome;
    }

    if (!focusClip.empty())
    {
        const MediaInfo info{sessions.front()->mediaInfo()};
        EXPECT_EQ(info.video.width, kFocusWidth);
        EXPECT_EQ(info.video.height, kFocusHeight);
        EXPECT_DOUBLE_EQ(info.video.fps, kClipFps);
    }
    const Clock::time_point warmupEnd{Clock::now() + warmup};
    for (Clock::time_point tick{Clock::now()}; tick < warmupEnd; tick += kPollTickInterval)
    {
        std::this_thread::sleep_until(tick);
        const double nowSec{steadyNowSeconds()};
        for (const std::shared_ptr<PlaybackSession>& session : sessions)
            (void)session->pollDueFrame(nowSec);
    }
    std::vector<std::size_t> presented(routeCount, 0U);
    const Clock::time_point pollStart{Clock::now()};
    const Clock::time_point pollDeadline{pollStart + duration};
    Clock::time_point nextTick{pollStart};
    Clock::time_point nextSample{pollStart};
    std::size_t tickCount{0U};
    std::size_t steadyThreads{0U};
    std::uint64_t peakWorkingSet{0U};
    while (Clock::now() < pollDeadline)
    {
        const double nowSec{steadyNowSeconds()};
        for (std::size_t index{0}; index < routeCount; ++index)
        {
            const PolledVideoFrame polled{sessions[index]->pollDueFrame(nowSec)};
            if (polled.result == FramePollResult::FrameReady)
                ++presented[index];
        }
        if (Clock::now() >= nextSample)
        {
            if (sampleThreads)
            {
                const std::size_t threads{countProcessThreads()};
                if (threads == 0U)
                    recordStageFailure(outcome, "Thread snapshot failed");
                steadyThreads = std::max(steadyThreads, threads);
            }
            if (focusMode && sessions.front()->stats().decodeTier != mymedia::engine::DecodeTier::Full)
                recordStageFailure(outcome, "Focus route left Full tier");
            peakWorkingSet = std::max(peakWorkingSet, runtime.stats().processWorkingSetBytes);
            nextSample += kSampleInterval;
        }
        ++tickCount;
        nextTick += kPollTickInterval;
        std::this_thread::sleep_until(nextTick);
    }
    outcome.m_pollTicks = tickCount;
    outcome.m_pollMs = std::chrono::duration<double, std::milli>(Clock::now() - pollStart).count();

    const EngineRuntimeStats runtimeStats{runtime.stats()};
    outcome.m_runtimeActiveSessions = runtimeStats.activeSessions;
    outcome.m_runtimeVisibleSessions = runtimeStats.visibleSessions;
    outcome.m_runtimeWorkingSetBytes = runtimeStats.processWorkingSetBytes;
    outcome.m_peakWorkingSetBytes = std::max(peakWorkingSet, runtimeStats.processWorkingSetBytes);
    outcome.m_steadyThreads = steadyThreads;
    outcome.m_routesWithProgress = 0U;
    outcome.m_minRoutePresented = presented.empty() ? 0U : presented[0];
    for (std::size_t index{0}; index < routeCount; ++index)
    {
        outcome.m_presentedTotal += presented[index];
        if (presented[index] > 0U)
            ++outcome.m_routesWithProgress;
        outcome.m_minRoutePresented = std::min(outcome.m_minRoutePresented, presented[index]);
        const PlayerState state{sessions[index]->state()};
        if (state != PlayerState::Playing)
        {
            recordStageFailure(outcome, "route=" + std::to_string(index) + " state=" + std::to_string(static_cast<int>(state)));
            break;
        }
        if (!sessions[index]->status().ok())
        {
            recordStageFailure(outcome, "route=" + std::to_string(index) + " status=" + sessions[index]->status().message);
            break;
        }
    }
    if (!sessions.empty())
    {
        outcome.m_focusPresented = presented[0];
        const double pollSeconds{outcome.m_pollMs / kMillisecondsPerSecond};
        outcome.m_focusFps = pollSeconds > 0.0 ? static_cast<double>(outcome.m_focusPresented) / pollSeconds : 0.0;
    }

    const Clock::time_point closeStart{Clock::now()};
    {
        std::vector<std::thread> closeThreads{};
        closeThreads.reserve(routeCount);
        for (std::size_t index{0}; index < routeCount; ++index)
            closeThreads.emplace_back([&, index] { sessions[index]->close(); });
        for (std::thread& thread : closeThreads)
            thread.join();
    }
    outcome.m_closeMs = std::chrono::duration<double, std::milli>(Clock::now() - closeStart).count();
    for (std::size_t index{0}; index < routeCount; ++index)
    {
        if (sessions[index]->state() != PlayerState::Stopped)
        {
            recordStageFailure(outcome, "route=" + std::to_string(index) + " not stopped after close");
            break;
        }
    }
    sessions.clear();
    return outcome;
}
} // namespace

TEST(MultiStreamHeadlessTest, PublicHeadersRequireZeroFfmpegIncludes)
{
    EngineRuntimeConfig config{};
    EXPECT_EQ(config.minDemuxWorkers, kMockMinWorkerCount);
    const PacketQueueLimits limits{mymedia::base::packetQueueLimitsForActiveSessions(kHeadlessRouteTotal)};
    EXPECT_EQ(limits.maxItems, 24U);
    MediaPacket packet{};
    EXPECT_EQ(packet.streamEpoch, kInitialEpoch);
    EXPECT_EQ(packet.mediaType, MediaType::Unknown);
    SUCCEED();
}

TEST(MultiStreamHeadlessTest, PushAsyncMockSourceIntegratesWithSessionAndEpochFilter)
{
    EngineRuntimeConfig config{};
    config.minDemuxWorkers = kMockMinWorkerCount;
    config.hwDecodeWorkers = 1U;
    config.swDecodeWorkers = kMockSwWorkerCount;
    EngineRuntime runtime{config};
    std::shared_ptr<PlaybackSession> session{runtime.createSession()};
    ASSERT_NE(session, nullptr);
    std::shared_ptr<MockPushSource> source{std::make_shared<MockPushSource>()};
    const SourceCapabilities capabilities{source->capabilities()};
    EXPECT_EQ(capabilities.deliveryMode, SourceDeliveryMode::PushAsync);

    const Status openStatus{session->openWithSource(source, nullptr, nullptr)};
    ASSERT_TRUE(openStatus.ok()) << openStatus.message;
    EXPECT_EQ(source->attachCount(), 1);
    EXPECT_NE(source->sink(), nullptr);
    EXPECT_EQ(source->attachedEpoch(), kInitialEpoch);
    EXPECT_EQ(session->state(), PlayerState::Opened);

    ASSERT_TRUE(session->start().ok());
    EXPECT_EQ(session->state(), PlayerState::Playing);
    const StreamEpoch initialEpoch{session->stats().streamEpoch};
    EXPECT_EQ(initialEpoch, kInitialEpoch);

    const Status seekStatus{session->seek(kMockSeekTargetSec, SeekMode::Accurate)};
    ASSERT_TRUE(seekStatus.ok()) << seekStatus.message;
    EXPECT_EQ(source->seekCount(), 1);
    EXPECT_DOUBLE_EQ(source->lastSeekTargetSec(), kMockSeekTargetSec);
    EXPECT_EQ(source->lastSeekMode(), SeekMode::Accurate);
    const StreamEpoch afterSeek{session->stats().streamEpoch};
    EXPECT_GT(afterSeek, initialEpoch);
    EXPECT_EQ(source->lastSeekEpoch(), afterSeek);

    const Status switchStatus{session->switchStreamProfile(StreamProfile::SubStream)};
    ASSERT_TRUE(switchStatus.ok()) << switchStatus.message;
    EXPECT_EQ(source->switchCount(), 1);
    EXPECT_EQ(source->lastProfile(), StreamProfile::SubStream);
    const StreamEpoch afterSwitch{session->stats().streamEpoch};
    EXPECT_GT(afterSwitch, afterSeek);
    EXPECT_EQ(source->lastSwitchEpoch(), afterSwitch);

    IMediaPacketSink* sink{source->sink()};
    ASSERT_NE(sink, nullptr);
    MediaPacket stalePacket{};
    stalePacket.mediaType = MediaType::Video;
    stalePacket.streamEpoch = afterSeek;
    stalePacket.byteCharge = kMockPacketSize;
    stalePacket.size = kMockPacketSize;
    stalePacket.isKeyFrame = true;
    EXPECT_TRUE(sink->onPacket(stalePacket));
    MediaPacket olderPacket{stalePacket};
    olderPacket.streamEpoch = initialEpoch;
    EXPECT_TRUE(sink->onPacket(olderPacket));

    const PlaybackSessionStats stats{session->stats()};
    EXPECT_EQ(stats.streamEpoch, afterSwitch);
    EXPECT_EQ(stats.droppedStalePackets, kMockStalePackets);
    EXPECT_EQ(stats.decodedVideoFrames, 0U);
    EXPECT_TRUE(session->status().ok()) << session->status().message;
    EXPECT_EQ(session->state(), PlayerState::Playing);

    session->close();
    EXPECT_GE(source->detachCount(), 1);
    EXPECT_GE(source->cancelCount(), 1);
    session.reset();
    runtime.shutdown();
}

TEST(MultiStreamHeadlessTest, HeadlessMultiStream64ChannelsRespectsThreadBudgetAndFocusPriority)
{
    TempClip clip{};
    ASSERT_TRUE(clip.ready()) << "Failed to generate ffmpeg clip";
    const std::size_t baselineThreads{countProcessThreads()};
    ASSERT_GT(baselineThreads, 0U);

    EngineRuntime runtime{};
    const std::size_t stageCounts[kSmallStageCount] = {1U, 4U, 16U, 32U};
    std::cout << "[MultiStreamHeadless] baselineThreads=" << baselineThreads << std::endl;
    for (const std::size_t routes : stageCounts)
    {
        const StageOutcome outcome{runStage(runtime, clip.path(), routes, kSmallStageDuration, false, false)};
        EXPECT_EQ(outcome.m_failures, 0U) << "routes=" << routes << " " << outcome.m_failureDetail;
        EXPECT_EQ(outcome.m_routesWithProgress, routes) << "routes=" << routes;
        std::cout << "[MultiStreamHeadless] stage routes=" << routes << " routesWithProgress=" << outcome.m_routesWithProgress
                  << " framesTotal=" << outcome.m_presentedTotal << " pollTicks=" << outcome.m_pollTicks
                  << " minRoutePresented=" << outcome.m_minRoutePresented << " openMs=" << outcome.m_openMs
                  << " pollMs=" << outcome.m_pollMs << " closeMs=" << outcome.m_closeMs << std::endl;
    }

    const StageOutcome focusOutcome{runStage(runtime, clip.path(), kHeadlessRouteTotal, kFocusStageDuration, true, true)};
    EXPECT_EQ(focusOutcome.m_failures, 0U) << focusOutcome.m_failureDetail;
    EXPECT_EQ(focusOutcome.m_routesWithProgress, kHeadlessRouteTotal);
    EXPECT_GT(focusOutcome.m_minRoutePresented, 0U);
    EXPECT_GE(focusOutcome.m_pollMs, static_cast<double>(kFocusMinimumDuration.count()));
    EXPECT_GE(focusOutcome.m_focusPresented, kFocusMinimumPresentedFrames);
    EXPECT_GE(focusOutcome.m_focusFps, kFocusMinimumFps);
    EXPECT_EQ(focusOutcome.m_runtimeActiveSessions, kHeadlessRouteTotal);
    EXPECT_EQ(focusOutcome.m_runtimeVisibleSessions, kHeadlessRouteTotal);
    EXPECT_GT(focusOutcome.m_runtimeWorkingSetBytes, 0U);
    EXPECT_GT(focusOutcome.m_peakWorkingSetBytes, 0U);

    const std::size_t addedThreads{focusOutcome.m_steadyThreads > baselineThreads ? focusOutcome.m_steadyThreads - baselineThreads : 0U};
    EXPECT_LE(addedThreads, kMaxThreadBudget);
    EXPECT_LE(focusOutcome.m_steadyThreads, kMaxThreadBudget);

    const Clock::time_point shutdownStart{Clock::now()};
    runtime.shutdown();
    const double shutdownMs{std::chrono::duration<double, std::milli>(Clock::now() - shutdownStart).count()};
    std::this_thread::sleep_for(kThreadReclaimSettle);
    const std::size_t postShutdownThreads{countProcessThreads()};
    EXPECT_LE(postShutdownThreads, baselineThreads);
    EXPECT_EQ(runtime.stats().activeSessions, kExpectedZeroSessions);
    EXPECT_EQ(runtime.createSession(), nullptr);

    RecordProperty("baseline_threads", std::to_string(baselineThreads));
    RecordProperty("steady_threads", std::to_string(focusOutcome.m_steadyThreads));
    RecordProperty("added_threads", std::to_string(addedThreads));
    RecordProperty("focus_frames", std::to_string(focusOutcome.m_focusPresented));
    RecordProperty("focus_fps", std::to_string(focusOutcome.m_focusFps));
    std::cout << "[MultiStreamHeadless] focus routes=" << kHeadlessRouteTotal << " baselineThreads=" << baselineThreads
              << " steadyThreads=" << focusOutcome.m_steadyThreads << " addedThreads=" << addedThreads
              << " focusFrames=" << focusOutcome.m_focusPresented << " focusFps=" << focusOutcome.m_focusFps
              << " routesWithProgress=" << focusOutcome.m_routesWithProgress
              << " framesTotal=" << focusOutcome.m_presentedTotal << " pollTicks=" << focusOutcome.m_pollTicks
              << " minRoutePresented=" << focusOutcome.m_minRoutePresented
              << " peakWorkingSetBytes=" << focusOutcome.m_peakWorkingSetBytes
              << " activeSessions=" << focusOutcome.m_runtimeActiveSessions
              << " visibleSessions=" << focusOutcome.m_runtimeVisibleSessions
              << " openMs=" << focusOutcome.m_openMs << " pollMs=" << focusOutcome.m_pollMs
              << " closeMs=" << focusOutcome.m_closeMs << " shutdownMs=" << shutdownMs
              << " postShutdownThreads=" << postShutdownThreads << std::endl;
}

TEST(MultiStreamHeadlessTest, Steady64RoutesWith1080p30FocusForThirtySeconds)
{
    const TempClip tiles{kClipWidth, kClipHeight, kLongClipSeconds};
    ASSERT_TRUE(tiles.ready());
    const TempClip focus{kFocusWidth, kFocusHeight, kLongClipSeconds};
    ASSERT_TRUE(focus.ready());
    const std::size_t baseline{countProcessThreads()};
    ASSERT_GT(baseline, 0U);
    EngineRuntimeConfig config{};
    config.enableSharedTextures = false;
    EngineRuntime runtime{config};
    const StageOutcome result{runStage(runtime, tiles.path(), kHeadlessRouteTotal, kSteadyWindow,
                                      true, true, focus.path(), kWarmup)};
    std::cout << "[MultiStreamHeadless] steady routes=" << kHeadlessRouteTotal
              << " focus=1920x1080p30 tiles=480x270p30 baselineThreads=" << baseline
              << " steadyThreads=" << result.m_steadyThreads << " peakWorkingSetBytes=" << result.m_peakWorkingSetBytes
              << " finalWorkingSetBytes=" << result.m_runtimeWorkingSetBytes << " focusFrames=" << result.m_focusPresented
              << " focusFps=" << result.m_focusFps << " pollMs=" << result.m_pollMs
              << " pollTicks=" << result.m_pollTicks << " routesWithProgress=" << result.m_routesWithProgress
              << " minRoutePresented=" << result.m_minRoutePresented << std::endl;
    RecordProperty("peak_threads", std::to_string(result.m_steadyThreads));
    RecordProperty("peak_working_set_bytes", std::to_string(result.m_peakWorkingSetBytes));
    RecordProperty("steady_focus_fps", std::to_string(result.m_focusFps));
    EXPECT_EQ(result.m_failures, 0U) << result.m_failureDetail;
    EXPECT_EQ(result.m_runtimeActiveSessions, kHeadlessRouteTotal);
    EXPECT_EQ(result.m_runtimeVisibleSessions, kHeadlessRouteTotal);
    EXPECT_EQ(result.m_routesWithProgress, kHeadlessRouteTotal);
    EXPECT_GE(result.m_pollMs, kSteadyWindow.count() * kMillisecondsPerSecond);
    EXPECT_GT(result.m_steadyThreads, baseline);
    EXPECT_LE(result.m_steadyThreads, kMaxThreadBudget);
    EXPECT_GT(result.m_runtimeWorkingSetBytes, 0U);
    EXPECT_LE(result.m_peakWorkingSetBytes, kWorkingSetTargetBytes);
    EXPECT_GE(result.m_focusFps, kSteadyFpsTarget);
    runtime.shutdown();
    EXPECT_EQ(runtime.stats().activeSessions, kExpectedZeroSessions);
}
