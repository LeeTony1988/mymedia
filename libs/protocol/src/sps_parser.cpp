#include "sps_parser.h"
#include <algorithm>
#include "common.h"

namespace mymedia::protocol
{
namespace
{
constexpr unsigned kBitsPerByte{8U};
constexpr unsigned kMaxExpGolomb{31U};
constexpr unsigned kMaxSpsBytes{65536};
constexpr unsigned kAvcSps{7};
constexpr unsigned kHevcSps{33};
constexpr unsigned kChroma444{3};
constexpr unsigned kChroma420{1};
constexpr unsigned kChroma422{2};
constexpr unsigned kMacroblock{16};
constexpr unsigned kMaxPocCycle{255};
constexpr unsigned kScaleModulo{256};
constexpr unsigned kInitialScale{8};
constexpr unsigned kMaxLayers{8};
constexpr unsigned kProfileBits{88};
constexpr unsigned kLevelBits{8};
constexpr unsigned kAvccPrefix{6};
constexpr unsigned kHvccPrefix{23};
constexpr unsigned kMaxDimension{65535};
constexpr uint32_t kExtendedSar{255};
constexpr unsigned kHighProfiles[]{44, 83, 86, 100, 110, 118, 122, 128, 134, 135, 138, 139, 144, 244};

class BitReader
{
public:
    explicit BitReader(const std::vector<uint8_t>& data) : m_data{data} {}
    bool read(unsigned count, uint32_t& value)
    {
        if (count > std::numeric_limits<uint32_t>::digits || count > remaining())
            return false;
        value = {};
        for (unsigned index{}; index < count; ++index)
            value = (value << 1U) | ((m_data[(m_offset + index) / kBitsPerByte] >> (7U - ((m_offset + index) % kBitsPerByte))) & 1U);
        m_offset += count;
        return true;
    }
    bool bit(bool& value)
    {
        uint32_t raw{};
        if (!read(1U, raw))
            return false;
        value = raw != 0U;
        return true;
    }
    bool ue(uint32_t& value)
    {
        unsigned zeros{};
        bool one{};
        while (zeros <= kMaxExpGolomb && bit(one) && !one)
            ++zeros;
        if (!one || zeros > kMaxExpGolomb)
            return false;
        uint32_t suffix{};
        if (zeros && !read(zeros, suffix))
            return false;
        value = ((uint32_t{1U} << zeros) - 1U) + suffix;
        return true;
    }
    bool se(int32_t& value)
    {
        uint32_t raw{};
        if (!ue(raw))
            return false;
        value = raw & 1U ? static_cast<int32_t>((raw + 1U) / 2U) : -static_cast<int32_t>(raw / 2U);
        return true;
    }
    bool skip(unsigned count)
    {
        if (count > remaining())
            return false;
        m_offset += count;
        return true;
    }
    std::size_t remaining() const
    {
        return m_data.size() * kBitsPerByte - m_offset;
    }

private:
    const std::vector<uint8_t>& m_data;
    std::size_t m_offset{};
};

std::vector<uint8_t> removeEmulation(const uint8_t* data, std::size_t size)
{
    std::vector<uint8_t> result{};
    if (!data || size > kMaxSpsBytes)
        return result;
    result.reserve(size);
    for (std::size_t index{}; index < size; ++index)
    {
        if (index + 2U < size && data[index] == 0U && data[index + 1U] == 0U && data[index + 2U] == 3U)
        {
            result.push_back(0U);
            result.push_back(0U);
            index += 2U;
        }
        else
            result.push_back(data[index]);
    }
    return result;
}

bool skipScalingList(BitReader& bits, unsigned size)
{
    int32_t last{kInitialScale};
    int32_t next{kInitialScale};
    for (unsigned index{}; index < size; ++index)
    {
        if (next)
        {
            int32_t delta{};
            if (!bits.se(delta))
                return false;
            next = static_cast<int32_t>((static_cast<uint32_t>(delta) + last) % kScaleModulo);
        }
        last = next ? next : last;
    }
    return true;
}

bool readTiming(BitReader& bits, double& fps)
{
    bool present{};
    uint32_t value{};
    if (!bits.bit(present))
        return false;
    if (present && (!bits.read(kBitsPerByte, value) || (value == kExtendedSar && !bits.skip(32))))
        return false;
    if (!bits.bit(present) || (present && !bits.skip(1)))
        return false; // overscan
    if (!bits.bit(present))
        return false;
    if (present)
    {
        bool colour{};
        if (!bits.skip(4) || !bits.bit(colour) || (colour && !bits.skip(24)))
            return false;
    }
    if (!bits.bit(present) || (present && (!bits.ue(value) || !bits.ue(value))))
        return false; // chroma location
    if (!bits.bit(present))
        return false;
    if (!present)
        return true;
    uint32_t tick{}, scale{};
    if (!bits.read(32, tick) || !bits.read(32, scale) || !bits.skip(1) || !tick || !scale)
        return false;
    fps = static_cast<double>(scale) / (2.0 * tick);
    return true;
}

bool dimensions(BitReader& bits, uint64_t w, uint64_t h, uint32_t chroma, unsigned fields, int& width, int& height)
{
    bool crop{};
    uint32_t left{}, right{}, top{}, bottom{};
    if (!bits.bit(crop) || (crop && (!bits.ue(left) || !bits.ue(right) || !bits.ue(top) || !bits.ue(bottom))))
        return false;
    const unsigned x{chroma == kChroma420 || chroma == kChroma422 ? 2U : 1U};
    const unsigned y{fields * (chroma == kChroma420 ? 2U : 1U)};
    const uint64_t dx{(uint64_t{left} + right) * x};
    const uint64_t dy{(uint64_t{top} + bottom) * y};
    if (w <= dx || h <= dy || w > kMaxDimension || h > kMaxDimension)
        return false;
    width = static_cast<int>(w - dx);
    height = static_cast<int>(h - dy);
    return true;
}

bool readChroma(BitReader& bits, uint32_t& chroma, bool& separate)
{
    return bits.ue(chroma) && chroma <= kChroma444 && (chroma != kChroma444 || bits.bit(separate));
}
} // namespace

bool parseH264Sps(const uint8_t* nalu, std::size_t size, int& width, int& height, double& fps)
{
    if (!nalu || size < 2 || nalType(nalu[0], false) != kAvcSps)
        return false;
    const Bytes bytes{removeEmulation(nalu + 1, size - 1)};
    BitReader bits{bytes};
    uint32_t profile{}, value{}, chroma{kChroma420};
    bool separate{};
    if (!bits.read(kBitsPerByte, profile) || !bits.skip(2 * kBitsPerByte) || !bits.ue(value))
        return false;
    if (std::find(std::begin(kHighProfiles), std::end(kHighProfiles), profile) != std::end(kHighProfiles))
    {
        bool scaling{};
        if (!readChroma(bits, chroma, separate) || !bits.ue(value) || !bits.ue(value) || !bits.skip(1) || !bits.bit(scaling))
            return false;
        if (scaling)
        {
            constexpr unsigned kSmallLists{6}, kSmallSize{16}, kLargeSize{64};
            const unsigned count{chroma == kChroma444 ? 12U : 8U};
            for (unsigned i{}; i < count; ++i)
            {
                bool present{};
                if (!bits.bit(present) || (present && !skipScalingList(bits, i < kSmallLists ? kSmallSize : kLargeSize)))
                    return false;
            }
        }
    }
    uint32_t poc{};
    if (!bits.ue(value) || !bits.ue(poc) || poc > 2)
        return false;
    if (poc == 0 && !bits.ue(value))
        return false;
    if (poc == 1)
    {
        int32_t delta{};
        if (!bits.skip(1) || !bits.se(delta) || !bits.se(delta) || !bits.ue(value) || value > kMaxPocCycle)
            return false;
        for (uint32_t i{}; i < value; ++i)
            if (!bits.se(delta))
                return false;
    }
    uint32_t columns{}, rows{};
    bool frameOnly{};
    if (!bits.ue(value) || !bits.skip(1) || !bits.ue(columns) || !bits.ue(rows) || !bits.bit(frameOnly)
        || (!frameOnly && !bits.skip(1)) || !bits.skip(1))
        return false;
    const unsigned fields{frameOnly ? 1U : 2U};
    int w{}, h{};
    bool vui{};
    double rate{};
    if (!dimensions(bits, (uint64_t{columns} + 1) * kMacroblock, (uint64_t{rows} + 1) * kMacroblock * fields, separate ? 0U : chroma, fields, w, h) || !bits.bit(vui))
        return false;
    if (vui && !readTiming(bits, rate))
        rate = 0.0;
    width = w;
    height = h;
    fps = rate;
    return true;
}

bool parseHevcSps(const uint8_t* nalu, std::size_t size, int& width, int& height)
{
    if (!nalu || size < 3 || nalType(nalu[0], true) != kHevcSps)
        return false;
    const Bytes bytes{removeEmulation(nalu + 2, size - 2)};
    BitReader bits{bytes};
    uint32_t layers{};
    if (!bits.skip(4) || !bits.read(3, layers) || layers >= kMaxLayers - 1 || !bits.skip(1 + kProfileBits + kLevelBits))
        return false;
    std::array<bool, kMaxLayers> profile{}, level{};
    for (unsigned i{}; i < layers; ++i)
        if (!bits.bit(profile[i]) || !bits.bit(level[i]))
            return false;
    if (layers && !bits.skip((kMaxLayers - layers) * 2))
        return false;
    for (unsigned i{}; i < layers; ++i)
        if ((profile[i] && !bits.skip(kProfileBits)) || (level[i] && !bits.skip(kLevelBits)))
            return false;
    uint32_t id{}, chroma{}, w{}, h{};
    bool separate{};
    return bits.ue(id) && readChroma(bits, chroma, separate) && bits.ue(w) && bits.ue(h)
        && dimensions(bits, w, h, separate ? 0U : chroma, 1, width, height);
}

void populateVideoInfoFromAnnexB(const Bytes& data, bool hevc, engine::VideoStreamInfo& video)
{
    constexpr uint8_t kPrefix[]{0, 0, 1};
    auto start{std::search(data.begin(), data.end(), std::begin(kPrefix), std::end(kPrefix))};
    while (start != data.end())
    {
        const auto first{start + sizeof(kPrefix)};
        start = std::search(first, data.end(), std::begin(kPrefix), std::end(kPrefix));
        if (first == start)
            continue;
        const std::size_t length{static_cast<std::size_t>(start - first)};
        if (hevc ? parseHevcSps(&*first, length, video.width, video.height)
                 : parseH264Sps(&*first, length, video.width, video.height, video.fps))
            return;
    }
}

void populateVideoInfoFromAvcc(const Bytes& data, engine::VideoStreamInfo& video)
{
    if (data.size() < kAvccPrefix)
        return;
    std::size_t pos{kAvccPrefix};
    const unsigned count{static_cast<unsigned>(data[kAvccPrefix - 1] & kH264TypeMask)};
    for (unsigned i{}; i < count && data.size() - pos >= sizeof(uint16_t); ++i)
    {
        const std::size_t length{read16(data.data() + pos)};
        pos += sizeof(uint16_t);
        if (length > data.size() - pos)
            return;
        if (parseH264Sps(data.data() + pos, length, video.width, video.height, video.fps))
            return;
        pos += length;
    }
}

void populateVideoInfoFromHvcc(const Bytes& data, engine::VideoStreamInfo& video)
{
    if (data.size() < kHvccPrefix)
        return;
    std::size_t pos{kHvccPrefix};
    for (unsigned i{}; i < data[kHvccPrefix - 1]; ++i)
    {
        if (data.size() - pos < 1 + sizeof(uint16_t))
            return;
        const unsigned type{data[pos++] & kHevcTypeMask};
        const unsigned count{read16(data.data() + pos)};
        pos += sizeof(uint16_t);
        for (unsigned n{}; n < count; ++n)
        {
            if (data.size() - pos < sizeof(uint16_t))
                return;
            const std::size_t length{read16(data.data() + pos)};
            pos += sizeof(uint16_t);
            if (length > data.size() - pos)
                return;
            if (type == kHevcSps && parseHevcSps(data.data() + pos, length, video.width, video.height))
                return;
            pos += length;
        }
    }
}
} // namespace mymedia::protocol
