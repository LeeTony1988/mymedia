#include "common.h"
#include "sps_parser.h"

namespace mymedia::protocol
{
namespace
{
constexpr unsigned kAvcSps{7};
constexpr unsigned kAvcPps{8};
constexpr unsigned kHevcVps{32};
constexpr unsigned kHevcPps{34};
constexpr std::size_t kMaxParameterBytes{65536};
constexpr std::size_t kParameterSlots{3};
constexpr int kMp2tPayload{33};
constexpr int kMaxPayloadType{127};
constexpr unsigned kMaxHeaderField{32};
constexpr uint32_t kMaxAudioRate{768000};
constexpr std::size_t kMaxTracks{16};
constexpr View kBase64{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
constexpr unsigned kHexRadix{16};
constexpr unsigned kBitsPerByte{8};
constexpr unsigned kBitsPerSymbol{6};
constexpr unsigned kVersion{2};
constexpr std::size_t kRtpHeader{12};
constexpr std::size_t kExtensionHeader{4};
constexpr uint8_t kExtension{0x10};
constexpr uint8_t kPadding{0x20};
constexpr uint8_t kFuStart{0x80};
constexpr uint8_t kFuEnd{0x40};
constexpr uint8_t kAvcFu{28};
constexpr uint8_t kHevcFu{49};
constexpr uint8_t kAvcStap{24};
constexpr uint8_t kHevcAp{48};
constexpr uint8_t kHevcHeaderMask{0x81};
constexpr uint8_t kAvcHeaderMask{0xe0};

bool appendParameterSet(View input, Bytes& output)
{
    const std::size_t start{output.size()};
    output.insert(output.end(), kStartCode.begin(), kStartCode.end());
    unsigned pending{}, bits{};
    while (!input.empty() && input.back() == '=')
        input.remove_suffix(1);
    for (char c : input)
    {
        const std::size_t symbol{kBase64.find(c)};
        if (symbol == View::npos)
            return false;
        pending = (pending << kBitsPerSymbol) | static_cast<unsigned>(symbol);
        bits += kBitsPerSymbol;
        if (bits >= kBitsPerByte)
        {
            bits -= kBitsPerByte;
            output.push_back(static_cast<uint8_t>(pending >> bits));
        }
    }
    return bits < kBitsPerSymbol && output.size() > start + kStartCode.size();
}

bool parameters(View text, RtspTrackInfo& track)
{
    while (!text.empty())
    {
        View field{trim(take(text, ';'))};
        const std::string name{lower(trim(take(field, '=')))};
        field = trim(field);
        if (name == "sprop-parameter-sets" || name == "sprop-vps" || name == "sprop-sps" || name == "sprop-pps")
        {
            do
            {
                if (!appendParameterSet(trim(take(field, ',')), track.extradata))
                    return false;
            }
            while (!field.empty());
        }
        else if (name == "config")
        {
            if (field.empty() || field.size() % 2)
                return false;
            while (!field.empty())
            {
                uint8_t byte{};
                if (!parseInteger(field.substr(0, 2), byte, kHexRadix))
                    return false;
                track.extradata.push_back(byte);
                field.remove_prefix(2);
            }
        }
        else
        {
            unsigned* length{};
            if (name == "sizelength")
                length = &track.sizeLength;
            else if (name == "indexlength")
                length = &track.indexLength;
            else if (name == "indexdeltalength")
                length = &track.indexDeltaLength;
            if (length && (!parseInteger(field, *length) || *length > kMaxHeaderField))
                return false;
        }
    }
    return true;
}

View word(View& text)
{
    text = trim(text);
    const View token{text.substr(0, text.find_first_of(" \t"))};
    text.remove_prefix(token.size());
    return token;
}
} // namespace

Status parseRtspSdp(const std::string& sdp, RtspSdpInfo& out)
{
    out = {};
    if (sdp.size() > kDefaultMaxRecvBufferBytes)
        return tooLarge();
    RtspSdpInfo info{};
    View input{sdp};
    RtspTrackInfo* current{};
    bool session{true};
    while (!input.empty())
    {
        View line{take(input, '\n')};
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.substr(0, 2) == "m=")
        {
            session = false;
            current = nullptr;
            line.remove_prefix(2);
            const View kind{word(line)};
            if (kind != "video" && kind != "audio")
                continue;
            if (info.tracks.size() >= kMaxTracks)
                return tooLarge();
            current = &info.tracks.emplace_back();
            current->mediaType = kind == "video" ? engine::MediaType::Video : engine::MediaType::Audio;
            word(line);
            word(line);
            if (!parseInteger(word(line), current->payloadType) || current->payloadType < 0 || current->payloadType > kMaxPayloadType)
                return invalid("Invalid SDP payload type");
            if (current->payloadType == kMp2tPayload)
            {
                current->codec = "mp2t";
                current->isMp2t = true;
            }
            continue;
        }
        if (line.substr(0, 2) != "a=")
            continue;
        line.remove_prefix(2);
        const std::string attribute{lower(take(line, ':'))};
        if (attribute == "control")
        {
            if (!validControlField(line))
                return invalid("Invalid SDP control field");
            if (current)
                current->control = line;
            else if (session)
                info.control = line;
            continue;
        }
        if (!current || (attribute != "rtpmap" && attribute != "fmtp"))
            continue;
        int payload{};
        if (!parseInteger(word(line), payload) || payload != current->payloadType)
            continue;
        line = trim(line);
        if (attribute == "fmtp")
        {
            if (!parameters(line, *current))
                return invalid("Invalid SDP format parameters");
            continue;
        }
        std::string codec{lower(take(line, '/'))};
        if (codec == "h265")
            codec = "hevc";
        if (codec == "mpeg4-generic")
            codec = "aac";
        current->codec = std::move(codec);
        current->isMp2t = current->payloadType == kMp2tPayload || current->codec == "mp2t";
        if (!parseInteger(take(line, '/'), current->clockRate) || !current->clockRate)
            return invalid("Invalid RTP clock");
        if (current->mediaType == engine::MediaType::Audio)
        {
            current->channels = 1;
            if (current->clockRate > kMaxAudioRate || (!line.empty() && (!parseInteger(line, current->channels)
                || current->channels <= 0 || static_cast<unsigned>(current->channels) > kMaxAudioChannels)))
                return invalid("Invalid audio format");
        }
    }
    std::vector<RtspTrackInfo>& tracks{info.tracks};
    tracks.erase(std::remove_if(tracks.begin(), tracks.end(), [](const RtspTrackInfo& t) {
        return !t.isMp2t && (t.mediaType == engine::MediaType::Video ? t.codec != "h264" && t.codec != "hevc" : t.codec != "aac");
    }),
        tracks.end());
    for (const RtspTrackInfo& t : tracks)
    {
        if (t.isMp2t)
            continue;
        if (t.mediaType == engine::MediaType::Video)
        {
            info.mediaInfo.video = {kVideoIndex, 0, 0, 0.0, t.codec, t.extradata};
            if (t.codec == "h264")
                populateVideoInfoFromAnnexB(t.extradata, false, info.mediaInfo.video);
            else if (t.codec == "hevc")
                populateVideoInfoFromAnnexB(t.extradata, true, info.mediaInfo.video);
        }
        else
            info.mediaInfo.audio = {kAudioIndex, static_cast<int>(t.clockRate), t.channels, t.codec, t.extradata};
    }
    if (tracks.empty())
        return Status::Error(ErrorCode::StreamNotFound, "No supported SDP tracks");
    out = std::move(info);
    return {};
}
Status RtspSdpParser::parse(const std::string& sdp, RtspSdpInfo& out)
{
    return parseRtspSdp(sdp, out);
}

struct RtpDepacketizer::Impl
{
    Impl(RtspTrackInfo track, StreamParserCallbacks callbacks, std::size_t limit) : m_track{std::move(track)}, m_callbacks{std::move(callbacks)}, m_limit{limit}
    {
        if (m_track.isMp2t || m_track.payloadType == kMp2tPayload || m_track.codec == "mp2t")
            m_ts = std::make_unique<MpegTsDemuxer>(m_callbacks, m_limit);
        else if (m_track.codec == "h264" || m_track.codec == "hevc" || m_track.codec == "h265")
        {
            m_hevc = m_track.codec == "hevc" || m_track.codec == "h265";
            m_info.video = {kVideoIndex, 0, 0, 0.0, m_hevc ? "hevc" : "h264", m_track.extradata};
            updateParameters(m_track.extradata, false);
        }
        else if (m_track.codec != "aac")
            m_supported = false;
    }

