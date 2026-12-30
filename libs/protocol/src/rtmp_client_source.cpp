#include <mymedia/protocol/rtmp_client_source.h>
#include <random>
#include "client_internal.h"

namespace mymedia::protocol
{
RtmpClientSource::RtmpClientSource(std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : AsyncClientSource{ProtocolType::Rtmp, std::move(pool), policy} {}
RtmpClientSource::RtmpClientSource(const std::string& url, std::shared_ptr<IoContextPool> pool, ReconnectPolicy policy)
    : RtmpClientSource{std::move(pool), policy}
{
    open(url);
}
RtmpClientSource::RtmpClientSource(std::shared_ptr<IoContextPool> pool, const std::string& url, ReconnectPolicy policy)
    : RtmpClientSource{url, std::move(pool), policy} {}
namespace
{
constexpr std::size_t kHandshakeBlock{1536};
constexpr std::size_t kHandshakeBytes{1 + 2 * kHandshakeBlock};
constexpr std::size_t kRandomStart{9};
constexpr uint8_t kVersion{3};
constexpr uint8_t kChunkSize{1};
constexpr uint8_t kAck{3};
constexpr uint8_t kUserControl{4};
constexpr uint8_t kWindow{5};
constexpr uint8_t kBandwidth{6};
constexpr uint8_t kRtmpAggregateMessageType{22U};
constexpr uint16_t kUserControlStreamEof{1U};
constexpr std::size_t kAggregateHeaderBytes{11U};
constexpr std::size_t kBackPointerBytes{sizeof(uint32_t)};
constexpr std::size_t kAggregateOverhead{kAggregateHeaderBytes + kBackPointerBytes};
constexpr std::size_t kDataSizeOffset{1U};
constexpr std::size_t kTimestampOffset{4U};
constexpr std::size_t kTimestampExtOffset{7U};
constexpr unsigned kTimestampExtShift{24U};
constexpr uint8_t kAmf3{17};
constexpr uint8_t kAmf0{20};
constexpr uint8_t kDataAmf0{18};
constexpr uint8_t kDataAmf3{15};
constexpr uint16_t kPing{6};
constexpr uint16_t kPong{7};
constexpr uint32_t kControlChannel{2};
constexpr uint32_t kCommandChannel{3};
constexpr uint32_t kStreamChannel{8};
constexpr uint32_t kWriteChunk{4096};
constexpr double kConnectId{1};
constexpr double kCreateId{2};
constexpr double kPlayId{0};
constexpr double kLiveStart{-1};
using Value = Amf0Value;

class Rtmp final : public WireProtocol
{
public:
    explicit Rtmp(Transport& transport)
        : WireProtocol{transport},
          m_flv{transport.callbacks(), transport.limit()},
          m_chunks{[this](RtmpMessage msg) { receive(std::move(msg)); }, transport.limit()} {}

    Status start() override
    {
        if (m_transport.limit() < kHandshakeBytes)
            return tooLarge();
        Bytes bytes(1 + kHandshakeBlock);
        bytes.front() = kVersion;
        std::minstd_rand random{static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count())};
        for (std::size_t i{kRandomStart}; i < bytes.size(); ++i)
            bytes[i] = static_cast<uint8_t>(random());
        return m_transport.send(std::move(bytes));
    }
    Status feed(const uint8_t* data, std::size_t size) override
    {
        if (!data || !size)
            return {};
        if (!m_ready)
        {
            const std::size_t n{std::min(kHandshakeBytes - m_handshake.size(), size)};
            m_handshake.insert(m_handshake.end(), data, data + n);
            data += n;
            size -= n;
            if (m_handshake.front() != kVersion)
                return invalid("Invalid RTMP server version");
            if (!m_c2 && m_handshake.size() >= 1 + kHandshakeBlock)
            {
                const Status status{m_transport.send(Bytes(m_handshake.begin() + 1, m_handshake.begin() + 1 + kHandshakeBlock))};
                if (!status.ok())
                    return status;
                m_c2 = true;
            }
            if (m_handshake.size() != kHandshakeBytes)
                return {};
            m_ready = true;
            m_handshake.clear();
            const Status status{connect()};
            if (!status.ok())
                return status;
        }
        m_received += size;
        const Status status{m_chunks.feed(data, size)};
        if (!status.ok())
            return status;
        if (!m_status.ok())
            return m_status;
        if (m_window && m_received - m_acked >= m_window)
        {
            m_acked = m_received;
            return control(kAck, static_cast<uint32_t>(m_received));
        }
        return {};
    }

private:
    Status send(RtmpMessage msg)
    {
        Bytes data{};
        const Status status{encodeChunkedMessage(msg, m_chunkSize, data)};
        if (!status.ok())
            return status;
        return m_transport.send(std::move(data));
    }
    Status control(uint8_t kind, uint32_t value)
    {
        Bytes body{};
        put32(body, value);
        return send({kControlChannel, 0, kind, 0, std::move(body)});
    }
    Status command(std::vector<Value> values, uint32_t stream = 0)
    {
        Bytes data{};
        const Status status{Amf0Codec::encode(values, data)};
        if (!status.ok())
            return status;
        return send({stream ? kStreamChannel : kCommandChannel, 0, kAmf0, stream, std::move(data)});
    }
    Status connect()
    {
        const Status status{control(kChunkSize, kWriteChunk)};
        if (!status.ok())
            return status;
        m_chunkSize = kWriteChunk;
        const ParsedUrl& url{m_transport.url()};
        const std::string tcUrl{"rtmp://" + authority(url) + "/" + url.rtmpApp};
        return command({Value::makeString("connect"), Value::makeNumber(kConnectId), Value::makeObject({{"app", Value::makeString(url.rtmpApp)}, {"tcUrl", Value::makeString(tcUrl)}, {"objectEncoding", Value::makeNumber(0)}, {"fpad", Value::makeBoolean(false)}})});
    }
    Status result(const Bytes& payload, bool amf3)
    {
        if (payload.empty())
            return invalid("Empty RTMP command");
        std::vector<Value> args{};
        const Status status{Amf0Codec::decode(payload.data() + amf3, payload.size() - amf3, args)};
        if (!status.ok())
            return status;
        if (args.size() < 2 || args[0].type != Amf0Type::String)
            return invalid("Malformed RTMP command");
        if (args[0].string == "_error")
            return Status::Error(ErrorCode::OpenFailed, "RTMP command rejected");
        if (args[0].string == "onStatus")
        {
            const Value* level{args.back().find("level")};
            if (level && level->string == "error")
                return Status::Error(ErrorCode::OpenFailed, "RTMP playback failed");
            const Value* code{args.back().find("code")};
            if (code && (code->string == "NetStream.Play.Stop" || code->string == "NetStream.Play.UnpublishNotify" || code->string == "NetStream.Play.Complete"))
                return Status::Error(ErrorCode::EndOfFile, "RTMP stream ended");
        }
        if (args[0].string != "_result" || args[1].type != Amf0Type::Number)
            return {};
        if (args[1].number == kConnectId)
            return command({Value::makeString("createStream"), Value::makeNumber(kCreateId), Value::makeNull()});
        if (args[1].number != kCreateId)
            return {};
        const double id{args.back().number};
        if (args.size() < 3 || args.back().type != Amf0Type::Number || !std::isfinite(id) || id < 1 || id > std::numeric_limits<uint32_t>::max() || std::floor(id) != id)
            return invalid("Invalid RTMP stream id");
        return command({Value::makeString("play"), Value::makeNumber(kPlayId), Value::makeNull(), Value::makeString(m_transport.url().rtmpStream), Value::makeNumber(kLiveStart)}, static_cast<uint32_t>(id));
    }
    void receive(RtmpMessage msg)
    {
        if (m_status.ok())
            m_status = message(std::move(msg));
    }

    Status aggregate(const RtmpMessage& msg)
    {
        const Bytes& body{msg.payload};
        if (body.empty())
            return invalid("Empty RTMP aggregate message");
        uint32_t baseTimestamp{};
        std::size_t offset{};
        while (offset < body.size())
        {
            const std::size_t remaining{body.size() - offset};
            if (remaining < kAggregateOverhead)
                return invalid("Malformed RTMP aggregate header");
            const uint8_t* header{body.data() + offset};
            if (header[0] == kRtmpAggregateMessageType)
                return invalid("Nested RTMP aggregate message");
            const std::size_t payloadSize{read24(header + kDataSizeOffset)};
            if (payloadSize > remaining - kAggregateOverhead)
                return invalid("Malformed RTMP aggregate payload");
            const uint32_t timestamp{read24(header + kTimestampOffset)
                | (uint32_t{header[kTimestampExtOffset]} << kTimestampExtShift)};
            if (!offset)
                baseTimestamp = timestamp;
            const uint32_t effective{msg.timestamp + (std::max(timestamp, baseTimestamp) - baseTimestamp)};
            // Aggregate payloads are FLV tags, never transport commands.
            const Status status{m_flv.feedTagPayload(header[0], effective, header + kAggregateHeaderBytes, payloadSize)};
            if (!status.ok())
                return status;
            offset += kAggregateOverhead + payloadSize;
        }
        return {};
    }

    Status message(const RtmpMessage& msg)
    {
        const Bytes& body{msg.payload};
        const uint8_t kind{msg.messageTypeId};
        if (body.size() > m_transport.limit())
            return tooLarge();
        if (kind == kRtmpAggregateMessageType)
            return aggregate(msg);
        if (kind == kFlvVideo || kind == kFlvAudio || kind == kDataAmf0)
            return m_flv.feedTagPayload(kind, msg.timestamp, body.data(), body.size());
        if (kind == kDataAmf3)
            return {};
        if (kind == kAmf0 || kind == kAmf3)
            return result(body, kind == kAmf3);
        if (kind == kWindow || kind == kBandwidth)
        {
            if (body.size() < sizeof(uint32_t))
                return invalid("Short RTMP control");
            const uint32_t value{read32(body.data())};
            if (kind == kWindow)
                m_window = value;
            else
                return control(kWindow, value);
        }
        if (kind == kUserControl && body.size() >= sizeof(uint16_t) + sizeof(uint32_t) && read16(body.data()) == kPing)
        {
            Bytes pong{};
            put16(pong, kPong);
            put32(pong, read32(body.data() + sizeof(uint16_t)));
            return send({kControlChannel, 0, kUserControl, 0, std::move(pong)});
        }
        if (kind == kUserControl && body.size() >= sizeof(uint16_t) + sizeof(uint32_t) && read16(body.data()) == kUserControlStreamEof)
            return Status::Error(ErrorCode::EndOfFile, "RTMP stream ended");
        return {};
    }
    FlvStreamParser m_flv;
    RtmpChunkAssembler m_chunks;
    Status m_status{};
    bool m_ready{}, m_c2{};
    uint32_t m_chunkSize{kDefaultRtmpChunkSize};
    uint32_t m_window{};
    uint64_t m_received{}, m_acked{};
    Bytes m_handshake{};
};
} // namespace
std::unique_ptr<WireProtocol> rtmpProtocol(Transport& transport)
{
    return std::make_unique<Rtmp>(transport);
}
} // namespace mymedia::protocol
