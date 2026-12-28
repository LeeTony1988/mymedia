#ifndef MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_INTERNAL_H
#define MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_INTERNAL_H

#include <mymedia/protocol/io_context_pool.h>
#include <boost/asio/io_context.hpp>

namespace mymedia::protocol
{
struct PoolAccess
{
    static std::shared_ptr<boost::asio::io_context> context(IoContextPool& pool);
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_IO_CONTEXT_POOL_INTERNAL_H