    // RTP parameter sets may arrive as individual packets, aggregates or
    // reconstructed FUs. Keep the other parameter sets when one changes.
    void updateParameters(const Bytes& annex, bool notify)
    {
        bool changed{};
        const unsigned first{m_hevc ? kHevcVps : kAvcSps};
        const unsigned last{m_hevc ? kHevcPps : kAvcPps};
        auto start{std::search(annex.begin(), annex.end(), kStartCode.begin(), kStartCode.end())};
        while (start != annex.end())
        {
            const auto begin{start + kStartCode.size()};
            start = std::search(begin, annex.end(), kStartCode.begin(), kStartCode.end());
            if (begin == start || static_cast<std::size_t>(start - begin) > kMaxParameterBytes)
                continue;
            const unsigned type{nalType(*begin, m_hevc)};
            if (type < first || type > last)
                continue;
            Bytes& saved{m_parameters[type - first]};
            if (!std::equal(saved.begin(), saved.end(), begin, start))
            {
                saved.assign(begin, start);
                changed = true;
            }
        }
        if (!changed)
            return;
        Bytes& extra{m_info.video.extradata};
        extra.clear();
        for (const Bytes& parameter : m_parameters)
        {
            if (parameter.empty())
                continue;
            extra.insert(extra.end(), kStartCode.begin(), kStartCode.end());
            extra.insert(extra.end(), parameter.begin(), parameter.end());
        }
        populateVideoInfoFromAnnexB(extra, m_hevc, m_info.video);
        if (notify && m_info.video.width && m_info.video.height)
        {
            ++m_videoEpoch;
            if (m_callbacks.onConfig)
                m_callbacks.onConfig(m_info, m_videoEpoch);
        }
    }

