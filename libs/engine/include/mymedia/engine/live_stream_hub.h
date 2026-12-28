#ifndef MYMEDIA_ENGINE_LIVE_STREAM_HUB_H
#define MYMEDIA_ENGINE_LIVE_STREAM_HUB_H

#include <mymedia/engine/media_source.h>

namespace mymedia::engine
{
inline constexpr std::size_t kDefaultGopPackets{512U};
inline constexpr std::size_t kDefaultGopBytes{8U * 1024U * 1024U};
inline constexpr std::size_t kDefaultSubscriberPackets{64U};
inline constexpr std::size_t kDefaultSubscriberBytes{2U * 1024U * 1024U};
inline constexpr int64_t kDefaultSubscriberDurationUs{1500000};

enum class SlowConsumerPolicy
{
    DropToNextKeyFrame,
    ErrorAndDetach
};

struct LiveHubOptions
{
    std::size_t maxGopPackets{kDefaultGopPackets};
    std::size_t maxGopBytes{kDefaultGopBytes};
};

struct SubscriberOptions
{
    SlowConsumerPolicy slowPolicy{SlowConsumerPolicy::DropToNextKeyFrame};
    std::size_t maxQueuePackets{kDefaultSubscriberPackets};
    std::size_t maxQueueBytes{kDefaultSubscriberBytes};
    int64_t maxQueueDurationUs{kDefaultSubscriberDurationUs};
};

struct LiveHubStats
{
    bool running{false};
    std::size_t subscriberCount{};
    uint64_t configEpoch{};
    std::size_t gopPackets{};
    std::size_t gopBytes{};
    uint64_t packetsIn{};
    uint64_t packetsDroppedSlowPreview{};
    uint64_t slowRecordersDetached{};
};

// Sink callbacks are serialized and must return promptly. A false packet
// result signals congestion. No subscriber owns a dedicated delivery thread.
class MYMEDIA_ENGINE_API LiveStreamHub
{
public:
    explicit LiveStreamHub(LiveHubOptions options = {});
    ~LiveStreamHub();

    base::Status start(std::shared_ptr<IMediaSource> source);
    void stop() noexcept;
    bool isRunning() const noexcept;
    std::shared_ptr<IMediaSource> subscribe(const SubscriberOptions& options = {});
    LiveHubStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_LIVE_STREAM_HUB_H
