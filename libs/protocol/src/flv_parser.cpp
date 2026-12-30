#include "common.h"
#include "sps_parser.h"

namespace mymedia::protocol
{
namespace
{

constexpr View kSignature{"FLV"};
constexpr std::size_t kFileHeader{9};
constexpr std::size_t kPreviousSize{4};
constexpr std::size_t kTagHeader{11};
constexpr std::size_t kVideoHeader{5};
constexpr std::size_t kAacHeader{2};
constexpr uint8_t kAvc{7};
constexpr uint8_t kHevc{12};
constexpr uint8_t kAac{10};
constexpr uint8_t kExtended{0x80};
constexpr uint32_t kHvc1{0x68766331U};
constexpr std::size_t kCtsSize{3};
constexpr uint8_t kSequence{0};
constexpr uint8_t kCoded{1};
constexpr uint8_t kCodedX{3};
constexpr uint8_t kKey{1};
constexpr uint8_t kDisposable{3};
constexpr uint32_t kSignBit{0x800000};
constexpr int32_t kCtsRange{0x1000000};
} // namespace

struct FlvStreamParser::Impl
{
    Impl(FlvParserCallbacks callbacks, std::size_t limit) : m_callbacks{std::move(callbacks)}, m_limit{std::min(kMaxFlvTagBytes, limit)} {}
    void config()
    {
        if (m_configured && m_info.sameStreamConfiguration(m_emittedInfo))
            return;
        ++m_epoch;
        m_emittedInfo = m_info;
        m_configured = true;
        if (m_callbacks.onConfig)
            m_callbacks.onConfig(m_info, m_epoch);
    }

    Status tag(uint8_t kind, uint32_t timestamp, const uint8_t* p, std::size_t size)
    {
        if (size > m_limit || (!p && size))
            return invalid("Invalid FLV tag");
        if (kind != kFlvVideo && kind != kFlvAudio)
            return {};
        if (!size)
            return invalid("Empty FLV media tag");
        const double dts{timestamp / kMillisPerSecond};
        engine::MediaPacket packet{};
        if (kind == kFlvAudio)
        {
            if ((p[0] >> 4) != kAac)
                return {};
            if (size <= kAacHeader)
                return invalid("Truncated AAC tag");
            if (p[1] == kSequence)
            {
                if (!configureAac(m_info.audio, Bytes(p + kAacHeader, p + size)))
                    return invalid("Invalid AAC configuration");
                config();
                return {};
            }
            if (p[1] != kCoded)
                return {};
            packet = makePacket(Bytes(p + kAacHeader, p + size), engine::MediaType::Audio, dts, dts, m_epoch, true);
            if (m_info.audio.sampleRate > 0)
                packet.durationSec = double(kAacSamples) / m_info.audio.sampleRate;
        }
        else
        {
            const bool enhanced{(p[0] & kExtended) != 0};
            const unsigned code{p[0] & 0x0fU};
            if (!enhanced && code != kAvc && code != kHevc)
                return {};
            if (size < kVideoHeader)
                return invalid("Truncated FLV video tag");
            if (enhanced && read32(p + 1) != kHvc1)
                return {}; // hvc1
            const unsigned type{enhanced ? code : p[1]};
            const unsigned frame{(p[0] >> 4) & 7U};
            if (type == kSequence)
            {
                if (size == kVideoHeader)
                    return invalid("Empty FLV video configuration");
                m_info.video = {kVideoIndex, 0, 0, 0.0, enhanced || code == kHevc ? "hevc" : "h264", Bytes(p + kVideoHeader, p + size)};
                if (m_info.video.codec == "h264")
                    populateVideoInfoFromAvcc(m_info.video.extradata, m_info.video);
                else
                    populateVideoInfoFromHvcc(m_info.video.extradata, m_info.video);
                config();
                return {};
            }
            if (type != kCoded && !(enhanced && type == kCodedX))
                return {};
            std::size_t offset{kVideoHeader};
            int32_t cts{};
            if (type == kCoded)
            {
                if (enhanced)
                    offset += kCtsSize;
                if (size < offset)
                    return invalid("Missing video composition time");
                cts = static_cast<int32_t>(read24(p + offset - kCtsSize));
                if (cts & kSignBit)
                    cts -= kCtsRange;
            }
            if (size <= offset)
                return invalid("Empty video frame");
            const double pts{(static_cast<int64_t>(timestamp) + cts) / kMillisPerSecond};
            packet = makePacket(Bytes(p + offset, p + size), engine::MediaType::Video, pts, dts, m_epoch, frame == kKey);
            packet.isDiscardable = frame == kDisposable;
        }
        if (m_callbacks.onPacket)
            m_callbacks.onPacket(std::move(packet));
        return {};
    }

