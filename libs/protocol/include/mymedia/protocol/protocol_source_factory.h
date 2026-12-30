#ifndef MYMEDIA_PROTOCOL_PROTOCOL_SOURCE_FACTORY_H
#define MYMEDIA_PROTOCOL_PROTOCOL_SOURCE_FACTORY_H

#include <mymedia/engine/source_manager.h>
#include <mymedia/protocol/io_context_pool.h>

namespace mymedia::protocol
{
class MYMEDIA_PROTOCOL_API ProtocolSourceFactory final : public engine::IMediaSourceFactory
{
public:
    explicit ProtocolSourceFactory(std::shared_ptr<IoContextPool> ioPool = {}, ReconnectPolicy reconnectPolicy = {}, std::shared_ptr<engine::IMediaSourceFactory> fallbackFactory = {});
    ~ProtocolSourceFactory() override;
    base::Status createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& outSource) override;
    base::Status createSource(const std::string& url, std::shared_ptr<engine::IMediaSource>& outSource,
                              const std::shared_ptr<std::atomic<bool>>& cancelFlag) override;
    std::shared_ptr<IoContextPool> ioPool() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_PROTOCOL_SOURCE_FACTORY_H
