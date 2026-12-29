#include "qt_test_helper.h"
#include "i18n_manager.h"
#include "integration/stage_b_audio.h"
#include "multi_pane_controller.h"
#include <QDragEnterEvent>
#include <QFileInfo>
#include <QMetaProperty>
#include <QMimeData>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

namespace
{
constexpr int kUiTimeoutMs{3000};
constexpr int kQuad{4};
constexpr int kFirstPane{0};
constexpr int kFirstTrack{0};
constexpr int kSecondPane{1};
constexpr int kSampleDurationSec{2};
constexpr int kSuccess{0};
constexpr double kRightPaneCenter{0.75};
constexpr double kTopRowCenter{0.25};

QQuickItem* findItem(QQuickItem* parent, const QString& name)
{
    for (QQuickItem* child : parent->childItems())
    {
        if (child->objectName() == name)
            return child;
        if (QQuickItem* match{findItem(child, name)})
            return match;
    }
    return nullptr;
}

class LocalFileDialogTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        ASSERT_NE(ensureGuiApplication(), nullptr);
    }

    void SetUp() override
    {
        ASSERT_TRUE(QCoreApplication::testAttribute(Qt::AA_DontUseNativeDialogs));
        ASSERT_NO_FATAL_FAILURE(m_audio.initialize());
        m_controller = std::make_unique<MultiPaneController>(nullptr, &m_i18n);
        QObject::connect(&m_engine, &QQmlEngine::warnings, &m_engine, [](const QList<QQmlError>& errors) {
            for (const QQmlError& error : errors)
                ADD_FAILURE() << error.toString().toStdString();
        });
        m_engine.setInitialProperties({{"controller", QVariant::fromValue(m_controller.get())},
            {"i18n", QVariant::fromValue(&m_i18n)}});
        m_engine.loadFromModule("MyMedia.Player", "Main");
        ASSERT_FALSE(m_engine.rootObjects().isEmpty());
        m_window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().first());
        ASSERT_NE(m_window, nullptr);
        ASSERT_TRUE(QTest::qWaitForWindowExposed(m_window, kUiTimeoutMs));
        const QList<QObject*> dialogs{m_window->findChildren<QObject*>("localFileDialog")};
        ASSERT_EQ(dialogs.size(), 1);
        m_dialog = dialogs.first();
        ASSERT_TRUE(m_directory.isValid());
        ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
            {"-nostdin", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "anullsrc",
             "-t", QString::number(kSampleDurationSec), "-c:a", "pcm_s16le", "-y", m_path}), kSuccess);
        ASSERT_TRUE(m_dialog->setProperty("currentFolder", QUrl::fromLocalFile(m_directory.path())));
    }

    void click(const QString& name)
    {
        SCOPED_TRACE(name.toStdString());
        QQuickItem* item{};
        ASSERT_TRUE(QTest::qWaitFor([&] {
            item = findItem(m_window->contentItem(), name);
            return item && item->isVisible() && item->isEnabled() && !item->size().isEmpty();
        }, kUiTimeoutMs));
        QSignalSpy frame{m_window, &QQuickWindow::frameSwapped};
        m_window->update();
        ASSERT_TRUE(!frame.isEmpty() || frame.wait(kUiTimeoutMs));
        const QPoint point{item->mapToScene(item->boundingRect().center()).toPoint()};
        QTest::mouseMove(m_window, point);
        QSignalSpy clicks{item, SIGNAL(clicked())};
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, point);
        EXPECT_EQ(clicks.count(), 1);
    }

    void checkDialog(const char* mode = "OpenFiles")
    {
        ASSERT_TRUE(QTest::qWaitFor([this] { return m_dialog->property("visible").toBool(); }, kUiTimeoutMs));
        const QMetaObject* meta{m_dialog->metaObject()};
        const QMetaProperty property{meta->property(meta->indexOfProperty("fileMode"))};
        EXPECT_STREQ(property.enumerator().valueToKey(property.read(m_dialog).toInt()), mode);
        EXPECT_FALSE(m_window->property("playbackKeys").toBool());
    }

    void acceptFile()
    {
        // Depending on the style, Qt hosts the picker in the overlay or its own window.
        QQuickItem* row{};
        ASSERT_TRUE(QTest::qWaitFor([&] {
            for (QWindow* window : QGuiApplication::allWindows())
            {
                QQuickWindow* quick{qobject_cast<QQuickWindow*>(window)};
                if (!quick || !quick->isExposed())
                    continue;
                row = findItem(quick->contentItem(), "fileDialogDelegate0");
                if (row && row->isVisible() && !row->size().isEmpty()
                    && QFileInfo{row->property("fileUrl").toUrl().toLocalFile()} == QFileInfo{m_path})
                    return true;
            }
            return false;
        }, kUiTimeoutMs)) << m_dialog->property("currentFolder").toUrl().toString().toStdString();
        QSignalSpy accepted{m_dialog, SIGNAL(accepted())};
        const QPoint point{row->mapToScene(row->boundingRect().center()).toPoint()};
        QTest::mouseDClick(row->window(), Qt::LeftButton, Qt::NoModifier, point);
        ASSERT_TRUE(QTest::qWaitFor([&] { return accepted.count() == 1; }, kUiTimeoutMs));
        ASSERT_EQ(m_controller->playlistModel()->count(), 1);
        ASSERT_EQ(m_controller->playlistModel()->pathAt(kFirstTrack), m_path);
    }

    void expectPlayback()
    {
        ASSERT_NO_FATAL_FAILURE(checkDialog());
        ASSERT_NO_FATAL_FAILURE(acceptFile());
        EXPECT_TRUE(QTest::qWaitFor([this] { return m_controller->playing(); }, kUiTimeoutMs));
        EXPECT_EQ(m_controller->currentPath(), m_path);
    }

    QPoint topRightPaneCenter() const
    {
        return {qRound(m_window->width() * kRightPaneCenter), qRound(m_window->height() * kTopRowCenter)};
    }

    void openContextMenu()
    {
        m_controller->setLayoutCount(kQuad);
        QTest::mouseClick(m_window, Qt::RightButton, Qt::NoModifier, topRightPaneCenter());
        // A click during the enter transition can mask a close-before-signal bug.
        ASSERT_TRUE(QTest::qWaitFor([this] {
            QObject* menu{m_window->findChild<QObject*>("stageContextMenu")};
            return menu && menu->property("opened").toBool();
        }, kUiTimeoutMs));
        ASSERT_EQ(m_controller->focusPane(), kSecondPane);
    }

    QTemporaryDir m_directory{};
    const QString m_path{m_directory.filePath("local sample.wav")};
    stage_b::DummyAudio m_audio{};
    I18nManager m_i18n{nullptr};
    std::unique_ptr<MultiPaneController> m_controller{};
    QQmlApplicationEngine m_engine{};
    QQuickWindow* m_window{};
    QObject* m_dialog{};
};

