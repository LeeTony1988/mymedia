#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include "control_barrier.h"

namespace
{
using namespace mymedia::engine;

constexpr std::size_t kNoParticipants{0};
constexpr std::size_t kSingleParticipant{1};
constexpr std::size_t kTwoParticipants{2};
constexpr std::size_t kThreeParticipants{3};
constexpr StreamEpoch kTargetEpoch{kInitialEpoch + 1};
constexpr StreamEpoch kNextEpoch{kTargetEpoch + 1};
constexpr StreamEpoch kUnrequestedEpoch{kInitialEpoch + 5};
constexpr StreamEpoch kEpochCount{30};
constexpr StreamEpoch kFinalEpoch{kInitialEpoch + kEpochCount};
constexpr std::chrono::milliseconds kBlockTimeout{20};
constexpr std::chrono::milliseconds kCompletionTimeout{500};
constexpr std::chrono::milliseconds kPollInterval{1};
constexpr std::chrono::seconds kStressTimeout{3};

// Only capture owned state. A broken barrier must not hang a future destructor
// or leave a timed-out worker accessing the test's stack.
template <typename Operation>
std::future<bool> startCall(Operation operation)
{
    std::promise<void> started{};
    std::future<void> entry{started.get_future()};
    std::packaged_task<bool()> task{std::move(operation)};
    std::future<bool> result{task.get_future()};
    std::thread{[started{std::move(started)}, task{std::move(task)}]() mutable {
        started.set_value();
        task.make_ready_at_thread_exit();
    }}.detach();
    EXPECT_EQ(entry.wait_for(kCompletionTimeout), std::future_status::ready);
    return result;
}

std::optional<bool> waitForResult(std::future<bool>& result, std::chrono::milliseconds timeout = kCompletionTimeout)
{
    if (result.wait_for(timeout) != std::future_status::ready)
    {
        return std::nullopt;
    }
    return result.get();
}

class ControlBarrierTest : public testing::Test
{
protected:
    std::shared_ptr<ControlBarrier> m_barrier{std::make_shared<ControlBarrier>()};

    std::future<bool> begin(StreamEpoch epoch)
    {
        return startCall([barrier{m_barrier}, epoch] { return barrier->beginPhase1(epoch); });
    }

    std::future<bool> acknowledge(StreamEpoch epoch)
    {
        return startCall([barrier{m_barrier}, epoch] { return barrier->ackAndWait(epoch); });
    }

    void TearDown() override
    {
        if (HasFailure())
        {
            m_barrier->abort();
        }
    }
};

TEST_F(ControlBarrierTest, ZeroParticipantsCompletesImmediately)
{
    m_barrier->reset(kNoParticipants, kInitialEpoch);
    std::future<bool> leader{begin(kTargetEpoch)};
    ASSERT_EQ(waitForResult(leader), true);
    EXPECT_EQ(m_barrier->requestedEpoch(), kTargetEpoch);
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);
    m_barrier->releasePhase2(kTargetEpoch);
    EXPECT_EQ(m_barrier->releasedEpoch(), kTargetEpoch);
}

TEST_F(ControlBarrierTest, ThreeParticipantsStrictTwoPhaseOrdering)
{
    m_barrier->reset(kThreeParticipants, kInitialEpoch);
    auto phase2Payload{std::make_shared<StreamEpoch>(kInvalidEpoch)};
    std::promise<bool> phase1Done{};
    std::future<bool> phase1{phase1Done.get_future()};
    std::promise<void> permitRelease{};
    std::future<bool> leader{startCall([barrier{m_barrier}, phase2Payload, done{std::move(phase1Done)}, permit{permitRelease.get_future()}]() mutable {
        const bool success{barrier->beginPhase1(kTargetEpoch)};
        done.set_value(success);
        if (!success || permit.wait_for(kCompletionTimeout) != std::future_status::ready)
        {
            return false;
        }
        // A failed assertion can also make the future ready via a broken promise.
        permit.get();
        *phase2Payload = kTargetEpoch;
        barrier->releasePhase2(kTargetEpoch);
        return true;
    })};
    const auto participate{[barrier{m_barrier}, phase2Payload] {
        return barrier->ackAndWait(kTargetEpoch) && *phase2Payload == kTargetEpoch;
    }};
    std::array<std::future<bool>, kThreeParticipants> participants{};
    for (std::size_t index{0}; index < kTwoParticipants; ++index)
    {
        participants[index] = startCall(participate);
    }
    EXPECT_EQ(phase1.wait_for(kBlockTimeout), std::future_status::timeout);
    EXPECT_EQ(m_barrier->requestedEpoch(), kTargetEpoch);

    participants.back() = startCall(participate);
    ASSERT_EQ(waitForResult(phase1), true);
    for (std::future<bool>& participant : participants)
    {
        ASSERT_EQ(participant.wait_for(kBlockTimeout), std::future_status::timeout);
    }
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);
    permitRelease.set_value();
    ASSERT_EQ(waitForResult(leader), true);
    for (std::future<bool>& participant : participants)
    {
        EXPECT_EQ(waitForResult(participant), true);
    }
    EXPECT_EQ(m_barrier->releasedEpoch(), kTargetEpoch);
}

