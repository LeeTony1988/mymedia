#ifndef MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H
#define MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H

#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include "decode_scheduler.h"
#include "demux_elastic_group.h"
#include "hw_device_context.h"
#include <mymedia/engine/audio_router.h>
#include "resource_monitor.h"

namespace mymedia::engine
{
// Lazy serial executors for calls that cannot run on shared decode workers.
class RuntimeDispatcher
{
public:
    explicit RuntimeDispatcher(std::shared_ptr<ThreadManager> threads);
    ~RuntimeDispatcher();
    template<class Work>
    bool post(const void* owner, Work&& work) noexcept
    {
        // Include allocating the type-erased callback in the failure boundary.
        try
        {
            return enqueue(owner, std::forward<Work>(work));
        }
        catch (...)
        {
            return false;
        }
    }
    bool cancelQueued(const void* owner);
    bool shutdown(std::chrono::milliseconds timeout = kDefaultShutdownTimeoutMs) noexcept;
    bool drain(std::chrono::milliseconds timeout) noexcept;

private:
    bool enqueue(const void* owner, std::function<void()> work);
    struct State;
    std::shared_ptr<State> m_state;
    std::shared_ptr<ThreadManager> m_threads;
};

struct EngineRuntimeInternal : std::enable_shared_from_this<EngineRuntimeInternal>
{
    explicit EngineRuntimeInternal(const EngineRuntimeConfig& config)
        : m_config{config},
          m_hwDevice{std::make_shared<HwDeviceContext>(config.maxHwDecodeSessions)},
          m_threads{std::make_shared<ThreadManager>(
              ElasticGroupConfig{config.minDemuxWorkers, config.maxStreams + kDemuxReclaimHeadroom},
              std::max(kSingleWorker, config.maxStreams))},
          m_demuxGroup{*m_threads},
          m_decodeScheduler{m_threads, config.hwDecodeWorkers, config.swDecodeWorkers},
          m_legacyAudio{m_threads},
          m_closeDispatcher{m_threads},
          m_resourceMonitor{config.softMemoryBudgetBytes, config.hardMemoryBudgetBytes},
          m_audioRouter{std::make_unique<AudioRouter>()}
    {
        m_threads->configureFixed(ThreadRole::Control, {kControlLanes});
    }
    static constexpr std::size_t kControlLanes{2U};
    static bool inCallback() noexcept;
    EngineRuntimeConfig m_config{};
    // Declared before worker groups so it is destroyed after all groups stop.
    HwDeviceContextPtr m_hwDevice{};
    std::mutex m_admissionMutex{};
    mutable std::mutex m_mutex{};
    std::condition_variable m_shutdownDone{};
    bool m_shuttingDown{false};
    ShutdownState m_shutdownState{ShutdownState::Running};
    std::vector<std::weak_ptr<PlaybackSession>> m_sessions{};
    std::vector<std::weak_ptr<StreamRecorder>> m_recorders{};
    std::shared_ptr<ThreadManager> m_threads;
    DemuxElasticGroup m_demuxGroup;
    DecodeScheduler m_decodeScheduler;
    // Never queue teardown behind a potentially blocking legacy audio call.
    RuntimeDispatcher m_legacyAudio;
    RuntimeDispatcher m_closeDispatcher;
    ResourceMonitor m_resourceMonitor;
    std::unique_ptr<AudioRouter> m_audioRouter{};
    std::atomic<std::size_t> m_activeSessions{};
    std::atomic<std::size_t> m_visiblePlayingSessions{0U};
    std::atomic<std::size_t> m_openingVisibleSessions{0U};
    std::atomic<bool> m_budgetBroadcastPending{};
    struct ProtocolIoStopper
    {
        uint64_t m_token{};
        std::size_t m_workers{};
        std::function<void()> m_stop{};
    };
    static constexpr uint64_t kInitialProtocolIoStopperToken{1U};
    uint64_t m_nextProtocolIoStopper{kInitialProtocolIoStopperToken};
    std::vector<ProtocolIoStopper> m_protocolIoStoppers{};
    std::vector<std::shared_ptr<PlaybackSession>> sessionSnapshot() noexcept;
    void applyMemoryPressure(MemoryPressureLevel pressure);
    void scheduleBudgetUpdate() noexcept;
    void scheduleResourceSample() noexcept;
    std::atomic<int64_t> m_nextResourceSampleMs{};
    void retireVideoBuffer(std::shared_ptr<void> buffer) noexcept;

private:
    void broadcastBudgetUpdate();
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H
