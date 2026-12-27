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

bool RuntimeDispatcher::isWorkerThread() noexcept
{
    return t_isDispatcherWorker;
}

RuntimeDispatcher::~RuntimeDispatcher()
{
    shutdown();
}

bool RuntimeDispatcher::post(const void* owner, std::function<void()> work)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping)
            return false;
        if (!m_thread.joinable())
            m_thread = std::thread{&RuntimeDispatcher::run, this};
        m_jobs.push_back({owner, std::move(work)});
    }
    m_ready.notify_one();
    return true;
}

bool RuntimeDispatcher::cancelQueued(const void* owner)
{
    std::lock_guard lock{m_mutex};
    const std::deque<Job>::iterator job{std::find_if(m_jobs.begin(), m_jobs.end(), [owner](const Job& item) { return item.m_owner == owner; })};
    if (job == m_jobs.end())
        return false;
    m_jobs.erase(job);
    return true;
}

void RuntimeDispatcher::run()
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
        std::lock_guard lock{m_mutex};
        m_stopping = true;
    }
    m_ready.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

ResourceMetrics EngineRuntimeInternal::sampleResources(std::chrono::steady_clock::time_point now)
{
    std::lock_guard lock{m_resourceSampleMutex};
    if (now >= m_nextResourceSample)
    {
        m_resourceSample.swQueueWaitP95Ms = m_decodeScheduler.stats().swQueueWaitP95Ms;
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
    result.activeHwSessions = m_impl->m_state->m_hwDevice->activeHwSessions();
    const DecodeSchedulerStats schedulerStats{m_impl->m_state->m_decodeScheduler.stats()};
    result.swQueueWaitP95Ms = schedulerStats.swQueueWaitP95Ms;
    result.processWorkingSetBytes = ResourceGovernor::processWorkingSetBytes();
    result.degradedSessionCount = m_impl->m_state->m_resourceGovernor.degradedSessionCount();
    return result;
}

void EngineRuntime::shutdown() noexcept
{
    if (!m_impl || !m_impl->m_state)
        return;
    std::vector<std::shared_ptr<PlaybackSession>> sessions{};
    {
        std::lock_guard lock{m_impl->m_state->m_mutex};
        if (m_impl->m_state->m_shutdown)
            return;
        m_impl->m_state->m_shutdown = true;
        for (const std::weak_ptr<PlaybackSession>& weak : m_impl->m_state->m_sessions)
        {
            if (std::shared_ptr<PlaybackSession> session{weak.lock()})
                sessions.push_back(std::move(session));
        }
        m_impl->m_state->m_sessions.clear();
    }
    for (const std::shared_ptr<PlaybackSession>& session : sessions)
        session->close();
    m_impl->m_state->m_fileDemuxPool.shutdown();
    m_impl->m_state->m_decodeScheduler.shutdown();
    m_impl->m_state->m_closeDispatcher.shutdown();
    m_impl->m_state->m_legacyAudio.shutdown();
    if (m_impl->m_state->m_audioRouter)
        m_impl->m_state->m_audioRouter->stop();
}

void EngineRuntime::configureHostD3D11Device(void* d3d11Device, void* d3d11Context) noexcept
{
    if (!m_impl || !m_impl->m_state)
        return;
    std::lock_guard lock{m_impl->m_state->m_mutex};
    if (m_impl->m_state->m_shutdown)
        return;
    m_impl->m_state->m_config.hostD3D11Device = d3d11Device;
    m_impl->m_state->m_hostD3D11Context = d3d11Context;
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
