#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <vector>
#include "engine_runtime_internal.h"

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::milliseconds kMinFinalDrainMs{100};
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
    std::condition_variable m_drained{};
    ThreadId m_runner{};
    bool m_scheduled{};
    std::deque<Job> m_jobs{};

    bool m_stopping{false};
};

RuntimeDispatcher::RuntimeDispatcher(std::shared_ptr<ThreadManager> threads)
    : m_state{std::make_shared<State>()}, m_threads{std::move(threads)}
{
}

RuntimeDispatcher::~RuntimeDispatcher()
{
    shutdown();
}

bool RuntimeDispatcher::enqueue(const void* owner, std::function<void()> work)
{
    std::lock_guard lock{m_state->m_mutex};
    if (m_state->m_stopping)
        return false;
    m_state->m_jobs.push_back({owner, std::move(work)});
    if (!m_state->m_scheduled)
    {
        try
        {
            m_state->m_scheduled = m_threads->submit(ThreadRole::Control, [state = m_state] { state->run(); });
        }
        catch (...)
        {
            m_state->m_jobs.pop_back();
            throw;
        }
        if (!m_state->m_scheduled)
            m_state->m_jobs.pop_back();
    }
    return m_state->m_scheduled;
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
    for (;;)
    {
        std::function<void()> job{};
        {
            std::lock_guard lock{m_mutex};
            if (m_jobs.empty())
            {
                m_scheduled = false;
                m_runner = {};
                m_drained.notify_all();
                return;
            }
            m_runner = std::this_thread::get_id();
            job = std::move(m_jobs.front().m_work);
            m_jobs.pop_front();
        }
        try
        {
            job();
        }
        catch (...)
        {
            std::fputs("Runtime dispatcher job failed\n", stderr);
        }
    }
}

bool RuntimeDispatcher::drain(std::chrono::milliseconds timeout) noexcept
{
    struct FenceState
    {
        std::mutex m_mutex{};
        std::condition_variable m_done{};
        bool m_complete{};
    };
    try
    {
        {
            std::lock_guard lock{m_state->m_mutex};
            if (m_state->m_runner == std::this_thread::get_id() || m_state->m_stopping)
                return false;
        }
        const std::shared_ptr<FenceState> fence{std::make_shared<FenceState>()};
        if (!post(this, [fence] {
                {
                    std::lock_guard lock{fence->m_mutex};
                    fence->m_complete = true;
                }
                fence->m_done.notify_all();
            }))
            return false;
        std::unique_lock lock{fence->m_mutex};
        return fence->m_done.wait_for(lock, timeout, [fence] { return fence->m_complete; });
    }
    catch (...)
    {
        return false;
    }
}

bool RuntimeDispatcher::shutdown(std::chrono::milliseconds timeout) noexcept
try
{
    std::unique_lock lock{m_state->m_mutex};
    m_state->m_stopping = true;
    if (m_state->m_runner == std::this_thread::get_id())
        return m_state->m_jobs.empty();
    return m_state->m_drained.wait_for(lock, timeout, [this] { return !m_state->m_scheduled; });
}
catch (...)
{
    return false;
}

std::vector<std::shared_ptr<PlaybackSession>> EngineRuntimeInternal::sessionSnapshot() noexcept
{
    std::vector<std::shared_ptr<PlaybackSession>> active{};
    try
    {
        std::lock_guard lock{m_mutex};
        m_sessions.erase(std::remove_if(m_sessions.begin(), m_sessions.end(),
            [](const std::weak_ptr<PlaybackSession>& item) { return item.expired(); }), m_sessions.end());
        active.reserve(m_sessions.size());
        for (const std::weak_ptr<PlaybackSession>& weak : m_sessions)
            if (std::shared_ptr<PlaybackSession> session{weak.lock()})
                active.push_back(std::move(session));
    }
    catch (...)
    {
        active.clear();
    }
    return active;
}

void EngineRuntimeInternal::applyMemoryPressure(MemoryPressureLevel pressure)
{
    for (const std::shared_ptr<PlaybackSession>& session : sessionSnapshot())
        session->reclaimMemory(pressure);
}