TEST_F(LocalFileDialogTest, TitleBar)
{
    ASSERT_NO_FATAL_FAILURE(click("btnOpenFile"));
    expectPlayback();
}

TEST_F(LocalFileDialogTest, TitleButtonConsumesSpaceWhileFocused)
{
    ASSERT_TRUE(m_controller->openFile(m_path));
    ASSERT_TRUE(QTest::qWaitFor([this] { return m_controller->playing(); }, kUiTimeoutMs));
    m_controller->pauseAllPanes();
    QQuickItem* button{findItem(m_window->contentItem(), "btnOpenFile")};
    ASSERT_NE(button, nullptr);
    button->forceActiveFocus(Qt::TabFocusReason);
    ASSERT_TRUE(button->hasActiveFocus());
    EXPECT_FALSE(m_window->property("stageKeys").toBool());
    QTest::keyClick(m_window, Qt::Key_Space);
    ASSERT_NO_FATAL_FAILURE(checkDialog());
    EXPECT_TRUE(m_controller->paused());
}

TEST_F(LocalFileDialogTest, Welcome)
{
    ASSERT_NO_FATAL_FAILURE(click("btnWelcomeOpenFile"));
    expectPlayback();
}

TEST_F(LocalFileDialogTest, ContextMenu)
{
    ASSERT_NO_FATAL_FAILURE(openContextMenu());
    ASSERT_NO_FATAL_FAILURE(click("menuOpenFile"));
    EXPECT_FALSE(m_window->property("contextOpen").toBool());
    ASSERT_NO_FATAL_FAILURE(checkDialog());
    m_controller->setFocusPane(kFirstPane);
    ASSERT_NO_FATAL_FAILURE(acceptFile());
    EXPECT_TRUE(QTest::qWaitFor([this] { return m_controller->pane(kSecondPane)->playing(); }, kUiTimeoutMs));
    EXPECT_FALSE(m_controller->pane(kFirstPane)->hasMedia());
}

