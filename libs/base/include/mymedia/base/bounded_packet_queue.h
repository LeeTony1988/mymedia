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
inline constexpr std::size_t kDefaultQueueMaxItems{128U};
inline constexpr std::size_t kDefaultQueueMaxBytes{16U * kBytesPerMiB};
// A queue may admit one packet above its soft byte watermark when empty, but
// never accepts an unbounded allocation from a malformed or hostile source.
inline constexpr std::size_t kHardPacketAdmissionBytes{64U * kBytesPerMiB};
inline constexpr double kDefaultLowWatermarkRatio{0.5};
inline constexpr int64_t kDefaultQueueDurationUs{3 * kMicrosecondsPerSecond};
inline constexpr int64_t kQueueDurationTwoSecondsUs{2 * kMicrosecondsPerSecond};
inline constexpr int64_t kQueueDurationOnePointFiveSecondsUs{1500000};
inline constexpr int64_t kQueueDurationEightHundredMsUs{800000};
inline constexpr std::size_t kFourRoutes{4U};
inline constexpr std::size_t kEightRoutes{8U};
inline constexpr std::size_t kSixteenRoutes{16U};

enum class PacketQueueOverflowPolicy
{
    RejectWhenFull,
    DropToNextKeyFrame
};

struct PacketQueueLimits
{
    std::size_t maxItems{kDefaultQueueMaxItems};
    std::size_t maxBytes{kDefaultQueueMaxBytes};
    int64_t maxDurationUs{kDefaultQueueDurationUs};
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
    uint64_t rejectedOversize{0};
};

using BoundedPacketQueueLimits = PacketQueueLimits;
using BoundedPacketQueueStats = PacketQueueStats;

inline constexpr PacketQueueLimits kEightRouteQueueLimits{96U, 8U * kBytesPerMiB, kQueueDurationTwoSecondsUs};
inline constexpr PacketQueueLimits kSixteenRouteQueueLimits{48U, 4U * kBytesPerMiB, kQueueDurationOnePointFiveSecondsUs};
inline constexpr PacketQueueLimits kLargeLayoutQueueLimits{24U, kBytesPerMiB, kQueueDurationEightHundredMsUs};

inline constexpr PacketQueueLimits packetQueueLimitsForActiveSessions(std::size_t activeSessions) noexcept
{
    if (activeSessions <= kFourRoutes)
        return {};
    if (activeSessions <= kEightRoutes)
        return kEightRouteQueueLimits;
    if (activeSessions <= kSixteenRoutes)
        return kSixteenRouteQueueLimits;
    return kLargeLayoutQueueLimits;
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
        if (bytes > kHardPacketAdmissionBytes)
        {
            ++m_stats.rejectedOversize;
            ++m_stats.droppedOverflow;
            return false;
        }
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
        m_durationUs = saturatingAdd(m_durationUs, durationUs);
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
        if (m_policy == PacketQueueOverflowPolicy::DropToNextKeyFrame)
        {
            while (!m_items.empty() && !m_items.front().isKeyFrame)
                removeFront(true);
            m_droppingUntilKeyFrame = m_items.empty() || m_droppingUntilKeyFrame;
        }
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
        if (!overLimit())
            return;
        while (overLimit() && !m_items.empty())
            removeFront(true);
        if (m_policy == PacketQueueOverflowPolicy::DropToNextKeyFrame)
        {
            while (!m_items.empty() && !m_items.front().isKeyFrame)
                removeFront(true);
            if (m_items.empty())
                m_droppingUntilKeyFrame = true;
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
        if (policy != m_policy)
        {
            m_policy = policy;
            m_droppingUntilKeyFrame = m_items.empty();
        }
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
        m_droppingUntilKeyFrame = true;
    }

    // Detach queued owners in constant time so a worker can retire them.
    std::deque<T> takeAll()
    {
        std::deque<T> items{};
        std::lock_guard lock{m_mutex};
        items.swap(m_items);
        m_bytes = 0;
        m_durationUs = 0;
        m_droppingUntilKeyFrame = true;
        return items;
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
        m_droppingUntilKeyFrame = true;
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

    bool isBelowLowWatermark(double ratio = kDefaultLowWatermarkRatio) const
    {
        std::lock_guard lock{m_mutex};
        const double itemRatio{static_cast<double>(m_items.size()) / static_cast<double>(m_limits.maxItems)};
        const double byteRatio{static_cast<double>(m_bytes) / static_cast<double>(m_limits.maxBytes)};
        const double durationRatio{m_limits.maxDurationUs > 0 ? static_cast<double>(m_durationUs) / static_cast<double>(m_limits.maxDurationUs) : 0.0};
        return std::max({itemRatio, byteRatio, durationRatio}) <= ratio;
    }

    bool isAtHighWatermark() const
    {
        std::lock_guard lock{m_mutex};
        return m_items.size() >= m_limits.maxItems || m_bytes >= m_limits.maxBytes || (m_limits.maxDurationUs > 0 && m_durationUs >= m_limits.maxDurationUs);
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
        const double micros{seconds * static_cast<double>(kMicrosecondsPerSecond)};
        if (micros >= static_cast<double>(std::numeric_limits<int64_t>::max()))
            return std::numeric_limits<int64_t>::max();
        return static_cast<int64_t>(micros);
    }

    static int64_t saturatingAdd(int64_t left, int64_t right)
    {
        if (right <= 0)
            return left;
        const int64_t maximum{std::numeric_limits<int64_t>::max()};
        return left > maximum - right ? maximum : left + right;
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
        m_items.pop_front();
        if (m_durationUs == std::numeric_limits<int64_t>::max())
        {
            // Saturation lost the excess. Restore the actual remaining sum.
            m_durationUs = 0;
            for (const T& remaining : m_items)
                m_durationUs = saturatingAdd(m_durationUs, packetDurationUs(remaining));
        }
        else
            m_durationUs = durationUs > m_durationUs ? 0 : m_durationUs - durationUs;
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
    // Ordinary pops can empty a queue in the middle of a decodable GOP.
    // Only a discontinuity or a dropped reference frame requires a fresh key.
    bool m_droppingUntilKeyFrame{true};
};
} // namespace mymedia::base

#endif // MYMEDIA_BASE_BOUNDED_PACKET_QUEUE_H
