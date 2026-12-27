#include <gtest/gtest.h>
#include <QQmlExtensionPlugin>

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)
#include <SDL2/SDL.h>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFontMetrics>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlProperty>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include "app_config_store.h"
#include "i18n_manager.h"
#include "player_controller.h"
#include "qt_test_helper.h"
#include "system_fonts.h"

#ifndef MYMEDIA_FFMPEG_EXECUTABLE
#error MYMEDIA_FFMPEG_EXECUTABLE must be defined for player controller tests
#endif

namespace
{
using namespace std::chrono_literals;
constexpr std::chrono::milliseconds kProcessEventsSlice{20};
constexpr std::chrono::milliseconds kThreadPollInterval{10};
constexpr std::chrono::milliseconds kQmlProcessEventsDuration{100};
constexpr std::chrono::milliseconds kSeekWaitTimeout{3000};
constexpr std::chrono::milliseconds kLoopWaitTimeout{5000};
constexpr std::chrono::milliseconds kPlaybackWaitTimeout{4000};
constexpr std::chrono::milliseconds kPlayingWaitTimeout{1000};
constexpr double kGeneratedMediaDurationSec{1.1};
constexpr double kSeekTargetSec{0.7};
constexpr double kSeekToleranceSec{0.18};
constexpr double kLoopProgressThresholdSec{0.4};
constexpr double kLoopRestartThresholdSec{0.3};
constexpr std::array<double, 5> kSeekDragTargets{0.1, 0.2, 0.3, 0.4, 0.5};
constexpr double kPersistedVolume{0.42};
constexpr int kPersistedLoopMode{2};
constexpr int kPersistedWindowWidth{1440};
constexpr int kPersistedWindowHeight{900};
QStringList* g_qmlWarnings{};
void captureQmlWarnings(QtMsgType type, const QMessageLogContext&, const QString& message)
{
    const bool isIgnoredLibPngNoise{message.contains(QStringLiteral("iCCP"), Qt::CaseInsensitive)
        && message.contains(QStringLiteral("libpng"), Qt::CaseInsensitive)};
    if (g_qmlWarnings != nullptr && !isIgnoredLibPngNoise
        && (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg))
        g_qmlWarnings->append(message);
}

class PlayerControllerTest : public testing::Test
{
protected:
    void SetUp() override
    {
        ensureGuiApplication();
        SDL_SetMainReady();
        SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
        ASSERT_EQ(SDL_Init(SDL_INIT_AUDIO), 0) << SDL_GetError();
        ASSERT_TRUE(m_directory.isValid());
        m_videoPath = m_directory.filePath(QStringLiteral("sample.mp4"));
        m_audioPath = m_directory.filePath(QStringLiteral("sample.wav"));
        const QString mediaDuration{QString::number(kGeneratedMediaDurationSec)};
        ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE), {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"), QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("testsrc=size=160x120:rate=15"), QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=800"), QStringLiteral("-t"), mediaDuration, QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), QStringLiteral("-c:v"), QStringLiteral("mpeg4"), QStringLiteral("-c:a"), QStringLiteral("aac"), QStringLiteral("-y"), m_videoPath}), 0);
        ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE), {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"), QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=400"), QStringLiteral("-t"), mediaDuration, QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), QStringLiteral("-y"), m_audioPath}), 0);
    }

    void TearDown() override
    {
        SDL_Quit();
    }

    bool waitFor(const std::function<bool()>& predicate, std::chrono::milliseconds timeout = kSeekWaitTimeout)
    {
        const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + timeout};
        while (std::chrono::steady_clock::now() < deadline)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, kProcessEventsSlice.count());
            if (predicate())
                return true;
            QThread::msleep(static_cast<unsigned long>(kThreadPollInterval.count()));
        }
        return predicate();
    }

    QTemporaryDir m_directory{};
    QString m_videoPath{};
    QString m_audioPath{};
};

TEST_F(PlayerControllerTest, HandlesVideoAndAudioLifecycleAndMetadata)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    QQmlEngine engine{};
    I18nManager i18n{&engine};
    PlayerController controller{&store, &i18n};
    VideoItem item{};
    controller.attachVideoItem(&item);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }, kPlaybackWaitTimeout));
    EXPECT_TRUE(controller.hasMedia());
    EXPECT_TRUE(controller.hasVideo());
    EXPECT_TRUE(controller.hasAudio());
    EXPECT_GT(controller.durationSec(), 0.0);
    ASSERT_TRUE(waitFor([&controller] { return controller.osdSummary().contains(QStringLiteral("mpeg4")); }));
    EXPECT_TRUE(controller.osdSummary().contains(QStringLiteral("mpeg4")));
    EXPECT_FALSE(controller.osdSummary().isEmpty());
    controller.pause();
    ASSERT_TRUE(waitFor([&controller] { return controller.paused(); }));
    controller.resume();
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }, kPlaybackWaitTimeout));
    controller.stop();
    EXPECT_EQ(controller.stateName(), QStringLiteral("Stopped"));

    ASSERT_TRUE(controller.openFile(m_audioPath));
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }));
    EXPECT_TRUE(controller.hasAudio());
    EXPECT_FALSE(controller.hasVideo());
    EXPECT_GT(controller.durationSec(), 0.0);
    controller.stop();
}