TEST_F(LocalFileDialogTest, ContextMenuFullscreen)
{
    ASSERT_NO_FATAL_FAILURE(openContextMenu());
    ASSERT_NO_FATAL_FAILURE(click("menuFullscreen"));
    EXPECT_FALSE(m_window->property("contextOpen").toBool());
    EXPECT_TRUE(QTest::qWaitFor([this] { return m_window->property("fullscreen").toBool(); }, kUiTimeoutMs));
}

TEST_F(LocalFileDialogTest, ContextMenuPlaylist)
{
    ASSERT_NO_FATAL_FAILURE(openContextMenu());
    ASSERT_NO_FATAL_FAILURE(click("menuPlaylist"));
    EXPECT_FALSE(m_window->property("contextOpen").toBool());
    EXPECT_TRUE(m_window->property("drawerOpen").toBool());
}

TEST_F(LocalFileDialogTest, ContextMenuShortcuts)
{
    ASSERT_NO_FATAL_FAILURE(openContextMenu());
    ASSERT_NO_FATAL_FAILURE(click("menuShortcuts"));
    EXPECT_FALSE(m_window->property("contextOpen").toBool());
    EXPECT_TRUE(m_window->property("shortcutsOpen").toBool());
    EXPECT_TRUE(QTest::qWaitFor([this] {
        QObject* popup{m_window->findChild<QObject*>("shortcutsPopup")};
        return popup && popup->property("opened").toBool();
    }, kUiTimeoutMs));
}

TEST_F(LocalFileDialogTest, ConsoleFocusKeepsKeysLocalAndAllowsClose)
{
    ASSERT_TRUE(m_controller->openFile(m_path));
    ASSERT_TRUE(QTest::qWaitFor([this] { return m_controller->playing(); }, kUiTimeoutMs));
    m_controller->pauseAllPanes();
    ASSERT_TRUE(m_controller->paused());
    const bool muted{m_controller->muted()};
    const bool osd{m_controller->osdVisible()};
    const auto toggleConsole{[this] {
        QTest::keyClick(m_window, Qt::Key_M, Qt::ControlModifier | Qt::ShiftModifier);
    }};
    toggleConsole();
    QQuickItem* slider{};
    ASSERT_TRUE(QTest::qWaitFor([&] {
        slider = findItem(m_window->contentItem(), "consoleGain");
        return slider && slider->isVisible();
    }, kUiTimeoutMs));
    ASSERT_TRUE(m_window->property("playbackKeys").toBool());
    QQuickItem* previousFocus{m_window->activeFocusItem()};
    ASSERT_NE(previousFocus, nullptr);
    slider->forceActiveFocus(Qt::TabFocusReason);
    ASSERT_TRUE(slider->hasActiveFocus());
    EXPECT_FALSE(m_window->property("stageKeys").toBool());
    EXPECT_FALSE(m_window->property("playbackKeys").toBool());
    const double gain{slider->property("value").toDouble()};
    QTest::keyClick(m_window, Qt::Key_Left);
    EXPECT_LT(slider->property("value").toDouble(), gain);
    for (const Qt::Key key : {Qt::Key_Right, Qt::Key_Up, Qt::Key_Down, Qt::Key_Space,
             Qt::Key_M, Qt::Key_F, Qt::Key_R, Qt::Key_O})
    {
        SCOPED_TRACE(key);
        QTest::keyClick(m_window, key);
        EXPECT_TRUE(m_controller->paused());
        EXPECT_EQ(m_controller->muted(), muted);
        EXPECT_EQ(m_controller->osdVisible(), osd);
        EXPECT_FLOAT_EQ(m_controller->volume(), slider->property("value").toDouble());
        EXPECT_FALSE(m_window->property("fullscreen").toBool());
    }
    previousFocus->forceActiveFocus(Qt::TabFocusReason);
    EXPECT_TRUE(m_window->property("consoleOpen").toBool());
    EXPECT_TRUE(m_window->property("playbackKeys").toBool());
    slider->forceActiveFocus(Qt::TabFocusReason);
    EXPECT_FALSE(m_window->property("playbackKeys").toBool());
    QTest::keyClick(m_window, Qt::Key_Escape);
    EXPECT_FALSE(m_window->property("consoleOpen").toBool());
    EXPECT_TRUE(m_window->property("playbackKeys").toBool());
    QTest::keyClick(m_window, Qt::Key_O);
    EXPECT_NE(m_controller->osdVisible(), osd);
    toggleConsole();
    QQuickItem* button{};
    ASSERT_TRUE(QTest::qWaitFor([&] {
        button = findItem(m_window->contentItem(), "btnOpenInOrder");
        return button && button->isVisible();
    }, kUiTimeoutMs));
    button->forceActiveFocus(Qt::TabFocusReason);
    EXPECT_FALSE(m_window->property("playbackKeys").toBool());
    toggleConsole();
    EXPECT_FALSE(m_window->property("consoleOpen").toBool());
}

