#ifndef MYMEDIA_BASE_BOUNDED_PACKET_QUEUE_H
#define MYMEDIA_BASE_BOUNDED_PACKET_QUEUE_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <mutex>
#include <utility>

namespace mymedia::base
{

inline constexpr std::size_t kBytesPerMiB{1024U * 1024U};
inline constexpr int64_t kMicrosecondsPerSecond{1000000};
inline constexpr int64_t kQueueDurationOneRouteUs{3 * kMicrosecondsPerSecond};
inline constexpr int64_t kQueueDurationFourRoutesUs{2500000};
inline constexpr int64_t kQueueDurationNineRoutesUs{2000000};
inline constexpr int64_t kQueueDurationSixteenRoutesUs{1500000};
inline constexpr int64_t kQueueDurationThirtyTwoRoutesUs{1000000};
inline constexpr int64_t kQueueDurationSixtyFourRoutesUs{800000};

enum class PacketQueueOverflowPolicy
{
    RejectWhenFull,
    DropToNextKeyFrame
};

struct PacketQueueLimits
{
    std::size_t maxItems{128};
    std::size_t maxBytes{16U * 1024U * 1024U};
    int64_t maxDurationUs{kQueueDurationOneRouteUs};
};

struct PacketQueueStats
{
    std::size_t items{0};
    std::size_t bytes{0};
    int64_t durationUs{0};
    std::size_t peakItems{0};
    std::size_t peakBytes{0};
    int64_t peakDurationUs{0};
    uint64_t droppedStaleEpoch{0};
    uint64_t droppedOverflow{0};
};

using BoundedPacketQueueLimits = PacketQueueLimits;
using BoundedPacketQueueStats = PacketQueueStats;

inline PacketQueueLimits packetQueueLimitsForActiveSessions(std::size_t activeSessions)
{
    if (activeSessions <= 1U)
        return {128U, 16U * kBytesPerMiB, kQueueDurationOneRouteUs};
    if (activeSessions <= 4U)
        return {96U, 8U * kBytesPerMiB, kQueueDurationFourRoutesUs};
    if (activeSessions <= 9U)
        return {64U, 4U * kBytesPerMiB, kQueueDurationNineRoutesUs};
    if (activeSessions <= 16U)
        return {48U, 2U * kBytesPerMiB, kQueueDurationSixteenRoutesUs};
    if (activeSessions <= 32U)
        return {32U, (3U * kBytesPerMiB) / 2U, kQueueDurationThirtyTwoRoutesUs};
    return {24U, kBytesPerMiB, kQueueDurationSixtyFourRoutesUs};
}

template <typename T>
class BoundedPacketQueue
{
public:
    explicit BoundedPacketQueue(PacketQueueLimits limits = {}, PacketQueueOverflowPolicy policy = PacketQueueOverflowPolicy::RejectWhenFull)
        : m_limits{normalize(limits)}, m_policy{policy}
    {
    }

    BoundedPacketQueue(const BoundedPacketQueue&) = delete;
    BoundedPacketQueue& operator=(const BoundedPacketQueue&) = delete;

    bool tryPush(T packet)
    {
        const uint64_t epoch{static_cast<uint64_t>(packet.streamEpoch)};
        std::lock_guard lock{m_mutex};
        if (epoch < m_minAcceptedEpoch.load(std::memory_order_acquire))
        {
            ++m_stats.droppedStaleEpoch;
            return false;
        }
        const std::size_t bytes{packetBytes(packet)};
        const int64_t durationUs{packetDurationUs(packet)};
        if (m_policy == PacketQueueOverflowPolicy::DropToNextKeyFrame)
        {
            if (packet.isKeyFrame)
            {
                m_droppingUntilKeyFrame = false;
                // A realtime queue must always start on a keyframe boundary.
                while (!m_items.empty() && !(fits(bytes, durationUs) && m_items.front().isKeyFrame))
                    removeFront(true);
            }
            else
            {
                if (m_droppingUntilKeyFrame)
                {
                    ++m_stats.droppedOverflow;
                    return false;
                }
                if (!fits(bytes, durationUs))
                {
                    auto nextKeyFrame{findNextKeyFrameLocked()};
                    if (nextKeyFrame == m_items.end())
                    {
                        m_droppingUntilKeyFrame = true;
                        ++m_stats.droppedOverflow;
                        return false;
                    }
                    while (m_items.begin() != nextKeyFrame)
                        removeFront(true);
                    if (!fits(bytes, durationUs))
                    {
                        m_droppingUntilKeyFrame = true;
                        ++m_stats.droppedOverflow;
                        return false;
                    }
                }
            }
        }
        else if (!fits(bytes, durationUs))
        {
            ++m_stats.droppedOverflow;
            return false;
        }
        if (!fits(bytes, durationUs))
        {
            ++m_stats.droppedOverflow;
            return false;
        }
        m_items.push_back(std::move(packet));
        m_bytes += bytes;
        m_durationUs += durationUs;
        updatePeaks();
        return true;
    }

