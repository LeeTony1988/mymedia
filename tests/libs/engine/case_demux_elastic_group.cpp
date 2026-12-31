#include "demux_elastic_group.h"
#include "integration/scoped_test_file.h"
#include <gtest/gtest.h>
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Source = std::shared_ptr<FFmpegFileSource>;

constexpr std::size_t kSlowOpens{2U};
constexpr std::size_t kLocalFiles{4U};
constexpr std::size_t kMaxWorkers{12U};
constexpr std::size_t kRuntimeStreams{8U};
constexpr std::size_t kSeekQuota{2U};
constexpr std::size_t kQuotaRounds{24U};
constexpr std::size_t kDispatchCount{kQuotaRounds * (kSeekQuota + 1U)};
constexpr std::size_t kBatchLimit{6U};
constexpr StreamEpoch kSeekEpoch{kInitialEpoch + 1U};
constexpr StreamEpoch kLatestEpoch{5U};
constexpr StreamEpoch kStaleEpoch{3U};
constexpr double kTargetSec{1.0};
constexpr double kStaleTargetSec{2.0};
constexpr auto kCompensationDelay{10ms};
constexpr auto kSlowOpenDuration{1200ms};
constexpr auto kLocalDeadline{500ms};
constexpr auto kWaitLimit{1500ms};
constexpr auto kShutdownLimit{2000ms};
constexpr auto kSafetyRelease{4000ms};
constexpr auto kPollInterval{1ms};
constexpr auto kSlowSinkDelay{3ms};
constexpr auto kRoleExitDuration{80ms};
constexpr auto kOpenCancelWait{500ms};
constexpr std::chrono::microseconds kExpectedBudget{2000};
constexpr int64_t kFourSecondsUs{4'000'000};
constexpr StreamEpoch kResetHighEpoch{10U};
constexpr StreamEpoch kResetLowEpoch{2U};
constexpr char kClipOptions[]{
    " -nostdin -v error -f lavfi -i testsrc2=size=128x96:rate=30:duration=10"
    " -c:v libx264 -preset ultrafast -g 30 -bf 0 -pix_fmt yuv420p "};

template<class Predicate>
bool waitUntil(Predicate ready, std::chrono::milliseconds timeout = kWaitLimit)
{
    const Clock::time_point deadline{Clock::now() + timeout};
    while (!ready())
    {
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(kPollInterval);
    }
    return true;
}

class PacketProbe final : public IMediaPacketSink
{
public:
    bool onPacket(MediaPacket packet) noexcept override
    {
        if (m_inCallback.fetch_add(1U) != 0U)
            ++m_overlaps;
        const std::size_t ordinal{++m_packets};
        if (m_hook)
            m_hook(ordinal, packet.streamEpoch);
        if (packet.streamEpoch == kStaleEpoch)
            ++m_stalePackets;
        m_lastEpoch = packet.streamEpoch;
        --m_inCallback;
        return true;
    }

    void onConfigTransition(const MediaInfo&, uint64_t) noexcept override {}
    void onEndOfStream(StreamEpoch epoch) noexcept override { m_eofEpoch = epoch; }
    void onSourceError(const mymedia::base::Status&, StreamEpoch) noexcept override { ++m_errors; }

    std::function<void(std::size_t, StreamEpoch)> m_hook{};
    std::atomic<std::size_t> m_packets{};
    std::atomic<std::size_t> m_errors{};
    std::atomic<std::size_t> m_overlaps{};
    std::atomic<std::size_t> m_stalePackets{};
    std::atomic<StreamEpoch> m_lastEpoch{kInvalidEpoch};
    std::atomic<StreamEpoch> m_eofEpoch{kInvalidEpoch};

private:
    std::atomic<std::size_t> m_inCallback{};
};

class FirstPacketGate
{
public:
    void block(std::size_t ordinal, StreamEpoch)
    {
        if (ordinal == 1U)
        {
            m_entered.set_value();
            if (m_release.get_future().wait_for(kSafetyRelease) != std::future_status::ready)
                m_expired = true;
        }
    }

