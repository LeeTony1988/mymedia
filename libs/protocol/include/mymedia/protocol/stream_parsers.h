#ifndef MYMEDIA_PROTOCOL_STREAM_PARSERS_H
#define MYMEDIA_PROTOCOL_STREAM_PARSERS_H

#include <mymedia/engine/media_packet.h>
#include <mymedia/protocol/protocol_types.h>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace mymedia::protocol
{
inline constexpr std::size_t kMaxFlvTagBytes{16U * 1024U * 1024U};
inline constexpr std::size_t kMaxAmf0Depth{16};
inline constexpr uint32_t kDefaultRtmpChunkSize{128};
inline constexpr uint32_t kMaxRtmpChunkSize{16U * 1024U * 1024U};
inline constexpr std::size_t kMaxRtmpMessageBytes{16U * 1024U * 1024U};
inline constexpr std::size_t kTsPacketSize{188};
inline constexpr uint32_t kVideoClockRate{90000};
inline constexpr unsigned kDefaultAuSizeLength{13};
inline constexpr unsigned kDefaultAuIndexLength{3};

struct StreamParserCallbacks
{
    std::function<void(const engine::MediaInfo&, uint64_t)> onConfig{};
    std::function<void(engine::MediaPacket)> onPacket{};
};
using FlvParserCallbacks = StreamParserCallbacks;

class MYMEDIA_PROTOCOL_API FlvStreamParser
{
public:
    explicit FlvStreamParser(FlvParserCallbacks callbacks = {}, std::size_t maxTagBytes = kMaxFlvTagBytes);
    ~FlvStreamParser();
    base::Status feed(const uint8_t* data, std::size_t size);
    base::Status feedTagPayload(uint8_t tagType, uint32_t timestampMs, const uint8_t* data, std::size_t size);
    void reset();
    bool atTagBoundary() const noexcept;
    engine::MediaInfo mediaInfo() const;
    uint64_t configEpoch() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

enum class Amf0Type
{
    Number,
    Boolean,
    String,
    Object,
    Null,
    EcmaArray
};
struct MYMEDIA_PROTOCOL_API Amf0Value
{
    using Type = Amf0Type;
    using Properties = std::vector<std::pair<std::string, Amf0Value>>;
    Type type{Type::Null};
    double number{};
    bool boolean{};
    std::string string{};
    Properties object{};

    static Amf0Value makeNumber(double value);
    static Amf0Value makeBoolean(bool value);
    static Amf0Value makeString(std::string value);
    static Amf0Value makeNull();
    static Amf0Value makeObject(Properties values = {});
    static Amf0Value makeEcmaArray(Properties values = {});
    const Amf0Value* find(const std::string& name) const;
};

class MYMEDIA_PROTOCOL_API Amf0Codec
{
public:
    static base::Status encode(const std::vector<Amf0Value>& values, std::vector<uint8_t>& out);
    static base::Status decode(const uint8_t* data, std::size_t size, std::vector<Amf0Value>& out);
};

struct RtmpMessage
{
    uint32_t csid{};
    uint32_t timestamp{};
    uint8_t messageTypeId{};
    uint32_t messageStreamId{};
    std::vector<uint8_t> payload{};
};

class MYMEDIA_PROTOCOL_API RtmpChunkAssembler
{
public:
    using Callback = std::function<void(RtmpMessage)>;
    explicit RtmpChunkAssembler(Callback callback = {}, std::size_t maxMessageBytes = kMaxRtmpMessageBytes);
    ~RtmpChunkAssembler();
    base::Status feed(const uint8_t* data, std::size_t size);
    base::Status setInChunkSize(uint32_t size);
    void reset();
    static base::Status encodeChunkedMessage(const RtmpMessage& message, uint32_t chunkSize, std::vector<uint8_t>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

MYMEDIA_PROTOCOL_API base::Status encodeChunkedMessage(const RtmpMessage& message, uint32_t chunkSize, std::vector<uint8_t>& out);

struct RtspTrackInfo
{
    engine::MediaType mediaType{engine::MediaType::Unknown};
    int payloadType{-1};
    std::string codec{};
    uint32_t clockRate{kVideoClockRate};
    int channels{};
    std::string control{};
    std::vector<uint8_t> extradata{};
    unsigned sizeLength{kDefaultAuSizeLength};
    unsigned indexLength{kDefaultAuIndexLength};
    unsigned indexDeltaLength{kDefaultAuIndexLength};
    bool isMp2t{};
};
struct RtspSdpInfo
{
    std::vector<RtspTrackInfo> tracks{};
    engine::MediaInfo mediaInfo{};
    std::string control{};
};
MYMEDIA_PROTOCOL_API base::Status parseRtspSdp(const std::string& sdp, RtspSdpInfo& out);

class MYMEDIA_PROTOCOL_API RtspSdpParser
{
public:
    static base::Status parse(const std::string& sdp, RtspSdpInfo& out);
};

class MYMEDIA_PROTOCOL_API RtpDepacketizer
{
public:
    RtpDepacketizer(RtspTrackInfo track, StreamParserCallbacks callbacks, std::size_t maxBufferBytes = kDefaultMaxRecvBufferBytes);
    ~RtpDepacketizer();
    base::Status feed(const uint8_t* data, std::size_t size);
    base::Status flush();
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

class MYMEDIA_PROTOCOL_API MpegTsDemuxer
{
public:
    explicit MpegTsDemuxer(StreamParserCallbacks callbacks = {}, std::size_t maxBufferBytes = kDefaultMaxRecvBufferBytes);
    ~MpegTsDemuxer();
    base::Status feed(const uint8_t* data, std::size_t size);
    base::Status flush();
    void reset();
    engine::MediaInfo mediaInfo() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_STREAM_PARSERS_H
