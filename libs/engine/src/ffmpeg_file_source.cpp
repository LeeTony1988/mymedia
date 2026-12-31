#include "ffmpeg_file_source.h"
#include <utility>
#include <algorithm>
#include <cctype>

namespace mymedia::engine
{
FFmpegFileSource::~FFmpegFileSource()
{
    cancel();
    detachSink();
    m_demuxer.close();
}

// Arm cancellation before submission, including time waiting for a Demux slot.
// A rejected or discarded task releases its reservation automatically.
bool FFmpegFileSource::reserveOpen(CancelFlag& cancel)
{
    std::lock_guard lock{m_cancelMutex};
    if (const CancelFlag pending{m_pendingOpen.lock()}; pending && !pending->load(std::memory_order_acquire))
        return false;
    if (!cancel)
        cancel = std::make_shared<std::atomic<bool>>(false);
    m_pendingOpen = cancel;
    return true;
}

base::Status FFmpegFileSource::open(const std::string& url, const DemuxerOpenOptions& options)
{
    std::lock_guard lock{m_mutex};
    if (m_ioActive || m_sink)
        return Status::Error(ErrorCode::InvalidArgument, "Source is in use");
    m_demuxer.close();
    m_videoStream = nullptr;
    m_audioStream = nullptr;
    m_snapshot.reset();
    DemuxerOpenOptions effective{options};
    {
        // Never wait for the demux mutex in cancel(): it is held across blocking I/O.
        std::lock_guard cancelLock{m_cancelMutex};
        if (m_pendingOpen.lock() == options.sourceCancelFlag)
            m_pendingOpen.reset();
        if (options.cancelled())
            return Status::Error(ErrorCode::Aborted, "Open cancelled");
        m_cancelFlag = options.sourceCancelFlag ? options.sourceCancelFlag : std::make_shared<std::atomic<bool>>(false);
        effective.sourceCancelFlag = m_cancelFlag;
        m_cancelled = false;
    }
    m_demandActive = true;
    m_pendingPacket.reset();
    m_info = {};
    m_live = false;
    m_seekable = false;
    const base::Status status{m_demuxer.open(url, effective)};
    if (effective.cancelled())
    {
        m_demuxer.close();
        return Status::Error(ErrorCode::Aborted, "Open cancelled");
    }
    if (status.ok())
    {
        // av_read_frame may update AVStream. Decoders use an immutable copy.
        m_snapshot.reset(avformat_alloc_context());
        const auto snapshot{[this](const AVStream* input, const AVStream*& result) {
            if (!input)
                return true;
            AVStream* stream{avformat_new_stream(m_snapshot.get(), nullptr)};
            if (!stream || avcodec_parameters_copy(stream->codecpar, input->codecpar) < 0)
                return false;
            stream->index = input->index;
            stream->time_base = input->time_base;
            result = stream;
            return true;
        }};
        if (!m_snapshot || !snapshot(m_demuxer.videoStream(), m_videoStream)
            || !snapshot(m_demuxer.audioStream(), m_audioStream))
        {
            m_videoStream = nullptr;
            m_audioStream = nullptr;
            m_snapshot.reset();
            m_demuxer.close();
            return Status::Error(ErrorCode::InternalError, "Stream snapshot allocation failed");
        }
        m_info = m_demuxer.mediaInfo();
        m_seekable = m_demuxer.seekable();
        const std::size_t separator{url.find("://")};
        if (separator != std::string::npos)
        {
            std::string scheme{url.substr(0, separator)};
            std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            m_live = scheme != "file" && (scheme == "rtmp" || scheme == "rtsp"
                || m_info.durationSec <= 0.0 || !m_seekable);
        }
    }
    else
    {
        m_demuxer.close();
    }
    return status;
}

SourceCapabilities FFmpegFileSource::capabilities() const noexcept
{
    std::lock_guard lock{m_mutex};
    return {SourceDeliveryMode::PullBatch, m_live, !m_live && m_seekable, false, m_info.durationSec};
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
    if (m_sink || m_ioActive)
        return Status::Error(ErrorCode::InvalidArgument, "Sink already attached");
    m_pendingPacket.reset();
    m_sink = sink;
    m_epoch.store(initialEpoch, std::memory_order_release);
    return base::Status::Ok();
}

void FFmpegFileSource::detachSink() noexcept
{
    detachSinkIf(nullptr);
}

void FFmpegFileSource::detachSinkIf(IMediaPacketSink* expected) noexcept
{
    std::unique_lock lock{m_mutex};
    if (expected && m_sink != expected)
        return;
    m_sink = nullptr;
    m_pendingPacket.reset();
    if (m_callbackThread != std::this_thread::get_id())
        m_idle.wait(lock, [this] { return m_callbackThread == ThreadId{}; });
}

IMediaPacketSink* FFmpegFileSource::beginCallback(StreamEpoch epoch)
{
    std::lock_guard lock{m_mutex};
    if (!m_sink || m_cancelled || m_pendingSeek || epoch != m_epoch)
        return nullptr;
    m_callbackThread = std::this_thread::get_id();
    return m_sink;
}

void FFmpegFileSource::endCallback()
{
    std::lock_guard lock{m_mutex};
    m_callbackThread = {};
    m_idle.notify_all();
}

base::Status FFmpegFileSource::pullBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof)
{
    reachedEof = false;
    {
        std::lock_guard lock{m_mutex};
        if (!maxPackets || m_ioActive || !demandActive() || epoch != m_epoch)
            return Status::Ok();
        if (!m_sink)
            return Status::Error(ErrorCode::InvalidArgument, "Source has no sink");
        m_ioActive = true;
    }
    const Status status{readBatch(maxPackets, epoch, reachedEof)};
    return finishIo(status, reachedEof);
}