void EngineRuntimeInternal::scheduleBudgetUpdate() noexcept
{
    if (m_budgetBroadcastPending.exchange(true, std::memory_order_acq_rel))
        return;
    const bool queued{m_closeDispatcher.post(this, [weak = weak_from_this()] {
        if (const std::shared_ptr<EngineRuntimeInternal> state{weak.lock()})
        {
            // Claim all pending changes before the scan. A route changing during
            // the scan can then schedule one follow-up for sessions already visited.
            state->m_budgetBroadcastPending.exchange(false, std::memory_order_acq_rel);
            state->broadcastBudgetUpdate();
        }
    })};
    if (!queued)
        m_budgetBroadcastPending.store(false, std::memory_order_release);
}

struct EngineRuntime::Impl
{
    explicit Impl(const EngineRuntimeConfig& value)
        : m_state{std::make_shared<EngineRuntimeInternal>(value)}, m_zeroCopyRequested{value.enableZeroCopy} {}
    std::shared_ptr<EngineRuntimeInternal> m_state{};
    const bool m_zeroCopyRequested;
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
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::shared_ptr<PlaybackSession> session{};
    MemoryPressureLevel pressure{};
    MemoryPressureLevel previous{};
    {
        // Serialize admission, but never hold the session registry across OS
        // calls or callbacks into a session.
        std::lock_guard admission{state.m_admissionMutex};
        std::optional<uint64_t> adapterLuid{};
        {
            std::lock_guard lock{state.m_mutex};
            if (state.m_shuttingDown)
                return {};
            adapterLuid = state.m_config.adapterLuid;
        }
        previous = state.m_resourceMonitor.cachedMemoryPressure();
        pressure = state.m_resourceMonitor.evaluateMemoryPressure(adapterLuid, true);
        if (pressure != MemoryPressureLevel::Critical)
        {
            std::lock_guard lock{state.m_mutex};
            if (state.m_shuttingDown)
                return {};
            session = std::make_shared<PlaybackSession>(m_impl->m_state);
            state.m_sessions.emplace_back(session);
        }
    }
    if (pressure != MemoryPressureLevel::None || previous == MemoryPressureLevel::Critical)
        state.applyMemoryPressure(pressure);
    return session;
}

std::shared_ptr<StreamRecorder> EngineRuntime::createRecorder(StreamRecorderOptions options)
{
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::lock_guard lock{state.m_mutex};
    if (state.m_shuttingDown)
        return {};
    auto recorder{std::make_shared<StreamRecorder>(options)};
    recorder->bindRuntime(state.m_threads);
    auto& recorders{state.m_recorders};
    recorders.erase(std::remove_if(recorders.begin(), recorders.end(),
        [](const std::weak_ptr<StreamRecorder>& entry) { return entry.expired(); }), recorders.end());
    recorders.emplace_back(recorder);
    return recorder;
}

void EngineRuntime::configureMaxStreams(std::size_t maxStreams) noexcept
{
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::lock_guard lock{state.m_mutex};
    if (state.m_shuttingDown || !maxStreams)
        return;
    state.m_config.maxStreams = maxStreams;
    state.m_threads->setDemuxMaxWorkers(maxStreams + kDemuxReclaimHeadroom);
}

bool EngineRuntime::submitAsyncOpen(std::shared_ptr<std::atomic<bool>> cancelFlag, std::function<void()> work)
{
    const std::shared_ptr<EngineRuntimeInternal> state{m_impl->m_state};
    {
        std::lock_guard lock{state->m_mutex};
        if (state->m_shuttingDown)
            return false;
    }
    return state->m_demuxGroup.submitOpen(std::move(cancelFlag), std::move(work));
}