    enum class Stage
    {
        Header,
        Extension,
        Tag,
        Payload
    };
    Status consume()
    {
        const uint8_t* p{m_buffer.data()};
        switch (m_stage)
        {
        case Stage::Header:
        {
            if (p[kSignature.size()] != 1)
                return invalid("Invalid FLV version");
            const uint32_t offset{read32(p + 5)};
            if (offset < kFileHeader || offset > m_limit)
                return invalid("Invalid FLV data offset");
            m_need = offset - kFileHeader + kPreviousSize;
            m_stage = Stage::Extension;
            break;
        }
        case Stage::Extension:
            m_stage = Stage::Tag;
            m_need = kTagHeader;
            break;
        case Stage::Tag:
            m_kind = p[0];
            m_timestamp = read24(p + 4) | (uint32_t{p[7]} << 24);
            m_need = read24(p + 1);
            if (m_need > m_limit)
                return invalid("Oversized FLV tag");
            m_need += kPreviousSize;
            m_stage = Stage::Payload;
            break;
        case Stage::Payload:
        {
            const std::size_t size{m_need - kPreviousSize};
            const uint32_t previous{read32(p + size)};
            if (previous && previous != size + kTagHeader)
                return invalid("Invalid FLV previous tag size");
            m_need = kTagHeader;
            m_stage = Stage::Tag;
            return tag(m_kind, m_timestamp, p, size);
        }
        }
        return {};
    }
    FlvParserCallbacks m_callbacks;
    std::size_t m_limit;
    Stage m_stage{Stage::Header};
    std::size_t m_need{kFileHeader};
    Bytes m_buffer{};
    uint8_t m_kind{};
    uint32_t m_timestamp{};
    engine::MediaInfo m_info{};
    engine::MediaInfo m_emittedInfo{};
    uint64_t m_epoch{};
    bool m_configured{};
};
FlvStreamParser::FlvStreamParser(FlvParserCallbacks callbacks, std::size_t limit) : m_impl{std::make_unique<Impl>(std::move(callbacks), limit)} {}
FlvStreamParser::~FlvStreamParser() = default;
Status FlvStreamParser::feed(const uint8_t* data, std::size_t size)
{
    if (!data && size)
        return invalid("Null FLV input");
    while (size)
    {
        const std::size_t count{std::min(size, m_impl->m_need - m_impl->m_buffer.size())};
        m_impl->m_buffer.insert(m_impl->m_buffer.end(), data, data + count);
        if (m_impl->m_stage == Impl::Stage::Header)
        {
            const std::size_t prefix{std::min(kSignature.size(), m_impl->m_buffer.size())};
            if (!std::equal(kSignature.begin(), kSignature.begin() + prefix, m_impl->m_buffer.begin()))
            {
                reset();
                return invalid("Invalid FLV signature");
            }
        }
        data += count;
        size -= count;
        if (m_impl->m_buffer.size() == m_impl->m_need)
        {
            const Status status{m_impl->consume()};
            m_impl->m_buffer.clear();
            if (!status.ok())
            {
                reset();
                return status;
            }
        }
    }
    return {};
}
Status FlvStreamParser::feedTagPayload(uint8_t kind, uint32_t timestamp, const uint8_t* p, std::size_t size)
{
    return m_impl->tag(kind, timestamp, p, size);
}
void FlvStreamParser::reset()
{
    *m_impl = Impl{std::move(m_impl->m_callbacks), m_impl->m_limit};
}
bool FlvStreamParser::atTagBoundary() const noexcept
{
    return m_impl->m_buffer.empty() && m_impl->m_stage == Impl::Stage::Tag;
}
engine::MediaInfo FlvStreamParser::mediaInfo() const
{
    return m_impl->m_info;
}
uint64_t FlvStreamParser::configEpoch() const noexcept
{
    return m_impl->m_epoch;
}
} // namespace mymedia::protocol
