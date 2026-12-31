#include "common.h"
#include "sps_parser.h"
#include <optional>

namespace mymedia::protocol
{
namespace
{
constexpr uint8_t kSync{0x47};
constexpr uint16_t kNullPid{0x1fff};
constexpr uint16_t kPat{0};
constexpr uint8_t kPmtTable{2};
constexpr unsigned kSectionMask{0xfff};
constexpr std::size_t kPatHeader{8};
constexpr std::size_t kPmtHeader{12};
constexpr std::size_t kTableCrc{4};
constexpr std::size_t kProgramSize{4};
constexpr std::size_t kDescriptorHeader{5};
constexpr uint8_t kAvc{0x1b};
constexpr uint8_t kHevc{0x24};
constexpr uint8_t kAac{0x0f};
constexpr std::size_t kPesPrefix{6};
constexpr std::size_t kPesHeader{9};
constexpr std::size_t kPtsSize{5};
constexpr std::size_t kAdtsHeader{7};
constexpr uint8_t kPtsFlag{0x80};
constexpr uint8_t kDtsFlag{0x40};
constexpr uint8_t kContinuityMask{0x0f};
constexpr uint8_t kDiscontinuity{0x80};
constexpr uint8_t kTransportError{0x80};
constexpr uint8_t kPayloadStart{0x40};
constexpr uint8_t kPayload{0x10};
constexpr uint8_t kAdaptation{0x20};
constexpr std::size_t kPacketHeader{4};
constexpr unsigned kSps{7};
constexpr unsigned kPps{8};
constexpr unsigned kHevcVps{32};
constexpr unsigned kHevcPps{34};
constexpr std::size_t kMaxParameters{65536};

uint64_t pts33(const uint8_t* p)
{
    return (uint64_t{p[0] & 14U} << 29) | ((uint64_t{read16(p + 1)} >> 1) << 15) | (read16(p + 3) >> 1);
}

struct Elementary
{
    unsigned m_pid{kNullPid};
    Bytes m_pes{};
    Timestamp<33> m_pts{};
    Timestamp<33> m_dts{};
    std::optional<uint8_t> m_continuity{};

    void interrupt()
    {
        m_pes.clear();
        m_continuity.reset();
    }

    bool accept(uint8_t counter, bool start)
    {
        if (m_continuity)
        {
            if (*m_continuity == counter)
                return false;
            if (((*m_continuity + 1U) & kContinuityMask) != counter)
                m_pes.clear();
        }
        m_continuity = counter;
        return start || !m_pes.empty();
    }
};

std::size_t nextStart(const Bytes& data, std::size_t start)
{
    for (std::size_t pos{start}; pos + 2 < data.size(); ++pos)
        if (!data[pos] && !data[pos + 1] && data[pos + 2] == 1)
            return pos;
    return data.size();
}
} // namespace

struct MpegTsDemuxer::Impl
{
    Impl(StreamParserCallbacks callbacks, std::size_t limit) : m_callbacks{std::move(callbacks)}, m_limit{limit} {}

    void config()
    {
        ++m_epoch;
        if (m_callbacks.onConfig)
            m_callbacks.onConfig(m_info, m_epoch);
    }

