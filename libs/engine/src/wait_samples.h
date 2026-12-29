#ifndef MYMEDIA_ENGINE_WAIT_SAMPLES_H
#define MYMEDIA_ENGINE_WAIT_SAMPLES_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <mutex>

namespace mymedia::engine
{
// Keep a rolling diagnostic window, but let governance evaluate only the
// measurements made since its preceding poll. One burst must not count as
// sustained pressure simply because a queue went idle afterwards.
class WaitSamples
{
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kCapacity{128U};
    static constexpr std::size_t kP95Percentile{95U};
    static constexpr std::size_t kPercentScale{100U};
    struct Sample
    {
        Clock::time_point m_end{};
        double m_durationMs{};
    };

public:
    void record(Clock::time_point begin, Clock::time_point end) noexcept
    {
        std::lock_guard lock{m_mutex};
        m_samples[m_cursor] = {end, std::chrono::duration<double, std::milli>{end - begin}.count()};
        m_cursor = (m_cursor + 1U) % kCapacity;
        m_count = std::min(kCapacity, m_count + 1U);
    }

    double p95Ms(Clock::time_point since = {}) const noexcept
    {
        std::array<double, kCapacity> values{};
        std::size_t count{};
        {
            std::lock_guard lock{m_mutex};
            for (std::size_t i{}; i < m_count; ++i)
                if (m_samples[i].m_end >= since)
                    values[count++] = m_samples[i].m_durationMs;
        }
        if (!count)
            return 0.0;
        const std::size_t index{std::min(count - 1U, count * kP95Percentile / kPercentScale)};
        std::nth_element(values.begin(), values.begin() + index, values.begin() + count);
        return values[index];
    }

private:
    mutable std::mutex m_mutex{};
    std::array<Sample, kCapacity> m_samples{};
    std::size_t m_cursor{};
    std::size_t m_count{};
};
} // namespace mymedia::engine
#endif // MYMEDIA_ENGINE_WAIT_SAMPLES_H
