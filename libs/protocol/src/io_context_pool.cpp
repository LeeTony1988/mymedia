#include <algorithm>
#include <boost/asio/executor_work_guard.hpp>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include "io_context_pool_internal.h"

namespace mymedia::protocol
{
namespace
{
using Context = boost::asio::io_context;
using Guard = boost::asio::executor_work_guard<Context::executor_type>;
struct Run
{
    std::shared_ptr<Context> m_context{std::make_shared<Context>()};
    std::optional<Guard> m_guard{boost::asio::make_work_guard(*m_context)};
    std::vector<std::thread> m_workers{};

    ~Run()
    {
        m_guard.reset();
        m_context->stop();
        for (std::thread& worker : m_workers)
        {
            // A sink may release the last pool owner on its own strand.
            if (worker.get_id() == std::this_thread::get_id())
                worker.detach();
            else
                worker.join();
        }
    }
};
} // namespace
struct IoContextPool::Impl
{
    explicit Impl(std::size_t count) : m_count{std::clamp(count, kDefaultIoContextThreads, kMaxIoContextThreads)} {}
    std::size_t m_count;
    std::mutex m_mutex{};
    std::unique_ptr<Run> m_run{};
};
IoContextPool::IoContextPool(std::size_t count) : m_impl{std::make_unique<Impl>(count)} {}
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
}
base::Status IoContextPool::start()
{
    std::lock_guard lock{m_impl->m_mutex};
    if (m_impl->m_run)
        return {};
    try
    {
        auto run{std::make_unique<Run>()};
        run->m_workers.reserve(m_impl->m_count);
        for (std::size_t i{}; i < m_impl->m_count; ++i)
            run->m_workers.emplace_back([context = run->m_context] { context->run(); });
        m_impl->m_run = std::move(run);
        return {};
    }
    catch (...)
    {
        return base::Status::Error(base::ErrorCode::ResourceExhausted, "Cannot start I/O workers");
    }
}
void IoContextPool::stop() noexcept
{
    std::unique_ptr<Run> run{};
    {
        std::lock_guard lock{m_impl->m_mutex};
        run = std::move(m_impl->m_run);
    }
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
} // namespace mymedia::protocol
