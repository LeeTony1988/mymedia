#ifndef MYMEDIA_ENGINE_WAIT_SAMPLES_H
#define MYMEDIA_ENGINE_WAIT_SAMPLES_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>

namespace mymedia::engine
{
// Diagnostic snapshots tolerate concurrent updates to individual slots.
class WaitSamples
{
    static_assert(std::atomic<double>::is_always_lock_free);
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kCapacity{128U};
    static constexpr std::size_t kP95Percentile{95U};
    static constexpr std::size_t kPercentScale{100U};

public:
    void record(Clock::time_point begin, Clock::time_point end) noexcept
    {
        // Writers are serialized by the owning decode queue or device lock.
        // Publish each slot only after its first value has been stored.
        const std::size_t written{m_written.load(std::memory_order_relaxed)};
        m_samples[written % kCapacity].store(std::chrono::duration<double, std::milli>{end - begin}.count(), std::memory_order_relaxed);
        m_written.store(written + 1U, std::memory_order_release);
    }

    double p95Ms() const noexcept
    {
        std::array<double, kCapacity> values{};
        const std::size_t count{std::min(kCapacity, m_written.load(std::memory_order_acquire))};
        for (std::size_t i{}; i < count; ++i)
            values[i] = m_samples[i].load(std::memory_order_relaxed);
        if (!count)
            return 0.0;
        const std::size_t index{std::min(count - 1U, count * kP95Percentile / kPercentScale)};
        std::nth_element(values.begin(), values.begin() + index, values.begin() + count);
        return values[index];
    }

private:
    std::array<std::atomic<double>, kCapacity> m_samples{};
    std::atomic<std::size_t> m_written{};
};
} // namespace mymedia::engine
#endif // MYMEDIA_ENGINE_WAIT_SAMPLES_H