TEST_F(ControlBarrierTest, ParticipantArrivingBeforeBeginPhase1StillSynchronizes)
{
    m_barrier->reset(kSingleParticipant, kInitialEpoch);
    std::future<bool> participant{acknowledge(kTargetEpoch)};
    ASSERT_EQ(participant.wait_for(kBlockTimeout), std::future_status::timeout);
    EXPECT_EQ(m_barrier->requestedEpoch(), kInitialEpoch);
    std::future<bool> leader{begin(kTargetEpoch)};
    ASSERT_EQ(waitForResult(leader), true);
    EXPECT_EQ(participant.wait_for(kBlockTimeout), std::future_status::timeout);
    m_barrier->releasePhase2(kTargetEpoch);
    EXPECT_EQ(waitForResult(participant), true);
}

TEST_F(ControlBarrierTest, RapidSequentialEpochsAcrossMultipleParticipants)
{
    m_barrier->reset(kThreeParticipants, kInitialEpoch);
    auto cleaned{std::make_shared<std::array<std::atomic<StreamEpoch>, kThreeParticipants>>()};
    auto payload{std::make_shared<std::atomic<StreamEpoch>>(kInvalidEpoch)};
    std::array<std::future<bool>, kThreeParticipants> participants{};
    const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + kStressTimeout};
    for (std::size_t index{0}; index < participants.size(); ++index)
    {
        (*cleaned)[index].store(kInitialEpoch, std::memory_order_relaxed);
        participants[index] = startCall([barrier{m_barrier}, cleaned, payload, index, deadline] {
            StreamEpoch localEpoch{kInitialEpoch};
            while (localEpoch < kFinalEpoch)
            {
                const StreamEpoch target{barrier->requestedEpoch()};
                if (barrier->isAborted() || std::chrono::steady_clock::now() >= deadline)
                {
                    return false;
                }
                if (target <= localEpoch)
                {
                    std::this_thread::sleep_for(kPollInterval);
                    continue;
                }
                (*cleaned)[index].store(target, std::memory_order_relaxed);
                if (target != localEpoch + 1 || !barrier->ackAndWait(target)
                    || payload->load(std::memory_order_relaxed) != target)
                {
                    barrier->abort();
                    return false;
                }
                localEpoch = target;
            }
            return true;
        });
    }

    std::future<bool> leader{startCall([barrier{m_barrier}, cleaned, payload] {
        for (StreamEpoch target{kTargetEpoch}; target <= kFinalEpoch; ++target)
        {
            if (!barrier->beginPhase1(target))
            {
                return false;
            }
            for (const std::atomic<StreamEpoch>& epoch : *cleaned)
            {
                if (epoch.load(std::memory_order_relaxed) != target)
                {
                    barrier->abort();
                    return false;
                }
            }
            payload->store(target, std::memory_order_relaxed);
            barrier->releasePhase2(target);
        }
        return true;
    })};
    ASSERT_EQ(waitForResult(leader, kStressTimeout), true);
    for (std::future<bool>& participant : participants)
    {
        EXPECT_EQ(waitForResult(participant), true);
    }
    EXPECT_EQ(m_barrier->releasedEpoch(), kFinalEpoch);
}

