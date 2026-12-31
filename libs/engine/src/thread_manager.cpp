#include "thread_manager.h"
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mymedia::engine
{
namespace
{
using Clock = std::chrono::steady_clock;
constexpr std::chrono::milliseconds kCancelPollInterval{10};
thread_local ThreadRole t_currentRole{ThreadRole::None};

constexpr std::size_t indexOf(ThreadRole role)
{
    return static_cast<std::size_t>(role);
}

void configureThread(ThreadRole role, std::size_t index, ThreadPriority priority)
{
#ifdef _WIN32
    constexpr std::array<const wchar_t*, kThreadRoleCount> kNames{
        L"reaper", L"demux", L"io", L"dec.hw", L"dec.sw", L"dec.aud", L"ctrl", L"shutdown", L"rec"};
    const std::wstring name{std::wstring{L"mm."} + kNames[indexOf(role)] + L"." + std::to_wstring(index)};
    // Older Windows SDKs and Windows releases may not export this API.
    using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const SetDescription setDescription{reinterpret_cast<SetDescription>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))};
    if (setDescription)
        setDescription(GetCurrentThread(), name.c_str());
    SetThreadPriority(GetCurrentThread(), priority == ThreadPriority::AboveNormal
        ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
#else
    (void)role;
    (void)index;
    (void)priority;
#endif
}
} // namespace

struct ThreadManager::State
{
    struct Job
    {
        std::function<void()> m_work{};
        CancelFlag m_cancel{};
        std::shared_ptr<std::promise<void>> m_returned{};
        std::shared_ptr<GroupHandle::Ticket> m_ticket{};
        Clock::time_point m_deadline{Clock::time_point::max()};
        std::function<void()> m_onTimeout{};

        bool cancelled() const noexcept { return m_cancel && m_cancel->load(std::memory_order_acquire); }
        void expire() noexcept
        {
            if (!cancelled() && m_onTimeout)
            {
                try { m_onTimeout(); }
                catch (...) { std::fputs("Open timeout callback failed\n", stderr); }
            }
        }
    };

    struct Group
    {
        std::condition_variable m_ready{};
        std::deque<Job> m_jobs{};
        std::size_t m_min{};
        std::size_t m_max{};
        std::size_t m_live{};
        std::size_t m_running{};
        std::size_t m_peak{};
        std::size_t m_nextIndex{};
        ThreadPriority m_priority{ThreadPriority::Normal};
        std::atomic<bool> m_stopping{};
        std::atomic<std::size_t> m_pendingCalls{};
    };

    struct Worker
    {
        State* m_owner{};
        ThreadRole m_role{};
        std::size_t m_index{};
        std::thread m_thread{};
        std::atomic<Clock::time_point> m_blockDeadline{Clock::time_point::max()};
        std::atomic<const ScopedBlockingCall*> m_scope{};
        std::atomic<bool> m_inspecting{};
        CancelFlag m_cancel{};
        bool m_active{};
        std::atomic<bool> m_reclaiming{};
        bool m_finished{};
    };

    static inline thread_local Worker* t_worker{};
    explicit State(ElasticGroupConfig config, std::size_t recorderSlots) : m_config{config}
    {
        Group& demux{m_groups[indexOf(ThreadRole::Demux)]};
        demux.m_min = std::min(config.minWorkers, config.maxWorkers);
        demux.m_max = config.maxWorkers;
        demux.m_priority = config.priority;
        m_groups[indexOf(ThreadRole::Recorder)].m_max = recorderSlots;
        m_groups[indexOf(ThreadRole::Shutdown)].m_max = kSingleWorker;
        m_groups[indexOf(ThreadRole::Control)].m_max = FixedGroupConfig{}.workers;
    }