    void video(Bytes payload, double pts, bool key, bool discardable)
    {
        updateParameters(payload, true);
        engine::MediaPacket packet{makePacket(std::move(payload), engine::MediaType::Video, pts, pts, m_videoEpoch, key)};
        packet.isDiscardable = discardable;
        if (m_callbacks.onPacket)
            m_callbacks.onPacket(std::move(packet));
    }

    Status audio(const uint8_t* p, std::size_t size, double pts)
    {
        if (size < sizeof(uint16_t) || !m_track.sizeLength || m_track.sizeLength > kMaxHeaderField
            || m_track.indexLength > kMaxHeaderField || m_track.indexDeltaLength > kMaxHeaderField)
            return invalid("Invalid AAC AU header");
        const unsigned bits{read16(p)};
        p += sizeof(uint16_t);
        size -= sizeof(uint16_t);
        const unsigned headerSize{(bits + kBitsPerByte - 1) / kBitsPerByte};
        if (!bits || headerSize > size)
            return invalid("Truncated AU headers");
        std::size_t offset{headerSize};
        unsigned index{};
        for (unsigned pos{}; pos < bits; ++index)
        {
            const unsigned skip{index ? m_track.indexDeltaLength : m_track.indexLength};
            if (bits - pos < m_track.sizeLength + skip)
                return invalid("Truncated AU header");
            uint32_t length{};
            for (unsigned i{}; i < m_track.sizeLength; ++i, ++pos)
                length = (length << 1) | ((p[pos / kBitsPerByte] >> (kBitsPerByte - 1 - pos % kBitsPerByte)) & 1);
            pos += skip;
            if (!length || length > size - offset)
                return invalid("Truncated AAC frame");
            const double duration{double(kAacSamples) / m_track.clockRate};
            const double time{pts + index * duration};
            engine::MediaPacket packet{makePacket(Bytes(p + offset, p + offset + length), engine::MediaType::Audio, time, time, engine::kInitialEpoch, true)};
            packet.durationSec = duration;
            if (m_callbacks.onPacket)
                m_callbacks.onPacket(std::move(packet));
            offset += length;
        }
        return {};
    }

