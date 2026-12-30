#ifndef MYMEDIA_PROTOCOL_DIGEST_AUTH_H
#define MYMEDIA_PROTOCOL_DIGEST_AUTH_H

#include <cstdint>
#include <string>
#include "common.h"

namespace mymedia::protocol
{
enum class AuthResult { None, Retry, TerminalFailure };

struct DigestChallenge
{
    std::string m_realm{};
    std::string m_nonce{};
    std::string m_qop{};
    std::string m_opaque{};
    std::string m_algorithm{"MD5"};
    bool m_stale{};
};

// Lives on the session strand across a challenge and its immediate retry.
class ClientAuth
{
public:
    AuthResult challenge(View headers);
    std::string authorization(View credentials, View method, View uri, View entity = {});
    void authenticated() noexcept { m_retries = 0; }

private:
    enum class Mode { None, Basic, Digest };
    Mode m_mode{Mode::None};
    unsigned m_retries{};
    DigestChallenge m_digest{};
    std::string m_cnonce{};
    uint32_t m_nonceCount{};
};
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_DIGEST_AUTH_H
