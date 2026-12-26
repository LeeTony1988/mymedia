#include <gtest/gtest.h>
#include <mymedia/base/log.h>
#include <mymedia/base/status.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
using namespace mymedia::base;

constexpr std::size_t kDatePrefixLength{11};
constexpr std::size_t kYearStartIndex{1};
constexpr std::size_t kFirstSeparatorIndex{5};
constexpr std::size_t kSecondSeparatorIndex{8};
constexpr std::size_t kRotationFileSizeBytes{256};
constexpr std::size_t kRotationFileCount{2};
constexpr int kRotationEntryCount{12};

class TemporaryLogDirectory final
{
public:
    explicit TemporaryLogDirectory(const std::string& prefix)
    {
        const std::filesystem::path root{std::filesystem::temp_directory_path()};
        do
        {
            const std::chrono::steady_clock::rep timestamp{std::chrono::steady_clock::now().time_since_epoch().count()};
            m_path = root / (prefix + std::to_string(timestamp));
        }
        while (!std::filesystem::create_directory(m_path));
    }

    ~TemporaryLogDirectory()
    {
        std::error_code error{};
        std::filesystem::remove_all(m_path, error);
        EXPECT_FALSE(error) << m_path << " " << error.message();
    }

    const std::filesystem::path& path() const
    {
        return m_path;
    }

private:
    std::filesystem::path m_path{};
};

bool hasDatePrefix(const std::string& line)
{
    if (line.size() < kDatePrefixLength || line.front() != '[' || line[kYearStartIndex] != '2'
        || line[kFirstSeparatorIndex] != '-' || line[kSecondSeparatorIndex] != '-')
    {
        return false;
    }
    for (std::size_t index{kYearStartIndex}; index < kDatePrefixLength; ++index)
    {
        if (index == kFirstSeparatorIndex || index == kSecondSeparatorIndex)
        {
            continue;
        }
        if (line[index] < '0' || line[index] > '9')
        {
            return false;
        }
    }
    return true;
}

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
    const TemporaryLogDirectory tempDir{"mymedia_log_test_"};
    const std::filesystem::path logFile{tempDir.path() / "nested" / "mymedia.log"};
    LogConfig config{};
    config.level = LogLevel::Debug;
    config.enableConsole = false;
    config.filePath = logFile.string();
    config.maxFileSizeBytes = kRotationFileSizeBytes;
    config.maxFiles = kRotationFileCount;
    config.flushOn = LogLevel::Warn;

    const Status status{initLog(config)};
    ASSERT_TRUE(status.ok()) << status.message;

    for (int i{0}; i < kRotationEntryCount; ++i)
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
    const std::filesystem::path rotatedFile{logFile.parent_path() / "mymedia.1.log"};
    EXPECT_TRUE(std::filesystem::exists(rotatedFile));

    const std::string content{readFileText(logFile) + readFileText(rotatedFile)};
    EXPECT_NE(content.find("rotating log entry index=" + std::to_string(kRotationEntryCount - 1)), std::string::npos);
    EXPECT_NE(content.find("case_log_and_status.cpp:"), std::string::npos);
    EXPECT_NE(content.find("TestBody"), std::string::npos);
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

TEST(LogAndStatusTest, RejectsZeroMaxFilesForFileLogging)
{
    LogConfig config;
    config.filePath = "logs/invalid-max-files.log";
    config.maxFileSizeBytes = 1024;
    config.maxFiles = 0;

    const Status status{initLog(config)};
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code, ErrorCode::InvalidArgument);
}

TEST(LogAndStatusTest, InitLogLevelPreservesFileSinkDatePattern)
{
    const TemporaryLogDirectory tempDir{"mymedia_log_pattern_test_"};
    const std::filesystem::path logFile{tempDir.path() / "mymedia.log"};
    LogConfig config;
    config.level = LogLevel::Info;
    config.enableConsole = false;
    config.filePath = logFile.string();
    config.maxFileSizeBytes = 1024;
    config.maxFiles = 1;
    config.flushOn = LogLevel::Warn;

    const Status initStatus{initLog(config)};
    ASSERT_TRUE(initStatus.ok()) << initStatus.message;
    initLog(LogLevel::Debug);
    MYMEDIA_LOG_DEBUG("date pattern preservation entry");
    flushLog();

    LogConfig consoleOnly;
    consoleOnly.level = LogLevel::Info;
    consoleOnly.enableConsole = true;
    ASSERT_TRUE(initLog(consoleOnly).ok());

    ASSERT_TRUE(std::filesystem::exists(logFile));
    const std::string content{readFileText(logFile)};
    const std::string marker{"date pattern preservation entry"};
    const std::size_t entryPosition{content.find(marker)};
    ASSERT_NE(entryPosition, std::string::npos);
    const std::size_t previousLineBreak{content.rfind('\n', entryPosition)};
    const std::size_t lineStart{previousLineBreak == std::string::npos ? 0 : previousLineBreak + 1};
    EXPECT_TRUE(hasDatePrefix(content.substr(lineStart, entryPosition - lineStart + marker.size())));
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
