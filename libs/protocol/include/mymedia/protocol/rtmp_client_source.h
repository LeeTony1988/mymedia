#ifndef MYMEDIA_PROTOCOL_RTMP_CLIENT_SOURCE_H
#define MYMEDIA_PROTOCOL_RTMP_CLIENT_SOURCE_H

#include <mymedia/protocol/async_client_source.h>

namespace mymedia::protocol
{
class MYMEDIA_PROTOCOL_API RtmpClientSource final : public AsyncClientSource
{
public:
    explicit RtmpClientSource(std::shared_ptr<IoContextPool> pool = {}, ReconnectPolicy policy = {});
    RtmpClientSource(const std::string& url, std::shared_ptr<IoContextPool> pool = {}, ReconnectPolicy policy = {});
    RtmpClientSource(std::shared_ptr<IoContextPool> pool, const std::string& url, ReconnectPolicy policy = {});
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_RTMP_CLIENT_SOURCE_H