TEST_F(PlayerControllerTest, ThrottlesDragSeekAndCompletesAccurateSeek)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    QQmlEngine engine{};
    I18nManager i18n{&engine};
    PlayerController controller{&store, &i18n};
    VideoItem item{};
    controller.attachVideoItem(&item);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }));
    controller.pause();
    ASSERT_TRUE(waitFor([&controller] { return controller.paused(); }));
    controller.beginSeekDrag();
    for (const double target : kSeekDragTargets)
        controller.seekDragTo(target);
    controller.endSeekDrag(kSeekTargetSec);
    ASSERT_TRUE(waitFor([&controller] { return std::abs(controller.positionSec() - kSeekTargetSec) < kSeekToleranceSec; }, kSeekWaitTimeout));
    EXPECT_NEAR(controller.positionSec(), kSeekTargetSec, kSeekToleranceSec);
    EXPECT_TRUE(controller.paused());
    controller.shutdown();
}

TEST_F(PlayerControllerTest, HandlesStopAndLoopPlaybackModesAcrossPlaylist)
{
    const QString secondPath{m_directory.filePath(QStringLiteral("second.mp4"))};
    ASSERT_TRUE(QFile::copy(m_videoPath, secondPath));
    AppConfigStore stopStore{m_directory.filePath(QStringLiteral("stop"))};
    QQmlEngine stopEngine{};
    I18nManager stopI18n{&stopEngine};
    PlayerController stopController{&stopStore, &stopI18n, true};
    VideoItem stopItem{};
    stopController.attachVideoItem(&stopItem);
    int autoExitCount{0};
    QObject::connect(&stopController, &PlayerController::autoExitRequested, [&autoExitCount] { ++autoExitCount; });
    ASSERT_TRUE(stopController.openFile(m_videoPath));
    ASSERT_TRUE(waitFor([&stopController] { return stopController.stateName() == QStringLiteral("EndOfFile"); }, kPlaybackWaitTimeout));
    EXPECT_GE(autoExitCount, 1);
    stopController.shutdown();

    AppConfigStore singleStore{m_directory.filePath(QStringLiteral("single"))};
    QQmlEngine singleEngine{};
    I18nManager singleI18n{&singleEngine};
    PlayerController singleController{&singleStore, &singleI18n};
    VideoItem singleItem{};
    singleController.attachVideoItem(&singleItem);
    singleController.setLoopMode(static_cast<int>(PlayerController::LoopMode::LoopSingle));
    ASSERT_TRUE(singleController.openFile(m_videoPath));
    ASSERT_TRUE(waitFor([&singleController] { return singleController.positionSec() >= kLoopProgressThresholdSec; }, kLoopWaitTimeout));
    ASSERT_TRUE(waitFor([&singleController] {
        return singleController.playing() && singleController.positionSec() < kLoopRestartThresholdSec;
    },
        kLoopWaitTimeout));
    singleController.shutdown();

    AppConfigStore playlistStore{m_directory.filePath(QStringLiteral("playlist"))};
    QQmlEngine playlistEngine{};
    I18nManager playlistI18n{&playlistEngine};
    PlayerController playlistController{&playlistStore, &playlistI18n};
    VideoItem playlistItem{};
    playlistController.attachVideoItem(&playlistItem);
    playlistController.setLoopMode(static_cast<int>(PlayerController::LoopMode::LoopPlaylist));
    ASSERT_TRUE(playlistController.openFiles({QUrl::fromLocalFile(m_videoPath), QUrl::fromLocalFile(secondPath)}));
    ASSERT_TRUE(waitFor([&playlistController] { return playlistController.playlistModel()->currentIndex() == 1; }, kPlaybackWaitTimeout));
    ASSERT_TRUE(waitFor([&playlistController] { return playlistController.playlistModel()->currentIndex() == 0; }, kPlaybackWaitTimeout));
    EXPECT_TRUE(waitFor([&playlistController] { return playlistController.playing(); }, kPlayingWaitTimeout));
}
TEST_F(PlayerControllerTest, PersistsControlsAndReportsMissingMediaError)
{
    const QString configPath{m_directory.filePath(QStringLiteral("persistent"))};
    AppConfigStore store{configPath};
    QQmlEngine engine{};
    I18nManager i18n{&engine};
    PlayerController controller{&store, &i18n};
    VideoItem item{};
    controller.attachVideoItem(&item);
    controller.setVolume(kPersistedVolume);
    controller.setMuted(true);
    controller.setLoopMode(kPersistedLoopMode);
    controller.saveWindowSize(kPersistedWindowWidth, kPersistedWindowHeight);
    controller.openFile(m_audioPath);
    controller.shutdown();
    EXPECT_TRUE(QFile::exists(store.filePath()));
    AppConfigStore restoredStore{configPath};
    QQmlEngine restoredEngine{};
    I18nManager restoredI18n{&restoredEngine};
    PlayerController restored{&restoredStore, &restoredI18n};
    EXPECT_FLOAT_EQ(restored.volume(), static_cast<float>(kPersistedVolume));
    EXPECT_TRUE(restored.muted());
    EXPECT_EQ(restored.loopMode(), kPersistedLoopMode);
    EXPECT_EQ(restored.windowWidth(), kPersistedWindowWidth);
    EXPECT_EQ(restored.windowHeight(), kPersistedWindowHeight);
    EXPECT_EQ(restored.playlistModel()->count(), 1);
    VideoItem missingItem{};
    restored.attachVideoItem(&missingItem);
    EXPECT_FALSE(restored.openFile(m_directory.filePath(QStringLiteral("missing.mkv"))));
    EXPECT_TRUE(waitFor([&restored] { return restored.hasError(); }));
    EXPECT_EQ(restored.stateName(), QStringLiteral("Error"));
}

