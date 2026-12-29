#include "worker_thread.h"
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <vector>
#include "engine_runtime_internal.h"

namespace mymedia::engine
{
namespace
{
thread_local bool t_isDispatcherWorker{false};
}

struct RuntimeDispatcher::State
{
    struct Job
    {
        const void* m_owner{};
        std::function<void()> m_work{};
    };
    void run();
    std::mutex m_mutex{};
    std::condition_variable m_ready{};
    std::deque<Job> m_jobs{};

    bool m_stopping{false};
};

RuntimeDispatcher::RuntimeDispatcher() : m_state{std::make_shared<State>()} {}

bool RuntimeDispatcher::isWorkerThread() noexcept
{
    return t_isDispatcherWorker;
}

RuntimeDispatcher::~RuntimeDispatcher()
{
    shutdown();
}

bool RuntimeDispatcher::enqueue(const void* owner, std::function<void()> work)
{
    {
        std::lock_guard lock{m_state->m_mutex};
        if (m_state->m_stopping)
            return false;
        if (!m_thread.joinable())
            m_thread = std::thread{[state = m_state] { state->run(); }};
        m_state->m_jobs.push_back({owner, std::move(work)});
    }
    m_state->m_ready.notify_one();
    return true;
}

bool RuntimeDispatcher::cancelQueued(const void* owner)
{
    std::lock_guard lock{m_state->m_mutex};
    const std::deque<State::Job>::iterator job{std::find_if(m_state->m_jobs.begin(), m_state->m_jobs.end(), [owner](const State::Job& item) { return item.m_owner == owner; })};
    if (job == m_state->m_jobs.end())
        return false;
    m_state->m_jobs.erase(job);
    return true;
}

void RuntimeDispatcher::State::run()
{
    t_isDispatcherWorker = true;
    for (;;)
    {
        std::function<void()> job{};
        {
            std::unique_lock lock{m_mutex};
            m_ready.wait(lock, [this] { return m_stopping || !m_jobs.empty(); });
            if (m_jobs.empty())
                return;
            job = std::move(m_jobs.front().m_work);
            m_jobs.pop_front();
        }
        job();
    }
}

void RuntimeDispatcher::shutdown() noexcept
{
    {
        std::lock_guard lock{m_state->m_mutex};
        if (m_state->m_stopping)
            return;
        m_state->m_stopping = true;
    }
    m_state->m_ready.notify_all();
    retireWorker(m_thread);
}

ResourceMetrics EngineRuntimeInternal::sampleResources(std::chrono::steady_clock::time_point now)
{
    std::lock_guard lock{m_resourceSampleMutex};
    if (now >= m_nextResourceSample)
    {
        const std::chrono::steady_clock::time_point since{now - kGovernanceInterval};
        const DecodeSchedulerStats queues{m_decodeScheduler.stats(since)};
        m_resourceSample.swQueueWaitP95Ms = queues.swQueueWaitP95Ms;
        m_resourceSample.hwQueueWaitP95Ms = queues.hwQueueWaitP95Ms;
        m_resourceSample.hwLockWaitP95Ms = m_hwDevice->lockWaitP95Ms(since);
        const AudioRouterStats audio{m_audioRouter->stats()};
        const uint64_t callbacks{audio.callbackCount - m_lastCallbacks};
        m_resourceSample.audioUnderrunRate = callbacks
            ? static_cast<double>(audio.underrunCount - m_lastUnderruns) / static_cast<double>(callbacks) : 0.0;
        m_lastCallbacks = audio.callbackCount;
        m_lastUnderruns = audio.underrunCount;
        m_resourceSample.processWorkingSetBytes = ResourceGovernor::processWorkingSetBytes();
        m_nextResourceSample = now + kGovernanceInterval;
    }
    return m_resourceSample;
}

struct EngineRuntime::Impl
{
    explicit Impl(const EngineRuntimeConfig& value) : m_state{std::make_shared<EngineRuntimeInternal>(value)} {}
    std::shared_ptr<EngineRuntimeInternal> m_state{};
};

EngineRuntime::EngineRuntime(const EngineRuntimeConfig& config)
    : m_impl{std::make_shared<Impl>(config)}
{
}

EngineRuntime::~EngineRuntime()
{
    shutdown();
}

std::shared_ptr<PlaybackSession> EngineRuntime::createSession()
{
    std::lock_guard lock{m_impl->m_state->m_mutex};
    if (m_impl->m_state->m_shutdown)
        return {};
    ResourceMetrics metrics{};
    metrics.processWorkingSetBytes = ResourceGovernor::processWorkingSetBytes();
    if (m_impl->m_state->m_resourceGovernor.hardMemoryLimitExceeded(metrics))
        return {};
    std::shared_ptr<PlaybackSession> session{std::make_shared<PlaybackSession>(m_impl->m_state)};
    m_impl->m_state->m_sessions.emplace_back(session);
    m_impl->m_state->m_activeSessions.fetch_add(1U, std::memory_order_relaxed);
    return session;
}

EngineRuntimeStats EngineRuntime::stats() const
{
    EngineRuntimeStats result{};
    std::vector<std::shared_ptr<PlaybackSession>> active{};
    {
        std::lock_guard lock{m_impl->m_state->m_mutex};
        std::vector<std::weak_ptr<PlaybackSession>>& sessions{m_impl->m_state->m_sessions};
        sessions.erase(std::remove_if(sessions.begin(), sessions.end(), [](const std::weak_ptr<PlaybackSession>& item) { return item.expired(); }), sessions.end());
        active.reserve(sessions.size());
        for (const std::weak_ptr<PlaybackSession>& weak : sessions)
        {
            if (std::shared_ptr<PlaybackSession> session{weak.lock()})
                active.push_back(std::move(session));
        }
    }
    for (const std::shared_ptr<PlaybackSession>& session : active)
        session->addRuntimeStats(result);
    result.outstandingLeases = m_impl->m_state->m_hwDevice->outstandingLeases();
    result.activeHwSessions = m_impl->m_state->m_hwDevice->activeHwSessions();
    const DecodeSchedulerStats schedulerStats{m_impl->m_state->m_decodeScheduler.stats()};
    result.swQueueWaitP95Ms = schedulerStats.swQueueWaitP95Ms;
    result.hwQueueWaitP95Ms = schedulerStats.hwQueueWaitP95Ms;
    result.hwLockWaitP95Ms = m_impl->m_state->m_hwDevice->lockWaitP95Ms();
    result.hwLockHoldP95Ms = m_impl->m_state->m_hwDevice->lockHoldP95Ms();
    result.processWorkingSetBytes = ResourceGovernor::processWorkingSetBytes();
    result.degradedSessionCount = m_impl->m_state->m_resourceGovernor.degradedSessionCount();
    return result;
}

void EngineRuntime::shutdown() noexcept
{
    if (!m_impl || !m_impl->m_state)
        return;
    const std::shared_ptr<EngineRuntimeInternal> state{m_impl->m_state};
    std::vector<std::weak_ptr<PlaybackSession>> sessions{};
    {
        std::lock_guard lock{state->m_mutex};
        if (state->m_shutdown)
            return;
        state->m_shutdown = true;
        sessions.swap(state->m_sessions);
    }
    for (const std::weak_ptr<PlaybackSession>& weak : sessions)
    {
        if (std::shared_ptr<PlaybackSession> session{weak.lock()})
            session->close();
    }
    const auto finish{[state] {
        state->m_fileDemuxPool.shutdown();
        state->m_decodeScheduler.shutdown();
        state->m_legacyAudio.shutdown();
        if (state->m_audioRouter)
            state->m_audioRouter->stop();
        state->m_closeDispatcher.shutdown();
    }};
    // A queued close may itself be waiting for this callback to return.
    // Drain it before retiring the workers, keeping the services alive.
    if (EngineRuntimeInternal::inCallback() && state->m_closeDispatcher.post(state.get(), finish))
        return;
    finish();
}

void EngineRuntime::configureDecodeAdapterLuid(uint64_t adapterLuid) noexcept
{
    EngineRuntimeInternal& runtime{*m_impl->m_state};
    std::lock_guard lock{runtime.m_mutex};
    if (runtime.m_shutdown)
        return;
    runtime.m_config.adapterLuid = adapterLuid;
}

AudioRouter* EngineRuntime::audioRouter() noexcept
{
    return m_impl && m_impl->m_state ? m_impl->m_state->m_audioRouter.get() : nullptr;
}

base::Status EngineRuntime::attachAudioDevice(IAudioDevice* device)
{
    if (!m_impl || !m_impl->m_state || !m_impl->m_state->m_audioRouter)
        return base::Status::Error(base::ErrorCode::Aborted, "Engine runtime is unavailable");
    return m_impl->m_state->m_audioRouter->attachDevice(device);
}

void EngineRuntime::detachAudioDevice() noexcept
{
    if (m_impl && m_impl->m_state && m_impl->m_state->m_audioRouter)
        m_impl->m_state->m_audioRouter->detachDevice();
}
} // namespace mymedia::engine