TEST_F(LocalFileDialogTest, EmptyPlayButton)
{
    ASSERT_NO_FATAL_FAILURE(click("btnPlay"));
    expectPlayback();
}

TEST_F(LocalFileDialogTest, KeyboardShortcut)
{
    QTest::keyClick(m_window, Qt::Key_O, Qt::ControlModifier);
    expectPlayback();
}

TEST_F(LocalFileDialogTest, PlaylistAddsWithoutPlayback)
{
    ASSERT_TRUE(m_window->setProperty("drawerOpen", true));
    ASSERT_NO_FATAL_FAILURE(click("btnPlaylistAddFiles"));
    ASSERT_NO_FATAL_FAILURE(checkDialog());
    ASSERT_NO_FATAL_FAILURE(acceptFile());
    EXPECT_FALSE(m_controller->opening());
    EXPECT_TRUE(m_controller->currentPath().isEmpty());
}

TEST_F(LocalFileDialogTest, PlaylistPathDoesNotOpenPicker)
{
    ASSERT_TRUE(m_window->setProperty("drawerOpen", true));
    QQuickItem* field{findItem(m_window->contentItem(), "playlistPathField")};
    ASSERT_NE(field, nullptr);
    ASSERT_TRUE(field->setProperty("text", m_path));
    field->forceActiveFocus();
    QTest::keyClick(m_window, Qt::Key_Return);
    EXPECT_EQ(m_controller->playlistModel()->pathAt(kFirstTrack), m_path);
    EXPECT_TRUE(field->property("text").toString().isEmpty());
    EXPECT_FALSE(m_dialog->property("visible").toBool());
    EXPECT_TRUE(m_controller->currentPath().isEmpty());
}

TEST_F(LocalFileDialogTest, DropOpensAtTargetWithoutPicker)
{
    m_controller->setLayoutCount(kQuad);
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    const QPointF topRight{topRightPaneCenter()};
#else
    const QPoint topRight{topRightPaneCenter()};
#endif
    QMimeData data{};
    data.setUrls({QUrl::fromLocalFile(m_path)});
    QDragEnterEvent enter{topRight, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier};
    QCoreApplication::sendEvent(m_window, &enter);
    ASSERT_TRUE(enter.isAccepted());
    QDropEvent drop{topRight, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier};
    QCoreApplication::sendEvent(m_window, &drop);
    ASSERT_TRUE(drop.isAccepted());
    EXPECT_EQ(m_controller->focusPane(), kSecondPane);
    EXPECT_TRUE(QTest::qWaitFor([this] { return m_controller->playing(); }, kUiTimeoutMs));
    EXPECT_EQ(m_controller->currentPath(), m_path);
    EXPECT_FALSE(m_dialog->property("visible").toBool());
}

TEST_F(LocalFileDialogTest, ConsoleCancelThenOpenInOrder)
{
    m_controller->setLayoutCount(kQuad);
    ASSERT_TRUE(m_window->setProperty("consoleOpen", true));
    ASSERT_NO_FATAL_FAILURE(click("btnFillWithFile"));
    ASSERT_NO_FATAL_FAILURE(checkDialog("OpenFile"));
    ASSERT_TRUE(QMetaObject::invokeMethod(m_dialog, "reject"));
    EXPECT_EQ(m_controller->playlistModel()->count(), 0);
    ASSERT_NO_FATAL_FAILURE(click("btnOpenInOrder"));
    ASSERT_NO_FATAL_FAILURE(expectPlayback());
    EXPECT_FALSE(m_controller->pane(kSecondPane)->hasMedia());
}

TEST_F(LocalFileDialogTest, ConsoleFillGrid)
{
    m_controller->setLayoutCount(kQuad);
    ASSERT_TRUE(m_window->setProperty("consoleOpen", true));
    ASSERT_NO_FATAL_FAILURE(click("btnFillWithFile"));
    ASSERT_NO_FATAL_FAILURE(checkDialog("OpenFile"));
    ASSERT_NO_FATAL_FAILURE(acceptFile());
    EXPECT_TRUE(QTest::qWaitFor([this] {
        for (int index{}; index < kQuad; ++index)
            if (!m_controller->pane(index)->playing())
                return false;
        return true;
    }, kUiTimeoutMs));
}
} // namespace