    Status table(const Bytes& section, bool pat)
    {
        const uint8_t* p{section.data()};
        if (section.size() < (pat ? kPatHeader : kPmtHeader) + kTableCrc)
            return invalid("Short TS table");
        const std::size_t end{section.size() - kTableCrc};
        if (pat)
        {
            if (p[0] != kPat)
                return {};
            for (std::size_t i{kPatHeader}; i + kProgramSize <= end; i += kProgramSize)
            {
                if (!read16(p + i))
                    continue;
                const unsigned pid{static_cast<unsigned>(read16(p + i + 2) & kNullPid)};
                if (pid != m_pmtPid)
                {
                    m_pmtPid = pid;
                    m_pmt.clear();
                }
                break;
            }
            return {};
        }
        if (p[0] != kPmtTable)
            return {};
        std::size_t i{kPmtHeader + (read16(p + 10) & kSectionMask)};
        if (i > end)
            return invalid("Invalid PMT descriptors");
        unsigned video{kNullPid}, audio{kNullPid};
        std::string codec{};
        while (i < end)
        {
            if (end - i < kDescriptorHeader)
                return invalid("Truncated PMT entry");
            const unsigned pid{static_cast<unsigned>(read16(p + i + 1) & kNullPid)};
            if (p[i] == kAvc || p[i] == kHevc)
            {
                video = pid;
                codec = p[i] == kAvc ? "h264" : "hevc";
            }
            else if (p[i] == kAac)
                audio = pid;
            i += kDescriptorHeader + (read16(p + i + 3) & kSectionMask);
            if (i > end)
                return invalid("Invalid PMT entry length");
        }
        bool change{};
        if (video != m_video.m_pid || codec != m_info.video.codec)
        {
            m_video = {};
            m_video.m_pid = video;
            m_parameters = {};
            m_info.video = {};
            if (video != kNullPid)
                m_info.video = {kVideoIndex, 0, 0, 0.0, codec, {}};
            change = true;
        }
        if (audio != m_audio.m_pid)
        {
            m_audio = {};
            m_audio.m_pid = audio;
            m_info.audio = {};
            if (audio != kNullPid)
                m_info.audio = {kAudioIndex, 0, 0, "aac", {}};
            change = true;
        }
        if (change)
            config();
        return {};
    }

    Status psi(Bytes& section, bool pat, bool start, const uint8_t* p, std::size_t size)
    {
        if (start)
        {
            if (!size || p[0] >= size)
                return invalid("Invalid TS pointer");
            const std::size_t skip{p[0]};
            if (skip && !section.empty())
            {
                const Status status{appendSection(section, pat, p + 1, skip)};
                if (!status.ok())
                    return status;
            }
            p += skip + 1;
            size -= skip + 1;
            section.clear();
        }
        else if (section.empty())
            return {};
        return appendSection(section, pat, p, size);
    }

    Status appendSection(Bytes& section, bool pat, const uint8_t* p, std::size_t size)
    {
        if (size > m_limit - section.size())
            return tooLarge();
        section.insert(section.end(), p, p + size);
        if (section.size() < 3)
            return {};
        const std::size_t length{3U + (read16(section.data() + 1) & kSectionMask)};
        if (section.size() < length)
            return {};
        section.resize(length);
        const Status status{table(section, pat)};
        section.clear();
        return status;
    }

    void emit(engine::MediaPacket packet)
    {
        if (m_callbacks.onPacket)
            m_callbacks.onPacket(std::move(packet));
    }

    void video(Bytes data, double pts, double dts)
    {
        const bool hevc{m_info.video.codec == "hevc"};
        bool key{}, changed{};
        for (std::size_t start{nextStart(data, 0)}; start + 3 < data.size();)
        {
            const std::size_t first{start + 3};
            const std::size_t next{nextStart(data, first)};
            const unsigned type{nalType(data[first], hevc)};
            key |= isIdr(type, hevc);
            if (hevc ? (type >= kHevcVps && type <= kHevcPps) : (type == kSps || type == kPps))
            {
                std::size_t end{next};
                while (end > first && !data[end - 1])
                    --end;
                if (end - first <= kMaxParameters)
                {
                    Bytes& parameter{m_parameters[type - (hevc ? kHevcVps : kSps)]};
                    Bytes bytes{data.begin() + first, data.begin() + end};
                    if (bytes != parameter)
                    {
                        parameter = std::move(bytes);
                        changed = true;
                    }
                }
            }
            start = next;
        }
        if (changed)
        {
            Bytes& extra{m_info.video.extradata};
            extra.clear();
            for (const Bytes& parameter : m_parameters)
                if (!parameter.empty())
                {
                    extra.insert(extra.end(), kStartCode.begin(), kStartCode.end());
                    extra.insert(extra.end(), parameter.begin(), parameter.end());
                }
            populateVideoInfoFromAnnexB(extra, hevc, m_info.video);
            config();
        }
        emit(makePacket(std::move(data), engine::MediaType::Video, pts, dts, m_epoch, key));
    }