    bool entered() { return m_entered.get_future().wait_for(kWaitLimit) == std::future_status::ready; }
    void release() { m_release.set_value(); }
    bool expired() const { return m_expired.load(); }

private:
    std::promise<void> m_entered{};
    std::promise<void> m_release{};
    std::atomic<bool> m_expired{};
};

class DemuxElasticGroupTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        m_clip = std::make_unique<mymedia::tests::ScopedTestFile>("elastic-group.mp4");
        std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\"" + std::string{kClipOptions}
                            + "\"" + m_clip->path() + "\""};
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        ASSERT_EQ(std::system(command.c_str()), EXIT_SUCCESS);
    }

    static void TearDownTestSuite() { m_clip.reset(); }

    void open(Source& source, PacketProbe& probe)
    {
        source = std::make_shared<FFmpegFileSource>();
        const mymedia::base::Status opened{source->open(m_clip->path())};
        ASSERT_TRUE(opened.ok()) << opened.message;
        ASSERT_TRUE(source->capabilities().seekable);
        ASSERT_TRUE(source->attachSink(&probe, kInitialEpoch).ok());
    }

    static inline std::unique_ptr<mymedia::tests::ScopedTestFile> m_clip{};
};

TEST_F(DemuxElasticGroupTest, QueuedSynchronousOpenReturnsResourceExhaustedAtDeadline)
{
    ElasticGroupConfig config{kSingleWorker, kSingleWorker};
    config.openQueueTimeout = kRoleExitDuration;
    ThreadManager threads{config};
    DemuxElasticGroup group{threads};
    auto gate{std::make_shared<std::promise<void>>()};
    auto started{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(group.submitOpen({}, [gate, started] {
        started->set_value();
        gate->get_future().wait_for(kSafetyRelease);
    }));
    ASSERT_EQ(started->get_future().wait_for(kWaitLimit), std::future_status::ready);
    const Clock::time_point start{Clock::now()};
    const mymedia::base::Status result{group.open(std::make_shared<FFmpegFileSource>(), m_clip->path(), {})};
    gate->set_value();
    EXPECT_EQ(result.code, mymedia::base::ErrorCode::ResourceExhausted);
    EXPECT_LT(Clock::now() - start, kLocalDeadline);
}

TEST_F(DemuxElasticGroupTest, TwoSlowBlockingTasksDoNotStarveLocalFilesAndSeek)
{
    std::array<PacketProbe, kLocalFiles> probes{};
    std::array<Source, kLocalFiles> sources{};
    std::atomic<std::size_t> entered{};
    std::atomic<std::size_t> returned{};
    std::atomic<std::size_t> acceptedSeeks{};
    ThreadManager threads{{kSlowOpens, kMaxWorkers, kCompensationDelay}};
    DemuxElasticGroup group{threads};
    for (std::size_t index{}; index < kLocalFiles; ++index)
    {
        ASSERT_NO_FATAL_FAILURE(open(sources[index], probes[index]));
        probes[index].m_hook = [&, index](std::size_t ordinal, StreamEpoch epoch) {
            if (ordinal == 1U && epoch == kInitialEpoch
                && group.enqueueSeek(sources[index], kTargetSec, SeekMode::Accurate, kSeekEpoch))
                ++acceptedSeeks;
        };
    }
    for (std::size_t index{}; index < kSlowOpens; ++index)
        ASSERT_TRUE(group.submitOpen({}, [&] {
            ++entered;
            std::this_thread::sleep_for(kSlowOpenDuration);
            ++returned;
        }));
    ASSERT_TRUE(waitUntil([&] { return entered.load() == kSlowOpens; }));
    const Clock::time_point start{Clock::now()};
    for (const Source& source : sources)
        ASSERT_TRUE(group.addSource(source));
    const bool finished{waitUntil([&] {
        return std::all_of(probes.begin(), probes.end(), [](const PacketProbe& probe) {
            return probe.m_lastEpoch.load() == kSeekEpoch;
        });
    }, kLocalDeadline)};
    const Clock::duration elapsed{Clock::now() - start};
    std::cout << "Four first packets and post-seek packets ms="
              << std::chrono::duration<double, std::milli>{elapsed}.count() << '\n';
    EXPECT_TRUE(finished);
    EXPECT_LT(elapsed, kLocalDeadline);
    EXPECT_EQ(returned.load(), 0U);
    EXPECT_EQ(acceptedSeeks.load(), kLocalFiles);
    for (std::size_t index{}; index < kLocalFiles; ++index)
    {
        EXPECT_EQ(sources[index]->currentEpoch(), kSeekEpoch);
        EXPECT_EQ(probes[index].m_lastEpoch.load(), kSeekEpoch);
        EXPECT_EQ(probes[index].m_errors.load(), 0U);
    }
    group.shutdown();
    EXPECT_TRUE(threads.shutdownAll(kWaitLimit));
    EXPECT_EQ(returned.load(), kSlowOpens);
}

TEST_F(DemuxElasticGroupTest, SeekToReadFairnessQuotaPreventsReadStarvation)
{
    PacketProbe seeking{};
    PacketProbe reading{};
    Source sourceA{};
    Source sourceB{};
    ASSERT_NO_FATAL_FAILURE(open(sourceA, seeking));
    ASSERT_NO_FATAL_FAILURE(open(sourceB, reading));

    // Interleave a producer callback before every scheduler ticket on the
    // single worker. A seek is always pending when the next ticket runs.
    std::function<void()> produce{};
    std::promise<void> done{};
    std::size_t posted{};
    std::size_t lastPackets{};
    std::size_t successfulSeeks{};
    std::size_t readBatches{};
    StreamEpoch previousEpoch{kInitialEpoch};
    ThreadManager threads{{kSingleWorker, kSingleWorker}};
    DemuxElasticGroup group{threads};
    produce = [&] {
        if (posted > kDispatchCount)
            return;
        if (posted)
        {
            const std::size_t packets{reading.m_packets.load()};
            const StreamEpoch epoch{sourceA->currentEpoch()};
            const bool readTurn{posted % (kSeekQuota + 1U) == 0U};
            if (readTurn)
            {
                EXPECT_GT(packets, lastPackets) << "dispatch " << posted;
                EXPECT_EQ(epoch, previousEpoch);
                if (packets > lastPackets)
                    ++readBatches;
            }
            else
            {
                EXPECT_EQ(epoch, kInitialEpoch + posted) << "dispatch " << posted;
                EXPECT_EQ(packets, lastPackets);
                if (epoch > previousEpoch)
                    ++successfulSeeks;
            }
            previousEpoch = epoch;
            lastPackets = packets;
        }
        if (posted == kDispatchCount)
        {
            ++posted;
            sourceA->setDemandActive(false);
            sourceB->setDemandActive(false);
            done.set_value();
            return;
        }
        ++posted;
        EXPECT_TRUE(group.enqueueSeek(sourceA, kTargetSec, SeekMode::Accurate, kInitialEpoch + posted));
        EXPECT_TRUE(group.submitOpen({}, produce));
    };
    ASSERT_TRUE(group.submitOpen({}, [&] {
        EXPECT_TRUE(group.submitOpen({}, produce));
        EXPECT_TRUE(group.addSource(sourceA));
        EXPECT_TRUE(group.submitOpen({}, produce));
        EXPECT_TRUE(group.addSource(sourceB));
    }));
    const std::future_status result{done.get_future().wait_for(kWaitLimit)};
    group.shutdown();
    ASSERT_TRUE(threads.shutdownAll(kWaitLimit));
    ASSERT_EQ(result, std::future_status::ready);
    std::cout << "Quota seeks=" << successfulSeeks << " read batches=" << readBatches
              << " packets=" << lastPackets << '\n';
    EXPECT_EQ(successfulSeeks, kQuotaRounds * kSeekQuota);
    EXPECT_EQ(readBatches, kQuotaRounds);
    EXPECT_GE(lastPackets, kQuotaRounds);
    EXPECT_EQ(seeking.m_packets.load(), 0U);
    EXPECT_EQ(seeking.m_errors.load(), 0U);
    EXPECT_EQ(reading.m_errors.load(), 0U);
}

TEST_F(DemuxElasticGroupTest, PullBatchYieldsOnTimeBudgetLimit)
{
    PacketProbe probe{};
    probe.m_hook = [](std::size_t, StreamEpoch) { std::this_thread::sleep_for(kSlowSinkDelay); };
    Source source{};
    ASSERT_NO_FATAL_FAILURE(open(source, probe));
    ASSERT_EQ(kDemuxBatchBudgetUs, kExpectedBudget);
    ASSERT_EQ(kFileDemuxBatchSize, kBatchLimit);
    bool eof{};
    ASSERT_TRUE(source->pullBatch(kBatchLimit, kInitialEpoch, eof).ok());
    EXPECT_FALSE(eof);
    EXPECT_EQ(probe.m_errors.load(), 0U);
    EXPECT_GT(probe.m_packets.load(), 0U);
    EXPECT_LT(probe.m_packets.load(), kBatchLimit);
    std::cout << "Slow sink packets=" << probe.m_packets.load() << '\n';
}

TEST_F(DemuxElasticGroupTest, PerSourceStrictSerializationAndStaleSeekEpochIgnored)
{
    auto gate{std::make_shared<FirstPacketGate>()};
    PacketProbe probe{};
    probe.m_hook = [gate](std::size_t ordinal, StreamEpoch epoch) { gate->block(ordinal, epoch); };
    Source source{};
    ASSERT_NO_FATAL_FAILURE(open(source, probe));
    ThreadManager threads{{kSlowOpens, kMaxWorkers, kCompensationDelay}};
    DemuxElasticGroup group{threads};
    ASSERT_TRUE(group.addSource(source));
    const bool entered{gate->entered()};
    EXPECT_TRUE(entered);
    EXPECT_TRUE(group.enqueueSeek(source, kTargetSec, SeekMode::Accurate, kLatestEpoch));
    EXPECT_TRUE(group.enqueueSeek(source, kStaleTargetSec, SeekMode::Accurate, kStaleEpoch));
    for (std::size_t index{}; index < kMaxWorkers; ++index)
        group.wake(source);
    EXPECT_EQ(source->currentEpoch(), kInitialEpoch);
    gate->release();
    EXPECT_TRUE(waitUntil([&] { return probe.m_eofEpoch.load() != kInvalidEpoch; }));
    group.shutdown();
    ASSERT_TRUE(threads.shutdownAll(kWaitLimit));
    EXPECT_FALSE(gate->expired());
    EXPECT_EQ(source->currentEpoch(), kLatestEpoch);
    EXPECT_EQ(probe.m_lastEpoch.load(), kLatestEpoch);
    EXPECT_EQ(probe.m_eofEpoch.load(), kLatestEpoch);
    EXPECT_EQ(probe.m_stalePackets.load(), 0U);
    EXPECT_EQ(probe.m_overlaps.load(), 0U);
    EXPECT_EQ(probe.m_errors.load(), 0U);
}

TEST_F(DemuxElasticGroupTest, RemoveAndReaddSameSourceWhileRunning)
{
    auto gate{std::make_shared<FirstPacketGate>()};
    PacketProbe probe{};
    probe.m_hook = [gate](std::size_t ordinal, StreamEpoch epoch) { gate->block(ordinal, epoch); };
    Source source{};
    ASSERT_NO_FATAL_FAILURE(open(source, probe));
    ThreadManager threads{};
    DemuxElasticGroup group{threads};
    ASSERT_TRUE(group.addSource(source));
    const bool entered{gate->entered()};
    EXPECT_TRUE(entered);
    const Clock::time_point start{Clock::now()};
    group.removeSource(source);
    const bool immediate{group.addSource(source)};
    const bool immediateSeek{group.enqueueSeek(source, kTargetSec, SeekMode::Accurate, kSeekEpoch)};
    const Clock::duration elapsed{Clock::now() - start};
    gate->release();
    std::cout << "While callback blocked: addSource=" << (immediate ? "true" : "false")
              << " enqueueSeek=" << (immediateSeek ? "true" : "false") << '\n';
    EXPECT_LT(elapsed, kLocalDeadline);
    EXPECT_TRUE(immediate);
    EXPECT_TRUE(immediateSeek);
    EXPECT_FALSE(gate->expired());
    EXPECT_TRUE(waitUntil([&] { return probe.m_eofEpoch.load() == kSeekEpoch; }));
    group.shutdown();
    ASSERT_TRUE(threads.shutdownAll(kWaitLimit));
    EXPECT_EQ(source->currentEpoch(), kSeekEpoch);
    EXPECT_EQ(probe.m_lastEpoch.load(), kSeekEpoch);
    EXPECT_EQ(probe.m_errors.load(), 0U);
    EXPECT_EQ(probe.m_overlaps.load(), 0U);
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}

TEST_F(DemuxElasticGroupTest, RemoveSourceClearsEpochStateWithoutStaleRejection)
{
    auto gate{std::make_shared<FirstPacketGate>()};
    PacketProbe probe{};
    probe.m_hook = [gate](std::size_t ordinal, StreamEpoch epoch) { gate->block(ordinal, epoch); };
    Source source{};
    ASSERT_NO_FATAL_FAILURE(open(source, probe));
    ThreadManager threads{};
    DemuxElasticGroup group{threads};
    ASSERT_TRUE(group.addSource(source));
    ASSERT_TRUE(gate->entered());
    ASSERT_TRUE(group.enqueueSeek(source, kTargetSec, SeekMode::Accurate, kResetHighEpoch));
    group.removeSource(source);
    ASSERT_TRUE(group.addSource(source, kInitialEpoch));
    ASSERT_TRUE(group.enqueueSeek(source, kTargetSec, SeekMode::Accurate, kResetLowEpoch));
    gate->release();
    ASSERT_TRUE(waitUntil([&] { return probe.m_eofEpoch.load() == kResetLowEpoch; }));
    group.shutdown();
    ASSERT_TRUE(threads.shutdownAll(kWaitLimit));
    EXPECT_FALSE(gate->expired());
    EXPECT_EQ(source->currentEpoch(), kResetLowEpoch);
    EXPECT_EQ(probe.m_lastEpoch.load(), kResetLowEpoch);
    EXPECT_EQ(probe.m_overlaps.load(), 0U);
    EXPECT_EQ(probe.m_errors.load(), 0U);
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}

TEST_F(DemuxElasticGroupTest, OpenCancelledViaSourceCancelUnblocksAndReclaims)
{
    ThreadManager threads{{kSingleWorker, kSingleWorker}};
    DemuxElasticGroup group{threads};
    auto blockerEntered{std::make_shared<std::promise<void>>()};
    ASSERT_TRUE(threads.submit(ThreadRole::Demux, [blockerEntered] {
        blockerEntered->set_value();
        std::this_thread::sleep_for(kRoleExitDuration);
    }));
    ASSERT_EQ(blockerEntered->get_future().wait_for(kWaitLimit), std::future_status::ready);

    Source source{std::make_shared<FFmpegFileSource>()};
    auto openStarted{std::make_shared<std::atomic<bool>>(false)};
    auto result{std::async(std::launch::async, [&group, source, openStarted] {
        openStarted->store(true, std::memory_order_release);
        DemuxerOpenOptions options{};
        return group.open(source, m_clip->path(), options);
    })};
    ASSERT_TRUE(waitUntil([openStarted] { return openStarted->load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(kPollInterval * 10U);
    source->cancel();
    ASSERT_EQ(result.wait_for(kOpenCancelWait), std::future_status::ready);
    const mymedia::base::Status status{result.get()};
    EXPECT_EQ(status.code, mymedia::base::ErrorCode::Aborted);
    group.shutdown();
    ASSERT_TRUE(threads.shutdownAll(kShutdownLimit));
    EXPECT_EQ(threads.reclaimingCount(), 0U);
}

TEST_F(DemuxElasticGroupTest, DefaultNetworkTimeoutIsFourSeconds)
{
    EXPECT_EQ(kDefaultNetworkTimeoutUs, kFourSecondsUs);
    EXPECT_EQ(DemuxerOpenOptions{}.rwTimeoutUs, kFourSecondsUs);
}

TEST_F(DemuxElasticGroupTest, EngineRuntimeShutdownUnderActiveDemuxAndOpenStress)
{
    EngineRuntimeConfig config{};
    config.maxStreams = kRuntimeStreams;
    config.hwDecodePreference = HwDecodePreference::Disabled;
    auto blocked{std::make_shared<std::atomic<std::size_t>>(0U)};
    auto cancelled{std::make_shared<std::atomic<std::size_t>>(0U)};
    auto started{std::make_shared<std::atomic<std::size_t>>(0U)};
    std::array<std::shared_ptr<PlaybackSession>, kLocalFiles> sessions{};
    EngineRuntime runtime{config};
    for (std::size_t index{}; index < kSlowOpens; ++index)
    {
        auto flag{std::make_shared<std::atomic<bool>>(false)};
        ASSERT_TRUE(runtime.submitAsyncOpen(flag, [flag, blocked, cancelled] {
            ++*blocked;
            if (waitUntil([&] { return flag->load(); }, kSafetyRelease))
                ++*cancelled;
            --*blocked;
        }));
    }
    ASSERT_TRUE(waitUntil([&] { return blocked->load() == kSlowOpens; }));
    for (std::shared_ptr<PlaybackSession>& session : sessions)
    {
        session = runtime.createSession();
        ASSERT_TRUE(session);
        ASSERT_TRUE(runtime.submitAsyncOpen({}, [session, started, path = m_clip->path()] {
            const mymedia::base::Status opened{session->open(path)};
            EXPECT_TRUE(opened.ok()) << opened.message;
            if (opened.ok())
            {
                const mymedia::base::Status playing{session->start()};
                EXPECT_TRUE(playing.ok()) << playing.message;
                if (playing.ok())
                    ++*started;
            }
        }));
    }
    ASSERT_TRUE(waitUntil([&] {
        return started->load() == kLocalFiles && std::all_of(sessions.begin(), sessions.end(),
            [](const std::shared_ptr<PlaybackSession>& session) {
                return session->state() == PlayerState::Playing && session->stats().decodedVideoFrames > 0U;
            });
    }));
    EXPECT_EQ(runtime.stats().activeSessions, kLocalFiles);
    EXPECT_EQ(blocked->load(), kSlowOpens);
    const Clock::time_point start{Clock::now()};
    runtime.shutdown();
    const Clock::duration elapsed{Clock::now() - start};
    const EngineRuntimeStats stats{runtime.stats()};
    std::cout << "Active runtime shutdown ms=" << std::chrono::duration<double, std::milli>{elapsed}.count()
              << " reclaiming=" << stats.reclaimingThreads << " cancelled=" << cancelled->load() << '\n';
    EXPECT_LT(elapsed, kShutdownLimit);
    EXPECT_EQ(blocked->load(), 0U);
    EXPECT_EQ(cancelled->load(), kSlowOpens);
    EXPECT_EQ(stats.activeSessions, 0U);
    EXPECT_EQ(stats.activeThreads, 0U);
    EXPECT_EQ(stats.idleThreads, 0U);
    EXPECT_EQ(stats.reclaimingThreads, 0U);
    EXPECT_EQ(stats.outstandingLeases, 0U);
    EXPECT_EQ(stats.totalQueuedPacketBytes, 0U);
    for (const std::shared_ptr<PlaybackSession>& session : sessions)
        EXPECT_EQ(session->state(), PlayerState::Stopped);
    EXPECT_FALSE(runtime.submitAsyncOpen({}, [] {}));
    EXPECT_FALSE(runtime.createSession());
}
} // namespace
