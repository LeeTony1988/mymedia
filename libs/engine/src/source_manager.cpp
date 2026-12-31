#include <mymedia/engine/source_manager.h>
#include <mymedia/engine/engine_runtime.h>
#include <algorithm>
#include <condition_variable>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#include "ffmpeg_file_source.h"

namespace mymedia::engine
{
namespace
{
constexpr std::chrono::milliseconds kCancelPollInterval{20};
constexpr unsigned kMaxSubscriptionAttempts{2};
constexpr char kSchemeSeparator[]{"://"};
constexpr char kRedaction[]{"***"};

void lowerAscii(std::string& text, std::size_t begin, std::size_t end)
{
    for (std::size_t index{begin}; index < end; ++index)
        if (text[index] >= 'A' && text[index] <= 'Z')
            text[index] += 'a' - 'A';
}

std::string normalizeUrl(std::string url, bool redact)
{
    const std::size_t scheme{url.find(kSchemeSeparator)};
    if (scheme != std::string::npos)
    {
        const std::size_t begin{scheme + std::char_traits<char>::length(kSchemeSeparator)};
        const std::size_t end{std::min(url.size(), url.find_first_of("/?#", begin))};
        const std::size_t at{url.rfind('@', end)};
        const bool credentials{at != std::string::npos && at >= begin};
        if (redact && credentials)
            url.replace(begin, at - begin, kRedaction);
        if (!redact)
        {
            // Keep credentials and signed query strings in the identity.
            lowerAscii(url, 0, scheme);
            lowerAscii(url, credentials ? at + 1 : begin, end);
        }
    }
    return url;
}

class FileFactory final : public IMediaSourceFactory
{
public:
    Status createSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource) override
    {
        auto file{std::make_shared<FFmpegFileSource>()};
        const Status status{file->open(url)};
        if (status.ok())
            outSource = std::move(file);
        return status;
    }
};

class FfmpegStreamFactory final : public IMediaSourceFactory
{
public:
    Status createSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource) override
    {
        return createSource(url, outSource, {});
    }

    Status createSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource,
                        const std::shared_ptr<std::atomic<bool>>& cancelFlag) override
    {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire))
            return Status::Error(ErrorCode::Aborted, "Source open cancelled");
        auto file{std::make_shared<FFmpegFileSource>()};
        DemuxerOpenOptions options{};
        options.allowNetworkProtocols = true;
        options.cancelFlag = cancelFlag;
        const Status status{file->open(url, options)};
        if (status.ok())
            outSource = std::move(file);
        return status;
    }
};

struct Flight;
struct Registry
{
    std::mutex m_mutex{};
    std::unordered_map<std::string, std::weak_ptr<Flight>> m_flights{};
    std::vector<std::weak_ptr<StreamRecorder>> m_recorders{};
    SourceManagerStats m_stats{};
};

struct Flight
{
    Flight(std::shared_ptr<Registry> registry, std::string key) : m_registry{std::move(registry)}, m_key{std::move(key)} {}
    ~Flight()
    {
        std::lock_guard lock{m_registry->m_mutex};
        const auto it{m_registry->m_flights.find(m_key)};
        if (it != m_registry->m_flights.end() && it->second.expired())
            m_registry->m_flights.erase(it);
    }

    std::shared_ptr<Registry> m_registry;
    std::string m_key;
    std::condition_variable m_ready{};
    bool m_pending{true};
    bool m_leaderCancelled{};
    Status m_status{};
    std::shared_ptr<LiveStreamHub> m_hub{};
};

// Member order detaches the view before dropping the last upstream reference.
struct Lease
{
    std::shared_ptr<Flight> m_flight{};
    std::shared_ptr<IMediaSource> m_view{};
};
} // namespace

std::string redactUrlForLog(const std::string& url)
{
    std::string result{normalizeUrl(url, true)};
    const std::size_t suffix{result.find_first_of("?#")};
    if (suffix != std::string::npos)
        result.replace(suffix, std::string::npos, "?***");
    return result;
}

std::shared_ptr<IMediaSourceFactory> createLocalFileSourceFactory()
{
    return std::make_shared<FileFactory>();
}

std::shared_ptr<IMediaSourceFactory> createFfmpegStreamSourceFactory()
{
    return std::make_shared<FfmpegStreamFactory>();
}

struct SourceManager::Impl
{
    Impl(std::shared_ptr<IMediaSourceFactory> factory, LiveHubOptions options)
        : m_factory{factory ? std::move(factory) : createLocalFileSourceFactory()}, m_options{options} {}