TEST_F(ControlBarrierTest, AbortDuringPhase1UnblocksLeaderAndWaitingParticipants)
{
    m_barrier->reset(kThreeParticipants, kInitialEpoch);
    std::future<bool> leader{begin(kTargetEpoch)};
    std::future<bool> participant{acknowledge(kTargetEpoch)};
    EXPECT_EQ(leader.wait_for(kBlockTimeout), std::future_status::timeout);
    EXPECT_EQ(participant.wait_for(kBlockTimeout), std::future_status::timeout);
    EXPECT_EQ(m_barrier->requestedEpoch(), kTargetEpoch);
    m_barrier->abort();
    EXPECT_EQ(waitForResult(leader), false);
    EXPECT_EQ(waitForResult(participant), false);
    EXPECT_TRUE(m_barrier->isAborted());
    std::future<bool> nextLeader{begin(kNextEpoch)};
    EXPECT_EQ(waitForResult(nextLeader), false);
    std::future<bool> nextParticipant{acknowledge(kNextEpoch)};
    EXPECT_EQ(waitForResult(nextParticipant), false);
}

TEST_F(ControlBarrierTest, AbortBetweenPhase1AndPhase2UnblocksParkedParticipants)
{
    m_barrier->reset(kThreeParticipants, kInitialEpoch);
    std::future<bool> leader{begin(kTargetEpoch)};
    std::array<std::future<bool>, kThreeParticipants> participants{};
    for (std::future<bool>& participant : participants)
    {
        participant = acknowledge(kTargetEpoch);
    }
    ASSERT_EQ(waitForResult(leader), true);
    for (std::future<bool>& participant : participants)
    {
        EXPECT_EQ(participant.wait_for(kBlockTimeout), std::future_status::timeout);
    }
    m_barrier->abort();
    for (std::future<bool>& participant : participants)
    {
        EXPECT_EQ(waitForResult(participant), false);
    }
    EXPECT_TRUE(m_barrier->isAborted());
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);
}

TEST_F(ControlBarrierTest, ReleasePhase2IgnoresUnrequestedAndAbortedEpochs)
{
    m_barrier->reset(kSingleParticipant, kInitialEpoch);
    m_barrier->releasePhase2(kUnrequestedEpoch);
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);

    std::future<bool> leader{begin(kTargetEpoch)};
    std::future<bool> participant{acknowledge(kTargetEpoch)};
    ASSERT_EQ(waitForResult(leader), true);
    m_barrier->abort();
    ASSERT_EQ(waitForResult(participant), false);
    m_barrier->releasePhase2(kTargetEpoch);
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);
}

TEST_F(ControlBarrierTest, InvalidNonMonotonicEpochRejectedAndResetReopensAfterAbort)
{
    m_barrier->reset(kSingleParticipant, kInitialEpoch);
    for (const StreamEpoch epoch : {kInitialEpoch, kInvalidEpoch})
    {
        std::future<bool> rejected{begin(epoch)};
        ASSERT_EQ(waitForResult(rejected), false);
        EXPECT_EQ(m_barrier->requestedEpoch(), kInitialEpoch);
    }
    std::future<bool> released{acknowledge(kInitialEpoch)};
    ASSERT_EQ(waitForResult(released), true);
    m_barrier->abort();
    ASSERT_TRUE(m_barrier->isAborted());

    m_barrier->reset(kTwoParticipants, kInitialEpoch);
    EXPECT_FALSE(m_barrier->isAborted());
    EXPECT_EQ(m_barrier->requestedEpoch(), kInitialEpoch);
    EXPECT_EQ(m_barrier->releasedEpoch(), kInitialEpoch);
    std::future<bool> leader{begin(kTargetEpoch)};
    std::future<bool> first{acknowledge(kTargetEpoch)};
    EXPECT_EQ(leader.wait_for(kBlockTimeout), std::future_status::timeout);
    std::future<bool> second{acknowledge(kTargetEpoch)};
    ASSERT_EQ(waitForResult(leader), true);
    m_barrier->releasePhase2(kTargetEpoch);
    EXPECT_EQ(waitForResult(first), true);
    EXPECT_EQ(waitForResult(second), true);
    EXPECT_EQ(m_barrier->releasedEpoch(), kTargetEpoch);
}
} // namespace