    // All bookkeeping, including the final finished transition, uses m_mutex.
    bool start(ThreadRole role)
    {
        Group& group{m_groups[indexOf(role)]};
        try
        {
            m_workers.emplace_back();
        }
        catch (...)
        {
            return false;
        }
        Worker& worker{m_workers.back()};
        worker.m_owner = this;
        worker.m_role = role;
        worker.m_index = group.m_nextIndex++;
        try
        {
            worker.m_thread = std::thread{[this, &worker] { run(worker); }};
        }
        catch (...)
        {
            m_workers.pop_back();
            return false;
        }
        group.m_peak = std::max(group.m_peak, ++group.m_live);
        m_peak = std::max(m_peak, ++m_live);
        return true;
    }

    void grow(ThreadRole role, std::size_t target)
    {
        Group& group{m_groups[indexOf(role)]};
        while (group.m_live < target)
            if (!start(role))
                break;
    }

    // Hot workers are already waiting on m_ready. Grow only for the part of
    // the backlog they cannot cover, keeping stalled workers in m_live.
    void compensate(Clock::time_point now)
    {
        Group& group{m_groups[indexOf(ThreadRole::Demux)]};
        if (group.m_stopping || group.m_jobs.empty() || group.m_live >= group.m_max)
            return;
        std::size_t target{std::max(group.m_min, kSingleWorker)};
        for (const Worker& worker : m_workers)
            if (worker.m_role == ThreadRole::Demux && !worker.m_finished
                && (worker.m_reclaiming || worker.m_blockDeadline.load() <= now))
                ++target;
        target = std::min({target, group.m_max, group.m_running + group.m_jobs.size()});
        grow(ThreadRole::Demux, target);
    }

    bool enqueue(ThreadRole role, Job job)
    {
        std::unique_lock lock{m_mutex};
        Group& group{m_groups[indexOf(role)]};
        if (m_stopping || group.m_stopping || !group.m_max)
            return false;
        if (job.m_deadline != Clock::time_point::max())
        {
            if (group.m_pendingCalls.load() >= m_config.maxQueuedOpens || job.cancelled())
                return false;
            armReaper(std::min(job.m_deadline, Clock::now() + kCancelPollInterval));
        }
        const std::size_t demand{group.m_running + group.m_jobs.size() + 1U};
        if (role == ThreadRole::Recorder && demand > group.m_max)
            return false;
        if (role != ThreadRole::Demux && demand > group.m_live && group.m_live < group.m_max
            && !start(role))
            return false;
        group.m_jobs.push_back(std::move(job));
        if (role == ThreadRole::Demux)
        {
            compensate(Clock::now());
            if (!group.m_live)
            {
                job = std::move(group.m_jobs.back());
                group.m_jobs.pop_back();
                return false;
            }
        }
        if (role == ThreadRole::Demux && !group.m_jobs.back().m_ticket)
            ++group.m_pendingCalls;
        group.m_ready.notify_one();
        return true;
    }

    void run(Worker& worker)
    {
        const ThreadRole role{worker.m_role};
        Group& group{m_groups[indexOf(role)]};
        t_worker = &worker;
        t_currentRole = role;
        configureThread(role, worker.m_index, group.m_priority);
        std::unique_lock lock{m_mutex};
        for (;;)
        {
            const auto ready{[&group] { return group.m_stopping || !group.m_jobs.empty(); }};
            if ((role == ThreadRole::Demux || role == ThreadRole::Recorder) && group.m_live > group.m_min)
            {
                if (!group.m_ready.wait_for(lock, m_config.idleKeepAlive, ready) && group.m_live > group.m_min)
                    break;
            }
            else
                group.m_ready.wait(lock, ready);
            if (role == ThreadRole::Demux && (m_stopping || group.m_stopping))
                break;
            if (group.m_jobs.empty())
            {
                if (group.m_stopping)
                    break;
                continue;
            }

            Job job{std::move(group.m_jobs.front())};
            group.m_jobs.pop_front();
            if (role == ThreadRole::Demux && !job.m_ticket)
                --group.m_pendingCalls;
            ++group.m_running;
            worker.m_active = true;
            worker.m_cancel = job.m_cancel;
            if (worker.m_cancel)
                armReaper(Clock::now() + kCancelPollInterval);
            lock.unlock();
            try
            {
                if (job.m_ticket)
                    job.m_ticket->dispatch();
                else if (Clock::now() >= job.m_deadline)
                    job.expire();
                else if (!job.cancelled())
                    job.m_work();
            }
            catch (...)
            {
                std::fputs("Engine worker callback failed\n", stderr);
            }
            // Captures may own the last runtime reference. Release them outside the lock.
            job.m_onTimeout = {};
            job.m_work = {};
            job.m_ticket.reset();
            lock.lock();
            --group.m_running;
            worker.m_active = false;
            worker.m_cancel.reset();
            if (job.m_returned)
                job.m_returned->set_value();
            if (worker.m_reclaiming)
                break;
        }
        --group.m_live;
        --m_live;
        t_worker = nullptr;
        t_currentRole = ThreadRole::None;
        worker.m_finished = true;
        m_changed.notify_one();
    }