TEST_F(PlayerControllerTest, KeepsTransportCenteredAndPlaybackIconsInSync)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    I18nManager i18n{nullptr};
    PlayerController controller{&store, &i18n};
    QQmlApplicationEngine engine{};
    engine.setInitialProperties({{QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine.loadFromModule(QStringLiteral("MyMedia.Player"), QStringLiteral("Main"));
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst())};
    ASSERT_NE(window, nullptr);
    QQuickItem* elapsedTime{window->findChild<QQuickItem*>(QStringLiteral("playbackTime"))};
    QQuickItem* transport{window->findChild<QQuickItem*>(QStringLiteral("transportControls"))};
    QQuickItem* options{window->findChild<QQuickItem*>(QStringLiteral("playbackOptions"))};
    QQuickItem* play{window->findChild<QQuickItem*>(QStringLiteral("btnPlay"))};
    QQuickItem* hud{window->findChild<QQuickItem*>(QStringLiteral("playbackHudIcon"))};
    QQuickItem* title{window->findChild<QQuickItem*>(QStringLiteral("mediaTitle"))};
    ASSERT_NE(elapsedTime, nullptr);
    ASSERT_NE(transport, nullptr);
    ASSERT_NE(options, nullptr);
    ASSERT_NE(play, nullptr);
    ASSERT_NE(hud, nullptr);
    ASSERT_NE(title, nullptr);
    EXPECT_TRUE(title->property("text").toString().isEmpty());

    for (const QSize& size : {AppConfig::kDefaultWindowSize, AppConfig::kMinimumWindowSize})
    {
        window->resize(size);
        ASSERT_TRUE(waitFor([window, size] { return window->contentItem()->size() == size; }));
        EXPECT_LT(elapsedTime->x() + elapsedTime->width(), transport->x());
        EXPECT_LT(transport->x() + transport->width(), options->x());
        EXPECT_EQ(transport->mapToScene(transport->boundingRect().center()).x(), size.width() / 2);
    }
    window->hide();

    const auto checkIcons{[play, hud](const QString& file) {
        const QUrl source{QQmlProperty::read(play, QStringLiteral("icon.source")).toUrl()};
        EXPECT_EQ(source.fileName(), file);
        EXPECT_EQ(hud->property("source").toUrl(), source);
    }};
    ASSERT_TRUE(controller.openFile(m_audioPath));
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }));
    EXPECT_EQ(title->property("text").toString(), controller.title());
    controller.togglePlayPause();
    ASSERT_TRUE(waitFor([&controller] { return controller.paused(); }));
    EXPECT_EQ(title->property("text").toString(), controller.title());
    checkIcons(QStringLiteral("play.svg"));
    controller.togglePlayPause();
    ASSERT_TRUE(waitFor([&controller] { return controller.playing(); }));
    checkIcons(QStringLiteral("pause.svg"));
    controller.stop();
    EXPECT_TRUE(title->property("text").toString().isEmpty());
}

