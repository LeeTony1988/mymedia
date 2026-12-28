#ifndef MYMEDIA_PROTOCOL_HTTP_FLV_CLIENT_SOURCE_H
#define MYMEDIA_PROTOCOL_HTTP_FLV_CLIENT_SOURCE_H

#include <mymedia/protocol/async_client_source.h>

namespace mymedia::protocol
{
class MYMEDIA_PROTOCOL_API HttpFlvClientSource final : public AsyncClientSource
{
public:
    explicit HttpFlvClientSource(std::shared_ptr<IoContextPool> pool = {}, ReconnectPolicy policy = {});
    HttpFlvClientSource(const std::string& url, std::shared_ptr<IoContextPool> pool = {}, ReconnectPolicy policy = {});
    HttpFlvClientSource(std::shared_ptr<IoContextPool> pool, const std::string& url, ReconnectPolicy policy = {});
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_HTTP_FLV_CLIENT_SOURCE_H
