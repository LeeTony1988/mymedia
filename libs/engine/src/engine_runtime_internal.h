#ifndef MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H
#define MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H

#include <mymedia/engine/engine_runtime.h>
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
#include <vector>
#include "decode_scheduler.h"
#include "file_demux_pool.h"
#include "hw_device_context.h"
#include <mymedia/engine/audio_router.h>
#include "resource_governor.h"

namespace mymedia::engine
{
// Lazy serial executors for calls that cannot run on shared decode workers.
class RuntimeDispatcher
{
public:
    ~RuntimeDispatcher();
    bool post(const void* owner, std::function<void()> work);
    bool cancelQueued(const void* owner);
    static bool isWorkerThread() noexcept;
    void shutdown() noexcept;

private:
    struct Job
    {
        const void* m_owner{};
        std::function<void()> m_work{};
    };
    void run();
    std::mutex m_mutex{};
    std::condition_variable m_ready{};
    std::deque<Job> m_jobs{};
    std::thread m_thread{};
    bool m_stopping{false};
};

struct EngineRuntimeInternal
{
    explicit EngineRuntimeInternal(const EngineRuntimeConfig& config)
        : m_config{config},
          m_fileDemuxPool{std::clamp(config.fileDemuxWorkers, kMinimumFileDemuxWorkers, kMaximumFileDemuxWorkers)},
          m_decodeScheduler{config.hwDecodeWorkers, config.swDecodeWorkers},
          m_resourceGovernor{config.softMemoryBudgetBytes, config.hardMemoryBudgetBytes},
          m_hwDevice{std::make_shared<HwDeviceContext>(config.maxHwDecodeSessions)},
          m_audioRouter{std::make_unique<AudioRouter>()}
    {
    }
    EngineRuntimeConfig m_config{};
    void* m_hostD3D11Context{nullptr};
    mutable std::mutex m_mutex{};
    bool m_shutdown{false};
    std::vector<std::weak_ptr<PlaybackSession>> m_sessions{};
    FileDemuxPool m_fileDemuxPool;
    DecodeScheduler m_decodeScheduler;
    // Never queue teardown behind a potentially blocking legacy audio call.
    RuntimeDispatcher m_legacyAudio{};
    RuntimeDispatcher m_closeDispatcher{};
    ResourceGovernor m_resourceGovernor;
    HwDeviceContextPtr m_hwDevice{};
    std::unique_ptr<AudioRouter> m_audioRouter{};
    std::atomic<std::size_t> m_activeSessions{0};
    std::atomic<uint64_t> m_nextSessionId{1U};
    static constexpr std::chrono::milliseconds kGovernanceInterval{100};
    ResourceMetrics sampleResources(std::chrono::steady_clock::time_point now);
    std::mutex m_resourceSampleMutex{};
    std::chrono::steady_clock::time_point m_nextResourceSample{};
    ResourceMetrics m_resourceSample{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_ENGINE_RUNTIME_INTERNAL_H
