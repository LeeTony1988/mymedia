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
    static bool isWorkerThread() noexcept;
    void shutdown() noexcept;

private:
    struct State;
    std::shared_ptr<State> m_state;
    std::vector<std::thread> m_workers{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_FILE_DEMUX_POOL_H
