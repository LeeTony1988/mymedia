#ifndef MYMEDIA_ENGINE_DEMUX_ELASTIC_GROUP_H
#define MYMEDIA_ENGINE_DEMUX_ELASTIC_GROUP_H

#include "ffmpeg_file_source.h"
#include "thread_manager.h"
#include <functional>
#include <string>

namespace mymedia::engine
{
class DemuxElasticGroup
{
public:
    explicit DemuxElasticGroup(ThreadManager& threads);
    ~DemuxElasticGroup();
    DemuxElasticGroup(const DemuxElasticGroup&) = delete;
    DemuxElasticGroup& operator=(const DemuxElasticGroup&) = delete;

    bool submitOpen(CancelFlag cancelFlag, std::function<void()> work,
                         std::function<void()> onTimeout = {});
    base::Status open(const std::shared_ptr<FFmpegFileSource>& source, const std::string& url,
                      const DemuxerOpenOptions& options);
    bool addSource(const std::shared_ptr<FFmpegFileSource>& source, StreamEpoch epoch = kInitialEpoch);
    void removeSource(const std::shared_ptr<FFmpegFileSource>& source) noexcept;
    void wake(const std::shared_ptr<FFmpegFileSource>& source) noexcept;
    bool enqueueSeek(const std::shared_ptr<FFmpegFileSource>& source, double targetSec,
                     SeekMode mode, StreamEpoch newEpoch) noexcept;
    bool shutdown(std::chrono::milliseconds timeout = kDefaultShutdownTimeoutMs) noexcept;

private:
    struct State;
    std::shared_ptr<State> m_state;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DEMUX_ELASTIC_GROUP_H
