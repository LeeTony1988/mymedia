#include <gtest/gtest.h>
#include "cli_options.h"
#include <array>

namespace
{
constexpr int kDefaultLayout{1};
constexpr int kDurationMs{1500};
constexpr std::array<int, 6> kLayouts{1, 4, 9, 16, 32, 64};

TEST(CliOptionsTest, TC_CLI_01_Defaults)
{
    CliOptions options{};
    QString error{};
    ASSERT_TRUE(options.parse({"player"}, &error)) << error.toStdString();
    EXPECT_EQ(options.layout, kDefaultLayout);
    EXPECT_FALSE(options.mixAll);
    EXPECT_FALSE(options.fillAll);
    EXPECT_EQ(options.streamBackend, QStringLiteral("protocol"));
    EXPECT_TRUE(options.mediaFiles.isEmpty());
    EXPECT_TRUE(options.mediaFile.isEmpty());
    EXPECT_EQ(options.rhi, QStringLiteral("d3d11"));
    EXPECT_TRUE(options.language.isEmpty());
    EXPECT_TRUE(options.configDir.isEmpty());
    EXPECT_TRUE(options.logFile.isEmpty());
    EXPECT_FALSE(options.autoExit);
    EXPECT_FALSE(options.osd);
    EXPECT_EQ(options.maxDurationMs, 0);
    EXPECT_FALSE(options.help);
}

TEST(CliOptionsTest, TC_CLI_02_LayoutsBackendsAndOrderedMedia)
{
    const QStringList paths{"a.mp4", "rtmp://127.0.0.1:1935/live/s1", "b.mp4"};
    for (const int layout : kLayouts)
    {
        for (const QString& backend : QStringList{"protocol", "ffmpeg"})
        {
            SCOPED_TRACE(layout);
            SCOPED_TRACE(backend.toStdString());
            CliOptions options{};
            QString error{};
            ASSERT_TRUE(options.parse({"player", paths.front(), "--layout", QString::number(layout),
                "--mix-all", "--stream-backend", backend, paths.at(1), "--fill-all", "--rhi", "opengl",
                "--lang", "zh", "--config-dir", "cfg", "--log-file", "app.log", "--auto-exit",
                "--max-duration-ms", QString::number(kDurationMs), "--osd", paths.back()}, &error))
                << error.toStdString();
            EXPECT_EQ(options.layout, layout);
            EXPECT_TRUE(options.mixAll);
            EXPECT_TRUE(options.fillAll);
            EXPECT_EQ(options.streamBackend, backend);
            EXPECT_EQ(options.mediaFiles, paths);
            EXPECT_EQ(options.mediaFile, paths.front());
            EXPECT_EQ(options.rhi, QStringLiteral("opengl"));
            EXPECT_EQ(options.language, QStringLiteral("zh"));
            EXPECT_EQ(options.configDir, QStringLiteral("cfg"));
            EXPECT_EQ(options.logFile, QStringLiteral("app.log"));
            EXPECT_TRUE(options.autoExit);
            EXPECT_EQ(options.maxDurationMs, kDurationMs);
            EXPECT_TRUE(options.osd);
        }
    }
    CliOptions options{};
    ASSERT_TRUE(options.parse({"player", "--mix-all"}));
    EXPECT_TRUE(options.mixAll);
    EXPECT_FALSE(options.fillAll);
    ASSERT_TRUE(options.parse({"player", "--fill-all"}));
    EXPECT_FALSE(options.mixAll);
    EXPECT_TRUE(options.fillAll);
}

TEST(CliOptionsTest, TC_CLI_03_HelpUsageListsDesignedParameters)
{
    CliOptions options{};
    QString error{};
    ASSERT_TRUE(options.parse({"player", "--help"}, &error));
    EXPECT_TRUE(options.help);
    const QString usage{options.usage()};
    for (const char* name : {"--rhi", "--lang", "--config-dir", "--log-file", "--auto-exit",
             "--max-duration-ms", "--osd", "--help", "--layout", "--mix-all", "--fill-all", "--stream-backend"})
        EXPECT_TRUE(usage.contains(QLatin1String{name})) << name;
}

TEST(CliOptionsTest, TC_CLI_04_RejectsInvalidArguments)
{
    const QList<QStringList> invalid{
        {"--layout", "0"}, {"--layout", "2"}, {"--layout", "3"}, {"--layout", "128"},
        {"--layout", "abc"}, {"--layout"}, {"--layout", "--osd"}, {"--stream-backend", "unknown"},
        {"--stream-backend"}, {"--unknown"}, {"--rhi"}, {"--lang"}, {"--config-dir"}, {"--log-file"},
        {"--rhi", "vulkan"}, {"--lang", "unknown"}, {"--max-duration-ms"}, {"--max-duration-ms", "0"},
        {"--max-duration-ms", "-5"}, {"--max-duration-ms", "abc"}};
    for (const QStringList& arguments : invalid)
    {
        SCOPED_TRACE(arguments.join(' ').toStdString());
        CliOptions options{};
        QString error{};
        EXPECT_FALSE(options.parse(QStringList{"player"} + arguments, &error));
        EXPECT_FALSE(error.isEmpty());
    }
}
} // namespace