    // Only the reaper and shutdown inspect scopes, serialized by m_mutex.
    // Publish the read-side guard before loading the stack head. The worker
    // unlinks a scope before checking the guard, so its flags remain alive.
    static bool inspect(Worker& worker, bool cancel)
    {
        worker.m_inspecting.store(true);
        bool cancelled{};
        for (const ScopedBlockingCall* scope{worker.m_scope.load()}; scope; scope = scope->m_previous)
        {
            for (const CancelFlag* flag : {&scope->m_cancel, &scope->m_sourceCancel})
            {
                if (!*flag)
                    continue;
                if (cancel)
                    (*flag)->store(true, std::memory_order_release);
                cancelled |= (*flag)->load(std::memory_order_acquire);
            }
        }
        // Make retirement visible before the ticket may advance to a different source.
        if (cancelled)
            worker.m_reclaiming = true;
        worker.m_inspecting.store(false);
        return cancelled;
    }

    void armReaper(Clock::time_point when)
    {
        if (when < m_reaperWakeAt.load())
        {
            m_reaperWakeAt.store(when);
            m_changed.notify_one();
        }
    }

    // Request cancellation separately from waiting: shutdownAll signals every
    // role before waiting so a dependent worker can still finish in time.
    void requestStop(ThreadRole role) noexcept
    {
        {
            std::lock_guard lock{m_mutex};
            Group& group{m_groups[indexOf(role)]};
            group.m_stopping = true;
            if (role == ThreadRole::Demux)
            {
                for (Worker& worker : m_workers)
                {
                    if (worker.m_role != role || !worker.m_active)
                        continue;
                    if (worker.m_cancel)
                        worker.m_cancel->store(true, std::memory_order_release);
                    worker.m_reclaiming = true;
                    inspect(worker, true);
                }
                for (const Job& job : group.m_jobs)
                    if (job.m_cancel)
                        job.m_cancel->store(true, std::memory_order_release);
            }
            group.m_ready.notify_all();
            m_changed.notify_one();
        }
        if (role == ThreadRole::Demux)
        {
            for (;;)
            {
                Job job{};
                {
                    std::unique_lock lock{m_mutex};
                    Group& group{m_groups[indexOf(role)]};
                    if (group.m_jobs.empty())
                        break;
                    job = std::move(group.m_jobs.front());
                    group.m_jobs.pop_front();
                    if (!job.m_ticket)
                        group.m_pendingCalls.fetch_sub(1U, std::memory_order_relaxed);
                }
                // Destroy user closures after releasing m_mutex. A closure may
                // synchronously query the runtime and acquire this mutex.
            }
        }
    }

    bool waitForExit(ThreadRole role, Clock::time_point deadline) noexcept
    {
        std::unique_lock lock{m_mutex};
        const Worker* self{t_worker && t_worker->m_owner == this ? t_worker : nullptr};
        const auto exited{[this, role, self] {
            if (role == ThreadRole::None && !self)
                return m_reaped;
            return std::none_of(m_workers.begin(), m_workers.end(), [role, self](const Worker& worker) {
                return &worker != self && (role == ThreadRole::None || worker.m_role == role);
            });
        }};
        if (m_done.wait_until(lock, deadline, exited))
            return true;
        std::fprintf(stderr, "ThreadManager shutdown timed out (role=%zu, live=%zu)\n", indexOf(role), m_live);
        return false;
    }

