#ifndef MYMEDIA_ENGINE_FILE_DEMUX_POOL_H
#define MYMEDIA_ENGINE_FILE_DEMUX_POOL_H

#include "ffmpeg_file_source.h"
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <unordered_set>
#include <unordered_map>

namespace mymedia::engine
{
inline constexpr std::size_t kMinimumFileDemuxWorkers{2U};
inline constexpr std::size_t kMaximumFileDemuxWorkers{4U};

class FileDemuxPool
{
public:
    explicit FileDemuxPool(std::size_t workerCount = 2U);
    ~FileDemuxPool();
    FileDemuxPool(const FileDemuxPool&) = delete;
    FileDemuxPool& operator=(const FileDemuxPool&) = delete;

    bool addSource(const std::shared_ptr<FFmpegFileSource>& source, StreamEpoch epoch = kInitialEpoch);
    void removeSource(const std::shared_ptr<FFmpegFileSource>& source) noexcept;
    void wake(const std::shared_ptr<FFmpegFileSource>& source) noexcept;
    bool enqueueSeek(const std::shared_ptr<FFmpegFileSource>& source, double targetSec, SeekMode mode, StreamEpoch newEpoch) noexcept;
    void shutdown() noexcept;

private:
    struct WorkItem
    {
        std::shared_ptr<FFmpegFileSource> m_source{};
        StreamEpoch m_epoch{kInitialEpoch};
        bool m_isSeek{false};
        double m_targetSec{0.0};
        SeekMode m_mode{SeekMode::Accurate};
    };

    void run();
    std::size_t m_workerCount{2U};
    std::mutex m_mutex{};
    std::condition_variable m_condition{};
    std::vector<WorkItem> m_ready{};
    std::unordered_set<FFmpegFileSource*> m_scheduled{};
    std::unordered_map<FFmpegFileSource*, WorkItem> m_pendingSeeks{};
    std::unordered_map<FFmpegFileSource*, StreamEpoch> m_latestSeekEpochs{};
    std::vector<std::thread> m_workers{};
    std::atomic<bool> m_stopping{false};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_FILE_DEMUX_POOL_H