    Status audio(const uint8_t* p, std::size_t size, double pts, double dts)
    {
        while (size)
        {
            if (size < kAdtsHeader || p[0] != 0xff || (p[1] & 0xf6) != 0xf0)
                return invalid("Invalid ADTS header");
            const std::size_t header{kAdtsHeader + ((p[1] & 1) ? 0U : 2U)};
            const std::size_t length{(read24(p + 3) >> 5) & 0x1fffU};
            if (length <= header || length > size)
                return invalid("Truncated ADTS frame");
            const unsigned profile{(p[2] >> 6) + 1U};
            const unsigned frequency{(p[2] >> 2) & 0x0fU};
            const unsigned channels{((p[2] & 1U) << 2) | (p[3] >> 6)};
            Bytes asc{static_cast<uint8_t>((profile << 3) | (frequency >> 1)), static_cast<uint8_t>((frequency << 7) | (channels << 3))};
            if (asc != m_info.audio.extradata)
            {
                if (!configureAac(m_info.audio, std::move(asc)))
                    return invalid("Unsupported ADTS format");
                config();
            }
            engine::MediaPacket packet{makePacket(Bytes(p + header, p + length), engine::MediaType::Audio, pts, dts, m_epoch, true)};
            const unsigned rawBlocks{static_cast<unsigned>(p[6] & 0x03U) + 1U};
            packet.durationSec = double(kAacSamples * rawBlocks) / m_info.audio.sampleRate;
            pts += packet.durationSec;
            dts += packet.durationSec;
            emit(std::move(packet));
            p += length;
            size -= length;
        }
        return {};
    }

    Status finish(Elementary& stream)
    {
        if (stream.m_pes.empty())
            return {};
        Bytes data{std::exchange(stream.m_pes, {})};
        if (data.size() < kPesHeader || read24(data.data()) != 1)
            return invalid("Invalid PES header");
        const std::size_t length{read16(data.data() + 4)};
        if (length && length + kPesPrefix > data.size())
            return invalid("Truncated PES packet");
        if (length)
            data.resize(length + kPesPrefix);
        if (data.size() < kPesHeader)
            return invalid("Invalid PES length");
        const std::size_t offset{kPesHeader + data[8]};
        if (offset >= data.size())
            return invalid("Empty PES packet");
        double pts{engine::kInvalidPts}, dts{engine::kInvalidPts};
        if (data[7] & kPtsFlag)
        {
            if (data[8] < kPtsSize)
                return invalid("Invalid PES PTS");
            pts = double(stream.m_pts.extend(pts33(data.data() + kPesHeader))) / kVideoClockRate;
            dts = pts;
            if (data[7] & kDtsFlag)
            {
                if (data[8] < 2 * kPtsSize)
                    return invalid("Invalid PES DTS");
                dts = double(stream.m_dts.extend(pts33(data.data() + kPesHeader + kPtsSize))) / kVideoClockRate;
            }
        }
        if (&stream == &m_video)
        {
            data.erase(data.begin(), data.begin() + offset);
            video(std::move(data), pts, dts);
            return {};
        }
        return audio(data.data() + offset, data.size() - offset, pts, dts);
    }

