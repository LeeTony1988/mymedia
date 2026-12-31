#ifndef MYMEDIA_TESTS_LIBS_ENGINE_STAGE_C_TEST_HELPERS_H
#define MYMEDIA_TESTS_LIBS_ENGINE_STAGE_C_TEST_HELPERS_H

#include <mymedia/engine/media_source.h>
#include <mymedia/engine/source_manager.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace mymedia::tests
{
class MockPushSource final : public engine::IMediaSource
{
public:
    explicit MockPushSource(engine::MediaInfo info = {}, bool live = true, bool seekable = false,
        engine::SourceDeliveryMode deliveryMode = engine::SourceDeliveryMode::PullBatch,
        bool explicitDeliveryMode = false)
        : m_info{std::move(info)}
        , m_live{live}
        , m_seekable{seekable}
        , m_deliveryMode{explicitDeliveryMode ? deliveryMode
              : (live ? engine::SourceDeliveryMode::PushAsync : engine::SourceDeliveryMode::PullBatch)}
    {}

    engine::SourceCapabilities capabilities() const noexcept override
    {
        return {m_deliveryMode, m_live, m_seekable, false, m_info.durationSec};
    }
    engine::MediaInfo mediaInfo() const override { return m_info; }
    base::Status attachSink(engine::IMediaPacketSink* sink, engine::StreamEpoch epoch) override
    {
        std::lock_guard lock{m_mutex};
        if (!sink || m_sink)
            return base::Status::Error(base::ErrorCode::InvalidArgument, "sink already attached");
        m_sink = sink;
        m_epoch = epoch;
        return m_afterAttach ? m_afterAttach() : base::Status::Ok();
    }
    void detachSink() noexcept override
    {
        detachSinkIf(nullptr);
    }
    void detachSinkIf(engine::IMediaPacketSink* expected) noexcept override
    {
        std::lock_guard lock{m_mutex};
        if (expected && m_sink != expected)
            return;
        m_sink = nullptr;
        ++m_detachCount;
    }
    base::Status pullBatch(std::size_t, engine::StreamEpoch, bool& eof) override
    {
        eof = false;
        return base::Status::Error(base::ErrorCode::NotSupported, "push source");
    }
    base::Status requestSeek(double, engine::SeekMode, engine::StreamEpoch) override
    {
        return base::Status::Error(base::ErrorCode::NotSupported, "live source");
    }
    base::Status switchProfile(engine::StreamProfile, engine::StreamEpoch) override
    {
        return base::Status::Error(base::ErrorCode::NotSupported, "live source");
    }
    void setDemandActive(bool active) noexcept override { m_demandActive.store(active); }
    void cancel() noexcept override { m_cancelled.store(true); }

    std::function<base::Status()> m_afterAttach{};
    void discontinuity()
    {
        std::lock_guard lock{m_mutex};
        if (m_sink)
            m_sink->onDiscontinuity();
    }
    void emitConfig(uint64_t epoch)
    {
        emitConfig(m_info, epoch);
    }
    void emitConfig(const engine::MediaInfo& info, uint64_t epoch)
    {
        std::lock_guard lock{m_mutex};
        if (m_sink)
            m_sink->onConfigTransition(info, epoch);
    }
    void emit(engine::MediaPacket packet)
    {
        std::lock_guard lock{m_mutex};
        if (m_sink)
        {
            packet.streamEpoch = m_epoch;
            m_sink->onPacket(std::move(packet));
        }
    }
    void end()
    {
        std::lock_guard lock{m_mutex};
        if (m_sink)
            m_sink->onEndOfStream(m_epoch);
    }
    bool cancelled() const noexcept { return m_cancelled.load(); }
    std::size_t detachCount() const noexcept { return m_detachCount.load(); }

private:
    engine::MediaInfo m_info{};
    mutable std::mutex m_mutex{};
    engine::IMediaPacketSink* m_sink{};
    engine::StreamEpoch m_epoch{engine::kInitialEpoch};
    std::atomic<bool> m_cancelled{false};
    std::atomic<bool> m_demandActive{false};
    std::atomic<std::size_t> m_detachCount{0};
    bool m_live{true};
    bool m_seekable{};
    engine::SourceDeliveryMode m_deliveryMode{engine::SourceDeliveryMode::PushAsync};
};

inline engine::MediaPacket makeTestPacket(std::size_t size, bool key, uint64_t configEpoch = 1,
                                          double pts = 0.0)
{
    auto bytes{std::make_shared<std::vector<uint8_t>>(size, static_cast<uint8_t>(key ? 0x65 : 0x41))};
    engine::MediaPacket packet{};
    packet.owner = bytes;
    packet.data = bytes->data();
    packet.size = bytes->size();
    packet.byteCharge = bytes->size();
    packet.mediaType = engine::MediaType::Video;
    packet.configEpoch = configEpoch;
    packet.ptsSec = pts;
    packet.dtsSec = pts;
    packet.durationSec = 0.04;
    packet.isKeyFrame = key;
    return packet;
}

class CaptureSink final : public engine::IMediaPacketSink
{
public:
    explicit CaptureSink(bool accept = true, std::size_t rejectAfter = 0)
        : m_accept{accept}, m_rejectAfter{rejectAfter} {}
    bool onPacket(engine::MediaPacket packet) noexcept override
    {
        m_packets.push_back(std::move(packet));
        if (!m_accept)
            return false;
        return !m_rejectAfter || m_packets.size() <= m_rejectAfter;
    }
    void onConfigTransition(const engine::MediaInfo& info, uint64_t epoch) noexcept override
    {
        m_infos.push_back(info);
        m_epochs.push_back(epoch);
    }
    void onEndOfStream(engine::StreamEpoch) noexcept override { m_ended = true; }
    void onSourceError(const base::Status& error, engine::StreamEpoch) noexcept override
    {
        m_error = error;
        m_errors += 1;
    }
    std::vector<engine::MediaPacket> m_packets{};
    std::vector<uint64_t> m_epochs{};
    std::vector<engine::MediaInfo> m_infos{};
    base::Status m_error{};
    std::size_t m_errors{};
    bool m_ended{};

private:
    bool m_accept{true};
    std::size_t m_rejectAfter{};
};

class CountingFactory final : public engine::IMediaSourceFactory
{
public:
    explicit CountingFactory(bool live) : m_live{live} {}
    base::Status createSource(const std::string&, std::shared_ptr<engine::IMediaSource>& out) override
    {
        ++m_count;
        if (m_delayMs)
            std::this_thread::sleep_for(std::chrono::milliseconds{m_delayMs});
        engine::MediaInfo info{};
        info.video.streamIndex = 0;
        info.video.codec = "h264";
        auto source{std::make_shared<MockPushSource>(info, m_live, !m_live)};
        if (!m_live)
            m_sourceCapabilities = false;
        out = std::move(source);
        return base::Status::Ok();
    }
    std::atomic<std::size_t> m_count{0};
    std::size_t m_delayMs{40};
    bool m_live{true};
    bool m_sourceCapabilities{true};
};
}
#endif // MYMEDIA_TESTS_LIBS_ENGINE_STAGE_C_TEST_HELPERS_H