    Status payload(const uint8_t* p, std::size_t size, uint16_t seq, uint32_t timestamp)
    {
        if (m_ts)
            return m_ts->feed(p, size);
        const double pts{double(m_clock.extend(timestamp)) / m_track.clockRate};
        if (m_track.codec == "aac")
            return audio(p, size, pts);
        const bool hevc{m_track.codec == "hevc" || m_track.codec == "h265"};
        const std::size_t header{hevc ? 2U : 1U};
        if (size < header)
            return invalid("Truncated RTP video");
        const unsigned type{nalType(*p, hevc)};
        if (type == (hevc ? kHevcFu : kAvcFu))
        {
            if (size <= header + 1)
            {
                m_fragment.clear();
                return invalid("Truncated FU");
            }
            const uint8_t flags{p[header]};
            if (flags & kFuStart)
            {
                m_fragment.assign(kStartCode.begin(), kStartCode.end());
                m_timestamp = timestamp;
                if (hevc)
                {
                    m_fragment.push_back(static_cast<uint8_t>((p[0] & kHevcHeaderMask) | ((flags & kHevcTypeMask) << 1)));
                    m_fragment.push_back(p[1]);
                }
                else
                    m_fragment.push_back(static_cast<uint8_t>((p[0] & kAvcHeaderMask) | (flags & kH264TypeMask)));
            }
            else if (m_fragment.empty() || seq != m_next || m_timestamp != timestamp)
            {
                m_fragment.clear();
                return {};
            }
            m_next = static_cast<uint16_t>(seq + 1);
            if (m_fragment.size() > m_limit || size - header - 1 > m_limit - m_fragment.size())
            {
                m_fragment.clear();
                return tooLarge();
            }
            m_fragment.insert(m_fragment.end(), p + header + 1, p + size);
            if (flags & kFuEnd)
            {
                const uint8_t first{m_fragment[kStartCode.size()]};
                video(std::exchange(m_fragment, {}), pts, isIdr(nalType(first, hevc), hevc), !hevc && !(first & kH264ReferenceMask));
            }
            return {};
        }
        m_fragment.clear();
        const bool aggregate{type == (hevc ? kHevcAp : kAvcStap)};
        if (!aggregate && (hevc ? type >= kHevcAp : !type || type >= kAvcStap))
            return invalid("Unsupported RTP NAL type");
        if (aggregate)
        {
            p += header;
            size -= header;
        }
        Bytes bytes{};
        bool key{};
        bool discardable{!hevc};
        while (size)
        {
            std::size_t length{size};
            if (aggregate)
            {
                if (size < sizeof(uint16_t))
                    return invalid("Truncated aggregate length");
                length = read16(p);
                p += sizeof(uint16_t);
                size -= sizeof(uint16_t);
                if (length < header || length > size)
                    return invalid("Invalid aggregate NAL length");
            }
            if (kStartCode.size() > m_limit - bytes.size() || length > m_limit - bytes.size() - kStartCode.size())
                return tooLarge();
            key |= isIdr(nalType(*p, hevc), hevc);
            discardable = discardable && !(*p & kH264ReferenceMask);
            bytes.insert(bytes.end(), kStartCode.begin(), kStartCode.end());
            bytes.insert(bytes.end(), p, p + length);
            p += length;
            size -= length;
        }
        if (bytes.empty())
            return invalid("Empty NAL aggregate");
        video(std::move(bytes), pts, key, discardable);
        return {};
    }
    RtspTrackInfo m_track;
    StreamParserCallbacks m_callbacks;
    std::size_t m_limit;
    Timestamp<32> m_clock{};
    uint32_t m_timestamp{};
    uint16_t m_next{};
    Bytes m_fragment{};
    bool m_hevc{};
    bool m_supported{true};
    std::array<Bytes, kParameterSlots> m_parameters{};
    engine::MediaInfo m_info{};
    uint64_t m_videoEpoch{engine::kInitialEpoch};
    std::unique_ptr<MpegTsDemuxer> m_ts{};
};

RtpDepacketizer::RtpDepacketizer(RtspTrackInfo track, StreamParserCallbacks callbacks, std::size_t limit)
    : m_impl{std::make_unique<Impl>(std::move(track), std::move(callbacks), limit)} {}
RtpDepacketizer::~RtpDepacketizer() = default;
void RtpDepacketizer::reset()
{
    *m_impl = Impl{std::move(m_impl->m_track), std::move(m_impl->m_callbacks), m_impl->m_limit};
}
Status RtpDepacketizer::flush()
{
    m_impl->m_fragment.clear();
    return m_impl->m_ts ? m_impl->m_ts->flush() : Status{};
}

Status RtpDepacketizer::feed(const uint8_t* p, std::size_t size)
{
    if (!m_impl->m_supported)
        return Status::Error(ErrorCode::NotSupported, "Unsupported RTP codec");
    if (!p || !m_impl->m_track.clockRate || size < kRtpHeader || size > std::numeric_limits<uint16_t>::max() || (p[0] >> 6) != kVersion)
        return invalid("Invalid RTP header");
    if (m_impl->m_track.payloadType >= 0 && (p[1] & kMaxPayloadType) != m_impl->m_track.payloadType)
        return invalid("Unexpected RTP payload type");
    std::size_t offset{kRtpHeader + (p[0] & 0x0fU) * sizeof(uint32_t)};
    if (offset > size)
        return invalid("Invalid RTP CSRC list");
    if (p[0] & kExtension)
    {
        if (size - offset < kExtensionHeader)
            return invalid("Truncated RTP extension");
        offset += kExtensionHeader + read16(p + offset + 2) * sizeof(uint32_t);
        if (offset > size)
            return invalid("Invalid RTP extension length");
    }
    if (p[0] & kPadding)
    {
        const std::size_t padding{p[size - 1]};
        if (!padding || padding > size - offset)
            return invalid("Invalid RTP padding");
        size -= padding;
    }
    if (offset >= size)
        return invalid("Empty RTP packet");
    return m_impl->payload(p + offset, size - offset, read16(p + 2), read32(p + 4));
}
} // namespace mymedia::protocol
