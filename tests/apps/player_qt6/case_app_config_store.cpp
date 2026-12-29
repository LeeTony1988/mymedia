#include <gtest/gtest.h>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include "app_config_store.h"

namespace
{
TEST(AppConfigStoreTest, SavesAndLoadsAllFieldsAndCreatesDirectory)
{
    constexpr double kStoredVolume{0.42};
    QTemporaryDir root{};
    ASSERT_TRUE(root.isValid());
    const QString directory{root.filePath(QStringLiteral("nested/config"))};
    AppConfigStore store{directory};
    AppConfig expected{};
    expected.language = QStringLiteral("zh_CN");
    expected.fontFamily = QStringLiteral("Test Font");
    expected.volume = kStoredVolume;
    expected.muted = true;
    expected.loopMode = 2;
    expected.windowSize = {1440, 900};
    expected.playlist = {QStringLiteral("one.mp4"), QStringLiteral("two.mp3")};
    ASSERT_TRUE(store.save(expected));
    EXPECT_TRUE(QFile::exists(store.filePath()));
    const AppConfig actual{store.load()};
    EXPECT_EQ(actual.language, expected.language);
    EXPECT_EQ(actual.fontFamily, expected.fontFamily);
    EXPECT_DOUBLE_EQ(actual.volume, expected.volume);
    EXPECT_EQ(actual.muted, expected.muted);
    EXPECT_EQ(actual.loopMode, expected.loopMode);
    EXPECT_EQ(actual.windowSize, expected.windowSize);
    EXPECT_EQ(actual.playlist, expected.playlist);
}

TEST(AppConfigStoreTest, HandlesMissingCorruptAndOutOfRangeData)
{
    constexpr double kUnityGain{1.0};
    constexpr double kNegativeVolume{-2.0};
    QTemporaryDir root{};
    ASSERT_TRUE(root.isValid());
    const QString directory{root.filePath(QStringLiteral("config"))};
    AppConfigStore missing{directory};
    const AppConfig defaults{missing.load()};
    EXPECT_TRUE(defaults.fontFamily.isEmpty());
    EXPECT_EQ(defaults.volume, AppConfig::kDefaultVolume);
    EXPECT_EQ(defaults.windowSize, AppConfig::kDefaultWindowSize);

    ASSERT_TRUE(QDir{}.mkpath(directory));
    QFile corrupt{missing.filePath()};
    ASSERT_TRUE(corrupt.open(QIODevice::WriteOnly));
    ASSERT_EQ(corrupt.write("{broken"), qsizetype{7});
    corrupt.close();
    const AppConfig recovered{missing.load()};
    EXPECT_EQ(recovered.volume, AppConfig::kDefaultVolume);
    EXPECT_EQ(recovered.loopMode, AppConfig::kMinLoopMode);

    QFile valid{missing.filePath()};
    ASSERT_TRUE(valid.open(QIODevice::WriteOnly | QIODevice::Truncate));
    // Amplified volumes were valid in earlier versions.
    valid.write(R"({"volume":2.5,"loopMode":99,"width":10,"height":-5,"playlist":["", "x.mp4"]})");
    valid.close();
    const AppConfig clamped{missing.load()};
    EXPECT_DOUBLE_EQ(clamped.volume, kUnityGain);
    EXPECT_EQ(clamped.loopMode, AppConfig::kMaxLoopMode);
    EXPECT_EQ(clamped.windowSize, AppConfig::kMinimumWindowSize);
    EXPECT_EQ(clamped.playlist, QStringList{QStringLiteral("x.mp4")});

    AppConfig negative{};
    negative.volume = kNegativeVolume;
    negative.loopMode = -1;
    negative.windowSize = {10, -5};
    ASSERT_TRUE(missing.save(negative));
    const AppConfig savedClamped{missing.load()};
    EXPECT_DOUBLE_EQ(savedClamped.volume, AppConfig::kMinVolume);
    EXPECT_EQ(savedClamped.loopMode, AppConfig::kMinLoopMode);
    EXPECT_EQ(savedClamped.windowSize, AppConfig::kMinimumWindowSize);
}
} // namespace
