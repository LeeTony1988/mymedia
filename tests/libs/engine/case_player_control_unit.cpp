#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>
#include "player_control.h"

namespace
{
using namespace mymedia::engine;
using mymedia::base::ErrorCode;
using mymedia::base::Status;

constexpr double kStartSec{1.0};
constexpr double kDurationSec{60.0};
constexpr double kBeforePickupSec{12.5};
constexpr double kAfterPickupSec{18.0};
constexpr double kReplacementSec{22.0};
constexpr StreamEpoch kSeekEpoch{kInitialEpoch + 1};
constexpr std::chrono::seconds kTimeout{2};
constexpr std::size_t kReaderCount{2};
constexpr int kResetCycles{100};
constexpr int kVideoIndex{0};
constexpr int kAudioIndex{1};
constexpr int kWidth{1280};
constexpr int kHeight{720};
constexpr double kFps{30.0};

MediaInfo makeMediaInfo(double duration = kDurationSec)
{
    return {{kVideoIndex, kWidth, kHeight, kFps, "test-video-codec"},
        {kAudioIndex, kDefaultAudioSampleRate, kDefaultAudioChannels, "test-audio-codec"},
        duration,
        kStartSec};
}

bool sameMediaInfo(const MediaInfo& actual, const MediaInfo& expected)
{
    return actual.video.streamIndex == expected.video.streamIndex
        && actual.video.width == expected.video.width
        && actual.video.height == expected.video.height
        && actual.video.fps == expected.video.fps
        && actual.video.codec == expected.video.codec
        && actual.audio.streamIndex == expected.audio.streamIndex
        && actual.audio.sampleRate == expected.audio.sampleRate
        && actual.audio.channels == expected.audio.channels
        && actual.audio.codec == expected.audio.codec
        && actual.durationSec == expected.durationSec
        && actual.startSec == expected.startSec;
}

void startPlayback(PlayerControl& control, IPlayerObserver* observer = nullptr, const MediaInfo& info = makeMediaInfo())
{
    control.resetForOpen(observer);
    control.markOpened(info, info.hasVideo(), info.hasAudio());
    ASSERT_TRUE(control.beginStart().ok());
    control.finishStartNotify();
    ASSERT_EQ(control.state(), PlayerState::Playing);
}

void reachEof(PlayerControl& control)
{
    const StreamEpoch epoch{control.activeEpoch()};
    ASSERT_FALSE(control.markTrackEof(true, epoch));
    ASSERT_EQ(control.state(), PlayerState::Playing);
    ASSERT_TRUE(control.markTrackEof(false, epoch));
    control.drainEvents();
    ASSERT_EQ(control.state(), PlayerState::EndOfFile);
}

void postSeek(PlayerControl& control, double target, SeekMode mode = SeekMode::Accurate)
{
    ASSERT_TRUE(control.requestSeek(target, mode).ok());
    control.finishSeekPosting();
}

void expectPlayingCommit(PlayerControl& control, const SeekRequest& request, double target)
{
    const SeekCommitResult result{control.tryCommitSeekEpoch(request, kSeekEpoch, false)};
    ASSERT_TRUE(result.m_committed);
    EXPECT_FALSE(result.m_targetPaused);
    EXPECT_EQ(result.m_state, PlayerState::Playing);
    EXPECT_EQ(result.m_plan.m_epoch, kSeekEpoch);
    EXPECT_DOUBLE_EQ(result.m_plan.m_targetSec, target);
    EXPECT_EQ(result.m_plan.m_mode, request.m_mode);
    EXPECT_EQ(control.state(), PlayerState::Playing);
    EXPECT_DOUBLE_EQ(control.currentPlan().m_targetSec, target);
    control.drainEvents();
}

class RecordingObserver : public IPlayerObserver
{
public:
    void onEvent(const PlayerEvent& event) noexcept override
    {
        std::lock_guard lock{m_mutex};
        m_events.push_back(event);
    }