base::Status FFmpegFileSource::readBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof)
{
    const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + kDemuxBatchBudgetUs};
    const std::size_t packetLimit{std::min(maxPackets, kFileDemuxBatchSize)};
    for (std::size_t index{}; index < packetLimit && demandActive(); ++index)
    {
        if (index && std::chrono::steady_clock::now() >= deadline)
            break;
        std::optional<MediaPacket> pending{};
        {
            std::lock_guard lock{m_mutex};
            if (!m_sink || m_pendingSeek || epoch != m_epoch)
                break;
            pending = std::exchange(m_pendingPacket, std::nullopt);
        }
        MediaPacket output{};
        if (pending)
            output = std::move(*pending);
        else
        {
            DemuxPacket packet{};
            // Only a blocked read needs a compensating worker. Packet-sink
            // callbacks may contend on session locks but do not perform I/O.
            Status status{};
            {
                ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, m_cancelFlag};
                status = m_demuxer.readPacket(packet);
            }
            if (!status.ok())
            {
                IMediaPacketSink* sink{beginCallback(epoch)};
                if (!sink)
                    break;
                reachedEof = status.code == ErrorCode::EndOfFile;
                if (reachedEof)
                    sink->onEndOfStream(epoch);
                else
                    sink->onSourceError(status, epoch);
                endCallback();
                return reachedEof ? Status::Ok() : status;
            }
            const AVStream* stream{m_demuxer.stream(packet.raw->stream_index)};
            if (!stream)
                continue;
            std::shared_ptr<AVPacket> owner{packet.raw.release(), AVPacketDeleter{}};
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
        }
        IMediaPacketSink* sink{beginCallback(epoch)};
        if (!sink)
            break;
        const bool accepted{sink->onPacket(output)};
        endCallback();
        if (!accepted)
        {
            std::lock_guard lock{m_mutex};
            if (m_sink && !m_cancelled && !m_pendingSeek && epoch == m_epoch)
                m_pendingPacket = std::move(output);
            break;
        }
    }
    return Status::Ok();
}

base::Status FFmpegFileSource::requestSeek(double targetSec, SeekMode, StreamEpoch newEpoch)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_cancelled)
            return Status::Error(ErrorCode::Aborted, "Source is cancelled");
        m_pendingSeek = PendingSeek{targetSec, newEpoch};
        if (m_ioActive)
            return Status::Ok();
        m_ioActive = true;
    }
    bool reachedEof{};
    return finishIo(Status::Ok(), reachedEof);
}

// Only the I/O owner accesses the demuxer. The mutex guards the pending packet.
// A seek racing a read is picked up here without blocking its caller.
base::Status FFmpegFileSource::finishIo(Status status, bool& reachedEof)
{
    std::unique_lock lock{m_mutex};
    while (m_pendingSeek && !m_cancelled)
    {
        const PendingSeek request{*m_pendingSeek};
        m_pendingSeek.reset();
        lock.unlock();
        {
            ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock, m_cancelFlag};
            status = m_demuxer.seek(request.m_target);
        }
        reachedEof = false;
        lock.lock();
        if (status.ok())
        {
            m_pendingPacket.reset();
            m_epoch = request.m_epoch;
        }
        else if (m_sink && !m_pendingSeek && !m_cancelled)
        {
            IMediaPacketSink* sink{m_sink};
            m_callbackThread = std::this_thread::get_id();
            lock.unlock();
            sink->onSourceError(status, request.m_epoch);
            endCallback();
            lock.lock();
        }
    }
    m_pendingSeek.reset();
    m_ioActive = false;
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
    return m_videoStream;
}

const AVStream* FFmpegFileSource::audioStream() const
{
    std::lock_guard lock{m_mutex};
    return m_audioStream;
}

void FFmpegFileSource::cancel() noexcept
{
    std::lock_guard cancelLock{m_cancelMutex};
    m_cancelled.store(true, std::memory_order_release);
    if (const CancelFlag pending{m_pendingOpen.lock()})
        pending->store(true, std::memory_order_release);
    if (m_cancelFlag)
        m_cancelFlag->store(true, std::memory_order_release);
}
} // namespace mymedia::engine
