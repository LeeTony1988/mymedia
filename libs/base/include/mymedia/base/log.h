#ifndef MYMEDIA_BASE_LOG_H
#define MYMEDIA_BASE_LOG_H

#include <mymedia/base/base_exports.h>
#include <mymedia/base/status.h>
#include <spdlog/logger.h>
#include <cstddef>
#include <memory>
#include <string>

namespace mymedia::base
{

enum class LogLevel
{
    Trace,
    Debug,
    Info,
    Warn,
    Error,
    Off
};

inline constexpr std::size_t kDefaultLogFileSizeBytes{10 * 1024 * 1024};
inline constexpr std::size_t kDefaultLogMaxFiles{3};

struct LogConfig
{
    LogLevel level{LogLevel::Info};
    bool enableConsole{true};
    std::string filePath;
    std::size_t maxFileSizeBytes{kDefaultLogFileSizeBytes};
    std::size_t maxFiles{kDefaultLogMaxFiles};
    LogLevel flushOn{LogLevel::Warn};
};

MYMEDIA_BASE_API Status initLog(const LogConfig& config);
MYMEDIA_BASE_API void initLog(LogLevel level = LogLevel::Info);
MYMEDIA_BASE_API void setLogLevel(LogLevel level);
MYMEDIA_BASE_API void flushLog();
MYMEDIA_BASE_API std::shared_ptr<spdlog::logger> defaultLogger();

} // namespace mymedia::base

#define MYMEDIA_LOG_TRACE(...) ::mymedia::base::defaultLogger()->log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::trace, __VA_ARGS__)
#define MYMEDIA_LOG_DEBUG(...) ::mymedia::base::defaultLogger()->log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::debug, __VA_ARGS__)
#define MYMEDIA_LOG_INFO(...) ::mymedia::base::defaultLogger()->log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::info, __VA_ARGS__)
#define MYMEDIA_LOG_WARN(...) ::mymedia::base::defaultLogger()->log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::warn, __VA_ARGS__)
#define MYMEDIA_LOG_ERROR(...) ::mymedia::base::defaultLogger()->log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::err, __VA_ARGS__)

#endif // MYMEDIA_BASE_LOG_H