    Status open(const std::string& url, std::shared_ptr<IMediaSource>& source,
                const std::shared_ptr<std::atomic<bool>>& cancelFlag)
    {
        {
            std::lock_guard lock{m_registry->m_mutex};
            ++m_registry->m_stats.totalUpstreamOpens;
        }
        try
        {
            const Status status{m_factory->createSource(url, source, cancelFlag)};
            if (!status.ok())
                return status;
            return source ? Status::Ok() : Status::Error(ErrorCode::OpenFailed, "Factory returned no source");
        }
        catch (...)
        {
            return Status::Error(ErrorCode::OpenFailed, "Source factory failed");
        }
    }

    std::shared_ptr<IMediaSourceFactory> m_factory;
    LiveHubOptions m_options;
    std::shared_ptr<Registry> m_registry{std::make_shared<Registry>()};
    std::shared_ptr<EngineRuntime> m_runtime{};
};

SourceManager::SourceManager(std::shared_ptr<IMediaSourceFactory> factory, LiveHubOptions options)
    : m_impl{std::make_unique<Impl>(std::move(factory), options)} {}
SourceManager::~SourceManager() = default;

Status SourceManager::acquireSource(const std::string& url, std::shared_ptr<IMediaSource>& outSource,
                                    const SubscriberOptions& subOptions,
                                    const std::shared_ptr<std::atomic<bool>>& cancelFlag)
{
    outSource.reset();
    if (url.empty())
        return Status::Error(ErrorCode::InvalidArgument, "Missing source URL");
    const auto cancelled{[&cancelFlag] { return cancelFlag && cancelFlag->load(std::memory_order_acquire); }};
    if (cancelled())
        return Status::Error(ErrorCode::Aborted, "Source open cancelled");
    const std::string key{normalizeUrl(url, false)};
    Registry& registry{*m_impl->m_registry};
    for (unsigned attempt{}; attempt < kMaxSubscriptionAttempts;)
    {
        std::shared_ptr<Flight> flight{};
        std::shared_ptr<Flight> retired{};
        bool leader{};
        {
            std::unique_lock lock{registry.m_mutex};
            std::weak_ptr<Flight>& entry{registry.m_flights[key]};
            flight = entry.lock();
            if (flight && !flight->m_pending && flight->m_hub && !flight->m_hub->isRunning())
            {
                retired = std::move(flight);
                entry.reset();
            }
            if (!flight)
            {
                leader = true;
                flight = std::make_shared<Flight>(m_impl->m_registry, key);
                entry = flight;
            }
            else if (flight->m_pending)
            {
                ++registry.m_stats.mergedWaiters;
                while (flight->m_pending && !cancelled())
                    flight->m_ready.wait_for(lock, kCancelPollInterval);
            }
        }

        // Flight destruction takes the registry mutex and can release an upstream.
        retired.reset();
        if (!leader && cancelled())
            return Status::Error(ErrorCode::Aborted, "Source open cancelled");
        std::shared_ptr<IMediaSource> source{};
        if (leader)
        {
            Status status{m_impl->open(url, source, cancelFlag)};
            const bool leaderCancelled{cancelled()};
            if (leaderCancelled)
            {
                if (source)
                    source->cancel();
                status = Status::Error(ErrorCode::Aborted, "Source open cancelled");
            }
            std::shared_ptr<LiveStreamHub> hub{};
            if (status.ok() && source->capabilities().isLive
                && source->capabilities().deliveryMode == SourceDeliveryMode::PushAsync)
            {
                try
                {
                    hub = std::make_shared<LiveStreamHub>(m_impl->m_options);
                    status = hub->start(source);
                }
                catch (...)
                {
                    status = Status::Error(ErrorCode::OpenFailed, "Live source attachment failed");
                }
            }
            {
                std::lock_guard lock{registry.m_mutex};
                flight->m_status = status;
                flight->m_leaderCancelled = leaderCancelled;
                flight->m_pending = false;
                if (status.ok() && hub)
                    flight->m_hub = std::move(hub);
                else
                    registry.m_flights.erase(key);
            }
            flight->m_ready.notify_all();
        }
        if (cancelled())
            return Status::Error(ErrorCode::Aborted, "Source open cancelled");
        // The next interested waiter competes for a fresh flight after leader cancellation.
        if (!leader && flight->m_leaderCancelled)
            continue;
        if (!flight->m_status.ok())
            return flight->m_status;
        if (!flight->m_hub)
        {
            if (!leader)
            {
                const Status status{m_impl->open(url, source, cancelFlag)};
                if (!status.ok())
                    return status;
            }
            if (cancelled())
            {
                source->cancel();
                return Status::Error(ErrorCode::Aborted, "Source open cancelled");
            }
            outSource = std::move(source);
            return Status::Ok();
        }

        auto lease{std::make_shared<Lease>()};
        lease->m_flight = flight;
        lease->m_view = flight->m_hub->subscribe(subOptions);
        if (!lease->m_view)
        {
            ++attempt;
            std::lock_guard lock{registry.m_mutex};
            const auto it{registry.m_flights.find(key)};
            if (it != registry.m_flights.end() && !it->second.owner_before(flight) && !flight.owner_before(it->second))
                registry.m_flights.erase(it);
            continue;
        }
        outSource = std::shared_ptr<IMediaSource>{lease, lease->m_view.get()};
        if (!leader)
        {
            std::lock_guard lock{registry.m_mutex};
            ++registry.m_stats.totalLiveReuses;
        }
        return Status::Ok();
    }
    return Status::Error(ErrorCode::Aborted, "Live source ended during subscription");
}

