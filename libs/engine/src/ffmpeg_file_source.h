#ifndef MYMEDIA_ENGINE_FFMPEG_FILE_SOURCE_H
#define MYMEDIA_ENGINE_FFMPEG_FILE_SOURCE_H

#include <mymedia/engine/media_source.h>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include "demuxer.h"
#include "thread_manager.h"

namespace mymedia::engine
{
inline constexpr std::size_t kFileDemuxBatchSize{6U};
inline constexpr std::chrono::microseconds kDemuxBatchBudgetUs{2000};

class FFmpegFileSource final : public IMediaSource
{
public:
    FFmpegFileSource() = default;
    ~FFmpegFileSource() override;

    base::Status open(const std::string& url, const DemuxerOpenOptions& options = {});
    SourceCapabilities capabilities() const noexcept override;
    MediaInfo mediaInfo() const override;
    base::Status attachSink(IMediaPacketSink* sink, StreamEpoch initialEpoch) override;
    void detachSink() noexcept override;
    void detachSinkIf(IMediaPacketSink* expected) noexcept override;
    base::Status pullBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof) override;
    base::Status requestSeek(double targetSec, SeekMode mode, StreamEpoch newEpoch) override;
    base::Status switchProfile(StreamProfile profile, StreamEpoch newEpoch) override;
    void setDemandActive(bool active) noexcept override;
    bool demandActive() const noexcept;
    StreamEpoch currentEpoch() const noexcept;
    const AVStream* videoStream() const;
    const AVStream* audioStream() const;
    void cancel() noexcept override;

private:
    friend class DemuxElasticGroup;
    bool reserveOpen(CancelFlag& cancel);
    struct PendingSeek
    {
        double m_target{};
        StreamEpoch m_epoch{};
    };
    base::Status readBatch(std::size_t maxPackets, StreamEpoch epoch, bool& reachedEof);
    base::Status finishIo(base::Status status, bool& reachedEof);
    IMediaPacketSink* beginCallback(StreamEpoch epoch);
    void endCallback();

    mutable std::mutex m_mutex{};
    std::condition_variable m_idle{};
    ThreadId m_callbackThread{};
    bool m_ioActive{};
    std::optional<PendingSeek> m_pendingSeek{};
    AVFormatContextPtr m_snapshot{};
    const AVStream* m_videoStream{};
    const AVStream* m_audioStream{};
    Demuxer m_demuxer{};
    std::optional<MediaPacket> m_pendingPacket{};
    IMediaPacketSink* m_sink{nullptr};
    std::atomic<StreamEpoch> m_epoch{kInitialEpoch};
    std::atomic<bool> m_demandActive{true};
    std::atomic<bool> m_cancelled{false};
    std::shared_ptr<std::atomic<bool>> m_cancelFlag{};
    std::weak_ptr<std::atomic<bool>> m_pendingOpen{};
    std::mutex m_cancelMutex{};
    bool m_live{};
    bool m_seekable{};
    MediaInfo m_info{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_FFMPEG_FILE_SOURCE_H
