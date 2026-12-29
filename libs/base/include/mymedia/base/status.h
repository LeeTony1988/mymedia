#ifndef MYMEDIA_BASE_STATUS_H
#define MYMEDIA_BASE_STATUS_H

#include <string>
#include <utility>

namespace mymedia::base
{
enum class ErrorCode
{
    Ok,
    InvalidArgument,
    OpenFailed,
    StreamNotFound,
    CodecNotFound,
    DecodeFailed,
    EndOfFile,
    Aborted,
    NotSupported,
    InternalError,
    ResourceExhausted,
    HardwareDecodeUnavailable
};

struct Status
{
    ErrorCode code{ErrorCode::Ok};
    std::string message;

    bool ok() const
    {
        return code == ErrorCode::Ok;
    }

    static Status Ok()
    {
        return {};
    }

    static Status Error(ErrorCode code, std::string message)
    {
        return {code, std::move(message)};
    }
};
} // namespace mymedia::base

#endif // MYMEDIA_BASE_STATUS_H
