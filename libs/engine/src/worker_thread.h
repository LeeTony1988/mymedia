#ifndef MYMEDIA_ENGINE_WORKER_THREAD_H
#define MYMEDIA_ENGINE_WORKER_THREAD_H

#include <thread>

namespace mymedia::engine
{
// The worker owns a shared reference to its loop state until run() returns.
inline void retireWorker(std::thread& worker) noexcept
{
    if (!worker.joinable())
        return;
    if (worker.get_id() == std::this_thread::get_id())
        worker.detach();
    else
        worker.join();
}
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_WORKER_THREAD_H