bool EngineRuntime::configureProtocolIoWorkers(std::size_t count) noexcept
try
{
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::lock_guard lock{state.m_mutex};
    if (!count || state.m_shuttingDown)
        return false;
    std::size_t registered{};
    for (const EngineRuntimeInternal::ProtocolIoStopper& entry : state.m_protocolIoStoppers)
    {
        if (entry.m_workers > std::numeric_limits<std::size_t>::max() - registered)
            return false;
        registered += entry.m_workers;
    }
    return state.m_threads->configureFixed(ThreadRole::ProtocolIo, {std::max(count, registered)});
}
catch (...)
{
    return false;
}

bool EngineRuntime::submitProtocolIoTask(std::function<void()> task) noexcept
try
{
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::lock_guard lock{state.m_mutex};
    return !state.m_shuttingDown && state.m_threads->submit(ThreadRole::ProtocolIo, std::move(task));
}
catch (...)
{
    return false;
}

bool EngineRuntime::isProtocolIoWorkerThread() const noexcept
{
    return m_impl && m_impl->m_state && ThreadManager::currentRole() == ThreadRole::ProtocolIo
        && m_impl->m_state->m_threads->ownsCurrentThread();
}

uint64_t EngineRuntime::registerProtocolIoStopper(std::function<void()> stopper, std::size_t workers) noexcept
try
{
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::lock_guard lock{state.m_mutex};
    if (!stopper || state.m_shuttingDown || !state.m_nextProtocolIoStopper)
        return 0U;
    const uint64_t token{state.m_nextProtocolIoStopper++};
    state.m_protocolIoStoppers.push_back({token, workers, std::move(stopper)});
    return token;
}
catch (...)
{
    return 0U;
}

void EngineRuntime::unregisterProtocolIoStopper(uint64_t token) noexcept
{
    if (!token)
        return;
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::function<void()> retired{};
    std::lock_guard lock{state.m_mutex};
    auto& stoppers{state.m_protocolIoStoppers};
    const auto found{std::find_if(stoppers.begin(), stoppers.end(),
        [token](const EngineRuntimeInternal::ProtocolIoStopper& item) { return item.m_token == token; })};
    if (found != stoppers.end())
    {
        retired = std::move(found->m_stop);
        stoppers.erase(found);
    }
}

void EngineRuntime::retireVideoBuffer(std::shared_ptr<void> buffer) noexcept
{
    m_impl->m_state->retireVideoBuffer(std::move(buffer));
}

void EngineRuntimeInternal::retireVideoBuffer(std::shared_ptr<void> buffer) noexcept
{
    if (buffer)
        m_closeDispatcher.post(this, [owner = std::move(buffer)]() mutable { owner.reset(); });
}

bool EngineRuntime::drainRetiredVideoBuffers(std::chrono::milliseconds timeout) noexcept
try
{
    if (!m_impl || !m_impl->m_state || EngineRuntimeInternal::inCallback())
        return false;
    EngineRuntimeInternal& state{*m_impl->m_state};
    {
        std::lock_guard lock{state.m_mutex};
        if (state.m_shuttingDown)
            return false;
    }
    return state.m_closeDispatcher.drain(timeout);
}
catch (...)
{
    return false;
}

int32_t EngineRuntime::decodeDeviceRemovedReason() const noexcept
{
    return m_impl && m_impl->m_state ? m_impl->m_state->m_hwDevice->deviceRemovedReason() : 0;
}

uint64_t EngineRuntime::decodeDeviceGeneration() const noexcept
{
    return m_impl && m_impl->m_state ? m_impl->m_state->m_hwDevice->generation() : 0U;
}

uint32_t EngineRuntime::outstandingLeases() const noexcept
{
    return m_impl->m_state->m_hwDevice->outstandingLeases();
}

std::size_t EngineRuntime::activeSessionCount() const noexcept
{
    return m_impl->m_state->m_activeSessions.load(std::memory_order_relaxed);
}

std::size_t EngineRuntime::visibleSessionCount() const noexcept
{
    return m_impl->m_state->m_visiblePlayingSessions.load(std::memory_order_relaxed);
}