    bool tryPush(T packet, uint64_t epoch)
    {
        packet.streamEpoch = epoch;
        return tryPush(std::move(packet));
    }

    bool tryPop(T& packet)
    {
        std::lock_guard lock{m_mutex};
        const uint64_t minEpoch{m_minAcceptedEpoch.load(std::memory_order_acquire)};
        while (!m_items.empty() && static_cast<uint64_t>(m_items.front().streamEpoch) < minEpoch)
        {
            removeFront(false, true);
        }
        if (m_items.empty())
            return false;
        packet = std::move(m_items.front());
        removeFront(false);
        return true;
    }

    void clearBeforeEpoch(uint64_t epoch)
    {
        uint64_t previous{m_minAcceptedEpoch.load(std::memory_order_relaxed)};
        while (epoch > previous && !m_minAcceptedEpoch.compare_exchange_weak(previous, epoch, std::memory_order_release, std::memory_order_relaxed))
        {
        }
        std::lock_guard lock{m_mutex};
        while (!m_items.empty() && static_cast<uint64_t>(m_items.front().streamEpoch) < epoch)
            removeFront(false, true);
        m_droppingUntilKeyFrame = false;
    }

    uint64_t minAcceptedEpoch() const noexcept
    {
        return m_minAcceptedEpoch.load(std::memory_order_acquire);
    }

    void setMinAcceptedEpoch(uint64_t epoch)
    {
        clearBeforeEpoch(epoch);
    }

    void setLimits(PacketQueueLimits limits)
    {
        std::lock_guard lock{m_mutex};
        m_limits = normalize(limits);
        while (overLimit() && !m_items.empty())
            removeFront(true);
        if (m_policy == PacketQueueOverflowPolicy::DropToNextKeyFrame)
        {
            while (!m_items.empty() && !m_items.front().isKeyFrame)
                removeFront(true);
        }
    }

    // Local/on-demand sources tighten watermarks by pausing demand and letting
    // the decoder drain naturally instead of discarding already queued packets.
    void setLimitsPreservingQueued(PacketQueueLimits limits)
    {
        std::lock_guard lock{m_mutex};
        m_limits = normalize(limits);
    }

    PacketQueueLimits limits() const
    {
        std::lock_guard lock{m_mutex};
        return m_limits;
    }

    void setOverflowPolicy(PacketQueueOverflowPolicy policy) noexcept
    {
        std::lock_guard lock{m_mutex};
        m_policy = policy;
    }

    PacketQueueOverflowPolicy overflowPolicy() const noexcept
    {
        std::lock_guard lock{m_mutex};
        return m_policy;
    }

    PacketQueueStats stats() const
    {
        std::lock_guard lock{m_mutex};
        PacketQueueStats result{m_stats};
        result.items = m_items.size();
        result.bytes = m_bytes;
        result.durationUs = m_durationUs;
        return result;
    }

    void clear()
    {
        std::lock_guard lock{m_mutex};
        m_items.clear();
        m_bytes = 0;
        m_durationUs = 0;
        m_droppingUntilKeyFrame = false;
    }

    // A fresh source starts at its own initial epoch. Only reset after detaching the previous source.
    void reset(PacketQueueLimits limits, PacketQueueOverflowPolicy policy)
    {
        std::lock_guard lock{m_mutex};
        m_items.clear();
        m_bytes = 0;
        m_durationUs = 0;
        m_stats = {};
        m_minAcceptedEpoch = 0;
        m_limits = normalize(limits);
        m_policy = policy;
        m_droppingUntilKeyFrame = false;
    }

    std::size_t size() const
    {
        std::lock_guard lock{m_mutex};
        return m_items.size();
    }

    bool empty() const
    {
        return size() == 0;
    }

