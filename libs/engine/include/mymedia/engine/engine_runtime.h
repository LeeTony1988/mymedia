#ifndef MYMEDIA_ENGINE_ENGINE_RUNTIME_H
#define MYMEDIA_ENGINE_ENGINE_RUNTIME_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/audio_router.h>
#include <mymedia/engine/stream_recorder.h>
#include <atomic>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <chrono>

namespace mymedia::engine
{
inline constexpr std::size_t kMinDemuxWorkers{2U};
inline constexpr std::size_t kDefaultStreamCount{8U};
inline constexpr std::chrono::milliseconds kDefaultRetirementDrainTimeoutMs{1000};

struct EngineRuntimeConfig
{
    std::size_t maxStreams{kDefaultStreamCount};
    std::size_t minDemuxWorkers{kMinDemuxWorkers};
    std::size_t hwDecodeWorkers{2};
    std::size_t swDecodeWorkers{0};
    uint32_t maxHwDecodeSessions{8};
    HwDecodePreference hwDecodePreference{HwDecodePreference::Auto};
    uint64_t softMemoryBudgetBytes{1800ULL * 1024ULL * 1024ULL};
    uint64_t hardMemoryBudgetBytes{2500ULL * 1024ULL * 1024ULL};
    std::optional<uint64_t> adapterLuid{};
    bool enableZeroCopy{true};
    bool enableZeroCopyP010{true};
};

enum class MemoryPressureLevel
{
    None,
    Moderate,
    Critical
};

struct EngineRuntimeStats
{
    std::size_t activeThreads{};
    std::size_t idleThreads{};
    std::size_t reclaimingThreads{};
    std::size_t peakThreads{};
    std::size_t activeSessions{0};
    std::size_t visibleSessions{0};
    uint32_t activeHwSessions{0};
    uint32_t outstandingLeases{};
    double swQueueWaitP95Ms{0.0};
    double hwQueueWaitP95Ms{};
    double hwLockWaitP95Ms{};
    double hwLockHoldP95Ms{};
    uint64_t totalQueuedPacketBytes{0};
    uint64_t processWorkingSetBytes{0};
    uint64_t vramUsageBytes{0};
    uint64_t vramBudgetBytes{0};
    double processCpuPercent{0.0};
    MemoryPressureLevel memoryPressure{MemoryPressureLevel::None};
    uint64_t degradedSessionCount{0};
};

enum class ShutdownState { Running, Stopping, Reclaiming, Complete };

class PlaybackSession;

class MYMEDIA_ENGINE_API EngineRuntime
{
public:
    explicit EngineRuntime(const EngineRuntimeConfig& config = {});
    ~EngineRuntime();
    EngineRuntime(const EngineRuntime&) = delete;
    EngineRuntime& operator=(const EngineRuntime&) = delete;
    std::shared_ptr<PlaybackSession> createSession();
    std::shared_ptr<StreamRecorder> createRecorder(StreamRecorderOptions options = {});
    void configureMaxStreams(std::size_t maxStreams) noexcept;
    bool submitAsyncOpen(std::shared_ptr<std::atomic<bool>> cancelFlag, std::function<void()> work,
                         std::function<void()> onTimeout = {});
    bool submitProtocolIoTask(std::function<void()> task) noexcept;
    bool configureProtocolIoWorkers(std::size_t count) noexcept;
    bool isProtocolIoWorkerThread() const noexcept;
    // Each registered reactor runs long-lived tasks. Account for concurrent
    // pools when sizing the fixed group. A zero token means registration failed.
    uint64_t registerProtocolIoStopper(std::function<void()> stopper, std::size_t workers = 0U) noexcept;
    void unregisterProtocolIoStopper(uint64_t token) noexcept;
    void retireVideoBuffer(std::shared_ptr<void> buffer) noexcept;
    // Video frame leases are retired asynchronously on the Control thread.
    // setVisible(false) and closeAsync() do not wait for reclamation. This
    // fence covers only jobs already enqueued, not leases held by consumers.
    // Returns false on timeout, during shutdown or from an engine callback.
    bool drainRetiredVideoBuffers(std::chrono::milliseconds timeout = kDefaultRetirementDrainTimeoutMs) noexcept;
    int32_t decodeDeviceRemovedReason() const noexcept;
    uint64_t decodeDeviceGeneration() const noexcept;
    uint32_t outstandingLeases() const noexcept;
    void configureHostD3D11Device(void* device, void* context, uint64_t adapterLuid) noexcept;
    void invalidateHostD3D11Device() noexcept;
    bool hostD3D11DeviceDrained() const noexcept;
    // attachAudioDevice borrows the caller-owned device until detachAudioDevice
    // completes. Keep the device alive across shutdown and asynchronous audio
    // callbacks, then detach after shutdown has completed.
    AudioRouter* audioRouter() noexcept;
    base::Status attachAudioDevice(IAudioDevice* device);
    void detachAudioDevice() noexcept;
    ShutdownState shutdownState() const noexcept;
    bool isShutdownComplete() const noexcept;
    // Matches the active-session accounting in stats() without sampling the OS.
    std::size_t activeSessionCount() const noexcept;
    std::size_t visibleSessionCount() const noexcept;
    EngineRuntimeStats stats() const;
    void shutdown() noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_ENGINE_RUNTIME_H
