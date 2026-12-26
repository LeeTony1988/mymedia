#include <gtest/gtest.h>
#include <mymedia/base/log.h>
#include <mymedia/base/status.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
using namespace mymedia::base;

std::string readFileText(const std::filesystem::path& path)
{
    std::ifstream ifs(path);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

TEST(LogAndStatusTest, SharedLoggerFollowsLevelChanges)
{
    auto logger{defaultLogger()};
    initLog(LogLevel::Warn);
    EXPECT_EQ(logger, defaultLogger());
    EXPECT_FALSE(logger->should_log(spdlog::level::info));
    EXPECT_TRUE(logger->should_log(spdlog::level::warn));
    setLogLevel(LogLevel::Off);
    MYMEDIA_LOG_TRACE("trace");
    MYMEDIA_LOG_DEBUG("debug");
    MYMEDIA_LOG_INFO("info");
    MYMEDIA_LOG_WARN("warning");
    MYMEDIA_LOG_ERROR("error");
    EXPECT_FALSE(logger->should_log(spdlog::level::err));
    setLogLevel(LogLevel::Info);
    EXPECT_TRUE(logger->should_log(spdlog::level::info));
}

TEST(LogAndStatusTest, WritesAndRotatesLogFiles)
{
    const auto tempDir{std::filesystem::temp_directory_path() / "mymedia_log_test"};
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);

    const auto logFile{tempDir / "nested" / "mymedia.log"};
    LogConfig config;
    config.level = LogLevel::Debug;
    config.enableConsole = false;
    config.filePath = logFile.string();
    config.maxFileSizeBytes = 256;
    config.maxFiles = 2;
    config.flushOn = LogLevel::Warn;

    const auto status{initLog(config)};
    ASSERT_TRUE(status.ok()) << status.message;

    for (int i{0}; i < 12; ++i)
    {
        MYMEDIA_LOG_INFO("rotating log entry index={} payload=0123456789abcdef0123456789abcdef", i);
    }
    flushLog();

    // Release the file sink handle before inspecting/removing files on Windows.
    LogConfig consoleOnly;
    consoleOnly.level = LogLevel::Info;
    consoleOnly.enableConsole = true;
    ASSERT_TRUE(initLog(consoleOnly).ok());

    ASSERT_TRUE(std::filesystem::exists(logFile));
    const auto rotatedFile{tempDir / "nested" / "mymedia.1.log"};
    EXPECT_TRUE(std::filesystem::exists(rotatedFile));

    const std::string content{readFileText(logFile) + readFileText(rotatedFile)};
    EXPECT_NE(content.find("rotating log entry index=11"), std::string::npos);
    EXPECT_NE(content.find("case_log_and_status.cpp:"), std::string::npos);
    EXPECT_NE(content.find("TestBody"), std::string::npos);

    std::filesystem::remove_all(tempDir, ec);
}

TEST(LogAndStatusTest, RejectsInvalidFileLogConfig)
{
    LogConfig badSize;
    badSize.filePath = "logs/invalid.log";
    badSize.maxFileSizeBytes = 0;
    const auto status{initLog(badSize)};
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code, ErrorCode::InvalidArgument);
}

TEST(LogAndStatusTest, PreservesCodeAndMessage)
{
    EXPECT_TRUE(Status::Ok().ok());
    const auto error{Status::Error(ErrorCode::OpenFailed, "missing")};
    EXPECT_FALSE(error.ok());
    EXPECT_EQ(error.code, ErrorCode::OpenFailed);
    EXPECT_EQ(error.message, "missing");
}
} // namespace