    Status packet(const uint8_t* p)
    {
        const unsigned pid{static_cast<unsigned>(read16(p + 1) & kNullPid)};
        if (pid == kNullPid)
            return {};
        Elementary* selected{pid == m_video.m_pid ? &m_video : pid == m_audio.m_pid ? &m_audio : nullptr};
        if (p[1] & kTransportError)
        {
            if (selected)
                selected->interrupt();
            return {};
        }
        const bool start{(p[1] & kPayloadStart) != 0};
        const uint8_t continuity{static_cast<uint8_t>(p[3] & kContinuityMask)};
        std::size_t offset{kPacketHeader};
        if (p[3] & kAdaptation)
        {
            const std::size_t length{p[offset++]};
            if (length > kTsPacketSize - offset)
            {
                if (selected)
                    selected->interrupt();
                return invalid("Invalid TS adaptation length");
            }
            if (selected && length && (p[offset] & kDiscontinuity))
                selected->interrupt();
            offset += length;
        }
        // Adaptation-only packets may signal a break but never advance CC.
        if (!(p[3] & kPayload) || offset == kTsPacketSize)
            return {};
        const std::size_t size{kTsPacketSize - offset};
        p += offset;
        if (pid == kPat || pid == m_pmtPid)
            return psi(pid == kPat ? m_pat : m_pmt, pid == kPat, start, p, size);
        if (!selected || !selected->accept(continuity, start))
            return {};
        Elementary& stream{*selected};
        if (start)
        {
            const Status status{finish(stream)};
            if (!status.ok())
                return status;
        }
        if (size > m_limit - stream.m_pes.size())
        {
            stream.m_pes.clear();
            return tooLarge();
        }
        stream.m_pes.insert(stream.m_pes.end(), p, p + size);
        if (stream.m_pes.size() >= kPesPrefix)
        {
            const std::size_t length{read16(stream.m_pes.data() + 4)};
            if (length && stream.m_pes.size() >= length + kPesPrefix)
                return finish(stream);
        }
        return {};
    }

    StreamParserCallbacks m_callbacks;
    std::size_t m_limit;
    std::array<uint8_t, kTsPacketSize> m_buffer{};
    std::size_t m_used{};
    unsigned m_pmtPid{kNullPid};
    Bytes m_pat{}, m_pmt{};
    Elementary m_video{}, m_audio{};
    std::array<Bytes, 3> m_parameters{};
    engine::MediaInfo m_info{};
    uint64_t m_epoch{};
};
MpegTsDemuxer::MpegTsDemuxer(StreamParserCallbacks callbacks, std::size_t limit) : m_impl{std::make_unique<Impl>(std::move(callbacks), limit)} {}
MpegTsDemuxer::~MpegTsDemuxer() = default;
void MpegTsDemuxer::reset()
{
    *m_impl = Impl{std::move(m_impl->m_callbacks), m_impl->m_limit};
}
engine::MediaInfo MpegTsDemuxer::mediaInfo() const
{
    return m_impl->m_info;
}
Status MpegTsDemuxer::feed(const uint8_t* data, std::size_t size)
{
    if (!data && size)
        return invalid("Null TS input");
    while (size)
    {
        if (!m_impl->m_used && *data != kSync)
        {
            ++data;
            --size;
            continue;
        }
        const std::size_t n{std::min(size, kTsPacketSize - m_impl->m_used)};
        std::copy_n(data, n, m_impl->m_buffer.data() + m_impl->m_used);
        m_impl->m_used += n;
        data += n;
        size -= n;
        if (m_impl->m_used == kTsPacketSize)
        {
            m_impl->m_used = 0;
            // Until a PAT is found, a sync byte in leading garbage may
            // precede the real packet boundary. Retain that inner candidate.
            const std::array<uint8_t, kTsPacketSize>& buffer{m_impl->m_buffer};
            if (m_impl->m_pmtPid == kNullPid && ((read16(buffer.data() + 1) & kNullPid) != kPat || !(buffer[3] & kPayload)))
            {
                const auto start{std::find(buffer.begin() + 1, buffer.end(), kSync)};
                m_impl->m_used = static_cast<std::size_t>(buffer.end() - start);
                std::copy(start, buffer.end(), m_impl->m_buffer.begin());
                continue;
            }
            const Status status{m_impl->packet(m_impl->m_buffer.data())};
            if (!status.ok())
                return status;
        }
    }
    return {};
}
Status MpegTsDemuxer::flush()
{
    const Status video{m_impl->finish(m_impl->m_video)};
    const Status audio{m_impl->finish(m_impl->m_audio)};
    return video.ok() ? audio : video;
}
} // namespace mymedia::protocol