    void reap()
    {
        configureThread(ThreadRole::None, 0U, ThreadPriority::Normal);
        std::unique_lock lock{m_mutex};
        for (;;)
        {
            const auto finished{std::find_if(m_workers.begin(), m_workers.end(),
                [](const Worker& worker) { return worker.m_finished; })};
            if (finished != m_workers.end())
            {
                // The list keeps each worker address stable until its own exit.
                lock.unlock();
                finished->m_thread.join();
                lock.lock();
                m_workers.erase(finished);
                m_done.notify_all();
                continue;
            }
            if (m_stopping && m_workers.empty())
                break;

            Group& demux{m_groups[indexOf(ThreadRole::Demux)]};
            // Invalidate the old window before scanning. A concurrent publisher
            // either appears in this scan or takes m_mutex to arm a new window.
            m_reaperWakeAt.store(Clock::time_point::max());
            Clock::time_point wake{Clock::time_point::max()};
            const Clock::time_point now{Clock::now()};
            // A saturated group cannot run its own timeout or dispose cancelled opens.
            const auto retired{std::find_if(demux.m_jobs.begin(), demux.m_jobs.end(), [now](const Job& job) {
                return job.m_deadline != Clock::time_point::max() && (job.cancelled() || job.m_deadline <= now);
            })};
            if (retired != demux.m_jobs.end())
            {
                Job job{std::move(*retired)};
                demux.m_jobs.erase(retired);
                --demux.m_pendingCalls;
                lock.unlock();
                job.expire();
                job = {};
                lock.lock();
                continue;
            }
            if (demux.m_pendingCalls.load())
                wake = now + kCancelPollInterval;
            for (Worker& worker : m_workers)
            {
                if (worker.m_role != ThreadRole::Demux || !worker.m_active || worker.m_reclaiming)
                    continue;
                const Clock::time_point deadline{worker.m_blockDeadline.load()};
                if (deadline > now)
                    wake = std::min(wake, deadline);
                if (worker.m_cancel || deadline != Clock::time_point::max())
                {
                    if (worker.m_cancel && worker.m_cancel->load(std::memory_order_acquire))
                        worker.m_reclaiming = true;
                    else if (!inspect(worker, false))
                        wake = std::min(wake, now + kCancelPollInterval);
                }
            }
            if (!demux.m_stopping)
            {
                grow(ThreadRole::Demux, demux.m_min);
                compensate(now);
            }
            m_reaperWakeAt.store(wake);
            if (wake == Clock::time_point::max())
                m_changed.wait(lock);
            else
                m_changed.wait_until(lock, wake);
        }
        m_reaped = true;
        std::function<void()> complete{std::move(m_onReaped)};
        m_done.notify_all();
        lock.unlock();
        if (complete)
            complete();
    }

    const ElasticGroupConfig m_config;
    std::array<Group, kThreadRoleCount> m_groups{};
    std::list<Worker> m_workers{};
    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::atomic<Clock::time_point> m_reaperWakeAt{Clock::time_point::max()};
    std::condition_variable m_done{};
    std::size_t m_live{};
    std::size_t m_peak{};
    bool m_stopping{};
    bool m_reaped{};
    std::function<void()> m_onReaped{};
};

ThreadManager::ThreadManager(ElasticGroupConfig demux, std::size_t recorderSlots)
    : m_state{std::make_shared<State>(demux, recorderSlots)}
{
    // The reaper retains the bookkeeping even if a kernel call outlives shutdown.
    std::lock_guard lock{m_state->m_mutex};
    std::thread{[state = m_state] { state->reap(); }}.detach();
    m_state->grow(ThreadRole::Demux, m_state->m_groups[indexOf(ThreadRole::Demux)].m_min);
}

ThreadManager::~ThreadManager()
{
    {
        std::lock_guard lock{m_state->m_mutex};
        if (m_state->m_stopping)
            return;
    }
    shutdownAll();
}

std::size_t ThreadManager::hardwareConcurrency() noexcept
{
    return std::thread::hardware_concurrency();
}

