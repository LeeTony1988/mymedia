#include "demux_elastic_group.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <iterator>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

namespace mymedia::engine
{
namespace
{
constexpr std::size_t kSeekQuota{2U};
constexpr std::size_t kBatchesPerTicket{8U};
constexpr std::chrono::milliseconds kOpenCancelPollInterval{10};
} // namespace

struct DemuxElasticGroup::State : ThreadManager::GroupHandle::Ticket, std::enable_shared_from_this<State>
{
    explicit State(ThreadManager& threads) : m_group{threads.group(ThreadRole::Demux)} {}

    struct WorkItem
    {
        std::shared_ptr<FFmpegFileSource> m_source{};
        StreamEpoch m_epoch{kInitialEpoch};
        bool m_isSeek{};
        double m_targetSec{};
        SeekMode m_mode{SeekMode::Accurate};
    };

    enum class Phase { Active, Removing, PendingReadd };

    struct Strand
    {
        Phase m_phase{Phase::Active};
        StreamEpoch m_readdEpoch{kInvalidEpoch};
        StreamEpoch m_latestSeekEpoch{kInvalidEpoch};
        std::optional<WorkItem> m_pendingSeek{};
        // A missing iterator means the worker owns this strand.
        std::optional<std::list<WorkItem>::iterator> m_queued{};
    };

    // Each queued item has one ticket. Choose its source only when the worker
    // starts, so that a queued read can turn into a seek without a second post.
    bool schedule(WorkItem item) noexcept
    {
        const auto token{m_scheduled.find(item.m_source.get())};
        if (token == m_scheduled.end())
            return false;
        std::list<WorkItem>& queue{item.m_isSeek ? m_seekQueue : m_readQueue};
        bool queued{};
        try
        {
            queue.push_back(std::move(item));
            queued = true;
            if (m_group.submitTicket(shared_from_this()))
            {
                Strand& strand{token->second};
                strand.m_queued = std::prev(queue.end());
                if (queue.back().m_isSeek)
                    strand.m_latestSeekEpoch = queue.back().m_epoch;
                return true;
            }
        }
        catch (...)
        {
            // Roll back both sides of the ticket if queue allocation failed.
        }
        if (queued)
            queue.pop_back();
        m_scheduled.erase(token);
        return false;
    }

    void dispatch() override
    {
        // A ticket represents one runnable source. Reuse its node and choose
        // afresh after every batch, yielding to queued opens in manager order.
        std::list<WorkItem> running{};
        std::unique_lock lock{m_mutex};
        for (std::size_t batches{}; ; ++batches)
        {
            if (m_stopping || (m_readQueue.empty() && m_seekQueue.empty()))
                return;
            const bool seek{!m_seekQueue.empty() && (m_readQueue.empty() || m_consecutiveSeeks < kSeekQuota)};
            std::list<WorkItem>& queue{seek ? m_seekQueue : m_readQueue};
            m_consecutiveSeeks = seek ? std::min(kSeekQuota, m_consecutiveSeeks + 1U) : 0U;
            running.splice(running.end(), queue, queue.begin());
            WorkItem& item{running.front()};
            FFmpegFileSource* source{item.m_source.get()};
            const auto token{m_scheduled.find(source)};
            if (token == m_scheduled.end())
                return;
            token->second.m_queued.reset();
            lock.unlock();

            bool reachedEof{};
            base::Status status{};
            try
            {
                status = seek
                    ? source->requestSeek(item.m_targetSec, item.m_mode, item.m_epoch)
                    : source->pullBatch(kFileDemuxBatchSize, item.m_epoch, reachedEof);
            }
            catch (...)
            {
                lock.lock();
                m_scheduled.erase(source);
                return;
            }

            lock.lock();
            if (m_stopping)
                return;
            const auto current{m_scheduled.find(source)};
            if (current == m_scheduled.end())
                return;
            Strand& strand{current->second};
            const bool readded{strand.m_phase == Phase::PendingReadd};
            if (strand.m_phase == Phase::Removing
                || (!strand.m_pendingSeek && !readded && (reachedEof || (!status.ok() && !seek) || !source->demandActive())))
            {
                m_scheduled.erase(current);
                return;
            }
            strand.m_phase = Phase::Active;
            if (strand.m_pendingSeek)
            {
                item = std::move(*strand.m_pendingSeek);
                strand.m_pendingSeek.reset();
            }
            else
            {
                item.m_isSeek = false;
                item.m_epoch = readded ? strand.m_readdEpoch : source->currentEpoch();
            }
            std::list<WorkItem>& next{item.m_isSeek ? m_seekQueue : m_readQueue};
            strand.m_queued = running.begin();
            next.splice(next.end(), running);
            if (batches + 1U < kBatchesPerTicket && m_group.canContinue())
                continue;
            if (!m_group.submitTicket(shared_from_this()))
            {
                running.splice(running.end(), next, *strand.m_queued);
                m_scheduled.erase(current);
            }
            return;
        }
    }