Status SourceManager::startLiveRecording(const std::string& url, const std::string& outputPath, std::shared_ptr<StreamRecorder>& outRecorder)
{
    outRecorder.reset();
    std::error_code error{};
    if (outputPath.empty() || std::filesystem::exists(std::filesystem::u8path(outputPath), error) || error)
        return Status::Error(ErrorCode::InvalidArgument, "Invalid or existing recording path");
    std::shared_ptr<IMediaSource> source{};
    const SubscriberOptions options{SlowConsumerPolicy::ErrorAndDetach, kDefaultRecorderPackets, kDefaultRecorderBytes, 0};
    Status status{acquireSource(url, source, options)};
    if (!status.ok())
        return status;
    const SourceCapabilities capabilities{source->capabilities()};
    if (!capabilities.isLive || capabilities.deliveryMode != SourceDeliveryMode::PushAsync)
        return Status::Error(ErrorCode::NotSupported, "Recording requires a live push source");
    std::shared_ptr<EngineRuntime> runtime{};
    {
        std::lock_guard lock{m_impl->m_registry->m_mutex};
        if (!m_impl->m_runtime)
            m_impl->m_runtime = std::make_shared<EngineRuntime>();
        runtime = m_impl->m_runtime;
    }
    std::shared_ptr<StreamRecorder> recorder{runtime->createRecorder()};
    if (!recorder)
        return Status::Error(ErrorCode::Aborted, "Recording runtime stopped");
    status = recorder->start(std::move(source), outputPath);
    if (!status.ok())
        return status;
    Registry& registry{*m_impl->m_registry};
    std::lock_guard lock{registry.m_mutex};
    auto& list{registry.m_recorders};
    list.erase(std::remove_if(list.begin(), list.end(), [](const auto& item) { return item.expired(); }), list.end());
    list.push_back(recorder);
    outRecorder = std::move(recorder);
    return Status::Ok();
}

void SourceManager::bindRuntime(const std::shared_ptr<EngineRuntime>& runtime) noexcept
{
    std::lock_guard lock{m_impl->m_registry->m_mutex};
    if (!m_impl->m_runtime)
        m_impl->m_runtime = runtime;
}

SourceManagerStats SourceManager::stats() const
{
    Registry& registry{*m_impl->m_registry};
    SourceManagerStats result{};
    std::vector<std::shared_ptr<Flight>> flights{};
    std::vector<std::shared_ptr<StreamRecorder>> recorders{};
    {
        std::lock_guard lock{registry.m_mutex};
        result = registry.m_stats;
        for (const auto& entry : registry.m_flights)
            if (std::shared_ptr<Flight> flight{entry.second.lock()})
                flights.push_back(std::move(flight));
        for (const auto& weak : registry.m_recorders)
            if (std::shared_ptr<StreamRecorder> recorder{weak.lock()})
                recorders.push_back(std::move(recorder));
    }
    for (const std::shared_ptr<Flight>& flight : flights)
    {
        std::shared_ptr<LiveStreamHub> hub{};
        {
            std::lock_guard lock{registry.m_mutex};
            hub = flight->m_hub;
        }
        if (hub)
        {
            const LiveHubStats stats{hub->stats()};
            if (stats.running)
                ++result.activeLiveHubs;
            result.activeLiveSubscribers += stats.subscriberCount;
        }
    }
    for (const std::shared_ptr<StreamRecorder>& recorder : recorders)
        if (recorder->isRunning())
            ++result.activeRecordings;
    return result;
}
} // namespace mymedia::engine
