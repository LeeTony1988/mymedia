#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QQmlEngine>
#include "i18n_manager.h"
#include "qt_test_helper.h"

namespace
{
TEST(I18nManagerTest, LoadsChineseAndRestoresEnglish)
{
    ensureGuiApplication();
    QQmlEngine engine{};
    I18nManager manager{&engine};
    int changed{0};
    QObject::connect(&manager, &I18nManager::languageChanged, [&changed] { ++changed; });
    ASSERT_TRUE(manager.setLanguage(QStringLiteral("zh")));
    EXPECT_EQ(manager.language(), QStringLiteral("zh_CN"));
    EXPECT_TRUE(manager.isChinese());
    EXPECT_EQ(QCoreApplication::translate("TitleBar", "Open local file"), QString::fromUtf8(u8"\u6253\u5F00\u672C\u5730\u6587\u4EF6"));
    EXPECT_EQ(QCoreApplication::translate("ShortcutsPopup", "Keyboard shortcuts"), QString::fromUtf8(u8"\u5FEB\u6377\u952E"));
    EXPECT_EQ(changed, 1);
    ASSERT_TRUE(manager.setLanguage(QStringLiteral("zh_CN")));
    EXPECT_EQ(changed, 1);
    ASSERT_TRUE(manager.setLanguage(QStringLiteral("en_US")));
    EXPECT_EQ(manager.language(), QStringLiteral("en"));
    EXPECT_FALSE(manager.isChinese());
    EXPECT_EQ(QCoreApplication::translate("TitleBar", "Open local file"), QStringLiteral("Open local file"));
    EXPECT_EQ(changed, 2);
}

TEST(I18nManagerTest, TogglesAndDetectsSystemLanguage)
{
    ensureGuiApplication();
    QQmlEngine engine{};
    I18nManager manager{&engine};
    const QString detected{I18nManager::detectSystemLanguage()};
    EXPECT_TRUE(detected == QStringLiteral("zh_CN") || detected == QStringLiteral("en"));
    ASSERT_TRUE(manager.setLanguage(QStringLiteral("en")));
    manager.toggleLanguage();
    EXPECT_TRUE(manager.isChinese());
    manager.toggleLanguage();
    EXPECT_FALSE(manager.isChinese());
}
} // namespace