    ThreadManager::GroupHandle m_group;
    std::mutex m_mutex{};
    std::list<WorkItem> m_seekQueue{};
    std::list<WorkItem> m_readQueue{};
    std::unordered_map<FFmpegFileSource*, Strand> m_scheduled{};
    std::size_t m_consecutiveSeeks{};
    bool m_stopping{};
};

DemuxElasticGroup::DemuxElasticGroup(ThreadManager& threads) : m_state{std::make_shared<State>(threads)} {}

DemuxElasticGroup::~DemuxElasticGroup()
{
    shutdown();
}

bool DemuxElasticGroup::submitOpen(CancelFlag cancelFlag, std::function<void()> work,
                                    std::function<void()> onTimeout)
{
    if (!work || (cancelFlag && cancelFlag->load(std::memory_order_acquire)))
        return false;
    std::lock_guard lock{m_state->m_mutex};
    if (m_state->m_stopping)
        return false;
    return m_state->m_group.submitOpen([work = std::move(work)] {
        ThreadManager::ScopedBlockingCall blocking{BlockingType::MayBlock};
        work();
    }, std::move(cancelFlag), std::move(onTimeout));
}

base::Status DemuxElasticGroup::open(const std::shared_ptr<FFmpegFileSource>& source, const std::string& url,
                                    const DemuxerOpenOptions& options)
{
    // The source is unpublished until open completes. A nested open already
    // owns a Demux slot and must not wait on its own group.
    if (!source)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Missing file source");
    if (options.cancelled())
        return base::Status::Error(base::ErrorCode::Aborted, "Open cancelled");
    DemuxerOpenOptions effective{options};
    if (!source->reserveOpen(effective.sourceCancelFlag))
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Open already pending");
    if (m_state->m_group.ownsCurrentThread())
        return source->open(url, effective);
    if (!effective.cancelFlag)
        effective.cancelFlag = std::make_shared<std::atomic<bool>>(false);
    auto task{std::make_shared<std::packaged_task<base::Status()>>(
        [source, url, effective] { return source->open(url, effective); })};
    std::future<base::Status> result{task->get_future()};
    auto timedOut{std::make_shared<std::atomic<bool>>(false)};
    if (!submitOpen(effective.cancelFlag, [task] { (*task)(); }, [timedOut] { timedOut->store(true); }))
        return effective.cancelled() ? base::Status::Error(base::ErrorCode::Aborted, "Open cancelled")
            : base::Status::Error(base::ErrorCode::ResourceExhausted, "Demux open queue unavailable");
    task.reset();
    while (!effective.cancelled())
    {
        const std::future_status state{result.wait_for(kOpenCancelPollInterval)};
        if (timedOut->load())
            return base::Status::Error(base::ErrorCode::ResourceExhausted, "Demux open queue timed out");
        if (state == std::future_status::ready && !effective.cancelled())
            return result.get();
    }
    return base::Status::Error(base::ErrorCode::Aborted, "Open cancelled");
}

bool DemuxElasticGroup::addSource(const std::shared_ptr<FFmpegFileSource>& source, StreamEpoch epoch)
{
    std::lock_guard lock{m_state->m_mutex};
    if (!source || m_state->m_stopping)
        return false;
    const auto [token, inserted]{m_state->m_scheduled.try_emplace(source.get())};
    if (inserted)
        return m_state->schedule({source, epoch});
    State::Strand& strand{token->second};
    if (strand.m_phase != State::Phase::Removing)
        return false;
    strand.m_phase = State::Phase::PendingReadd;
    strand.m_readdEpoch = epoch;
    return true;
}

void DemuxElasticGroup::removeSource(const std::shared_ptr<FFmpegFileSource>& source) noexcept
try
{
    std::lock_guard lock{m_state->m_mutex};
    const auto token{m_state->m_scheduled.find(source.get())};
    if (token == m_state->m_scheduled.end())
        return;
    if (!token->second.m_queued)
    {
        // The running ticket continues to own the source until its callback returns.
        token->second = {};
        token->second.m_phase = State::Phase::Removing;
        return;
    }
    const auto queued{*token->second.m_queued};
    std::list<State::WorkItem>& queue{queued->m_isSeek ? m_state->m_seekQueue : m_state->m_readQueue};
    queue.erase(queued);
    m_state->m_scheduled.erase(token);
}
catch (...)
{
    std::fputs("Demux removeSource failed\n", stderr);
}

void DemuxElasticGroup::wake(const std::shared_ptr<FFmpegFileSource>& source) noexcept
try
{
    if (!source)
        return;
    std::lock_guard lock{m_state->m_mutex};
    if (!m_state->m_stopping && source->demandActive() && m_state->m_scheduled.try_emplace(source.get()).second)
        m_state->schedule({source, source->currentEpoch()});
}
catch (...)
{
    std::fputs("Demux wake failed\n", stderr);
}

bool DemuxElasticGroup::enqueueSeek(const std::shared_ptr<FFmpegFileSource>& source, double targetSec,
                                   SeekMode mode, StreamEpoch newEpoch) noexcept
try
{
    std::lock_guard lock{m_state->m_mutex};
    if (!source || m_state->m_stopping)
        return false;
    const auto existing{m_state->m_scheduled.find(source.get())};
    if (existing != m_state->m_scheduled.end() && existing->second.m_phase == State::Phase::Removing)
        return false;
    if (newEpoch < source->currentEpoch())
        return true;
    const State::WorkItem request{source, newEpoch, true, targetSec, mode};
    if (existing == m_state->m_scheduled.end())
    {
        m_state->m_scheduled.try_emplace(source.get());
        return m_state->schedule(request);
    }
    State::Strand& strand{existing->second};
    if (newEpoch < std::max(strand.m_latestSeekEpoch, strand.m_readdEpoch))
        return true;
    if (!strand.m_queued)
        strand.m_pendingSeek = request;
    else
    {
        const auto queued{*strand.m_queued};
        if (!queued->m_isSeek)
            m_state->m_seekQueue.splice(m_state->m_seekQueue.end(), m_state->m_readQueue, queued);
        *queued = request;
    }
    strand.m_latestSeekEpoch = newEpoch;
    return true;
}
catch (...)
{
    return false;
}

bool DemuxElasticGroup::shutdown(std::chrono::milliseconds timeout) noexcept
{
    {
        std::lock_guard lock{m_state->m_mutex};
        m_state->m_stopping = true;
        m_state->m_seekQueue.clear();
        m_state->m_readQueue.clear();
        m_state->m_scheduled.clear();
    }
    return m_state->m_group.shutdown(timeout);
}
} // namespace mymedia::engine