ThreadRole ThreadManager::currentRole() noexcept
{
    return t_currentRole;
}

bool ThreadManager::ownsCurrentThread() const noexcept
{
    return State::t_worker && State::t_worker->m_owner == m_state.get();
}

bool ThreadManager::isEngineWorkerThread() noexcept
{
    return currentRole() != ThreadRole::None;
}

ThreadManager::ScopedBlockingCall::ScopedBlockingCall(BlockingType type, CancelFlag cancel,
                                                        CancelFlag sourceCancel) noexcept
{
    if (currentRole() != ThreadRole::Demux)
        return;
    State::Worker& worker{*State::t_worker};
    State& state{*worker.m_owner};
    m_cancel = std::move(cancel);
    m_sourceCancel = std::move(sourceCancel);
    m_previous = worker.m_scope.load();
    m_previousDeadline = worker.m_blockDeadline.load();
    const Clock::time_point now{Clock::now()};
    const Clock::time_point deadline{std::min(m_previousDeadline,
        type == BlockingType::WillBlock ? now : now + state.m_config.blockingCompensateThreshold)};
    worker.m_scope.store(this);
    worker.m_blockDeadline.store(deadline);
    if (worker.m_reclaiming)
    {
        if (m_cancel)
            m_cancel->store(true, std::memory_order_release);
        if (m_sourceCancel)
            m_sourceCancel->store(true, std::memory_order_release);
    }
    const Clock::time_point wake{std::min(deadline, now + kCancelPollInterval)};
    if (deadline <= now || wake < state.m_reaperWakeAt.load())
    {
        std::lock_guard lock{state.m_mutex};
        if (deadline <= now)
            state.compensate(now);
        state.armReaper(wake);
    }
}

ThreadManager::ScopedBlockingCall::~ScopedBlockingCall()
{
    if (currentRole() != ThreadRole::Demux)
        return;
    State::Worker& worker{*State::t_worker};
    worker.m_scope.store(m_previous);
    worker.m_blockDeadline.store(m_previousDeadline);
    while (worker.m_inspecting.load())
        std::this_thread::yield();
}

void ThreadManager::setDemuxMaxWorkers(std::size_t workers) noexcept
{
    std::lock_guard lock{m_state->m_mutex};
    State::Group& group{m_state->m_groups[indexOf(ThreadRole::Demux)]};
    if (!group.m_stopping && !m_state->m_stopping)
    {
        group.m_max = std::max(group.m_min, workers);
        m_state->m_changed.notify_one();
    }
}

bool ThreadManager::configureFixed(ThreadRole role, FixedGroupConfig config)
{
    if (role == ThreadRole::None || role == ThreadRole::Demux || role == ThreadRole::Recorder || !config.workers)
        return false;
    std::lock_guard lock{m_state->m_mutex};
    State::Group& group{m_state->m_groups[indexOf(role)]};
    if (group.m_stopping || m_state->m_stopping || (group.m_live && role != ThreadRole::ProtocolIo))
        return false;
    // A stopped reactor leaves idle fixed workers available for the next run.
    group.m_max = role == ThreadRole::ProtocolIo ? std::max(group.m_max, config.workers) : config.workers;
    if (!group.m_live)
        group.m_priority = config.priority;
    if (!config.lazy)
        m_state->grow(role, group.m_max);
    return config.lazy || group.m_live == group.m_max;
}

bool ThreadManager::submit(ThreadRole role, std::function<void()> work, CancelFlag cancel)
{
    return group(role).submit(std::move(work), std::move(cancel));
}

bool ThreadManager::GroupHandle::ownsCurrentThread() const noexcept
{
    return State::t_worker && State::t_worker->m_owner == m_state.get() && currentRole() == m_role;
}

bool ThreadManager::GroupHandle::canContinue() const noexcept
{
    const State::Group& group{m_state->m_groups[indexOf(m_role)]};
    return ownsCurrentThread() && !State::t_worker->m_reclaiming && !group.m_stopping
        && !group.m_pendingCalls.load(std::memory_order_relaxed);
}