    // Inspect only after all drainers have finished.
    std::vector<PlayerEvent> m_events{};

private:
    std::mutex m_mutex{};
};

void expectStates(const std::vector<PlayerEvent>& events, const std::vector<PlayerState>& states)
{
    ASSERT_EQ(events.size(), states.size());
    for (std::size_t index{0}; index < states.size(); ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(events[index].type, PlayerEventType::StateChanged);
        EXPECT_EQ(events[index].state, states[index]);
    }
}

TEST(PlayerControlUnitTest, LifecycleStatesAndInPlaceResetPreservesSnapshots)
{
    RecordingObserver observer{};
    PlayerControl control{};
    const MediaInfo original{makeMediaInfo()};
    ASSERT_NO_FATAL_FAILURE(startPlayback(control, &observer, original));
    ASSERT_TRUE(control.requestSetPaused(true).m_changed);
    ASSERT_TRUE(control.requestSetPaused(false).m_changed);
    ASSERT_NO_FATAL_FAILURE(reachEof(control));
    control.finishStop();
    expectStates(observer.m_events, {PlayerState::Opened, PlayerState::Playing, PlayerState::Paused, PlayerState::Playing, PlayerState::EndOfFile, PlayerState::Stopped});

    ASSERT_NO_FATAL_FAILURE(startPlayback(control, &observer, original));
    const MediaInfo snapshot{control.mediaInfo()};
    ASSERT_TRUE(sameMediaInfo(snapshot, original));
    observer.m_events.clear();
    const Status first{Status::Error(ErrorCode::DecodeFailed, "initial decode error")};
    control.fail(first);
    control.fail(Status::Error(ErrorCode::InternalError, "later error"));
    ASSERT_EQ(control.state(), PlayerState::Error);
    EXPECT_EQ(control.status().code, first.code);
    EXPECT_EQ(control.status().message, first.message);
    constexpr std::size_t kFailureEvents{2};
    ASSERT_EQ(observer.m_events.size(), kFailureEvents);
    const PlayerEvent& error{observer.m_events.front()};
    EXPECT_EQ(error.type, PlayerEventType::Error);
    EXPECT_EQ(error.state, PlayerState::Error);
    EXPECT_EQ(error.error.code, first.code);
    EXPECT_EQ(error.error.message, first.message);
    EXPECT_EQ(observer.m_events.back().type, PlayerEventType::StateChanged);
    EXPECT_EQ(observer.m_events.back().state, PlayerState::Error);
    observer.m_events.clear();
    control.finishStop();
    expectStates(observer.m_events, {PlayerState::Stopped});
    EXPECT_EQ(control.state(), PlayerState::Stopped);
    EXPECT_EQ(control.status().code, first.code);
    EXPECT_EQ(control.status().message, first.message);

    control.resetForOpen(&observer);
    EXPECT_EQ(control.state(), PlayerState::Idle);
    EXPECT_EQ(control.activeEpoch(), kInvalidEpoch);
    EXPECT_FALSE(control.isStopRequested());
    EXPECT_TRUE(control.status().ok());
    EXPECT_TRUE(control.status().message.empty());
    EXPECT_TRUE(sameMediaInfo(control.mediaInfo(), MediaInfo{}));
    EXPECT_TRUE(sameMediaInfo(snapshot, original));
    MediaInfo replacement{};
    replacement.audio = original.audio;
    replacement.audio.codec = "replacement-audio-codec";
    control.markOpened(replacement, false, true);
    EXPECT_TRUE(sameMediaInfo(control.mediaInfo(), replacement));
    EXPECT_TRUE(sameMediaInfo(snapshot, original));
}

TEST(PlayerControlUnitTest, EofSeekThenResumePreservesSeekTargetAndUpgradesIntent)
{
    for (const bool pickedUp : {false, true})
    {
        SCOPED_TRACE(pickedUp ? "resume after pickup" : "resume before pickup");
        PlayerControl control{};
        ASSERT_NO_FATAL_FAILURE(startPlayback(control));
        ASSERT_NO_FATAL_FAILURE(reachEof(control));
        const double target{pickedUp ? kAfterPickupSec : kBeforePickupSec};
        ASSERT_NO_FATAL_FAILURE(postSeek(control, target));
        EXPECT_TRUE(control.desiredPaused());
        std::optional<SeekRequest> request{};
        if (pickedUp)
        {
            request = control.waitOrTakeDemuxSeek(kInitialEpoch, true);
            ASSERT_TRUE(request.has_value());
        }
        ASSERT_EQ(control.state(), PlayerState::EndOfFile);
        const PauseTransition resume{control.requestSetPaused(false)};
        ASSERT_TRUE(resume.m_status.ok());
        ASSERT_FALSE(resume.m_triggeredReplay);
        EXPECT_FALSE(control.desiredPaused());
        if (!pickedUp)
        {
            request = control.waitOrTakeDemuxSeek(kInitialEpoch, true);
            ASSERT_TRUE(request.has_value());
        }
        EXPECT_DOUBLE_EQ(request->m_targetSec, target);
        EXPECT_EQ(request->m_mode, SeekMode::Accurate);
        if (pickedUp)
        {
            const SeekCommitResult retry{control.tryCommitSeekEpoch(*request, kSeekEpoch, true)};
            ASSERT_FALSE(retry.m_committed);
            EXPECT_FALSE(retry.m_targetPaused);
            EXPECT_EQ(control.activeEpoch(), kInitialEpoch);
            EXPECT_EQ(control.state(), PlayerState::EndOfFile);
        }
        expectPlayingCommit(control, *request, target);
    }
}

TEST(PlayerControlUnitTest, EofResumeThenSeekPreservesPlayIntentAndUpdatesTarget)
{
    PlayerControl control{};
    ASSERT_NO_FATAL_FAILURE(startPlayback(control));
    ASSERT_NO_FATAL_FAILURE(reachEof(control));
    const PauseTransition replay{control.requestSetPaused(false)};
    ASSERT_TRUE(replay.m_status.ok());
    ASSERT_TRUE(replay.m_triggeredReplay);
    control.finishSeekPosting();
    ASSERT_EQ(control.state(), PlayerState::EndOfFile);
    ASSERT_NO_FATAL_FAILURE(postSeek(control, kReplacementSec, SeekMode::KeyFrame));
    const std::optional<SeekRequest> request{control.waitOrTakeDemuxSeek(kInitialEpoch, true)};
    ASSERT_TRUE(request.has_value());
    EXPECT_DOUBLE_EQ(request->m_targetSec, kReplacementSec);
    EXPECT_EQ(request->m_mode, SeekMode::KeyFrame);
    EXPECT_FALSE(control.desiredPaused());
    expectPlayingCommit(control, *request, kReplacementSec);
}

TEST(PlayerControlUnitTest, PauseAfterPhase2PreservesPreviewPendingUntilFirstFrame)
{
    PlayerControl control{};
    ASSERT_NO_FATAL_FAILURE(startPlayback(control));
    ASSERT_NO_FATAL_FAILURE(postSeek(control, kBeforePickupSec));
    const std::optional<SeekRequest> request{control.waitOrTakeDemuxSeek(kInitialEpoch, false)};
    ASSERT_TRUE(request.has_value());
    const SeekCommitResult result{control.tryCommitSeekEpoch(*request, kSeekEpoch, false)};
    ASSERT_TRUE(result.m_committed);
    ASSERT_EQ(result.m_state, PlayerState::Playing);
    EXPECT_FALSE(result.m_plan.m_previewPending);
    ASSERT_TRUE(control.requestSetPaused(true).m_changed);
    ASSERT_TRUE(control.currentPlan().m_previewPending);
    std::future<bool> presentation{std::async(std::launch::async, [&control] {
        return control.waitForPresentation(kSeekEpoch);
    })};
    if (presentation.wait_for(kTimeout) != std::future_status::ready)
    {
        control.requestStop();
        FAIL() << "Preview required an external wakeup";
    }
    EXPECT_TRUE(presentation.get());
    EXPECT_TRUE(control.consumePreviewPending(kSeekEpoch));
    EXPECT_FALSE(control.consumePreviewPending(kSeekEpoch));
    control.notifySeekCompleted(kSeekEpoch, kBeforePickupSec);
    ASSERT_TRUE(control.requestSetPaused(false).m_changed);
    ASSERT_TRUE(control.requestSetPaused(true).m_changed);
    EXPECT_FALSE(control.currentPlan().m_previewPending);
}

class QueryingObserver final : public RecordingObserver
{
public:
    void onEvent(const PlayerEvent& event) noexcept override
    {
        if (event.epoch != kSeekEpoch)
        {
            return;
        }
        const PlayerState state{m_control.state()};
        const StreamEpoch epoch{m_control.activeEpoch()};
        const MediaInfo info{m_control.mediaInfo()};
        const Status status{m_control.status()};
        if (state != event.state || epoch != event.epoch || !sameMediaInfo(info, makeMediaInfo()) || !status.ok())
        {
            m_queriesValid = false;
        }
        if (event.type == PlayerEventType::StateChanged && event.state == PlayerState::Playing && !m_entered.exchange(true))
        {
            // Hold the first callback until pause has enqueued its event and is
            // competing for the notification lock. Record only after the wait.
            const auto deadline{std::chrono::steady_clock::now() + kTimeout};
            while (m_control.state() != PlayerState::Paused && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::yield();
            }
            m_sawPause = m_control.state() == PlayerState::Paused;
        }
        RecordingObserver::onEvent(event);
    }

