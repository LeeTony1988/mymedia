#ifndef MYMEDIA_ENGINE_MEDIA_SOURCE_H
#define MYMEDIA_ENGINE_MEDIA_SOURCE_H

#include <mymedia/base/status.h>
#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/media_packet.h>
#include <mymedia/engine/media_types.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
enum class SourceDeliveryMode
{
    PushAsync,
    PullBatch
};

enum class StreamProfile
{
    Primary,
    SubStream
};

struct SourceCapabilities
{
    SourceDeliveryMode deliveryMode{SourceDeliveryMode::PullBatch};
    bool isLive{false};
    bool seekable{false};
    bool supportsSubStream{false};
    double durationSec{0.0};
};

class MYMEDIA_ENGINE_API IMediaPacketSink
{
public:
    virtual ~IMediaPacketSink() = default;
    virtual bool onPacket(MediaPacket packet) noexcept = 0;
    virtual void onConfigTransition(const MediaInfo& newInfo, uint64_t newConfigEpoch) noexcept = 0;
    // A new transport segment may reuse the previous codec configuration.
    virtual void onDiscontinuity() noexcept {}
    virtual void onEndOfStream(StreamEpoch epoch) noexcept = 0;
    virtual void onSourceError(const base::Status& error, StreamEpoch epoch) noexcept = 0;
};

class MYMEDIA_ENGINE_API IMediaSource
{
public:
    virtual ~IMediaSource() = default;
    virtual SourceCapabilities capabilities() const noexcept = 0;
    virtual MediaInfo mediaInfo() const = 0;
    virtual base::Status attachSink(IMediaPacketSink* sink, StreamEpoch initialEpoch) = 0;
    virtual void detachSink() noexcept = 0;
    // Roll back even a partial attachment. Shared sources must check identity.
    virtual void detachSinkIf(IMediaPacketSink* expected) noexcept
    {
        (void)expected;
        detachSink();
    }
    virtual base::Status pullBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof) = 0;
    virtual base::Status requestSeek(double targetSec, SeekMode mode, StreamEpoch newEpoch) = 0;
    virtual base::Status switchProfile(StreamProfile profile, StreamEpoch newEpoch) = 0;
    virtual void setDemandActive(bool active) noexcept = 0;
    virtual void cancel() noexcept = 0;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_SOURCE_H
