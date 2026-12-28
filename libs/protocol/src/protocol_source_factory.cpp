#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/protocol_source_factory.h>
#include <mymedia/protocol/rtmp_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include "common.h"

namespace mymedia::protocol
{
struct ProtocolSourceFactory::Impl
{
    std::shared_ptr<IoContextPool> m_pool{};
    ReconnectPolicy m_policy{};
    std::shared_ptr<engine::IMediaSourceFactory> m_fallback{};
};

ProtocolSourceFactory::ProtocolSourceFactory(std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy, std::shared_ptr<engine::IMediaSourceFactory> fallback)
    : m_impl{std::make_unique<Impl>()}
{
    m_impl->m_pool = pool ? std::move(pool) : IoContextPool::sharedDefault();
    m_impl->m_policy = policy;
    m_impl->m_fallback = fallback ? std::move(fallback) : engine::createLocalFileSourceFactory();
    m_impl->m_pool->start();
}
ProtocolSourceFactory::~ProtocolSourceFactory() = default;
std::shared_ptr<IoContextPool> ProtocolSourceFactory::ioPool() const noexcept
{
    return m_impl->m_pool;
}
Status ProtocolSourceFactory::createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& out)
{
    out.reset();
    if (url.empty())
        return invalid("Missing media URL");
    const std::size_t separator{url.find("://")};
    if (separator == std::string::npos || lower(View{url}.substr(0, separator)) == "file")
    {
        if (separator == std::string::npos && url.find(':') != std::string::npos && url.find(':') != 1)
            return invalid("Malformed URL scheme");
        return m_impl->m_fallback->createSource(url, out);
    }
    ParsedUrl parsed{};
    const Status status{parseProtocolUrl(url, parsed)};
    if (!status.ok())
        return status;
    switch (parsed.protocol)
    {
    case ProtocolType::HttpFlv:
        out = std::make_shared<HttpFlvClientSource>(url, m_impl->m_pool, m_impl->m_policy);
        break;
    case ProtocolType::Rtmp:
        out = std::make_shared<RtmpClientSource>(url, m_impl->m_pool, m_impl->m_policy);
        break;
    case ProtocolType::Rtsp:
        out = std::make_shared<RtspClientSource>(url, m_impl->m_pool, m_impl->m_policy);
        break;
    default:
        return Status::Error(ErrorCode::NotSupported, "Unsupported stream scheme");
    }
    return {};
}
} // namespace mymedia::protocol