    PlayerControl m_control{};
    std::atomic<bool> m_entered{false};
    std::atomic<bool> m_queriesValid{true};
    bool m_sawPause{false};
};

// Each task owns the observer and control so even a self-deadlocked callback
// can fail the test on timeout without accessing an expired stack frame.
template <typename Operation>
std::future<bool> runDrainer(Operation operation)
{
    std::packaged_task<bool()> task{std::move(operation)};
    std::future<bool> result{task.get_future()};
    std::thread{[task{std::move(task)}]() mutable { task.make_ready_at_thread_exit(); }}.detach();
    return result;
}

TEST(PlayerControlUnitTest, ConcurrentStateTransitionsDeliverStrictlyOrderedEventsWithoutDeadlock)
{
    auto observer{std::make_shared<QueryingObserver>()};
    PlayerControl& control{observer->m_control};
    ASSERT_NO_FATAL_FAILURE(startPlayback(control, observer.get()));
    ASSERT_NO_FATAL_FAILURE(reachEof(control));
    ASSERT_TRUE(control.requestSetPaused(false).m_triggeredReplay);
    control.finishSeekPosting();
    const std::optional<SeekRequest> request{control.waitOrTakeDemuxSeek(kInitialEpoch, true)};
    ASSERT_TRUE(request.has_value());
    const SeekCommitResult result{control.tryCommitSeekEpoch(*request, kSeekEpoch, false)};
    ASSERT_TRUE(result.m_committed);
    ASSERT_EQ(result.m_state, PlayerState::Playing);

    std::future<bool> pause{runDrainer([observer] {
        const auto deadline{std::chrono::steady_clock::now() + kTimeout};
        while (!observer->m_entered.load())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::yield();
        }
        // requestSetPaused drains its own StateChanged event synchronously.
        return observer->m_control.requestSetPaused(true).m_changed;
    })};
    std::future<bool> playing{runDrainer([observer] {
        observer->m_control.drainEvents();
        return true;
    })};
    ASSERT_EQ(playing.wait_for(kTimeout), std::future_status::ready);
    ASSERT_EQ(pause.wait_for(kTimeout), std::future_status::ready);
    EXPECT_TRUE(playing.get());
    EXPECT_TRUE(pause.get());
    EXPECT_TRUE(observer->m_queriesValid.load());
    EXPECT_TRUE(observer->m_sawPause);
    ASSERT_NO_FATAL_FAILURE(expectStates(observer->m_events, {PlayerState::Playing, PlayerState::Paused}));
    EXPECT_EQ(observer->m_events.back().state, control.state());
}

