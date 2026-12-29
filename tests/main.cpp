#include <gtest/gtest.h>

#include <clocale>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace
{

std::string trim(const std::string& s)
{
    const auto first{s.find_first_not_of(" \t\r\n")};
    if (first == std::string::npos)
    {
        return "";
    }
    const auto last{s.find_last_not_of(" \t\r\n")};
    return s.substr(first, last - first + 1);
}

bool hasExplicitGtestFilter(int argc, char* argv[])
{
    constexpr const char* kPrefix{"--gtest_filter"};
    const std::size_t prefixLen{std::strlen(kPrefix)};
    for (int i{1}; i < argc; ++i)
    {
        if (argv[i] != nullptr && std::strncmp(argv[i], kPrefix, prefixLen) == 0)
        {
            if (argv[i][prefixLen] == '\0' || argv[i][prefixLen] == '=')
            {
                return true;
            }
        }
    }
    return false;
}

std::string extractConfigPathArg(int& argc, char* argv[])
{
    std::string configPath{};
    int writeIdx{1};
    for (int i{1}; i < argc; ++i)
    {
        const std::string arg{argv[i] ? argv[i] : ""};
        if (arg == "--config" && i + 1 < argc)
        {
            configPath = argv[++i];
            continue;
        }
        constexpr const char* kPrefix{"--config="};
        if (arg.rfind(kPrefix, 0) == 0)
        {
            configPath = arg.substr(std::strlen(kPrefix));
            continue;
        }
        argv[writeIdx++] = argv[i];
    }
    argc = writeIdx;
    return configPath;
}

std::string loadFilterFromConfig(const std::string& filePath)
{
    std::ifstream ifs{filePath};
    if (!ifs.is_open())
    {
        throw std::runtime_error("Failed to open test cases config: " + filePath);
    }

    std::vector<std::string> positive;
    std::vector<std::string> negative;
    std::string rawLine;
    while (std::getline(ifs, rawLine))
    {
        const std::string line{trim(rawLine)};
        if (line.empty() || line[0] == '#' || line.rfind("//", 0) == 0)
        {
            continue;
        }
        if (line[0] == '-')
        {
            const std::string pattern{trim(line.substr(1))};
            if (!pattern.empty())
            {
                negative.push_back(pattern);
            }
        }
        else
        {
            positive.push_back(line);
        }
    }

    std::ostringstream oss;
    if (!positive.empty())
    {
        for (std::size_t i{0}; i < positive.size(); ++i)
        {
            if (i > 0)
            {
                oss << ':';
            }
            oss << positive[i];
        }
    }
    else if (!negative.empty())
    {
        oss << '*';
    }

    if (!negative.empty())
    {
        oss << '-';
        for (std::size_t i{0}; i < negative.size(); ++i)
        {
            if (i > 0)
            {
                oss << ':';
            }
            oss << negative[i];
        }
    }

    return oss.str();
}

void setupUtf8Console()
{
#if defined(_WIN32)
    std::setlocale(LC_ALL, ".utf-8");
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#elif defined(__APPLE__)
    std::setlocale(LC_ALL, "UTF-8");
#elif defined(__unix__)
    std::setlocale(LC_ALL, "C.utf-8");
#endif
}

} // namespace

int main(int argc, char* argv[])
{
    setupUtf8Console();

    const bool explicitFilter{hasExplicitGtestFilter(argc, argv)};
    std::string configPath{extractConfigPathArg(argc, argv)};
    if (configPath.empty())
    {
#ifdef MYMEDIA_TEST_CASES_CONFIG_PATH
        configPath = MYMEDIA_TEST_CASES_CONFIG_PATH;
#else
        configPath = "./cases_config.txt";
#endif
    }

    testing::InitGoogleTest(&argc, argv);

    if (!explicitFilter)
    {
        try
        {
            const std::string filter{loadFilterFromConfig(configPath)};
            if (filter.empty())
            {
                std::cerr << "[mymedia_tests] Error: no active test patterns in " << configPath << std::endl;
                return EXIT_FAILURE;
            }
            else
            {
                std::cout << "[mymedia_tests] Loaded filter from " << configPath << ": " << filter << std::endl;
            }
            testing::GTEST_FLAG(filter) = filter;
        }
        catch (const std::exception& e)
        {
            std::cerr << "[mymedia_tests] " << e.what() << std::endl;
            return EXIT_FAILURE;
        }
    }

    const int result{RUN_ALL_TESTS()};
    const int runnableTestCount{testing::UnitTest::GetInstance()->test_to_run_count()};
    if (runnableTestCount == 0)
    {
        std::cerr << "[mymedia_tests] Error: gtest filter selected zero runnable tests" << std::endl;
        return EXIT_FAILURE;
    }

    return result;
}
