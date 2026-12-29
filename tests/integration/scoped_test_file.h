#ifndef MYMEDIA_TESTS_INTEGRATION_SCOPED_TEST_FILE_H
#define MYMEDIA_TESTS_INTEGRATION_SCOPED_TEST_FILE_H

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace mymedia::tests
{
// Reserve a private directory atomically. The recorder creates uniquely suffixed
// sidecars, so cleanup must cover them even when an assertion ends the test.
class ScopedTestFile final
{
public:
    explicit ScopedTestFile(const std::string& filename)
    {
        static std::atomic<unsigned long long> sequence{};
        const std::string stamp{std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())};
        do
        {
            m_directory = std::filesystem::path{MYMEDIA_TEST_TEMP_DIR}
                / ("mymedia-test-" + stamp + "-" + std::to_string(++sequence));
        } while (!std::filesystem::create_directory(m_directory));
        m_path = (m_directory / filename).string();
    }

    ~ScopedTestFile()
    {
        std::error_code error{};
        std::filesystem::remove_all(m_directory, error);
        EXPECT_FALSE(error) << m_directory << ": " << error.message();
    }

    const std::string& path() const noexcept { return m_path; }

    bool hasPartialFile() const
    {
        for (const auto& entry : std::filesystem::directory_iterator(m_directory))
            if (entry.path().extension() == ".part")
                return true;
        return false;
    }

private:
    std::filesystem::path m_directory{};
    std::string m_path{};
    ScopedTestFile(const ScopedTestFile&);
    ScopedTestFile& operator=(const ScopedTestFile&);
};
}
#endif
