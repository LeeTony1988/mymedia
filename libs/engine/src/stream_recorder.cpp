#include <mymedia/engine/stream_recorder.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <utility>
#include "codec.h"
#include "thread_manager.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mymedia::engine
{
namespace
{
namespace fs = std::filesystem;
constexpr int kIoBufferSize{32 * 1024};
constexpr int kWriteMode{1};
constexpr int64_t kMinimumTick{1};
constexpr int kTemporaryAttempts{8};
constexpr int kDefaultAacFrameSize{1024};

std::FILE* createExclusive(const fs::path& path)
{
#ifdef _WIN32
    int descriptor{};
    if (_wsopen_s(&descriptor, path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0)
        return nullptr;
    std::FILE* file{_wfdopen(descriptor, L"wb")};
    if (!file)
        _close(descriptor);
#else
    const int descriptor{::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR)};
    if (descriptor < 0)
        return nullptr;
    std::FILE* file{fdopen(descriptor, "wb")};
    if (!file)
        ::close(descriptor);
#endif
    if (!file)
    {
        std::error_code ignored{};
        fs::remove(path, ignored);
    }
    return file;
}

int writeBytes(void* opaque, const uint8_t* data, int size)
{
    const std::size_t count{static_cast<std::size_t>(size)};
    return std::fwrite(data, 1, count, static_cast<std::FILE*>(opaque)) == count ? size : AVERROR(EIO);
}

int64_t seekBytes(void* opaque, int64_t offset, int origin)
{
    std::FILE* file{static_cast<std::FILE*>(opaque)};
    if (origin & AVSEEK_SIZE)
        return AVERROR(ENOSYS);
    origin &= ~AVSEEK_FORCE;
#ifdef _WIN32
    return _fseeki64(file, offset, origin) == 0 ? _ftelli64(file) : AVERROR(EIO);
#else
    return fseeko(file, offset, origin) == 0 ? ftello(file) : AVERROR(EIO);
#endif
}

struct OutputTrack
{
    AVStream* m_stream{};
    int64_t m_lastDts{AV_NOPTS_VALUE};
    int64_t m_nextDts{};
};

// Only the writer touches the muxer after startup. Custom IO keeps the
// exclusively created file open until the last trailer byte has been flushed.
class RecordingFile
{
public:
    ~RecordingFile()
    {
        close();
        if (!m_temporary.empty())
        {
            std::error_code ignored{};
            fs::remove(m_temporary, ignored);
        }
    }

    Status prepare(const std::string& outputPath)
    {
        m_output = fs::u8path(outputPath);
        std::error_code error{};
        if (m_output.empty() || fs::exists(m_output, error) || error)
            return Status::Error(ErrorCode::InvalidArgument, "Recording path is unavailable");
        const int result{avformat_alloc_output_context2(&m_format, nullptr, nullptr, outputPath.c_str())};
        if (result < 0 || !m_format)
            return Status::Error(ErrorCode::NotSupported, "Unsupported recording container");
        const std::string format{m_format->oformat->name};
        if (format != "mp4" && format != "matroska" && format != "flv")
            return Status::Error(ErrorCode::NotSupported, "Unsupported recording container");

        static std::atomic<uint64_t> sequence{};
        const std::chrono::steady_clock::rep stamp{std::chrono::steady_clock::now().time_since_epoch().count()};
        for (int attempt{}; attempt < kTemporaryAttempts; ++attempt)
        {
            fs::path candidate{m_output};
            candidate += "." + std::to_string(stamp) + "." + std::to_string(++sequence) + ".part";
            m_file = createExclusive(candidate);
            if (m_file)
            {
                m_temporary = std::move(candidate);
                break;
            }
        }
        if (!m_file)
            return Status::Error(ErrorCode::OpenFailed, "Cannot create temporary recording");
        uint8_t* buffer{static_cast<uint8_t*>(av_malloc(kIoBufferSize))};
        if (buffer)
            m_format->pb = avio_alloc_context(buffer, kIoBufferSize, kWriteMode, m_file, nullptr, writeBytes, seekBytes);
        if (!m_format->pb)
        {
            av_free(buffer);
            return Status::Error(ErrorCode::ResourceExhausted, "Cannot allocate recording IO");
        }
        m_format->flags |= AVFMT_FLAG_CUSTOM_IO;
        return Status::Ok();
    }

    Status begin(const MediaInfo& info)
    {
        if (info.hasVideo())
        {
            const Status status{addTrack(info.video, m_video)};
            if (!status.ok())
                return status;
        }
        if (info.hasAudio())
        {
            const Status status{addTrack(info.audio, m_audio)};
            if (!status.ok())
                return status;
        }
        const int result{avformat_write_header(m_format, nullptr)};
        return result < 0 ? ffError(ErrorCode::OpenFailed, result) : Status::Ok();
    }

    Status write(const MediaPacket& packet, double& endSec, bool discontinuity)
    {
        OutputTrack& track{packet.mediaType == MediaType::Video ? m_video : m_audio};
        AVStream* stream{track.m_stream};
        if (!stream)
            return Status::Error(ErrorCode::StreamNotFound, "Recording track unavailable");
        AVPacketPtr native{};
        const Status status{copyPacket(packet, stream->index, native)};
        if (!status.ok())
            return status;
        if (native->dts == AV_NOPTS_VALUE)
            native->dts = native->pts;
        if (discontinuity)
            m_origin = AV_NOPTS_VALUE;
        if (m_origin == AV_NOPTS_VALUE && native->dts != AV_NOPTS_VALUE)
            m_origin = av_sat_sub64(native->dts, m_endUs);
        const int64_t delay{native->pts != AV_NOPTS_VALUE && native->dts != AV_NOPTS_VALUE
                ? std::max<int64_t>(0, av_sat_sub64(native->pts, native->dts))
                : 0};
        const AVRational timeBase{stream->time_base};
        int64_t dts{native->dts == AV_NOPTS_VALUE ? track.m_nextDts : av_rescale_q(av_sat_sub64(native->dts, m_origin), AV_TIME_BASE_Q, timeBase)};
        dts = std::max<int64_t>(0, dts);
        if (track.m_lastDts != AV_NOPTS_VALUE)
            dts = std::max(dts, av_sat_add64(track.m_lastDts, kMinimumTick));
        native->dts = dts;
        native->pts = av_sat_add64(dts, av_rescale_q(delay, AV_TIME_BASE_Q, timeBase));
        native->duration = av_rescale_q(native->duration, AV_TIME_BASE_Q, timeBase);
        const int64_t inferred{track.m_lastDts == AV_NOPTS_VALUE || discontinuity
            ? kMinimumTick : av_sat_sub64(dts, track.m_lastDts)};
        track.m_lastDts = dts;
        const int64_t duration{native->duration > 0 ? native->duration : std::max(kMinimumTick, inferred)};
        track.m_nextDts = av_sat_add64(dts, duration);
        m_endUs = std::max(m_endUs, av_rescale_q(track.m_nextDts, timeBase, AV_TIME_BASE_Q));
        endSec = seconds(av_sat_add64(native->pts, native->duration), timeBase);
        const int result{av_interleaved_write_frame(m_format, native.get())};
        return result < 0 ? ffError(ErrorCode::InternalError, result) : Status::Ok();
    }

    Status finalize()
    {
        const int result{av_write_trailer(m_format)};
        avio_flush(m_format->pb);
        const int ioError{m_format->pb->error};
        const bool closed{close()};
        if (result < 0 || ioError < 0 || !closed)
            return Status::Error(ErrorCode::InternalError, "Cannot finalize recording");
        return Status::Ok();
    }

    Status publish()
    {
        // Never replace a file created by another writer during recording.
#ifdef _WIN32
        if (!MoveFileW(m_temporary.c_str(), m_output.c_str()))
            return Status::Error(ErrorCode::OpenFailed, "Cannot publish recording");
        m_temporary.clear();
#else
        std::error_code error{};
        fs::create_hard_link(m_temporary, m_output, error);
        if (error)
            return Status::Error(ErrorCode::OpenFailed, "Cannot publish recording");
#endif
        return Status::Ok();
    }

private:
    Status addTrack(CodecInput input, OutputTrack& track)
    {
        AVStream* stream{avformat_new_stream(m_format, nullptr)};
        if (!stream)
            return Status::Error(ErrorCode::ResourceExhausted, "Cannot allocate recording track");
        const AVCodec* decoder{};
        const Status status{input.fillParameters(*stream->codecpar, decoder)};
        if (!status.ok())
            return status;
        stream->time_base = AV_TIME_BASE_Q;
        if (input.m_video)
            stream->avg_frame_rate = stream->codecpar->framerate;
        else
        {
            if (stream->codecpar->codec_id == AV_CODEC_ID_AAC && stream->codecpar->frame_size == 0)
                stream->codecpar->frame_size = kDefaultAacFrameSize;
            if (stream->codecpar->sample_rate > 0)
                stream->time_base = {1, stream->codecpar->sample_rate};
        }
        track.m_stream = stream;
        return Status::Ok();
    }

    bool close()
    {
        if (m_format)
        {
            if (m_format->pb)
            {
                av_freep(&m_format->pb->buffer);
                avio_context_free(&m_format->pb);
            }
            avformat_free_context(std::exchange(m_format, nullptr));
        }
        return !m_file || std::fclose(std::exchange(m_file, nullptr)) == 0;
    }

    fs::path m_output{};
    fs::path m_temporary{};
    std::FILE* m_file{};
    AVFormatContext* m_format{};
    OutputTrack m_video{};
    OutputTrack m_audio{};
    int64_t m_origin{AV_NOPTS_VALUE};
    int64_t m_endUs{};
};
} // namespace

struct StreamRecorder::Impl final : IMediaPacketSink
{
    explicit Impl(StreamRecorderOptions options) : m_options{options} {}

    void finishLocked(const Status& status)
    {
        if (!status.ok() && m_stats.lastError.ok())
        {
            m_stats.lastError = status;
            m_stats.state = RecorderState::Error;
        }
        m_finishing = true;
        m_ready.notify_one();
    }

    bool onPacket(MediaPacket packet) noexcept override
    {
        std::lock_guard lock{m_mutex};
        if (m_finishing)
            return true;
        const bool video{packet.mediaType == MediaType::Video};
        if (video ? !m_info.hasVideo() : packet.mediaType != MediaType::Audio || !m_info.hasAudio())
            return true;
        if ((!m_started || m_discontinuity) && m_info.hasVideo() && !(video && packet.isKeyFrame))
            return true;
        packet.byteCharge = std::max(packet.size, packet.byteCharge);
        if (m_queue.size() >= m_options.maxQueuePackets || packet.byteCharge > m_options.maxQueueBytes - m_bytes)
        {
            finishLocked(Status::Error(ErrorCode::ResourceExhausted, "Recording queue full"));
            return false;
        }
        m_started = true;
        m_bytes += packet.byteCharge;
        m_queue.push_back({std::move(packet), std::exchange(m_discontinuity, false)});
        m_ready.notify_one();
        return true;
    }

    void onDiscontinuity() noexcept override
    {
        std::lock_guard lock{m_mutex};
        m_discontinuity = true;
    }

    void onConfigTransition(const MediaInfo& info, uint64_t epoch) noexcept override
    {
        std::lock_guard lock{m_mutex};
        if (m_finishing || (m_configured && epoch <= m_configEpoch))
            return;
        // A track header cannot be rewritten after packets are accepted.
        if (m_started)
        {
            if (m_info.sameStreamConfiguration(info))
            {
                m_configEpoch = epoch;
                return;
            }
            finishLocked(Status::Error(ErrorCode::NotSupported, "Stream configuration changed during recording"));
            return;
        }
        m_configured = true;
        m_configEpoch = epoch;
        m_info = info;
    }

    void onEndOfStream(StreamEpoch) noexcept override
    {
        std::lock_guard lock{m_mutex};
        finishLocked({});
    }

    void onSourceError(const Status& error, StreamEpoch) noexcept override
    {
        std::lock_guard lock{m_mutex};
        finishLocked(error);
    }

    void writeLoop(std::unique_ptr<RecordingFile> file, std::shared_ptr<IMediaSource> source) noexcept
    {
        try
        {
            drain(file, source);
        }
        catch (...)
        {
            {
                std::lock_guard lock{m_mutex};
                finishLocked(Status::Error(ErrorCode::InternalError, "Recording writer failed"));
                m_queue.clear();
                m_bytes = 0;
            }
            if (source)
                source->detachSink();
        }
    }

    void drain(std::unique_ptr<RecordingFile>& file, std::shared_ptr<IMediaSource>& source)
    {
        bool written{};
        Status status{};
        for (;;)
        {
            MediaPacket packet{};
            bool discontinuity{};
            MediaInfo info{};
            {
                std::unique_lock lock{m_mutex};
                m_ready.wait(lock, [this] { return m_finishing || !m_queue.empty(); });
                if (m_queue.empty() || !m_stats.lastError.ok())
                    break;
                discontinuity = m_queue.front().m_discontinuity;
                packet = std::move(m_queue.front().m_packet);
                m_queue.pop_front();
                m_bytes -= packet.byteCharge;
                if (!written)
                    info = m_info;
            }
            if (!written)
                status = file->begin(info);
            double endSec{};
            if (status.ok())
                status = file->write(packet, endSec, discontinuity);
            if (!status.ok())
                break;
            written = true;
            std::lock_guard lock{m_mutex};
            ++m_stats.writtenPackets;
            m_stats.writtenBytes += packet.size;
            m_stats.durationSec = std::max(m_stats.durationSec, endSec);
        }
        {
            std::lock_guard lock{m_mutex};
            finishLocked(status);
            m_queue.clear();
            m_bytes = 0;
        }
        source->detachSink();
        source.reset();
        // Finalization may block on disk. Only the final no-replace rename
        // is serialized with cancel, after all sink callbacks have retired.
        if (written && status.ok())
            status = file->finalize();
        std::lock_guard lock{m_mutex};
        if (written && status.ok() && !m_cancelled && m_stats.lastError.ok())
            status = file->publish();
        file.reset();
        finishLocked(status);
        if (m_stats.lastError.ok())
            m_stats.state = RecorderState::Stopped;
    }

    Status stop(bool cancel)
    {
        std::lock_guard control{m_control};
        {
            std::lock_guard lock{m_mutex};
            if (m_stats.state == RecorderState::Recording)
            {
                m_cancelled = cancel;
                finishLocked(cancel ? Status::Error(ErrorCode::Aborted, "Recording cancelled") : Status::Ok());
            }
        }
        m_writer.wait();
        m_standalone.reset();
        std::lock_guard lock{m_mutex};
        return m_stats.lastError;
    }

    StreamRecorderOptions m_options{};
    std::mutex m_control{};
    std::mutex m_mutex{};
    std::condition_variable m_ready{};
    static constexpr std::size_t kNoDemuxWorkers{};
    std::shared_ptr<ThreadManager> m_threads{};
    std::unique_ptr<ThreadManager> m_standalone{};
    bool m_runtimeRetired{};
    ThreadManager::DedicatedLease m_writer{};
    StreamRecorderStats m_stats{};
    struct Entry
    {
        MediaPacket m_packet{};
        bool m_discontinuity{};
    };
    std::deque<Entry> m_queue{};
    bool m_discontinuity{};
    std::size_t m_bytes{};
    MediaInfo m_info{};
    uint64_t m_configEpoch{};
    bool m_configured{};
    bool m_finishing{};
    bool m_started{};
    bool m_cancelled{};
};

StreamRecorder::StreamRecorder(StreamRecorderOptions options) : m_impl{std::make_unique<Impl>(options)} {}
StreamRecorder::~StreamRecorder()
{
    stop();
}

void StreamRecorder::bindRuntime(std::shared_ptr<ThreadManager> threads)
{
    m_impl->m_threads = std::move(threads);
}

void StreamRecorder::retireRuntime() noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    m_impl->m_runtimeRetired = true;
    if (m_impl->m_stats.state == RecorderState::Recording)
        m_impl->finishLocked(Status::Ok());
}