    bool isBelowLowWatermark(double ratio = 0.5) const
    {
        const PacketQueueStats current{stats()};
        const double itemRatio{static_cast<double>(current.items) / static_cast<double>(m_limits.maxItems)};
        const double byteRatio{static_cast<double>(current.bytes) / static_cast<double>(m_limits.maxBytes)};
        const double durationRatio{m_limits.maxDurationUs > 0 ? static_cast<double>(current.durationUs) / static_cast<double>(m_limits.maxDurationUs) : 0.0};
        return std::max({itemRatio, byteRatio, durationRatio}) <= ratio;
    }

    bool isAtHighWatermark() const
    {
        const PacketQueueStats current{stats()};
        return current.items >= m_limits.maxItems || current.bytes >= m_limits.maxBytes || (m_limits.maxDurationUs > 0 && current.durationUs >= m_limits.maxDurationUs);
    }

private:
    static PacketQueueLimits normalize(PacketQueueLimits limits)
    {
        limits.maxItems = std::max<std::size_t>(limits.maxItems, 1U);
        limits.maxBytes = std::max<std::size_t>(limits.maxBytes, 1U);
        limits.maxDurationUs = std::max<int64_t>(limits.maxDurationUs, 0);
        return limits;
    }

    static std::size_t packetBytes(const T& packet)
    {
        return static_cast<std::size_t>(packet.byteCharge);
    }

    static int64_t packetDurationUs(const T& packet)
    {
        const double seconds{static_cast<double>(packet.durationSec)};
        if (!(seconds > 0.0))
            return 0;
        const double micros{seconds * 1000000.0};
        if (micros >= static_cast<double>(std::numeric_limits<int64_t>::max()))
            return std::numeric_limits<int64_t>::max();
        return static_cast<int64_t>(micros);
    }

    bool fits(std::size_t bytes, int64_t durationUs) const
    {
        // A single oversized packet (for example a 64-route 1 MiB keyframe budget)
        // must still make forward progress when the queue is empty.
        if (m_items.empty())
            return m_limits.maxItems > 0U;
        const bool itemFits{m_items.size() < m_limits.maxItems};
        const bool bytesFits{bytes <= m_limits.maxBytes && m_bytes <= m_limits.maxBytes - bytes};
        const bool durationFits{m_limits.maxDurationUs == 0 || (durationUs <= m_limits.maxDurationUs && m_durationUs <= m_limits.maxDurationUs - durationUs)};
        return itemFits && bytesFits && durationFits;
    }

    bool overLimit() const
    {
        return m_items.size() > m_limits.maxItems || m_bytes > m_limits.maxBytes || (m_limits.maxDurationUs > 0 && m_durationUs > m_limits.maxDurationUs);
    }

    typename std::deque<T>::iterator findNextKeyFrameLocked()
    {
        auto iterator{m_items.begin()};
        if (iterator != m_items.end() && iterator->isKeyFrame)
            ++iterator;
        while (iterator != m_items.end() && !iterator->isKeyFrame)
            ++iterator;
        return iterator;
    }

    void removeFront(bool overflowDrop, bool staleDrop = false)
    {
        const T& item{m_items.front()};
        const std::size_t bytes{packetBytes(item)};
        const int64_t durationUs{packetDurationUs(item)};
        m_bytes = bytes > m_bytes ? 0 : m_bytes - bytes;
        m_durationUs = durationUs > m_durationUs ? 0 : m_durationUs - durationUs;
        m_items.pop_front();
        if (overflowDrop)
            ++m_stats.droppedOverflow;
        if (staleDrop)
            ++m_stats.droppedStaleEpoch;
    }

    void updatePeaks()
    {
        m_stats.peakItems = std::max(m_stats.peakItems, m_items.size());
        m_stats.peakBytes = std::max(m_stats.peakBytes, m_bytes);
        m_stats.peakDurationUs = std::max(m_stats.peakDurationUs, m_durationUs);
    }

    mutable std::mutex m_mutex{};
    std::deque<T> m_items{};
    PacketQueueLimits m_limits{};
    PacketQueueOverflowPolicy m_policy{PacketQueueOverflowPolicy::RejectWhenFull};
    std::size_t m_bytes{0};
    int64_t m_durationUs{0};
    PacketQueueStats m_stats{};
    std::atomic<uint64_t> m_minAcceptedEpoch{0};
    bool m_droppingUntilKeyFrame{false};
};
} // namespace mymedia::base

#endif // MYMEDIA_BASE_BOUNDED_PACKET_QUEUE_H
