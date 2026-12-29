#include <unordered_map>
#include "common.h"

namespace mymedia::protocol
{
namespace
{
constexpr uint8_t kSetChunkSize{1};
constexpr uint32_t kReservedChunkBit{0x80000000U};
constexpr uint32_t kExtendedTime{0xffffff};
constexpr uint32_t kMinCsid{2};
constexpr uint32_t kCsidBase{64};
constexpr uint32_t kThreeBytes{kCsidBase + 256};
constexpr uint32_t kMaxCsid{kCsidBase + 65535};
constexpr unsigned kFormatShift{6};
constexpr unsigned kCsidMask{0x3f};
constexpr unsigned kContinuation{3};
constexpr std::size_t kMaxStreams{1024};
constexpr std::size_t kHeaderSizes[]{11, 7, 3, 0};

void basicHeader(Bytes& out, unsigned fmt, uint32_t csid)
{
    const uint8_t prefix{static_cast<uint8_t>(fmt << kFormatShift)};
    if (csid < kCsidBase)
        out.push_back(static_cast<uint8_t>(prefix | csid));
    else
    {
        out.push_back(static_cast<uint8_t>(prefix | (csid >= kThreeBytes)));
        out.push_back(static_cast<uint8_t>(csid - kCsidBase));
        if (csid >= kThreeBytes)
            out.push_back(static_cast<uint8_t>((csid - kCsidBase) >> 8));
    }
}
struct Channel
{
    RtmpMessage m_message{};
    uint32_t m_length{};
    uint32_t m_delta{};
    bool m_wasAbsolute{false};
    bool m_extended{};
    bool m_valid{};
};
} // namespace

Status encodeChunkedMessage(const RtmpMessage& msg, uint32_t chunkSize, Bytes& out)
{
    if (msg.csid < kMinCsid || msg.csid > kMaxCsid || msg.payload.size() > kExtendedTime || !chunkSize || chunkSize > kMaxRtmpChunkSize)
        return invalid("Invalid RTMP message");
    out.clear();
    basicHeader(out, 0, msg.csid);
    put24(out, std::min(msg.timestamp, kExtendedTime));
    put24(out, static_cast<uint32_t>(msg.payload.size()));
    out.push_back(msg.messageTypeId);
    for (unsigned i{}; i < sizeof(uint32_t); ++i)
        out.push_back(static_cast<uint8_t>(msg.messageStreamId >> (8 * i)));
    std::size_t pos{};
    do
    {
        if (pos)
            basicHeader(out, kContinuation, msg.csid);
        if (msg.timestamp >= kExtendedTime)
            put32(out, msg.timestamp);
        const std::size_t end{std::min(pos + chunkSize, msg.payload.size())};
        out.insert(out.end(), msg.payload.begin() + pos, msg.payload.begin() + end);
        pos = end;
    }
    while (pos < msg.payload.size());
    return {};
}

struct RtmpChunkAssembler::Impl
{
    Impl(Callback callback, std::size_t limit) : m_callback{std::move(callback)}, m_limit{std::min(limit, kMaxRtmpMessageBytes)} {}

    Status header()
    {
        const uint8_t* p{m_header.data()};
        const unsigned fmt{static_cast<unsigned>(p[0]) >> kFormatShift};
        const unsigned code{p[0] & kCsidMask};
        const std::size_t basic{code == 0 ? 2U : code == 1 ? 3U
                                                           : 1U};
        const std::size_t count{basic + kHeaderSizes[fmt]};
        if (m_header.size() < count)
        {
            m_need = count;
            return {};
        }
        const uint32_t id{code >= kMinCsid ? code : kCsidBase + p[1] + (code == 1 ? uint32_t{p[2]} << 8 : 0U)};
        if (!m_channels.count(id) && m_channels.size() >= kMaxStreams)
            return tooLarge();
        Channel& ch{m_channels[id]};
        if (fmt && !ch.m_valid)
            return invalid("Missing RTMP chunk context");
        p += basic;
        const bool continuation{!ch.m_message.payload.empty()};
        if (continuation && fmt != kContinuation)
            return invalid("Interrupted RTMP message");
        const bool extended{fmt == kContinuation ? ch.m_extended : read24(p) == kExtendedTime};
        if (extended && m_header.size() < count + sizeof(uint32_t))
        {
            m_need = count + sizeof(uint32_t);
            return {};
        }
        if (!continuation)
        {
            if (fmt != kContinuation)
            {
                const uint32_t time{extended ? read32(m_header.data() + count) : read24(p)};
                ch.m_wasAbsolute = fmt == 0;
                ch.m_delta = ch.m_wasAbsolute ? 0U : time;
                ch.m_extended = extended;
                ch.m_message.timestamp = ch.m_wasAbsolute ? time : ch.m_message.timestamp + time;
                if (fmt < 2)
                {
                    ch.m_length = read24(p + 3);
                    ch.m_message.messageTypeId = p[6];
                }
                if (!fmt)
                    ch.m_message.messageStreamId = p[7] | (uint32_t{p[8]} << 8) | (uint32_t{p[9]} << 16) | (uint32_t{p[10]} << 24);
                ch.m_valid = true;
                ch.m_message.csid = id;
            }
            else if (extended)
            {
                // A fresh fmt 3 message inherits the previous timestamp mode.
                const uint32_t ext{read32(m_header.data() + count)};
                if (ch.m_wasAbsolute)
                    ch.m_message.timestamp = ext;
                else
                {
                    ch.m_delta = ext;
                    ch.m_message.timestamp += ext;
                }
            }
            else
                ch.m_message.timestamp += ch.m_delta;
            if (ch.m_length > m_limit - m_pending)
                return tooLarge();
            m_pending += ch.m_length;
        }
        m_channel = &ch;
        m_remaining = std::min<std::size_t>(m_chunkSize, ch.m_length - ch.m_message.payload.size());
        m_header.clear();
        m_need = 1;
        return {};
    }

