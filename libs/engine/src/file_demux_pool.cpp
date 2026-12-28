#include "file_demux_pool.h"
#include <algorithm>

namespace mymedia::engine
{
FileDemuxPool::FileDemuxPool(std::size_t workerCount)
    : m_workerCount{std::clamp(workerCount, kMinimumFileDemuxWorkers, kMaximumFileDemuxWorkers)}
{
    m_workers.reserve(m_workerCount);
    for (std::size_t index{0}; index < m_workerCount; ++index)
        m_workers.emplace_back([this] { run(); });
}

FileDemuxPool::~FileDemuxPool()
{
    shutdown();
}

bool FileDemuxPool::addSource(const std::shared_ptr<FFmpegFileSource>& source, StreamEpoch epoch)
{
    if (!source || m_stopping.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping || m_scheduled.find(source.get()) != m_scheduled.end())
            return false;
        m_ready.push_back({source, epoch});
        m_scheduled.insert(source.get());
    }
    m_condition.notify_one();
    return true;
}

void FileDemuxPool::removeSource(const std::shared_ptr<FFmpegFileSource>& source) noexcept
{
    std::lock_guard lock{m_mutex};
    m_scheduled.erase(source.get());
    m_pendingSeeks.erase(source.get());
    m_latestSeekEpochs.erase(source.get());
    m_ready.erase(std::remove_if(m_ready.begin(), m_ready.end(), [&source](const WorkItem& item) { return item.m_source == source; }), m_ready.end());
}

void FileDemuxPool::wake(const std::shared_ptr<FFmpegFileSource>& source) noexcept
{
    if (!source || m_stopping.load(std::memory_order_acquire))
        return;
    std::lock_guard lock{m_mutex};
    if (!m_stopping && source->demandActive() && m_scheduled.find(source.get()) == m_scheduled.end())
    {
        m_ready.push_back({source, source->currentEpoch()});
        m_scheduled.insert(source.get());
        m_condition.notify_one();
    }
}

bool FileDemuxPool::enqueueSeek(const std::shared_ptr<FFmpegFileSource>& source, double targetSec, SeekMode mode, StreamEpoch newEpoch) noexcept
{
    if (!source || m_stopping.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping)
            return false;
        StreamEpoch existingPendingEpoch{kInvalidEpoch};
        bool hasPendingEpoch{false};
        const std::unordered_map<FFmpegFileSource*, StreamEpoch>::iterator latest{m_latestSeekEpochs.find(source.get())};
        if (latest != m_latestSeekEpochs.end())
        {
            existingPendingEpoch = latest->second;
            hasPendingEpoch = true;
        }
        const std::unordered_map<FFmpegFileSource*, WorkItem>::iterator pending{m_pendingSeeks.find(source.get())};
        if (pending != m_pendingSeeks.end() && (!hasPendingEpoch || pending->second.m_epoch > existingPendingEpoch))
        {
            existingPendingEpoch = pending->second.m_epoch;
            hasPendingEpoch = true;
        }
        for (const WorkItem& item : m_ready)
        {
            if (item.m_source == source && item.m_isSeek && (!hasPendingEpoch || item.m_epoch > existingPendingEpoch))
            {
                existingPendingEpoch = item.m_epoch;
                hasPendingEpoch = true;
            }
        }
        // Never let a stale concurrent seek overwrite a newer pending seek.
        if (hasPendingEpoch && newEpoch < existingPendingEpoch)
            return true;
        m_latestSeekEpochs[source.get()] = newEpoch;
        const WorkItem request{source, newEpoch, true, targetSec, mode};
        for (std::vector<WorkItem>::iterator iterator{m_ready.begin()}; iterator != m_ready.end(); ++iterator)
        {
            if (iterator->m_source == source)
            {
                m_ready.erase(iterator);
                m_ready.insert(m_ready.begin(), request);
                m_pendingSeeks.erase(source.get());
                m_condition.notify_one();
                return true;
            }
        }
        if (m_scheduled.insert(source.get()).second)
            m_ready.insert(m_ready.begin(), request);
        else
            m_pendingSeeks[source.get()] = request;
    }
    m_condition.notify_one();
    return true;
}

void FileDemuxPool::shutdown() noexcept
{
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping.exchange(true, std::memory_order_acq_rel))
            return;
    }
    m_condition.notify_all();
    for (std::thread& worker : m_workers)
    {
        if (worker.joinable())
            worker.join();
    }
    m_workers.clear();
    std::lock_guard lock{m_mutex};
    m_ready.clear();
    m_scheduled.clear();
    m_pendingSeeks.clear();
    m_latestSeekEpochs.clear();
}

void FileDemuxPool::run()
{
    while (!m_stopping.load(std::memory_order_acquire))
    {
        WorkItem item{};
        {
            std::unique_lock lock{m_mutex};
            m_condition.wait(lock, [this] { return m_stopping.load(std::memory_order_acquire) || !m_ready.empty(); });
            if (m_stopping.load(std::memory_order_acquire))
                return;
            item = std::move(m_ready.front());
            m_ready.erase(m_ready.begin());
        }
        bool reachedEof{false};
        const base::Status status{item.m_isSeek ? item.m_source->requestSeek(item.m_targetSec, item.m_mode, item.m_epoch) : item.m_source->pullBatch(kFileDemuxBatchSize, item.m_epoch, reachedEof)};
        {
            std::lock_guard lock{m_mutex};
            if (m_stopping || !m_scheduled.count(item.m_source.get()))
                continue;
            // Keep the per-source token across the handoff, including seeks posted during a seek.
            const std::unordered_map<FFmpegFileSource*, WorkItem>::iterator pending{m_pendingSeeks.find(item.m_source.get())};
            if (pending != m_pendingSeeks.end())
            {
                m_ready.insert(m_ready.begin(), std::move(pending->second));
                m_pendingSeeks.erase(pending);
            }
            else if (status.ok() && !reachedEof && item.m_source->demandActive())
                m_ready.push_back({item.m_source, item.m_source->currentEpoch()});
            else
            {
                m_scheduled.erase(item.m_source.get());
                continue;
            }
        }
        m_condition.notify_one();
    }
}
} // namespace mymedia::engine