EngineRuntimeStats EngineRuntime::stats() const
{
    EngineRuntimeStats result{};
    EngineRuntimeInternal& state{*m_impl->m_state};
    std::optional<uint64_t> adapterLuid{};
    {
        std::lock_guard lock{state.m_mutex};
        adapterLuid = state.m_config.adapterLuid;
    }
    const MemoryPressureLevel previous{state.m_resourceMonitor.cachedMemoryPressure()};
    const SystemResourceSample sample{state.m_resourceMonitor.sampleSystem(adapterLuid)};
    if (sample.memoryPressure != MemoryPressureLevel::None || previous == MemoryPressureLevel::Critical)
        state.applyMemoryPressure(sample.memoryPressure);
    result.processWorkingSetBytes = sample.processWorkingSetBytes;
    result.processCpuPercent = sample.processCpuPercent;
    result.vramUsageBytes = sample.vramUsageBytes;
    result.vramBudgetBytes = sample.vramBudgetBytes;
    result.memoryPressure = sample.memoryPressure;
    for (const std::shared_ptr<PlaybackSession>& session : state.sessionSnapshot())
        session->addRuntimeStats(result);
    const ThreadManagerStats threads{state.m_threads->stats()};
    result.activeThreads = threads.activeThreads;
    result.idleThreads = threads.idleThreads;
    result.reclaimingThreads = threads.reclaimingThreads;
    result.peakThreads = threads.peakThreads;
    result.outstandingLeases = state.m_hwDevice->outstandingLeases();
    const DecodeSchedulerStats schedulerStats{state.m_decodeScheduler.stats()};
    result.swQueueWaitP95Ms = schedulerStats.swQueueWaitP95Ms;
    result.hwQueueWaitP95Ms = schedulerStats.hwQueueWaitP95Ms;
    result.hwLockWaitP95Ms = state.m_hwDevice->lockWaitP95Ms();
    result.hwLockHoldP95Ms = state.m_hwDevice->lockHoldP95Ms();
    return result;
}