Status StreamRecorder::start(LiveStreamHub& hub, const std::string& outputPath)
{
    const SubscriberOptions options{SlowConsumerPolicy::ErrorAndDetach,
        m_impl->m_options.maxQueuePackets,
        m_impl->m_options.maxQueueBytes,
        0};
    return start(hub.subscribe(options), outputPath);
}

Status StreamRecorder::start(std::shared_ptr<IMediaSource> subscription, const std::string& outputPath)
{
    std::lock_guard control{m_impl->m_control};
    if (m_impl->m_writer.valid())
        return Status::Error(ErrorCode::InvalidArgument, "Stop the previous recording first");
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_runtimeRetired)
            return Status::Error(ErrorCode::Aborted, "Runtime stopped");
    }
    if (!subscription || !subscription->capabilities().isLive
        || subscription->capabilities().deliveryMode != SourceDeliveryMode::PushAsync)
        return Status::Error(ErrorCode::NotSupported, "Expected a live subscription");

    auto file{std::make_unique<RecordingFile>()};
    Status status{file->prepare(outputPath)};
    if (!status.ok())
    {
        std::lock_guard lock{m_impl->m_mutex};
        m_impl->m_stats = {};
        m_impl->finishLocked(status);
        return status;
    }
    const MediaInfo info{subscription->mediaInfo()};
    {
        std::lock_guard lock{m_impl->m_mutex};
        if (m_impl->m_runtimeRetired)
            return Status::Error(ErrorCode::Aborted, "Runtime stopped");
        m_impl->m_info = info;
        m_impl->m_stats = {};
        m_impl->m_stats.state = RecorderState::Recording;
        m_impl->m_started = false;
        m_impl->m_discontinuity = false;
        m_impl->m_finishing = false;
        m_impl->m_configured = false;
        m_impl->m_configEpoch = 0;
        m_impl->m_cancelled = false;
    }
    struct Attachment
    {
        IMediaSource& m_source;
        IMediaPacketSink* m_sink;
        ~Attachment() { if (m_sink) m_source.detachSinkIf(m_sink); }
    } rollback{*subscription, m_impl.get()};
    try
    {
        status = subscription->attachSink(m_impl.get(), kInitialEpoch);
        if (status.ok())
        {
            std::lock_guard lock{m_impl->m_mutex};
            status = m_impl->m_stats.lastError;
        }
        if (status.ok())
        {
            if (!m_impl->m_threads)
                m_impl->m_standalone = std::make_unique<ThreadManager>(
                    ElasticGroupConfig{Impl::kNoDemuxWorkers, Impl::kNoDemuxWorkers});
            ThreadManager& threads{m_impl->m_threads ? *m_impl->m_threads : *m_impl->m_standalone};
            m_impl->m_writer = threads.acquireDedicated(
                [impl = m_impl.get(), file = std::move(file), subscription]() mutable {
                    impl->writeLoop(std::move(file), std::move(subscription));
                });
            if (m_impl->m_writer.valid())
            {
                rollback.m_sink = nullptr;
                return Status::Ok();
            }
            status = Status::Error(ErrorCode::OpenFailed, "Recording worker unavailable");
        }
    }
    catch (...)
    {
        status = Status::Error(ErrorCode::OpenFailed, "Cannot start recording");
    }
    m_impl->m_standalone.reset();
    std::lock_guard lock{m_impl->m_mutex};
    m_impl->finishLocked(status);
    m_impl->m_queue.clear();
    m_impl->m_bytes = 0;
    return status;
}

Status StreamRecorder::stop() noexcept
{
    return m_impl->stop(false);
}
void StreamRecorder::cancel() noexcept
{
    m_impl->stop(true);
}

bool StreamRecorder::isRunning() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_stats.state == RecorderState::Recording;
}

StreamRecorderStats StreamRecorder::stats() const
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_stats;
}
} // namespace mymedia::engine
