#ifndef MYMEDIA_ENGINE_SOURCE_MANAGER_H
#define MYMEDIA_ENGINE_SOURCE_MANAGER_H

#include <mymedia/engine/stream_recorder.h>
#include <atomic>

namespace mymedia::engine
{
class EngineRuntime;
MYMEDIA_ENGINE_API std::string redactUrlForLog(const std::string& url);

class MYMEDIA_ENGINE_API IMediaSourceFactory
{
public:
    virtual ~IMediaSourceFactory() = default;
    virtual base::Status createSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource) = 0;
    virtual base::Status createSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource,
                                      const std::shared_ptr<std::atomic<bool>>& cancelFlag)
    {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire))
            return base::Status::Error(base::ErrorCode::Aborted, "Source open cancelled");
        return createSource(url, outSource);
    }
};

MYMEDIA_ENGINE_API std::shared_ptr<IMediaSourceFactory> createLocalFileSourceFactory();
MYMEDIA_ENGINE_API std::shared_ptr<IMediaSourceFactory> createFfmpegStreamSourceFactory();

struct SourceManagerStats
{
    uint64_t totalUpstreamOpens{};
    uint64_t totalLiveReuses{};
    uint64_t mergedWaiters{};
    std::size_t activeLiveHubs{};
    std::size_t activeLiveSubscribers{};
    std::size_t activeRecordings{};
};

class MYMEDIA_ENGINE_API SourceManager
{
public:
    explicit SourceManager(std::shared_ptr<IMediaSourceFactory> factory = {}, LiveHubOptions options = {});
    ~SourceManager();

    base::Status acquireSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource,
                               const SubscriberOptions& subOptions = {},
                               const std::shared_ptr<std::atomic<bool>>& cancelFlag = {});
    base::Status startLiveRecording(const std::string& url, const std::string& outputPath,
                                    std::shared_ptr<StreamRecorder>& outRecorder);
    // Share recorder admission and worker budget with the owning runtime.
    // Bind before recording. Otherwise the manager lazily owns one runtime.
    void bindRuntime(const std::shared_ptr<EngineRuntime>& runtime) noexcept;
    SourceManagerStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_SOURCE_MANAGER_H
