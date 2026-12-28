#include "ffmpeg_file_source.h"
#include <utility>
#include <algorithm>
#include <cctype>

namespace mymedia::engine
{
FFmpegFileSource::~FFmpegFileSource()
{
    cancel();
    std::lock_guard lock{m_mutex};
    m_sink = nullptr;
    m_demuxer.close();
}

base::Status FFmpegFileSource::open(const std::string& url, const DemuxerOpenOptions& options)
{
    std::lock_guard lock{m_mutex};
    DemuxerOpenOptions effective{options};
    {
        // Never wait for the demux mutex in cancel(): it is held across blocking I/O.
        std::lock_guard cancelLock{m_cancelMutex};
        if (options.cancelled())
            return Status::Error(ErrorCode::Aborted, "Open cancelled");
        m_cancelFlag = std::make_shared<std::atomic<bool>>(false);
        effective.sourceCancelFlag = m_cancelFlag;
        m_cancelled = false;
    }
    m_demandActive = true;
    m_pendingPacket.reset();
    m_info = {};
    m_live = false;
    const base::Status status{m_demuxer.open(url, effective)};
    if (effective.cancelled())
        return Status::Error(ErrorCode::Aborted, "Open cancelled");
    if (status.ok())
    {
        m_info = m_demuxer.mediaInfo();
        const std::size_t separator{url.find("://")};
        if (separator != std::string::npos)
        {
            std::string scheme{url.substr(0, separator)};
            std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            m_live = scheme != "file" && (scheme == "rtmp" || scheme == "rtsp"
                || m_info.durationSec <= 0.0 || !m_demuxer.seekable());
        }
    }
    return status;
}

SourceCapabilities FFmpegFileSource::capabilities() const noexcept
{
    std::lock_guard lock{m_mutex};
    return {SourceDeliveryMode::PullBatch, m_live, !m_live, false, m_info.durationSec};
}

MediaInfo FFmpegFileSource::mediaInfo() const
{
    std::lock_guard lock{m_mutex};
    return m_info;
}

base::Status FFmpegFileSource::attachSink(IMediaPacketSink* sink, StreamEpoch initialEpoch)
{
    if (!sink)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Missing packet sink");
    std::lock_guard lock{m_mutex};
    m_sink = sink;
    m_epoch.store(initialEpoch, std::memory_order_release);
    return base::Status::Ok();
}

void FFmpegFileSource::detachSink() noexcept
{
    std::lock_guard lock{m_mutex};
    m_sink = nullptr;
}

base::Status FFmpegFileSource::pullBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof)
{
    reachedEof = false;
    if (maxPackets == 0U)
        return base::Status::Ok();
    std::unique_lock lock{m_mutex};
    IMediaPacketSink* sink{m_sink};
    if (!sink)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Source has no sink");
    if (m_cancelled.load(std::memory_order_acquire) || !m_demandActive.load(std::memory_order_acquire))
        return base::Status::Ok();
    const StreamEpoch currentEpoch{m_epoch.load(std::memory_order_acquire)};
    if (epoch != currentEpoch)
        return base::Status::Ok();
    const std::size_t packetLimit{std::min<std::size_t>(maxPackets, kFileDemuxBatchSize)};
    for (std::size_t index{0}; index < packetLimit; ++index)
    {
        if (!demandActive())
            break;
        if (m_pendingPacket)
        {
            if (!sink->onPacket(*m_pendingPacket))
                break;
            m_pendingPacket.reset();
            continue;
        }
        DemuxPacket packet{};
        const base::Status status{m_demuxer.readPacket(packet)};
        if (!status.ok())
        {
            if (status.code == base::ErrorCode::EndOfFile)
            {
                reachedEof = true;
                sink->onEndOfStream(epoch);
                return base::Status::Ok();
            }
            sink->onSourceError(status, epoch);
            return status;
        }
        const AVStream* stream{m_demuxer.stream(packet.raw->stream_index)};
        if (!stream)
            continue;
        std::shared_ptr<AVPacket> owner{packet.raw.release(), AVPacketDeleter{}};
        MediaPacket output{};
        output.owner = std::shared_ptr<const void>{owner, owner.get()};
        output.data = owner->data;
        output.size = static_cast<std::size_t>(std::max(owner->size, 0));
        output.mediaType = packet.type;
        output.streamEpoch = epoch;
        output.configEpoch = kInitialEpoch;
        output.ptsSec = seconds(owner->pts, stream->time_base);
        output.dtsSec = seconds(owner->dts, stream->time_base);
        output.durationSec = seconds(owner->duration, stream->time_base);
        output.byteCharge = output.size;
        output.isKeyFrame = (owner->flags & AV_PKT_FLAG_KEY) != 0;
        output.isDiscardable = (owner->flags & AV_PKT_FLAG_DISPOSABLE) != 0;
        if (!sink->onPacket(output))
        {
            // The sink paused demand before releasing the queue lock. Preserve a concurrent wake.
            m_pendingPacket = std::move(output);
            break;
        }
    }
    return base::Status::Ok();
}

base::Status FFmpegFileSource::requestSeek(double targetSec, SeekMode, StreamEpoch newEpoch)
{
    std::lock_guard lock{m_mutex};
    if (m_cancelled)
        return base::Status::Error(base::ErrorCode::Aborted, "Source is cancelled");
    const base::Status status{m_demuxer.seek(targetSec)};
    if (status.ok())
    {
        m_pendingPacket.reset();
        m_epoch.store(newEpoch, std::memory_order_release);
        // Demand belongs to the session. A hide or mute can race this seek,
        // so completion must not reactivate a parked source.
    }
    else if (m_sink)
        m_sink->onSourceError(status, newEpoch);
    return status;
}

base::Status FFmpegFileSource::switchProfile(StreamProfile, StreamEpoch)
{
    return base::Status::Error(base::ErrorCode::NotSupported, "File source has no alternate profile");
}

void FFmpegFileSource::setDemandActive(bool active) noexcept
{
    m_demandActive.store(active, std::memory_order_release);
}

bool FFmpegFileSource::demandActive() const noexcept
{
    return !m_cancelled && m_demandActive.load(std::memory_order_acquire);
}

StreamEpoch FFmpegFileSource::currentEpoch() const noexcept
{
    return m_epoch.load(std::memory_order_acquire);
}

const AVStream* FFmpegFileSource::videoStream() const
{
    std::lock_guard lock{m_mutex};
    return m_demuxer.videoStream();
}

const AVStream* FFmpegFileSource::audioStream() const
{
    std::lock_guard lock{m_mutex};
    return m_demuxer.audioStream();
}

void FFmpegFileSource::cancel() noexcept
{
    std::lock_guard cancelLock{m_cancelMutex};
    m_cancelled.store(true, std::memory_order_release);
    if (m_cancelFlag)
        m_cancelFlag->store(true, std::memory_order_release);
}
} // namespace mymedia::engine
