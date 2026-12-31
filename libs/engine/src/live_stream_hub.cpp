#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/live_stream_hub.h>
#include <algorithm>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace mymedia::engine
{
namespace
{
using base::ErrorCode;
using base::Status;

bool keyFrame(const MediaPacket& packet)
{
    return packet.mediaType == MediaType::Video && packet.isKeyFrame;
}

struct Slot
{
    SubscriberOptions m_options{};
    IMediaPacketSink* m_sink{};
    StreamEpoch m_epoch{kInitialEpoch};
    // Upstream callbacks and GOP replay can overlap at attach time.
    uint64_t m_replayedThrough{};
    uint64_t m_configEpoch{};
    bool m_video{};
    bool m_active{true};
    bool m_waitForKey{};
    bool m_slowPreview{};
    bool m_removed{};
    std::recursive_mutex m_callbackMutex{};
};

// A run is never recycled. Views from a stopped run cannot reach its successor.
struct Run final : IMediaPacketSink, std::enable_shared_from_this<Run>
{
    explicit Run(LiveHubOptions options) : m_options{options} {}

    // Lock order is always slot then registry. Never wait on a slot under m_gate.
    void remove(Slot& slot, IMediaPacketSink* expected = nullptr)
    {
        std::lock_guard callbackLock{slot.m_callbackMutex};
        std::lock_guard lock{m_gate};
        if (expected && slot.m_sink != expected)
            return;
        slot.m_sink = nullptr;
        slot.m_removed = true;
        m_slots.erase(std::remove_if(m_slots.begin(), m_slots.end(), [&slot](const std::shared_ptr<Slot>& current) { return current.get() == &slot; }), m_slots.end());
    }

    void deliver(Slot& slot, MediaPacket packet, uint64_t sequence = 0)
    {
        std::unique_lock callbackLock{slot.m_callbackMutex};
        if (!slot.m_sink || !slot.m_active || slot.m_removed || (sequence && sequence <= slot.m_replayedThrough)
            || packet.configEpoch < slot.m_configEpoch)
            return;
        if (slot.m_waitForKey && !keyFrame(packet))
        {
            if (slot.m_slowPreview)
            {
                std::lock_guard lock{m_gate};
                ++m_stats.packetsDroppedSlowPreview;
            }
            return;
        }
        slot.m_waitForKey = false;
        slot.m_slowPreview = false;
        packet.streamEpoch = slot.m_epoch;
        const SubscriberOptions limits{slot.m_options};
        IMediaPacketSink* sink{slot.m_sink};
        const bool fits{limits.maxQueuePackets && packet.byteCharge <= limits.maxQueueBytes
            && (limits.maxQueueDurationUs <= 0
                || !(packet.durationSec * base::kMicrosecondsPerSecond > limits.maxQueueDurationUs))};
        if (fits && sink->onPacket(std::move(packet)))
            return;
        if (!slot.m_sink)
            return;
        if (limits.slowPolicy == SlowConsumerPolicy::ErrorAndDetach)
        {
            remove(slot);
            {
                std::lock_guard lock{m_gate};
                ++m_stats.slowRecordersDetached;
            }
            sink->onSourceError(Status::Error(ErrorCode::ResourceExhausted, "Recording queue full"), slot.m_epoch);
        }
        else
        {
            std::lock_guard lock{m_gate};
            ++m_stats.packetsDroppedSlowPreview;
            slot.m_waitForKey = slot.m_video;
            slot.m_slowPreview = true;
        }
    }

    void clearGop()
    {
        m_gop.clear();
        m_stats.gopBytes = 0;
    }

    void cache(const MediaPacket& packet)
    {
        if (keyFrame(packet))
            clearGop();
        else if (m_info.hasVideo() && m_gop.empty())
            return;
        if (!m_options.maxGopPackets || packet.byteCharge > m_options.maxGopBytes)
        {
            clearGop();
            return;
        }
        while (m_gop.size() >= m_options.maxGopPackets
            || packet.byteCharge > m_options.maxGopBytes - m_stats.gopBytes)
        {
            // A partial video GOP would replay across a missing reference.
            if (m_info.hasVideo())
            {
                clearGop();
                return;
            }
            m_stats.gopBytes -= m_gop.front().byteCharge;
            m_gop.pop_front();
        }
        m_gop.push_back(packet);
        m_stats.gopBytes += packet.byteCharge;
    }

    bool onPacket(MediaPacket packet) noexcept override
    {
        const std::shared_ptr<Run> keepAlive{shared_from_this()};
        std::vector<std::shared_ptr<Slot>> slots{};
        uint64_t sequence{};
        {
            std::lock_guard lock{m_gate};
            if (!m_stats.running || packet.streamEpoch != kInitialEpoch
                || (packet.configEpoch && packet.configEpoch != m_stats.configEpoch))
                return true;
            packet.configEpoch = m_stats.configEpoch;
            packet.byteCharge = std::max(packet.byteCharge, packet.size);
            sequence = ++m_stats.packetsIn;
            cache(packet);
            slots = m_slots;
        }
        for (const std::shared_ptr<Slot>& slot : slots)
        {
            deliver(*slot, packet, sequence);
        }
        return true;
    }

    static void notify(Slot& slot, const MediaInfo& info, uint64_t epoch)
    {
        std::lock_guard callbackLock{slot.m_callbackMutex};
        if (!slot.m_sink || epoch <= slot.m_configEpoch)
            return;
        slot.m_configEpoch = epoch;
        slot.m_video = info.hasVideo();
        slot.m_waitForKey = slot.m_video;
        slot.m_sink->onConfigTransition(info, epoch);
    }

    void onDiscontinuity() noexcept override
    {
        const std::shared_ptr<Run> keepAlive{shared_from_this()};
        std::vector<std::shared_ptr<Slot>> slots{};
        {
            std::lock_guard lock{m_gate};
            if (!m_stats.running)
                return;
            clearGop();
            slots = m_slots;
        }
        for (const std::shared_ptr<Slot>& slot : slots)
        {
            std::lock_guard lock{slot->m_callbackMutex};
            slot->m_waitForKey = slot->m_video;
            if (slot->m_sink)
                slot->m_sink->onDiscontinuity();
        }
    }

    void onConfigTransition(const MediaInfo& info, uint64_t epoch) noexcept override
    {
        const std::shared_ptr<Run> keepAlive{shared_from_this()};
        std::vector<std::shared_ptr<Slot>> slots{};
        {
            std::lock_guard lock{m_gate};
            if (!m_stats.running || (m_configured && epoch <= m_stats.configEpoch))
                return;
            m_info = info;
            m_stats.configEpoch = epoch;
            m_configured = true;
            clearGop();
            slots = m_slots;
        }
        for (const std::shared_ptr<Slot>& slot : slots)
            notify(*slot, info, epoch);
    }

    void finish(const Status& error)
    {
        const std::shared_ptr<Run> keepAlive{shared_from_this()};
        std::vector<std::shared_ptr<Slot>> slots{};
        {
            std::lock_guard lock{m_gate};
            if (!m_stats.running)
                return;
            m_stats.running = false;
            m_terminal = error;
            clearGop();
            slots = std::move(m_slots);
        }
        for (const std::shared_ptr<Slot>& slot : slots)
        {
            std::lock_guard callbackLock{slot->m_callbackMutex};
            if (IMediaPacketSink * sink{std::exchange(slot->m_sink, nullptr)})
            {
                if (error.ok())
                    sink->onEndOfStream(slot->m_epoch);
                else
                    sink->onSourceError(error, slot->m_epoch);
            }
        }
    }

    void onEndOfStream(StreamEpoch epoch) noexcept override
    {
        if (epoch == kInitialEpoch)
            finish({});
    }

    void onSourceError(const Status& error, StreamEpoch epoch) noexcept override
    {
        if (epoch == kInitialEpoch)
            finish(error);
    }

    std::mutex m_gate{};
    LiveHubOptions m_options{};
    LiveHubStats m_stats{};
    std::shared_ptr<IMediaSource> m_upstream{};
    MediaInfo m_info{};
    bool m_configured{};
    Status m_terminal{};
    std::vector<std::shared_ptr<Slot>> m_slots{};
    std::deque<MediaPacket> m_gop{};
};

class Subscription final : public IMediaSource
{
public:
    Subscription(std::shared_ptr<Run> run, const SubscriberOptions& options)
        : m_run{std::move(run)}, m_slot{std::make_shared<Slot>()}
    {
        m_slot->m_options = options;
        m_run->m_slots.push_back(m_slot);
    }

    ~Subscription() override
    {
        cancel();
    }

    SourceCapabilities capabilities() const noexcept override
    {
        return {SourceDeliveryMode::PushAsync, true, false, false, 0.0};
    }

    MediaInfo mediaInfo() const override
    {
        std::lock_guard lock{m_run->m_gate};
        return m_run->m_info;
    }

    Status attachSink(IMediaPacketSink* sink, StreamEpoch epoch) override
    {
        const std::shared_ptr<Run> run{m_run};
        const std::shared_ptr<Slot> slot{m_slot};
        std::deque<MediaPacket> snapshot{};
        MediaInfo info{};
        uint64_t configEpoch{};
        std::lock_guard callbackLock{slot->m_callbackMutex};
        {
            std::lock_guard lock{run->m_gate};
            if (!sink || slot->m_sink)
                return Status::Error(ErrorCode::InvalidArgument, "Invalid subscriber sink");
            if (slot->m_removed || !run->m_stats.running)
                return run->m_terminal.ok() ? Status::Error(ErrorCode::Aborted, "Subscription closed") : run->m_terminal;
            slot->m_epoch = epoch;
            slot->m_sink = sink;
            slot->m_video = run->m_info.hasVideo();
            slot->m_waitForKey = slot->m_video;
            slot->m_replayedThrough = run->m_stats.packetsIn;
            slot->m_configEpoch = run->m_stats.configEpoch;
            slot->m_slowPreview = false;
            info = run->m_info;
            configEpoch = run->m_stats.configEpoch;
            snapshot = run->m_gop;
        }
        sink->onConfigTransition(info, configEpoch);
        for (const MediaPacket& packet : snapshot)
            run->deliver(*slot, packet);
        return Status::Ok();
    }

    void detachSink() noexcept override
    {
        m_run->remove(*m_slot);
    }

    void detachSinkIf(IMediaPacketSink* expected) noexcept override
    {
        m_run->remove(*m_slot, expected);
    }

    void cancel() noexcept override
    {
        detachSink();
    }

    void setDemandActive(bool active) noexcept override
    {
        std::lock_guard lock{m_slot->m_callbackMutex};
        m_slot->m_active = active;
        if (!active)
            m_slot->m_waitForKey = m_slot->m_video;
    }

    Status pullBatch(std::size_t, StreamEpoch, bool& eof) override
    {
        eof = false;
        return Status::Error(ErrorCode::NotSupported, "Live subscription is push-only");
    }
    Status requestSeek(double, SeekMode, StreamEpoch) override
    {
        return Status::Error(ErrorCode::NotSupported, "Live subscription is not seekable");
    }
    Status switchProfile(StreamProfile, StreamEpoch) override
    {
        return Status::Error(ErrorCode::NotSupported, "Cannot change a shared upstream profile");
    }

private:
    std::shared_ptr<Run> m_run;
    std::shared_ptr<Slot> m_slot;
};
} // namespace

struct LiveStreamHub::Impl
{
    explicit Impl(LiveHubOptions options) : m_options{options} {}

    std::shared_ptr<Run> current() const
    {
        std::lock_guard lock{m_mutex};
        return m_run;
    }

    LiveHubOptions m_options{};
    mutable std::mutex m_mutex{};
    std::shared_ptr<Run> m_run{};
};

LiveStreamHub::LiveStreamHub(LiveHubOptions options) : m_impl{std::make_unique<Impl>(options)} {}
LiveStreamHub::~LiveStreamHub()
{
    stop();
}

Status LiveStreamHub::start(std::shared_ptr<IMediaSource> source)
{
    if (!source || !source->capabilities().isLive || source->capabilities().deliveryMode != SourceDeliveryMode::PushAsync)
        return Status::Error(ErrorCode::NotSupported, "Expected a live push source");
    std::lock_guard lock{m_impl->m_mutex};
    if (m_impl->m_run)
        return Status::Error(ErrorCode::InvalidArgument, "Hub already started");
    auto run{std::make_shared<Run>(m_impl->m_options)};
    run->m_upstream = source;
    run->m_info = source->mediaInfo();
    run->m_stats.running = true;
    Status status{};
    try
    {
        status = source->attachSink(run.get(), kInitialEpoch);
    }
    catch (...)
    {
        status = Status::Error(ErrorCode::OpenFailed, "Live source attachment failed");
    }
    if (!status.ok())
    {
        source->detachSink();
        source->cancel();
        return status;
    }
    m_impl->m_run = std::move(run);
    return Status::Ok();
}

void LiveStreamHub::stop() noexcept
{
    std::shared_ptr<Run> run{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        run = std::move(m_impl->m_run);
    }
    if (run)
    {
        run->finish({});
        run->m_upstream->detachSink();
        run->m_upstream->cancel();
        run->m_upstream.reset();
    }
}

bool LiveStreamHub::isRunning() const noexcept
{
    return stats().running;
}

std::shared_ptr<IMediaSource> LiveStreamHub::subscribe(const SubscriberOptions& options)
{
    const std::shared_ptr<Run> run{m_impl->current()};
    if (!run)
        return {};
    std::lock_guard lock{run->m_gate};
    if (!run->m_stats.running)
        return {};
    return std::make_shared<Subscription>(run, options);
}

LiveHubStats LiveStreamHub::stats() const noexcept
{
    const std::shared_ptr<Run> run{m_impl->current()};
    if (!run)
        return {};
    std::lock_guard lock{run->m_gate};
    LiveHubStats result{run->m_stats};
    result.subscriberCount = run->m_slots.size();
    result.gopPackets = run->m_gop.size();
    return result;
}
} // namespace mymedia::engine