    Status setInChunkSize(uint32_t size)
    {
        if (!size || (size & kReservedChunkBit) || size > kMaxRtmpChunkSize)
            return invalid("Invalid RTMP chunk size");
        m_chunkSize = size;
        return {};
    }

    Status feed(const uint8_t* data, std::size_t size)
    {
        while (size)
        {
            if (!m_channel)
            {
                const std::size_t n{std::min(size, m_need - m_header.size())};
                m_header.insert(m_header.end(), data, data + n);
                data += n;
                size -= n;
                if (m_header.size() < m_need)
                    continue;
                const Status status{header()};
                if (!status.ok())
                    return status;
                if (!m_channel)
                    continue;
            }
            Channel& ch{*m_channel};
            const std::size_t n{std::min(size, m_remaining)};
            Bytes& bytes{ch.m_message.payload};
            bytes.insert(bytes.end(), data, data + n);
            data += n;
            size -= n;
            m_remaining -= n;
            if (m_remaining)
                continue;
            m_channel = nullptr;
            if (bytes.size() == ch.m_length)
            {
                m_pending -= ch.m_length;
                RtmpMessage message{std::move(ch.m_message)};
                // Keep the previous header for compressed messages, release the body.
                ch.m_message = {message.csid, message.timestamp, message.messageTypeId, message.messageStreamId, {}};
                // Apply framing changes before parsing any more bytes in this feed.
                if (message.messageTypeId == kSetChunkSize)
                {
                    if (message.payload.size() != sizeof(uint32_t))
                        return invalid("Invalid RTMP chunk size length");
                    const Status status{setInChunkSize(read32(message.payload.data()))};
                    if (!status.ok())
                        return status;
                }
                if (m_callback)
                    m_callback(std::move(message));
            }
        }
        return {};
    }

    Callback m_callback;
    std::size_t m_limit;
    std::unordered_map<uint32_t, Channel> m_channels{};
    Channel* m_channel{};
    uint32_t m_chunkSize{kDefaultRtmpChunkSize};
    std::size_t m_remaining{};
    std::size_t m_pending{};
    std::size_t m_need{1};
    Bytes m_header{};
};

RtmpChunkAssembler::RtmpChunkAssembler(Callback callback, std::size_t limit) : m_impl{std::make_unique<Impl>(std::move(callback), limit)} {}
RtmpChunkAssembler::~RtmpChunkAssembler() = default;
Status RtmpChunkAssembler::feed(const uint8_t* data, std::size_t size)
{
    if (!data && size)
        return invalid("Null RTMP input");
    const Status status{m_impl->feed(data, size)};
    if (!status.ok())
        reset();
    return status;
}
void RtmpChunkAssembler::reset()
{
    *m_impl = Impl{std::move(m_impl->m_callback), m_impl->m_limit};
}
Status RtmpChunkAssembler::setInChunkSize(uint32_t size)
{
    return m_impl->setInChunkSize(size);
}
Status RtmpChunkAssembler::encodeChunkedMessage(const RtmpMessage& message, uint32_t size, Bytes& out)
{
    return protocol::encodeChunkedMessage(message, size, out);
}
} // namespace mymedia::protocol
