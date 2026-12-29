#ifndef MYMEDIA_PROTOCOL_COMMON_H
#define MYMEDIA_PROTOCOL_COMMON_H

#include <mymedia/protocol/stream_parsers.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <string_view>

namespace mymedia::protocol
{
using base::ErrorCode;
using base::Status;
using Bytes = std::vector<uint8_t>;
using View = std::string_view;

inline constexpr int kVideoIndex{0};
inline constexpr int kAudioIndex{1};
inline constexpr unsigned kAacSamples{1024};
inline constexpr uint8_t kFlvAudio{8};
inline constexpr uint8_t kFlvVideo{9};
inline constexpr double kMillisPerSecond{1000.0};
inline constexpr uint8_t kH264Idr{5};
inline constexpr uint8_t kH264TypeMask{0x1f};
inline constexpr uint8_t kH264ReferenceMask{0x60};
inline constexpr unsigned kFirstIrap{16};
inline constexpr unsigned kLastIrap{21};
inline constexpr unsigned kHevcTypeMask{0x3f};
inline constexpr std::array<uint8_t, 4> kStartCode{0, 0, 0, 1};
inline constexpr std::array<int, 13> kSampleRates{96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
inline constexpr std::array<int, 8> kChannelCounts{0, 1, 2, 3, 4, 5, 6, 8};
inline constexpr unsigned kMaxAudioChannels{8};

inline Status invalid(const char* message)
{
    return Status::Error(ErrorCode::InvalidArgument, message);
}
inline Status tooLarge()
{
    return Status::Error(ErrorCode::ResourceExhausted, "Protocol buffer limit exceeded");
}

inline std::string lower(View s)
{
    std::string result{s};
    for (char& c : result)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return result;
}

inline bool validControlField(View value)
{
    return !value.empty() && std::none_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch <= ' ' || ch == 0x7f || ch == '\\';
    });
}

inline View trim(View s)
{
    constexpr View kSpace{" \t\r\n"};
    const std::size_t begin{s.find_first_not_of(kSpace)};
    if (begin == View::npos)
        return {};
    return s.substr(begin, s.find_last_not_of(kSpace) - begin + 1);
}

inline View take(View& text, char delimiter)
{
    const std::size_t end{text.find(delimiter)};
    const View value{text.substr(0, end)};
    text = end == View::npos ? View{} : text.substr(end + 1);
    return value;
}

template <typename Integer>
bool parseInteger(View text, Integer& value, int radix = 10)
{
    if (text.empty())
        return false;
    const char* end{text.data() + text.size()};
    const std::from_chars_result parsed{std::from_chars(text.data(), end, value, radix)};
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

inline uint16_t read16(const uint8_t* p)
{
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t read24(const uint8_t* p)
{
    return (uint32_t{p[0]} << 16) | read16(p + 1);
}
inline uint32_t read32(const uint8_t* p)
{
    return (uint32_t{p[0]} << 24) | read24(p + 1);
}
inline void put16(Bytes& b, uint32_t n)
{
    b.push_back(static_cast<uint8_t>(n >> 8));
    b.push_back(static_cast<uint8_t>(n));
}
inline void put24(Bytes& b, uint32_t n)
{
    b.push_back(static_cast<uint8_t>(n >> 16));
    put16(b, n);
}
inline void put32(Bytes& b, uint32_t n)
{
    put16(b, n >> 16);
    put16(b, n);
}

inline engine::MediaPacket makePacket(Bytes data, engine::MediaType type, double pts, double dts, uint64_t epoch, bool key = false)
{
    auto owner{std::make_shared<const Bytes>(std::move(data))};
    engine::MediaPacket packet{};
    packet.owner = owner;
    packet.data = owner->data();
    packet.size = packet.byteCharge = owner->size();
    packet.mediaType = type;
    packet.configEpoch = epoch;
    packet.ptsSec = pts;
    packet.dtsSec = dts;
    packet.isKeyFrame = key;
    return packet;
}

inline bool configureAac(engine::AudioStreamInfo& info, Bytes asc)
{
    if (asc.size() < 2)
        return false;
    const unsigned rate{(read16(asc.data()) >> 7) & 0x0fU};
    const unsigned channels{(asc[1] >> 3) & 0x0fU};
    if (rate >= kSampleRates.size() || channels == 0U || channels >= kChannelCounts.size()
        || kChannelCounts[channels] > kMaxAudioChannels)
        return false;
    info = {kAudioIndex, kSampleRates[rate], kChannelCounts[channels], "aac", std::move(asc)};
    return true;
}

inline unsigned nalType(uint8_t first, bool hevc)
{
    return hevc ? (first >> 1) & kHevcTypeMask : first & kH264TypeMask;
}
inline bool isIdr(unsigned type, bool hevc)
{
    return hevc ? type >= kFirstIrap && type <= kLastIrap : type == kH264Idr;
}

// Extend modular clocks using a signed nearest-neighbour delta. Small
// negative changes (reordered presentation timestamps) are not wraps.
template <unsigned Bits>
struct Timestamp
{
    int64_t extend(uint64_t raw)
    {
        constexpr uint64_t kPeriod{uint64_t{1} << Bits};
        constexpr uint64_t kHalf{kPeriod / 2};
        if (!m_seen)
        {
            m_value = static_cast<int64_t>(raw);
            m_seen = true;
        }
        else
        {
            const uint64_t delta{(raw - m_previous + kHalf) & (kPeriod - 1)};
            m_value += static_cast<int64_t>(delta) - static_cast<int64_t>(kHalf);
        }
        m_previous = raw;
        return m_value;
    }
    uint64_t m_previous{};
    int64_t m_value{};
    bool m_seen{};
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_COMMON_H
