#ifndef MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_H
#define MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_H

#include <mymedia/protocol/protocol_types.h>
#include <memory>

namespace mymedia::engine
{
class EngineRuntime;
}

namespace mymedia::protocol
{
inline constexpr std::size_t kDefaultIoContextThreads{2U};
inline constexpr std::size_t kMaxIoContextThreads{4U};

class MYMEDIA_PROTOCOL_API IoContextPool
{
public:
    explicit IoContextPool(std::size_t threadCount = kDefaultIoContextThreads,
                           std::shared_ptr<engine::EngineRuntime> runtime = {});
    static std::shared_ptr<IoContextPool> sharedDefault();
    ~IoContextPool();
    IoContextPool(const IoContextPool&) = delete;
    IoContextPool& operator=(const IoContextPool&) = delete;
    base::Status start();
    void stop() noexcept;
    std::size_t threadCount() const noexcept;
    bool isRunning() const noexcept;

private:
    friend struct PoolAccess;
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_H
