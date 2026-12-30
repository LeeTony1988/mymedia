#include "digest_auth.h"
#include <array>
#include <cstddef>
#include <iomanip>
#include <limits>
#include <locale>
#include <random>
#include <sstream>
#include <utility>

namespace mymedia::protocol
{
namespace
{
constexpr unsigned kMaxAuthenticationRetries{2U};
constexpr unsigned kByteBits{std::numeric_limits<uint8_t>::digits};
constexpr int kByteHexDigits{2};
constexpr int kNonceCountDigits{sizeof(uint32_t) * kByteHexDigits};
constexpr std::size_t kCnonceWords{4};
constexpr unsigned kBase64Bits{6};
constexpr unsigned kBase64Group{4};
constexpr View kEncoding{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
constexpr unsigned kBase64Mask{kEncoding.size() - 1U};

std::string basicAuthorization(View credentials)
{
    std::string out{};
    uint32_t acc{};
    unsigned bits{};
    for (unsigned char c : credentials)
    {
        acc = (acc << kByteBits) | c;
        bits += kByteBits;
        while (bits >= kBase64Bits)
        {
            bits -= kBase64Bits;
            out.push_back(kEncoding[(acc >> bits) & kBase64Mask]);
        }
    }
    if (bits)
        out.push_back(kEncoding[(acc << (kBase64Bits - bits)) & kBase64Mask]);
    while (out.size() % kBase64Group)
        out += '=';
    return "Authorization: Basic " + out + "\r\n";
}

// RFC 1321, used only for legacy Digest authentication.
class Md5
{
public:
    static std::string hash(View value)
    {
        Md5 state{};
        state.update(reinterpret_cast<const uint8_t*>(value.data()), value.size());
        return state.finish();
    }

private:
    static constexpr unsigned kWordBits{std::numeric_limits<uint32_t>::digits};
    static constexpr unsigned kBlockBytes{64U};
    static constexpr unsigned kLengthOffset{kBlockBytes - sizeof(uint64_t)};
    static constexpr unsigned kBlockWords{kBlockBytes / sizeof(uint32_t)};
    static constexpr unsigned kRounds{4U};
    static constexpr unsigned kSteps{kRounds * kBlockWords};
    static constexpr uint8_t kPaddingBit{0x80U};
    static constexpr std::size_t kMd5StateWords{4U};
    static constexpr std::array<uint32_t, kMd5StateWords> kInitialState{0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U};

    static uint32_t rotate(uint32_t value, unsigned shift) noexcept
    {
        return (value << shift) | (value >> (kWordBits - shift));
    }
    void update(const uint8_t* data, std::size_t size)
    {
        m_length += size;
        while (size)
        {
            const std::size_t count{std::min(size, m_buffer.size() - m_buffered)};
            std::copy_n(data, count, m_buffer.data() + m_buffered);
            m_buffered += count;
            data += count;
            size -= count;
            if (m_buffered == m_buffer.size())
            {
                transform(m_buffer.data());
                m_buffered = 0;
            }
        }
    }
    void transform(const uint8_t* data)
    {
        static constexpr std::array<uint32_t, kSteps> kShift{
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
            5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        static constexpr std::array<uint32_t, kSteps> kTable{
            0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU, 0xf57c0fafU, 0x4787c62aU, 0xa8304613U, 0xfd469501U,
            0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU, 0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U,
            0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU, 0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
            0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU, 0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU,
            0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU, 0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
            0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U, 0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
            0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U, 0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
            0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U, 0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U};
        static constexpr std::array<unsigned, kRounds> kWordStride{1U, 5U, 3U, 7U};
        static constexpr std::array<unsigned, kRounds> kWordOffset{0U, 1U, 5U, 0U};
        std::array<uint32_t, kBlockWords> words{};
        for (uint32_t& word : words)
            for (unsigned shift{}; shift < kWordBits; shift += kByteBits)
                word |= uint32_t{*data++} << shift;

        uint32_t a{m_state[0]};
        uint32_t b{m_state[1]};
        uint32_t c{m_state[2]};
        uint32_t d{m_state[3]};
        unsigned step{};
        for (unsigned round{}; round < kRounds; ++round)
        {
            for (unsigned i{}; i < kBlockWords; ++i, ++step)
            {
                uint32_t f{};
                switch (round)
                {
                case 0: f = (b & c) | (~b & d); break;
                case 1: f = (d & b) | (~d & c); break;
                case 2: f = b ^ c ^ d; break;
                default: f = c ^ (b | ~d); break;
                }
                const unsigned index{(kWordStride[round] * i + kWordOffset[round]) % kBlockWords};
                const uint32_t next{b + rotate(a + f + kTable[step] + words[index], kShift[step])};
                a = d;
                d = c;
                c = b;
                b = next;
            }
        }
        m_state[0] += a;
        m_state[1] += b;
        m_state[2] += c;
        m_state[3] += d;
    }
    std::string finish()
    {
        const uint64_t bits{m_length * kByteBits};
        const std::array<uint8_t, kBlockBytes> padding{kPaddingBit};
        const std::size_t count{m_buffered < kLengthOffset ? kLengthOffset - m_buffered
                                                         : kBlockBytes + kLengthOffset - m_buffered};
        update(padding.data(), count);
        std::array<uint8_t, sizeof(bits)> length{};
        for (std::size_t i{}; i < length.size(); ++i)
            length[i] = static_cast<uint8_t>(bits >> (kByteBits * i));
        update(length.data(), length.size());
        std::ostringstream output{};
        output.imbue(std::locale::classic());
        output << std::hex << std::setfill('0');
        for (uint32_t value : m_state)
            for (unsigned shift{}; shift < kWordBits; shift += kByteBits)
                output << std::setw(kByteHexDigits) << ((value >> shift) & std::numeric_limits<uint8_t>::max());
        return output.str();
    }
    std::array<uint32_t, kMd5StateWords> m_state{kInitialState};
    std::array<uint8_t, kBlockBytes> m_buffer{};
    std::size_t m_buffered{};
    uint64_t m_length{};
};

constexpr View kWhitespace{" \t"};

// Commas can separate challenges, parameters or quoted qop alternatives.
// Only a token not followed by '=' starts a new challenge.
View nextChallenge(View& field)
{
    bool quoted{};
    for (std::size_t pos{}; pos < field.size(); ++pos)
    {
        if (quoted && field[pos] == '\\')
        {
            ++pos;
            continue;
        }
        if (field[pos] == '"')
            quoted = !quoted;
        if (quoted || field[pos] != ',')
            continue;
        const View rest{trim(field.substr(pos + 1))};
        const std::size_t separator{rest.find_first_of(" \t=,")};
        const std::size_t next{rest.find_first_not_of(kWhitespace, separator)};
        if (next != View::npos && rest[next] == '=')
            continue;
        const View challenge{trim(field.substr(0, pos))};
        field = rest;
        return challenge;
    }
    return std::exchange(field, View{});
}

bool readValue(View& params, std::string& value)
{
    params = trim(params);
    if (params.empty())
        return false;
    if (params.front() != '"')
    {
        value = trim(take(params, ','));
        return validControlField(value);
    }
    params.remove_prefix(1);
    while (!params.empty())
    {
        char ch{params.front()};
        params.remove_prefix(1);
        if (ch == '"')
        {
            params = trim(params);
            if (params.empty())
                return true;
            if (params.front() != ',')
                return false;
            params.remove_prefix(1);
            return true;
        }
        if (ch == '\\')
        {
            if (params.empty())
                return false;
            ch = params.front();
            params.remove_prefix(1);
        }
        if (static_cast<unsigned char>(ch) < ' ' && ch != '\t')
            return false;
        value += ch;
    }
    return false;
}

bool parseDigest(View params, DigestChallenge& out)
{
    while (!params.empty())
    {
        const std::string key{lower(trim(take(params, '=')))};
        std::string value{};
        if (key.empty() || !readValue(params, value))
            return false;
        if (key == "realm")
            out.m_realm = std::move(value);
        else if (key == "nonce")
            out.m_nonce = std::move(value);
        else if (key == "opaque")
            out.m_opaque = std::move(value);
        else if (key == "stale")
            out.m_stale = lower(trim(value)) == "true";
        else if (key == "algorithm")
        {
            const std::string algorithm{lower(trim(value))};
            if (algorithm != "md5" && algorithm != "md5-sess")
                return false;
            out.m_algorithm = algorithm == "md5" ? "MD5" : "MD5-sess";
        }
        else if (key == "qop")
        {
            View options{value};
            out.m_qop.clear();
            while (!options.empty())
            {
                const std::string option{lower(trim(take(options, ',')))};
                if (option == "auth" || option == "auth-int")
                    out.m_qop = option;
                if (option == "auth")
                    break;
            }
            if (out.m_qop.empty())
                return false;
        }
        params = trim(params);
    }
    return !out.m_realm.empty() && !out.m_nonce.empty();
}

std::string randomCnonce()
{
    std::random_device random{};
    std::ostringstream token{};
    token.imbue(std::locale::classic());
    token << std::hex << std::setfill('0');
    for (std::size_t i{}; i < kCnonceWords; ++i)
        token << std::setw(kNonceCountDigits) << random();
    return token.str();
}
} // namespace

AuthResult ClientAuth::challenge(View headers)
{
    if (m_retries >= kMaxAuthenticationRetries)
        return AuthResult::TerminalFailure;
    bool basic{};
    bool digest{};
    while (!headers.empty())
    {
        View field{take(headers, '\n')};
        if (lower(trim(take(field, ':'))) != "www-authenticate")
            continue;
        field = trim(field);
        while (!field.empty())
        {
            const View challenge{nextChallenge(field)};
            const View scheme{challenge.substr(0, challenge.find_first_of(kWhitespace))};
            const std::string name{lower(scheme)};
            if (name == "basic")
                basic = true;
            if (name != "digest")
                continue;
            digest = true;
            DigestChallenge parsed{};
            if (!parseDigest(trim(challenge.substr(scheme.size())), parsed))
                continue;
            if (m_mode == Mode::Digest && !parsed.m_stale)
                return AuthResult::TerminalFailure;
            try
            {
                m_cnonce = randomCnonce();
            }
            catch (...)
            {
                return AuthResult::TerminalFailure;
            }
            m_digest = std::move(parsed);
            m_nonceCount = 0;
            m_mode = Mode::Digest;
            ++m_retries;
            return AuthResult::Retry;
        }
    }
    // Never downgrade an attempted or unsupported Digest challenge to Basic.
    if (basic && !digest && m_mode == Mode::None)
    {
        m_mode = Mode::Basic;
        ++m_retries;
        return AuthResult::Retry;
    }
    return AuthResult::TerminalFailure;
}

std::string ClientAuth::authorization(View credentials, View method, View uri, View entity)
{
    if (m_mode == Mode::None || credentials.empty())
        return {};
    if (m_mode == Mode::Basic)
        return basicAuthorization(credentials);

    const View username{take(credentials, ':')};
    const bool session{m_digest.m_algorithm == "MD5-sess"};
    const bool useQop{!m_digest.m_qop.empty()};
    std::string ha1{Md5::hash(std::string{username} + ":" + m_digest.m_realm + ":" + std::string{credentials})};
    if (session)
        ha1 = Md5::hash(ha1 + ":" + m_digest.m_nonce + ":" + m_cnonce);
    std::string a2{std::string{method} + ":" + std::string{uri}};
    if (m_digest.m_qop == "auth-int")
        a2 += ":" + Md5::hash(entity);
    std::string input{ha1 + ":" + m_digest.m_nonce + ":"};
    std::ostringstream output{};
    output << "Authorization: Digest username=" << std::quoted(username)
           << ", realm=" << std::quoted(m_digest.m_realm)
           << ", nonce=" << std::quoted(m_digest.m_nonce)
           << ", uri=" << std::quoted(uri)
           << ", algorithm=" << m_digest.m_algorithm;
    if (useQop)
    {
        std::ostringstream nc{};
        nc.imbue(std::locale::classic());
        nc << std::hex << std::setw(kNonceCountDigits) << std::setfill('0') << ++m_nonceCount;
        input += nc.str() + ":" + m_cnonce + ":" + m_digest.m_qop + ":";
        output << ", qop=" << m_digest.m_qop << ", nc=" << nc.str();
    }
    if (useQop || session)
        output << ", cnonce=" << std::quoted(m_cnonce);
    if (!m_digest.m_opaque.empty())
        output << ", opaque=" << std::quoted(m_digest.m_opaque);
    output << ", response=" << std::quoted(Md5::hash(input + Md5::hash(a2))) << "\r\n";
    return output.str();
}
} // namespace mymedia::protocol
