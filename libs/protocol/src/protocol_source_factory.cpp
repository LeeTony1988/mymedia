#include <mymedia/protocol/http_flv_client_source.h>
#include <mymedia/protocol/protocol_source_factory.h>
#include <mymedia/protocol/rtmp_client_source.h>
#include <mymedia/protocol/rtsp_client_source.h>
#include "common.h"

namespace mymedia::protocol
{
namespace
{
constexpr View kSchemeSeparator{"://"};
constexpr View kHlsSuffix{".m3u8"};
constexpr std::size_t kDriveColonIndex{1U};

bool isHlsPath(View url, std::size_t authorityBegin)
{
    const std::size_t pathBegin{url.find('/', authorityBegin)};
    const std::size_t queryBegin{url.find_first_of("?#", authorityBegin)};
    const std::size_t pathEnd{queryBegin == View::npos ? url.size() : queryBegin};
    if (pathBegin == View::npos || pathBegin >= pathEnd)
        return false;
    const View path{url.substr(pathBegin, pathEnd - pathBegin)};
    return path.size() >= kHlsSuffix.size() && lower(path.substr(path.size() - kHlsSuffix.size())) == kHlsSuffix;
}
} // namespace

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
    m_impl->m_fallback = fallback ? std::move(fallback) : engine::createFfmpegStreamSourceFactory();
}
ProtocolSourceFactory::~ProtocolSourceFactory() = default;
std::shared_ptr<IoContextPool> ProtocolSourceFactory::ioPool() const noexcept
{
    return m_impl->m_pool;
}
Status ProtocolSourceFactory::createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& out)
{
    return createSource(url, out, {});
}

Status ProtocolSourceFactory::createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& out,
                                           const std::shared_ptr<std::atomic<bool>>& cancelFlag)
{
    out.reset();
    if (url.empty())
        return invalid("Missing media URL");
    const std::size_t separator{url.find(kSchemeSeparator)};
    if (separator == std::string::npos)
    {
        const std::size_t colon{url.find(':')};
        if (colon != std::string::npos && colon != kDriveColonIndex)
            return invalid("Malformed URL scheme");
        return m_impl->m_fallback->createSource(url, out, cancelFlag);
    }
    const std::string scheme{lower(View{url}.substr(0, separator))};
    if (scheme == "file" || scheme == "https" || scheme == "rtmps" || scheme == "rtsps"
        || (scheme == "http" && isHlsPath(url, separator + kSchemeSeparator.size())))
        return m_impl->m_fallback->createSource(url, out, cancelFlag);
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire))
        return Status::Error(ErrorCode::Aborted, "Source open cancelled");
    ParsedUrl parsed{};
    const Status status{parseProtocolUrl(url, parsed)};
    if (!status.ok())
        return status;
    const Status poolStatus{m_impl->m_pool->start()};
    if (!poolStatus.ok())
        return poolStatus;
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
