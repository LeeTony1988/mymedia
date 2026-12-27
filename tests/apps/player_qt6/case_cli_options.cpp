#include <gtest/gtest.h>
#include "cli_options.h"

namespace
{
TEST(CliOptionsTest, ParsesDefaultsAndCompleteArguments)
{
    CliOptions options{};
    QString error{};
    ASSERT_TRUE(options.parse({QStringLiteral("player")}, &error)) << error.toStdString();
    EXPECT_EQ(options.rhi, QStringLiteral("d3d11"));
    EXPECT_FALSE(options.autoExit);
    EXPECT_FALSE(options.osd);
    EXPECT_EQ(options.maxDurationMs, 0);
    EXPECT_FALSE(options.help);

    ASSERT_TRUE(options.parse({QStringLiteral("player"), QStringLiteral("movie.mp4"), QStringLiteral("--rhi"), QStringLiteral("opengl"), QStringLiteral("--lang"), QStringLiteral("zh"), QStringLiteral("--config-dir"), QStringLiteral("cfg"), QStringLiteral("--log-file"), QStringLiteral("app.log"), QStringLiteral("--auto-exit"), QStringLiteral("--max-duration-ms"), QStringLiteral("1500"), QStringLiteral("--osd")}, &error)) << error.toStdString();
    EXPECT_EQ(options.mediaFile, QStringLiteral("movie.mp4"));
    EXPECT_EQ(options.rhi, QStringLiteral("opengl"));
    EXPECT_EQ(options.language, QStringLiteral("zh"));
    EXPECT_EQ(options.configDir, QStringLiteral("cfg"));
    EXPECT_EQ(options.logFile, QStringLiteral("app.log"));
    EXPECT_TRUE(options.autoExit);
    EXPECT_EQ(options.maxDurationMs, 1500);
    EXPECT_TRUE(options.osd);
}

TEST(CliOptionsTest, HelpUsageListsDesignedParameters)
{
    CliOptions options{};
    QString error{};
    ASSERT_TRUE(options.parse({QStringLiteral("player"), QStringLiteral("--help")}, &error));
    EXPECT_TRUE(options.help);
    const QString usage{options.usage()};
    for (const QString& name : {QStringLiteral("--rhi"), QStringLiteral("--lang"), QStringLiteral("--config-dir"), QStringLiteral("--log-file"), QStringLiteral("--auto-exit"), QStringLiteral("--max-duration-ms"), QStringLiteral("--osd"), QStringLiteral("--help")})
        EXPECT_TRUE(usage.contains(name)) << name.toStdString();
}

TEST(CliOptionsTest, RejectsInvalidArguments)
{
    const QList<QStringList> invalid{
        {QStringLiteral("player"), QStringLiteral("--unknown")},
        {QStringLiteral("player"), QStringLiteral("--rhi")},
        {QStringLiteral("player"), QStringLiteral("--lang")},
        {QStringLiteral("player"), QStringLiteral("--config-dir")},
        {QStringLiteral("player"), QStringLiteral("--rhi"), QStringLiteral("vulkan")},
        {QStringLiteral("player"), QStringLiteral("--max-duration-ms"), QStringLiteral("0")},
        {QStringLiteral("player"), QStringLiteral("--max-duration-ms"), QStringLiteral("-5")},
        {QStringLiteral("player"), QStringLiteral("--max-duration-ms"), QStringLiteral("abc")},
        {QStringLiteral("player"), QStringLiteral("a.mp4"), QStringLiteral("b.mp4")}};
    for (const QStringList& arguments : invalid)
    {
        CliOptions options{};
        QString error{};
        EXPECT_FALSE(options.parse(arguments, &error));
        EXPECT_FALSE(error.isEmpty());
    }
}
} // namespace
