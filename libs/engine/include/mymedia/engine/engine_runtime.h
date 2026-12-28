#ifndef MYMEDIA_ENGINE_ENGINE_RUNTIME_H
#define MYMEDIA_ENGINE_ENGINE_RUNTIME_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/gpu_interop.h>
#include <mymedia/engine/audio_router.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
struct EngineRuntimeConfig
{
    std::size_t fileDemuxWorkers{2};
    std::size_t hwDecodeWorkers{2};
    std::size_t swDecodeWorkers{0};
    uint32_t maxHwDecodeSessions{8};
    HwDecodePreference hwDecodePreference{HwDecodePreference::Auto};
    void* hostD3D11Device{nullptr};
    uint64_t softMemoryBudgetBytes{1800ULL * 1024ULL * 1024ULL};
    uint64_t hardMemoryBudgetBytes{2500ULL * 1024ULL * 1024ULL};
};

struct EngineRuntimeStats
{
    std::size_t activeSessions{0};
    std::size_t visibleSessions{0};
    uint32_t activeHwSessions{0};
    double swQueueWaitP95Ms{0.0};
    uint64_t totalQueuedPacketBytes{0};
    uint64_t processWorkingSetBytes{0};
    uint64_t degradedSessionCount{0};
};

class PlaybackSession;

class MYMEDIA_ENGINE_API EngineRuntime
{
public:
    explicit EngineRuntime(const EngineRuntimeConfig& config = {});
    ~EngineRuntime();
    EngineRuntime(const EngineRuntime&) = delete;
    EngineRuntime& operator=(const EngineRuntime&) = delete;
    std::shared_ptr<PlaybackSession> createSession();
    void configureHostD3D11Device(void* d3d11Device, void* d3d11Context = nullptr) noexcept;
    AudioRouter* audioRouter() noexcept;
    base::Status attachAudioDevice(IAudioDevice* device);
    void detachAudioDevice() noexcept;
    EngineRuntimeStats stats() const;
    void shutdown() noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_ENGINE_RUNTIME_H
