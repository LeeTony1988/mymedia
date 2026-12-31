#include <mymedia/engine/engine_runtime.h>
#include <algorithm>
#include <boost/asio/executor_work_guard.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <vector>
#include <utility>
#include "io_context_pool_internal.h"

namespace mymedia::protocol
{
namespace
{
using Context = boost::asio::io_context;
using Guard = boost::asio::executor_work_guard<Context::executor_type>;
constexpr std::chrono::milliseconds kPoolStopTimeout{250};
constexpr std::size_t kStandaloneStreamCount{1U};
constexpr std::size_t kNoWorkers{0U};

std::shared_ptr<engine::EngineRuntime> standaloneRuntime()
{
    engine::EngineRuntimeConfig config{};
    config.maxStreams = kStandaloneStreamCount;
    config.minDemuxWorkers = kNoWorkers;
    config.hwDecodeWorkers = kNoWorkers;
    config.swDecodeWorkers = kNoWorkers;
    return std::make_shared<engine::EngineRuntime>(config);
}

// Workers retain only their own generation, never the pool or the runtime.
struct Run
{
    std::shared_ptr<Context> m_context{std::make_shared<Context>()};
    std::optional<Guard> m_guard{boost::asio::make_work_guard(*m_context)};
    std::mutex m_mutex{};
    std::condition_variable m_done{};
    std::size_t m_active{};
    std::vector<std::weak_ptr<PoolClient>> m_clients{};

    void workerDone() noexcept
    {
        std::lock_guard lock{m_mutex};
        if (!--m_active)
            m_done.notify_all();
    }

    void execute() noexcept
    {
        struct Completion
        {
            Run& m_owner;
            ~Completion() { m_owner.workerDone(); }
        } completion{*this};
        for (;;)
        {
            try
            {
                m_context->run();
                return;
            }
            catch (...)
            {
                // Asio permits re-entering run() after an individual handler throws.
                std::fputs("Protocol I/O handler failed\n", stderr);
            }
        }
    }

    void stop(bool onWorker) noexcept
    {
        // The run is detached under the pool lock. New registrations cannot
        // race this walk, and callbacks can start a fresh generation.
        for (const std::weak_ptr<PoolClient>& weak : m_clients)
        {
            if (const std::shared_ptr<PoolClient> client{weak.lock()})
            {
                try { client->poolStopping(); }
                catch (...) { std::fputs("Protocol shutdown callback failed\n", stderr); }
            }
        }
        // Let the strands close sockets and drain cancellation handlers. A
        // hard context stop here would strand those handlers and their links.
        m_guard.reset();
        if (!onWorker)
        {
            std::unique_lock lock{m_mutex};
            if (!m_done.wait_for(lock, kPoolStopTimeout, [this] { return !m_active; }))
                std::fputs("Protocol I/O workers did not drain in time\n", stderr);
        }
    }
};
} // namespace

struct IoContextPool::Impl
{
    Impl(std::size_t count, std::shared_ptr<engine::EngineRuntime> runtime)
        : m_count{std::clamp(count, kDefaultIoContextThreads, kMaxIoContextThreads)},
          m_ownsRuntime{!runtime},
          m_runtime{runtime ? std::move(runtime) : standaloneRuntime()} {}

    void stop() noexcept
    {
        std::shared_ptr<Run> run{};
        {
            std::lock_guard lock{m_mutex};
            run = std::move(m_run);
        }
        if (run)
            run->stop(m_runtime->isProtocolIoWorkerThread());
    }

    const std::size_t m_count;
    const bool m_ownsRuntime;
    const std::shared_ptr<engine::EngineRuntime> m_runtime;
    std::mutex m_mutex{};
    std::shared_ptr<Run> m_run{};
    uint64_t m_stopperToken{};
};

IoContextPool::IoContextPool(std::size_t count, std::shared_ptr<engine::EngineRuntime> runtime)
    : m_impl{std::make_shared<Impl>(count, std::move(runtime))}
{
    const std::weak_ptr<Impl> weak{m_impl};
    m_impl->m_stopperToken = m_impl->m_runtime->registerProtocolIoStopper([weak] {
        if (const std::shared_ptr<Impl> impl{weak.lock()})
            impl->stop();
    }, m_impl->m_count);
}

std::shared_ptr<IoContextPool> IoContextPool::sharedDefault()
{
    static std::mutex mutex{};
    static std::weak_ptr<IoContextPool> shared{};
    std::lock_guard lock{mutex};
    std::shared_ptr<IoContextPool> pool{shared.lock()};
    if (!pool)
    {
        pool = std::make_shared<IoContextPool>();
        shared = pool;
    }
    return pool;
}

IoContextPool::~IoContextPool()
{
    stop();
    m_impl->m_runtime->unregisterProtocolIoStopper(m_impl->m_stopperToken);
    if (m_impl->m_ownsRuntime)
        m_impl->m_runtime->shutdown();
}

base::Status IoContextPool::start()
{
    std::lock_guard lock{m_impl->m_mutex};
    if (m_impl->m_run)
        return {};
    engine::EngineRuntime& runtime{*m_impl->m_runtime};
    if (!m_impl->m_stopperToken || !runtime.configureProtocolIoWorkers(m_impl->m_count))
        return base::Status::Error(base::ErrorCode::Aborted, "Protocol I/O workers unavailable");

    std::shared_ptr<Run> run{};
    try
    {
        run = std::make_shared<Run>();
        // Serialize completion with admission, including partial startup failure.
        std::lock_guard admission{run->m_mutex};
        while (run->m_active < m_impl->m_count)
        {
            if (!runtime.submitProtocolIoTask([run] { run->execute(); }))
                break;
            ++run->m_active;
        }
        if (run->m_active == m_impl->m_count)
        {
            m_impl->m_run = run;
            return {};
        }
    }
    catch (...)
    {
        // Creating the type-erased task can throw after earlier submissions.
    }
    if (run)
        run->stop(runtime.isProtocolIoWorkerThread());
    return base::Status::Error(base::ErrorCode::ResourceExhausted, "Cannot start protocol I/O workers");
}

void IoContextPool::stop() noexcept
{
    m_impl->stop();
}

std::size_t IoContextPool::threadCount() const noexcept
{
    return m_impl->m_count;
}

bool IoContextPool::isRunning() const noexcept
{
    std::lock_guard lock{m_impl->m_mutex};
    return m_impl->m_run != nullptr;
}

std::shared_ptr<Context> PoolAccess::context(IoContextPool& pool)
{
    std::lock_guard lock{pool.m_impl->m_mutex};
    return pool.m_impl->m_run ? pool.m_impl->m_run->m_context : nullptr;
}

bool PoolAccess::registerClient(IoContextPool& pool, const std::shared_ptr<Context>& context,
                                const std::shared_ptr<PoolClient>& client)
{
    std::lock_guard lock{pool.m_impl->m_mutex};
    const std::shared_ptr<Run>& run{pool.m_impl->m_run};
    if (!run || run->m_context != context)
        return false;
    auto& clients{run->m_clients};
    clients.erase(std::remove_if(clients.begin(), clients.end(),
        [](const std::weak_ptr<PoolClient>& entry) { return entry.expired(); }), clients.end());
    clients.emplace_back(client);
    return true;
}
} // namespace mymedia::protocol
