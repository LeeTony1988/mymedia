#include <gtest/gtest.h>
#include <QFile>
#include <QTemporaryDir>
#include <QUrl>
#include "playlist_model.h"

namespace
{
TEST(PlaylistModelTest, AddsNormalizesDeduplicatesAndExposesRoles)
{
    QTemporaryDir root{};
    ASSERT_TRUE(root.isValid());
    const QString existing{root.filePath(QStringLiteral("sample.mp4"))};
    QFile file{existing};
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.close();
    const QString missing{root.filePath(QStringLiteral("missing.mp4"))};
    PlaylistModel model{};
    model.addFile({});
    model.addFile(QUrl::fromLocalFile(existing).toString());
    model.addFile(existing);
    model.addFiles({missing, existing, QStringLiteral(" ")});
    EXPECT_EQ(model.count(), 2);
    EXPECT_EQ(model.pathAt(0), PlaylistModel::normalizedPath(existing));
    EXPECT_EQ(model.pathAt(1), PlaylistModel::normalizedPath(missing));
    EXPECT_EQ(model.data(model.index(0), PlaylistModel::TitleRole).toString(), QStringLiteral("sample.mp4"));
    EXPECT_EQ(model.data(model.index(0), PlaylistModel::PathRole).toString(), model.pathAt(0));
    EXPECT_TRUE(model.data(model.index(0), PlaylistModel::ExistsRole).toBool());
    EXPECT_FALSE(model.data(model.index(1), PlaylistModel::ExistsRole).toBool());
    EXPECT_TRUE(model.pathAt(-1).isEmpty());
    EXPECT_TRUE(model.pathAt(9).isEmpty());
}

TEST(PlaylistModelTest, MaintainsCurrentIndexAcrossRemovalAndClear)
{
    PlaylistModel model{};
    model.addFiles({QStringLiteral("a.mp4"), QStringLiteral("b.mp4"), QStringLiteral("c.mp4")});
    model.setCurrentIndex(1);
    model.removeAt(0);
    EXPECT_EQ(model.currentIndex(), 0);
    EXPECT_EQ(model.count(), 2);
    model.removeAt(0);
    EXPECT_EQ(model.currentIndex(), 0);
    EXPECT_EQ(model.count(), 1);
    model.removeAt(0);
    EXPECT_EQ(model.currentIndex(), PlaylistModel::kNoSelection);
    EXPECT_EQ(model.count(), 0);
    model.addFiles({QStringLiteral("d.mp4"), QStringLiteral("e.mp4"), QStringLiteral("f.mp4")});
    model.setCurrentIndex(1);
    model.removeAt(2);
    EXPECT_EQ(model.currentIndex(), 1);
    model.removeAt(8);
    EXPECT_EQ(model.currentIndex(), 1);
    model.clear();
    EXPECT_EQ(model.currentIndex(), PlaylistModel::kNoSelection);
    EXPECT_EQ(model.count(), 0);
}
} // namespace