bool ThreadManager::GroupHandle::submitOpen(std::function<void()> work, CancelFlag cancel,
                                             std::function<void()> onTimeout) const
{
    if (!work || m_role != ThreadRole::Demux)
        return false;
    return m_state->enqueue(m_role, {std::move(work), std::move(cancel), {}, {},
        Clock::now() + m_state->m_config.openQueueTimeout, std::move(onTimeout)});
}

bool ThreadManager::GroupHandle::submitTicket(std::shared_ptr<Ticket> ticket) const noexcept
try
{
    const bool supported{m_role == ThreadRole::Demux || m_role == ThreadRole::DecodeHw
        || m_role == ThreadRole::DecodeSw || m_role == ThreadRole::DecodeAudio};
    return supported && ticket && m_state->enqueue(m_role, {{}, {}, {}, std::move(ticket)});
}
catch (...)
{
    return false;
}

bool ThreadManager::GroupHandle::submit(std::function<void()> work, CancelFlag cancel) const
{
    if (!work || m_role == ThreadRole::None || m_role == ThreadRole::Recorder)
        return false;
    return m_state->enqueue(m_role, {std::move(work), std::move(cancel)});
}

ThreadManager::DedicatedLease ThreadManager::acquireLease(std::packaged_task<void()> work)
{
    DedicatedLease lease{};
    if (!work.valid())
        return lease;
    auto task{std::make_shared<std::packaged_task<void()>>(std::move(work))};
    auto returned{std::make_shared<std::promise<void>>()};
    if (m_state->enqueue(ThreadRole::Recorder, {[task] { (*task)(); }, {}, returned}))
        lease.m_done = returned->get_future();
    return lease;
}

void ThreadManager::DedicatedLease::wait() noexcept
{
    if (valid())
    {
        m_done.wait();
        m_done = {};
    }
}

ThreadManagerStats ThreadManager::stats() const noexcept
{
    std::lock_guard lock{m_state->m_mutex};
    ThreadManagerStats stats{};
    stats.peakThreads = m_state->m_peak;
    for (std::size_t index{}; index < kThreadRoleCount; ++index)
        stats.roles[index].peak = m_state->m_groups[index].m_peak;
    for (const State::Worker& worker : m_state->m_workers)
    {
        if (worker.m_finished)
            continue;
        ThreadRoleStats& role{stats.roles[indexOf(worker.m_role)]};
        if (worker.m_reclaiming)
        {
            ++role.reclaiming;
            ++stats.reclaimingThreads;
        }
        else if (worker.m_active)
        {
            ++role.active;
            ++stats.activeThreads;
        }
        else
        {
            ++role.idle;
            ++stats.idleThreads;
        }
    }
    return stats;
}

std::size_t ThreadManager::reclaimingCount() const noexcept
{
    return stats().reclaimingThreads;
}

bool ThreadManager::GroupHandle::shutdown(std::chrono::milliseconds timeout) const noexcept
{
    if (m_role == ThreadRole::None)
        return false;
    const Clock::time_point deadline{Clock::now() + timeout};
    m_state->requestStop(m_role);
    return m_state->waitForExit(m_role, deadline);
}

bool ThreadManager::shutdownGroup(ThreadRole role, std::chrono::milliseconds timeout) noexcept
{
    return group(role).shutdown(timeout);
}

void ThreadManager::onReaped(std::function<void()> completion)
{
    std::lock_guard lock{m_state->m_mutex};
    m_state->m_onReaped = std::move(completion);
}

bool ThreadManager::shutdownAll(std::chrono::milliseconds timeout) noexcept
{
    const Clock::time_point deadline{Clock::now() + timeout};
    {
        std::lock_guard lock{m_state->m_mutex};
        m_state->m_stopping = true;
    }
    for (std::size_t index{indexOf(ThreadRole::Demux)}; index < kThreadRoleCount; ++index)
        m_state->requestStop(static_cast<ThreadRole>(index));
    return m_state->waitForExit(ThreadRole::None, deadline);
}
} // namespace mymedia::engine
