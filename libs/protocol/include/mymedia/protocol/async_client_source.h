#ifndef MYMEDIA_PROTOCOL_ASYNC_CLIENT_SOURCE_H
#define MYMEDIA_PROTOCOL_ASYNC_CLIENT_SOURCE_H

#include <mymedia/engine/media_source.h>
#include <mymedia/protocol/io_context_pool.h>

namespace mymedia::protocol
{
class MYMEDIA_PROTOCOL_API AsyncClientSource : public engine::IMediaSource
{
public:
    ~AsyncClientSource() override;
    base::Status open(const std::string& url);
    ProtocolClientStats stats() const;
    engine::SourceCapabilities capabilities() const noexcept override;
    engine::MediaInfo mediaInfo() const override;
    base::Status attachSink(engine::IMediaPacketSink* sink, engine::StreamEpoch epoch) override;
    void detachSink() noexcept override;
    void detachSinkIf(engine::IMediaPacketSink* expected) noexcept override;
    void cancel() noexcept override;
    void setDemandActive(bool active) noexcept override;
    base::Status pullBatch(std::size_t, engine::StreamEpoch, bool& eof) override;
    base::Status requestSeek(double, engine::SeekMode, engine::StreamEpoch) override;
    base::Status switchProfile(engine::StreamProfile, engine::StreamEpoch) override;

protected:
    AsyncClientSource(ProtocolType type, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_ASYNC_CLIENT_SOURCE_H