TEST_F(PlayerControllerTest, AppliesInstalledFontAndFallsBackWhenUnavailable)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    AppConfig config{};
    config.fontFamily = QStringLiteral("Unavailable Font For MyMedia Test");
    ASSERT_TRUE(store.save(config));
    I18nManager i18n{nullptr};
    PlayerController controller{&store, &i18n};
    EXPECT_TRUE(controller.fontFamily().isEmpty());
    ASSERT_TRUE(i18n.setLanguage(QStringLiteral("zh")));
    QQmlApplicationEngine engine{};
    engine.setInitialProperties({{QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine.loadFromModule(QStringLiteral("MyMedia.Player"), QStringLiteral("Main"));
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst())};
    ASSERT_NE(window, nullptr);
    QQuickItem* title{window->findChild<QQuickItem*>(QStringLiteral("mediaTitle"))};
    ASSERT_NE(title, nullptr);
    const QFont initialFont{title->property("font").value<QFont>()};
    EXPECT_TRUE(QFontMetrics{initialFont}.inFont(QLatin1Char('0')));
    QStringList fonts{SystemFonts::selectableFamilies()};
    fonts.removeAll(initialFont.family());
    ASSERT_FALSE(fonts.isEmpty());
    const QString family{fonts.constFirst()};
    ASSERT_FALSE(family.trimmed().isEmpty());

    window->setProperty("toolsOpen", true);
    ASSERT_TRUE(waitFor([window] {
        QObject* tools{window->findChild<QObject*>(QStringLiteral("toolsPopup"))};
        return tools && tools->property("opened").toBool();
    }));
    QObject* entry{window->findChild<QObject*>(QStringLiteral("fontSettingsEntry"))};
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(entry, "triggered"));
    ASSERT_TRUE(waitFor([window] {
        QObject* settings{window->findChild<QObject*>(QStringLiteral("fontSettingsPopup"))};
        return settings && settings->property("opened").toBool();
    }));
    EXPECT_FALSE(window->property("toolsOpen").toBool());
    QObject* search{window->findChild<QObject*>(QStringLiteral("fontSearch"))};
    QObject* apply{window->findChild<QObject*>(QStringLiteral("applyFont"))};
    ASSERT_NE(search, nullptr);
    ASSERT_NE(apply, nullptr);
    search->setProperty("text", family);
    ASSERT_TRUE(QMetaObject::invokeMethod(search, "accepted"));
    EXPECT_TRUE(controller.fontFamily().isEmpty());
    ASSERT_TRUE(QMetaObject::invokeMethod(apply, "clicked"));
    EXPECT_EQ(controller.fontFamily(), family);
    EXPECT_EQ(title->property("font").value<QFont>().family(), family);
    QQuickItem* timeRow{window->findChild<QQuickItem*>(QStringLiteral("playbackTime"))};
    ASSERT_NE(timeRow, nullptr);
    ASSERT_FALSE(timeRow->childItems().isEmpty());
    EXPECT_EQ(timeRow->childItems().constFirst()->property("font").value<QFont>().family(), family);
    controller.shutdown();
    EXPECT_EQ(store.load().fontFamily, family);
    PlayerController restored{&store, &i18n};
    EXPECT_EQ(restored.fontFamily(), family);
    restored.setFontFamily({});
    EXPECT_TRUE(restored.fontFamily().isEmpty());
}

TEST_F(PlayerControllerTest, LoadsQmlModuleWithoutWarnings)
{
    qputenv("QSG_RHI_BACKEND", QByteArray{"software"});
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    I18nManager i18n{nullptr};
    PlayerController controller{&store, &i18n};
    std::unique_ptr<QQmlApplicationEngine> engine{std::make_unique<QQmlApplicationEngine>()};
    QStringList warnings{};
    g_qmlWarnings = &warnings;
    const QtMessageHandler previous{qInstallMessageHandler(captureQmlWarnings)};
    engine->setInitialProperties({{QStringLiteral("controller"), QVariant::fromValue(&controller)}, {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine->loadFromModule(QStringLiteral("MyMedia.Player"), QStringLiteral("Main"));
    ASSERT_FALSE(engine->rootObjects().isEmpty());
    QObject* root{engine->rootObjects().constFirst()};
    root->setProperty("visible", false);
    QCoreApplication::processEvents(QEventLoop::AllEvents, kQmlProcessEventsDuration.count());
    EXPECT_NE(root->findChild<QObject*>(QStringLiteral("videoItem")), nullptr);
    engine.reset();
    QCoreApplication::processEvents(QEventLoop::AllEvents, kQmlProcessEventsDuration.count());
    g_qmlWarnings = nullptr;
    qInstallMessageHandler(previous);
    EXPECT_TRUE(warnings.isEmpty()) << warnings.join(QStringLiteral("\n"))
                                           .toStdString();
}
} // namespace
