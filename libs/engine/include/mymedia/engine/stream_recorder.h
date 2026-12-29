#ifndef MYMEDIA_ENGINE_STREAM_RECORDER_H
#define MYMEDIA_ENGINE_STREAM_RECORDER_H

#include <mymedia/engine/live_stream_hub.h>
#include <string>

namespace mymedia::engine
{
inline constexpr std::size_t kDefaultRecorderPackets{1024U};
inline constexpr std::size_t kDefaultRecorderBytes{16U * 1024U * 1024U};

enum class RecorderState
{
    Idle,
    Recording,
    Stopped,
    Error
};

struct StreamRecorderOptions
{
    std::size_t maxQueuePackets{kDefaultRecorderPackets};
    std::size_t maxQueueBytes{kDefaultRecorderBytes};
};

struct StreamRecorderStats
{
    RecorderState state{RecorderState::Idle};
    uint64_t writtenPackets{};
    uint64_t writtenBytes{};
    double durationSec{};
    base::Status lastError{};
};

class MYMEDIA_ENGINE_API StreamRecorder
{
public:
    explicit StreamRecorder(StreamRecorderOptions options = {});
    ~StreamRecorder();

    base::Status start(LiveStreamHub& hub, const std::string& outputPath);
    base::Status start(std::shared_ptr<IMediaSource> subscription, const std::string& outputPath);
    // Drains accepted packets and publishes a nonempty recording.
    base::Status stop() noexcept;
    void cancel() noexcept;
    bool isRunning() const noexcept;
    StreamRecorderStats stats() const;

private:
    friend class EngineRuntime;
    void bindRuntime(std::shared_ptr<class ThreadManager> threads);
    void retireRuntime() noexcept;
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_STREAM_RECORDER_H