void checkSeekTarget(PlayerControl& control, double input, double expected)
{
    SCOPED_TRACE(input);
    const StreamEpoch epoch{control.activeEpoch()};
    ASSERT_NO_FATAL_FAILURE(postSeek(control, input));
    const std::optional<SeekRequest> request{control.waitOrTakeDemuxSeek(epoch, false)};
    ASSERT_TRUE(request.has_value());
    EXPECT_DOUBLE_EQ(request->m_targetSec, expected);
    ASSERT_TRUE(control.tryCommitSeekEpoch(*request, epoch + 1, false).m_committed);
}

TEST(PlayerControlUnitTest, SeekClampHandlesKnownAndUnknownDurationAndRejectsInvalidInput)
{
    constexpr double kKnownDurationSec{10.0};
    constexpr double kUnknownDurationSec{0.0};
    constexpr double kBeforeStartSec{-5.0};
    constexpr double kBeyondEndSec{50.0};
    constexpr double kUnboundedTargetSec{25.0};
    constexpr double kNegativeTargetSec{-2.0};
    PlayerControl control{};
    ASSERT_NO_FATAL_FAILURE(startPlayback(control, nullptr, makeMediaInfo(kKnownDurationSec)));
    checkSeekTarget(control, kBeforeStartSec, kStartSec);
    checkSeekTarget(control, kBeyondEndSec, kStartSec + kKnownDurationSec);
    for (const double target : {kInvalidPts, std::numeric_limits<double>::infinity()})
    {
        EXPECT_EQ(control.requestSeek(target, SeekMode::Accurate).code, ErrorCode::InvalidArgument);
        EXPECT_FALSE(control.isInterrupted(control.activeEpoch()));
    }
    control.requestStop();
    control.finishStop();
    ASSERT_NO_FATAL_FAILURE(startPlayback(control, nullptr, makeMediaInfo(kUnknownDurationSec)));
    checkSeekTarget(control, kUnboundedTargetSec, kUnboundedTargetSec);
    checkSeekTarget(control, kNegativeTargetSec, kStartSec);
}