void EngineRuntime::shutdown() noexcept
{
    try
    {
        if (!m_impl || !m_impl->m_state)
            return;
        const std::shared_ptr<EngineRuntimeInternal> state{m_impl->m_state};
        std::vector<std::weak_ptr<PlaybackSession>> sessions{};
        std::vector<std::weak_ptr<StreamRecorder>> recorders{};
        {
            std::unique_lock lock{state->m_mutex};
            if (state->m_shutdownComplete)
                return;
            if (state->m_shuttingDown)
            {
                if (state->m_shutdownThread == std::this_thread::get_id() || EngineRuntimeInternal::inCallback())
                    return;
                if (!state->m_shutdownDone.wait_for(lock, kDefaultShutdownTimeoutMs + kMinFinalDrainMs,
                        [state] { return state->m_shutdownComplete; }))
                {
                    lock.unlock();
                    state->m_audioRouter->detachDevice();
                }
                return;
            }
            state->m_shuttingDown = true;
            state->m_shutdownThread = std::this_thread::get_id();
            sessions.swap(state->m_sessions);
            recorders.swap(state->m_recorders);
        }
        const std::chrono::steady_clock::time_point shutdownDeadline{
            std::chrono::steady_clock::now() + kDefaultShutdownTimeoutMs};
        for (const std::weak_ptr<PlaybackSession>& weak : sessions)
            if (std::shared_ptr<PlaybackSession> session{weak.lock()})
                session->close();
        for (const std::weak_ptr<StreamRecorder>& weak : recorders)
            if (const std::shared_ptr<StreamRecorder> recorder{weak.lock()})
                recorder->retireRuntime();
        const auto finish{[state, shutdownDeadline] {
        try
        {
            {
                std::lock_guard lock{state->m_mutex};
                state->m_shutdownThread = std::this_thread::get_id();
            }
        bool allStopped{true};
        try
        {
            auto deadline{shutdownDeadline};
            const auto remaining{[&deadline] {
                return std::max(std::chrono::milliseconds::zero(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
            }};
            allStopped = state->m_demuxGroup.shutdown(remaining());
            std::vector<EngineRuntimeInternal::ProtocolIoStopper> stoppers{};
            {
                std::lock_guard lock{state->m_mutex};
                stoppers.swap(state->m_protocolIoStoppers);
            }
            for (const EngineRuntimeInternal::ProtocolIoStopper& entry : stoppers)
            {
                try
                {
                    entry.m_stop();
                }
                catch (...)
                {
                    allStopped = false;
                    std::fputs("Protocol I/O stop callback failed\n", stderr);
                }
            }
            // Share a single grace period across all remaining phases.
            deadline = std::max(deadline, std::chrono::steady_clock::now() + kMinFinalDrainMs);
            allStopped = state->m_threads->shutdownGroup(ThreadRole::ProtocolIo, remaining()) && allStopped;
            allStopped = state->m_decodeScheduler.shutdown(remaining()) && allStopped;
            allStopped = state->m_legacyAudio.shutdown(remaining()) && allStopped;
            allStopped = state->m_closeDispatcher.shutdown(remaining()) && allStopped;
            allStopped = state->m_threads->shutdownGroup(ThreadRole::Control, remaining()) && allStopped;
            allStopped = state->m_threads->shutdownAll(remaining()) && allStopped;
        }
        catch (...)
        {
            allStopped = false;
        }
        state->m_audioRouter->stop();
        if (allStopped)
            state->m_hwDevice->releaseDevice();
        else
            std::fputs("Incomplete engine shutdown, deferring D3D11 device release\n", stderr);
        {
            std::lock_guard lock{state->m_mutex};
            state->m_shutdownComplete = true;
            state->m_shutdownThread = {};
        }
        state->m_shutdownDone.notify_all();
        }
        catch (...)
        {
            std::lock_guard lock{state->m_mutex};
            state->m_shutdownComplete = true;
            state->m_shutdownThread = {};
            state->m_shutdownDone.notify_all();
        }
    }};
    // A queued close may itself be waiting for this callback to return.
    // Drain it before retiring the workers, keeping the services alive.
    if (EngineRuntimeInternal::inCallback() && state->m_closeDispatcher.post(state.get(), finish))
        return;
        finish();
    }
    catch (...)
    {
    }
}

void EngineRuntime::configureHostD3D11Device(void* device, void* context, uint64_t adapterLuid) noexcept
{
    EngineRuntimeInternal& runtime{*m_impl->m_state};
    std::lock_guard lock{runtime.m_mutex};
    if (runtime.m_shuttingDown || !device || !context)
        return;
    runtime.m_hwDevice->configureHostDevice(device, context, adapterLuid);
    if (runtime.m_hwDevice->hasHostDevice())
    {
        runtime.m_config.adapterLuid = runtime.m_hwDevice->deviceLuid();
        runtime.m_config.enableZeroCopy = m_impl->m_zeroCopyRequested;
    }
}

void EngineRuntime::invalidateHostD3D11Device() noexcept
try
{
    EngineRuntimeInternal& runtime{*m_impl->m_state};
    {
        std::lock_guard lock{runtime.m_mutex};
        if (runtime.m_shuttingDown)
            return;
        runtime.m_hwDevice->invalidateHostDevice();
        runtime.m_config.adapterLuid.reset();
        runtime.m_config.enableZeroCopy = false;
    }
    for (const std::shared_ptr<PlaybackSession>& session : runtime.sessionSnapshot())
        session->notifyDeviceLost();
}
catch (...)
{
    std::fputs("Unable to wake sessions after device loss\n", stderr);
}

bool EngineRuntime::hostD3D11DeviceDrained() const noexcept
{
    const HwDeviceContext& device{*m_impl->m_state->m_hwDevice};
    return !device.activeHwSessions() && !device.outstandingLeases();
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

bool EngineRuntime::isShutdownComplete() const noexcept
{
    try
    {
        if (!m_impl || !m_impl->m_state)
            return true;
        std::lock_guard lock{m_impl->m_state->m_mutex};
        return m_impl->m_state->m_shutdownComplete;
    }
    catch (...)
    {
        return false;
    }
}
} // namespace mymedia::engine
