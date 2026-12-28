#ifndef MYMEDIA_ENGINE_DEMUXER_H
#define MYMEDIA_ENGINE_DEMUXER_H

#include "ffmpeg_utils.h"
#include <atomic>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
inline constexpr int64_t kDefaultNetworkTimeoutUs{10'000'000};

struct DemuxerOpenOptions
{
    bool allowNetworkProtocols{false};
    int64_t rwTimeoutUs{kDefaultNetworkTimeoutUs};
    std::shared_ptr<std::atomic<bool>> cancelFlag{};
    std::shared_ptr<std::atomic<bool>> sourceCancelFlag{};

    bool cancelled() const noexcept
    {
        return (cancelFlag && cancelFlag->load(std::memory_order_acquire))
            || (sourceCancelFlag && sourceCancelFlag->load(std::memory_order_acquire));
    }
};

class Demuxer
{
public:
    base::Status open(const std::string& url, const DemuxerOpenOptions& options = {});
    void close();
    bool seekable() const noexcept;
    const MediaInfo& mediaInfo() const;
    const AVStream* videoStream() const;
    const AVStream* audioStream() const;
    const AVStream* stream(int index) const;
    base::Status seek(double targetSec);
    base::Status readPacket(DemuxPacket& packet);

private:
    std::unique_ptr<DemuxerOpenOptions> m_interruptContext{};
    AVFormatContextPtr m_context{};
    MediaInfo m_info{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DEMUXER_H