TEST(PlayerControlUnitTest, ConcurrentQueriesDuringRepeatedResetAndOpenAreSafe)
{
    PlayerControl control{};
    const MediaInfo opened{makeMediaInfo()};
    std::atomic<bool> done{false};
    std::atomic<std::size_t> readersActive{0};
    std::array<std::future<bool>, kReaderCount> readers{};
    for (std::future<bool>& reader : readers)
    {
        reader = std::async(std::launch::async, [&] {
            bool sawOpen{false};
            bool valid{true};
            while (!done.load())
            {
                // Each query is a separate snapshot and can span a reset.
                const PlayerState state{control.state()};
                control.isFinished();
                const StreamEpoch epoch{control.activeEpoch()};
                const MediaInfo info{control.mediaInfo()};
                const Status status{control.status()};
                const EpochPlan plan{control.currentPlan()};
                const bool hasMedia{sameMediaInfo(info, opened)};
                valid = valid && (state == PlayerState::Idle || state == PlayerState::Opened || state == PlayerState::Playing || state == PlayerState::Stopped)
                    && (epoch == kInvalidEpoch || epoch == kInitialEpoch)
                    && (hasMedia || sameMediaInfo(info, MediaInfo{}))
                    && status.ok() && plan.m_epoch == kInitialEpoch && !plan.m_isSeek;
                if (!sawOpen && hasMedia)
                {
                    sawOpen = true;
                    ++readersActive;
                }
            }
            return valid && sawOpen;
        });
    }
    for (int cycle{0}; cycle < kResetCycles; ++cycle)
    {
        control.resetForOpen(nullptr);
        control.markOpened(opened, true, true);
        EXPECT_TRUE(control.beginStart().ok());
        control.finishStartNotify();
        if (cycle == 0)
        {
            const auto deadline{std::chrono::steady_clock::now() + kTimeout};
            while (readersActive.load() < kReaderCount && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::yield();
            }
            EXPECT_EQ(readersActive.load(), kReaderCount);
        }
        control.requestStop();
        control.finishStop();
    }
    done = true;
    for (std::future<bool>& reader : readers)
    {
        EXPECT_EQ(reader.wait_for(kTimeout), std::future_status::ready);
        EXPECT_TRUE(reader.get());
    }
    EXPECT_EQ(control.state(), PlayerState::Stopped);
}
} // namespace
