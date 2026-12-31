#include <mymedia/base/log.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <filesystem>
#include <mutex>
#include <vector>

namespace mymedia::base
{
namespace
{

constexpr const char* kConsolePattern{"[%H:%M:%S.%e] [%^%l%$] [%t] [%!:%s:%#] %v"};
constexpr const char* kFilePattern{"[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] [%!:%s:%#] %v"};

spdlog::level::level_enum toSpdlogLevel(LogLevel level)
{
    using namespace spdlog::level;
    switch (level)
    {
    case LogLevel::Trace:
        return trace;
    case LogLevel::Debug:
        return debug;
    case LogLevel::Info:
        return info;
    case LogLevel::Warn:
        return warn;
    case LogLevel::Error:
        return err;
    case LogLevel::Off:
        return off;
    }
    return info;
}

struct LoggerHolder
{
    std::mutex m_mutex;
    std::shared_ptr<spdlog::logger> m_logger;

    LoggerHolder()
    {
        auto sink{std::make_shared<spdlog::sinks::stdout_color_sink_mt>()};
        sink->set_pattern(kConsolePattern);
        m_logger = std::make_shared<spdlog::logger>("mymedia", std::move(sink));
        m_logger->set_level(spdlog::level::info);
        m_logger->flush_on(spdlog::level::warn);
    }
};

LoggerHolder& loggerHolder()
{
    // Avoid spdlog's per-module header-only registry. Every DLL/app shares this holder.
    static LoggerHolder holder;
    return holder;
}

} // namespace

std::shared_ptr<spdlog::logger> defaultLogger()
{
    LoggerHolder& holder{loggerHolder()};
    std::lock_guard<std::mutex> lock(holder.m_mutex);
    return holder.m_logger;
}

Status initLog(const LogConfig& config)
{
    if (!config.filePath.empty() && config.maxFileSizeBytes == 0)
    {
        return Status::Error(ErrorCode::InvalidArgument, "maxFileSizeBytes must be greater than zero");
    }
    if (!config.filePath.empty() && config.maxFiles == 0)
    {
        return Status::Error(ErrorCode::InvalidArgument, "maxFiles must be greater than zero");
    }

    std::vector<spdlog::sink_ptr> sinks;
    if (config.enableConsole)
    {
        auto consoleSink{std::make_shared<spdlog::sinks::stdout_color_sink_mt>()};
        consoleSink->set_pattern(kConsolePattern);
        sinks.push_back(std::move(consoleSink));
    }

    if (!config.filePath.empty())
    {
        try
        {
            const std::filesystem::path logPath(config.filePath);
            if (logPath.has_parent_path())
            {
                std::error_code ec;
                std::filesystem::create_directories(logPath.parent_path(), ec);
                if (ec)
                {
                    return Status::Error(ErrorCode::OpenFailed, "Failed to create log directory: " + ec.message());
                }
            }
            auto fileSink{std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                config.filePath, config.maxFileSizeBytes, config.maxFiles)};
            fileSink->set_pattern(kFilePattern);
            sinks.push_back(std::move(fileSink));
        }
        catch (const std::exception& ex)
        {
            return Status::Error(ErrorCode::OpenFailed, std::string("Failed to open log file: ") + ex.what());
        }
    }

    if (sinks.empty())
    {
        sinks.push_back(std::make_shared<spdlog::sinks::null_sink_mt>());
    }

    auto logger{std::make_shared<spdlog::logger>("mymedia", sinks.begin(), sinks.end())};
    logger->set_level(toSpdlogLevel(config.level));
    logger->flush_on(toSpdlogLevel(config.flushOn));

    LoggerHolder& holder{loggerHolder()};
    std::lock_guard<std::mutex> lock(holder.m_mutex);
    holder.m_logger = std::move(logger);
    return Status::Ok();
}

void initLog(LogLevel level)
{
    setLogLevel(level);
}

void setLogLevel(LogLevel level)
{
    defaultLogger()->set_level(toSpdlogLevel(level));
}

void flushLog()
{
    defaultLogger()->flush();
}

} // namespace mymedia::base
