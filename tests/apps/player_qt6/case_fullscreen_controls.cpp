#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#endif
#include "qt_test_helper.h"
#include "i18n_manager.h"
#include "integration/stage_b_audio.h"
#include "multi_pane_controller.h"
#include "player_keys.h"

#include <QElapsedTimer>
#include <QFile>
#include <QPointer>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QSignalMapper>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QWheelEvent>
#include <gtest/gtest.h>
#include <cmath>
#include <iostream>

namespace
{
constexpr int kTimeoutMs{5000};
constexpr int kSchedulingMs{500};
constexpr int kActivityMarginMs{800};
constexpr int kEncodeTimeoutMs{30000};
constexpr QSize kMediaSize{320, 180};
constexpr int kMediaFps{25};
constexpr int kGopFrames{25};
constexpr int kAudioSec{2};
constexpr int kMicroMotionPx{2};
constexpr int kFrameToleranceMs{100};
constexpr int kBarHeight{68};
constexpr int kResizeEdges{8};
constexpr int kFirst{0};
constexpr int kSecond{1};
constexpr int kSingle{1};
constexpr int kQuad{4};
constexpr int kNoZoom{-1};
constexpr int kWheelStep{120};
constexpr int kPointerShift{12};
constexpr int kDurationSec{60};
constexpr int kTabLimit{24};
constexpr int kRapidCycles{5};
constexpr double kStageFraction{0.18};
constexpr double kHalf{0.5};
constexpr double kSeekToleranceSec{0.1};
constexpr double kGainTolerance{0.015};
constexpr double kSeekStartSec{16.0};
constexpr QSize kWindowSize{760, 540};
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
namespace media = mymedia::tests::stage_c;
using mymedia::tests::HttpFlvLoopbackServer;
constexpr std::chrono::seconds kLiveLifetime{45};
#endif

QQuickItem* visual(QQuickItem* root, const QString& name)
{
    for (QQuickItem* child : root->childItems())
    {
        if (child->objectName() == name)
            return child;
        if (QQuickItem* match{visual(child, name)})
            return match;
    }
    return nullptr;
}

QPoint center(QQuickItem* target)
{
    return target->mapToScene(target->boundingRect().center()).toPoint();
}

void encodeMedia(const QStringList& arguments)
{
    QProcess encoder{};
    encoder.start(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
                  QStringList{"-nostdin", "-loglevel", "error", "-y"} + arguments);
    if (!encoder.waitForFinished(kEncodeTimeoutMs))
    {
        const QString error{encoder.errorString()};
        encoder.kill();
        encoder.waitForFinished(kTimeoutMs);
        FAIL() << error.toStdString() << " " << encoder.readAllStandardError().toStdString();
    }
    const std::string diagnostics{encoder.readAllStandardError().toStdString()};
    ASSERT_EQ(encoder.exitStatus(), QProcess::NormalExit) << diagnostics;
    ASSERT_EQ(encoder.exitCode(), EXIT_SUCCESS) << diagnostics;
}

class FullscreenControlsTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        ASSERT_NE(ensureGuiApplication(), nullptr);
        ASSERT_TRUE(QCoreApplication::testAttribute(Qt::AA_DontUseNativeDialogs));
        m_mediaDirectory = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(m_mediaDirectory->isValid());
        m_clip = m_mediaDirectory->filePath("clip.mp4");
        const QString source{QStringLiteral("color=red:s=%1x%2:r=%3")
            .arg(kMediaSize.width()).arg(kMediaSize.height()).arg(kMediaFps)};
        ASSERT_NO_FATAL_FAILURE(encodeMedia({"-f", "lavfi", "-i", source, "-f", "lavfi", "-i", "anullsrc",
            "-t", QString::number(kDurationSec), "-c:v", "libx264", "-preset", "ultrafast",
            "-g", QString::number(kGopFrames), "-c:a", "aac", m_clip}));
    }

    static void TearDownTestSuite()
    {
        m_mediaDirectory.reset();
    }

    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(m_audio.initialize());
        m_engine = std::make_unique<QQmlApplicationEngine>();
        QObject::connect(m_engine.get(), &QQmlEngine::warnings, m_engine.get(), [this](const QList<QQmlError>& errors) {
            for (const QQmlError& error : errors)
                m_warnings.append(error.toString());
        });
        m_i18n = std::make_unique<I18nManager>(m_engine.get());
        m_controller = std::make_unique<MultiPaneController>(nullptr, m_i18n.get());
        m_engine->setInitialProperties({{"controller", QVariant::fromValue(m_controller.get())},
            {"i18n", QVariant::fromValue(m_i18n.get())}, {"visible", false}});
        m_engine->loadFromModule("MyMedia.Player", "Main");
        ASSERT_FALSE(m_engine->rootObjects().isEmpty());
        m_window = qobject_cast<QQuickWindow*>(m_engine->rootObjects().first());
        ASSERT_NE(m_window, nullptr);
        m_window->resize(kWindowSize);
        m_window->show();
        m_window->requestActivate();
        ASSERT_TRUE(QTest::qWaitForWindowExposed(m_window, kTimeoutMs));
        ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kTimeoutMs));
        m_bar = item("controlBar");
        m_stage = item("multiPaneStage");
        ASSERT_NE(m_bar, nullptr);
        ASSERT_NE(m_stage, nullptr);
        for (const char* name : {"btnPlay", "btnMute", "btnLoop", "btnFullscreen", "progressSlider",
                                 "volumeSlider", "progressBubble", "titleBar", "controlsActivitySurface",
                                 "playlistDrawer", "btnPlaybackRate", "osdPanel"})
            ASSERT_NE(item(name), nullptr) << name;
        for (QQuickItem* child : m_window->contentItem()->childItems())
            if (child->property("hostWindow").isValid() && child->childItems().size() == kResizeEdges
                && child->childItems().first()->property("edges").isValid())
                m_handles = child;
        ASSERT_NE(m_handles, nullptr);
        QObject* timer{m_window->findChild<QObject*>("hideControlsTimer")};
        ASSERT_NE(timer, nullptr);
        m_delay = timer->property("interval").toInt();
        m_theme = m_engine->singletonInstance<QObject*>("MyMedia.Player", "Theme");
        ASSERT_NE(m_theme, nullptr);
        m_animation = m_theme->property("animNormalMs").toInt();
        ASSERT_GT(m_delay, kActivityMarginMs);
        ASSERT_GT(m_animation, 0);
        ASSERT_EQ(m_delay, m_theme->property("hideControlsDelayMs").toInt());
        ASSERT_EQ(m_bar->height(), kBarHeight);
        ASSERT_TRUE(m_window->property("cursorHidden").isValid());
        if (QGuiApplication::platformName() == "offscreen")
        {
            EXPECT_FALSE(flag("cursorHidden"));
            m_cursorChanges = std::make_unique<QSignalSpy>(m_window, SIGNAL(cursorHiddenChanged()));
            ASSERT_TRUE(m_cursorChanges->isValid());
        }
        away();
        std::cout << "[fs] platform=" << QGuiApplication::platformName().toStdString()
                  << " interval=" << m_delay << " animation=" << m_animation << state() << std::endl;
    }

    void TearDown() override
    {
        if (m_window && m_window->isVisible())
            m_window->close();
        if (m_controller)
            m_controller->shutdown();
        m_engine.reset();
        if (m_cursorChanges)
            EXPECT_EQ(m_cursorChanges->count(), 0);
        EXPECT_TRUE(m_warnings.isEmpty()) << m_warnings.join('\n').toStdString();
    }

    QQuickItem* item(const QString& name) const { return visual(m_window->contentItem(), name); }
    bool flag(const char* name) const { return m_window->property(name).toBool(); }
    bool barFlag(const char* name) const { return m_bar->property(name).toBool(); }
    std::string state() const
    {
        QQuickItem* focus{m_window->activeFocusItem()};
        return QStringLiteral(" active=%1 mode=%2 target=%3 visible=%4 enabled=%5 opacity=%6 inhibited=%7"
                              " running=%8 over=%9 keys=%10 focus=%11 state=%12 navigating=%13 dragging=%14")
            .arg(m_window->isActive()).arg(m_window->visibility()).arg(flag("controlsVisible"))
            .arg(m_bar->isVisible()).arg(m_bar->isEnabled()).arg(m_bar->opacity()).arg(flag("controlsInhibited"))
            .arg(flag("hideTimerRunning")).arg(flag("pointerOverControls")).arg(flag("stageKeys"))
            .arg(focus ? focus->objectName() : QStringLiteral("null")).arg(m_controller->stateName())
            .arg(barFlag("keyboardNavigating")).arg(barFlag("dragging")).toStdString();
    }
    QPoint stagePoint() const
    {
        return {qRound(m_window->width() * kStageFraction), qRound(m_window->height() * kStageFraction)};
    }
    void away()
    {
        QTest::mouseMove(m_window, stagePoint() + QPoint{kPointerShift, 0});
        QTest::mouseMove(m_window, stagePoint());
        EXPECT_FALSE(flag("pointerOverControls")) << state();
    }
    void key(Qt::Key code, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QTest::keyClick(m_window, code, modifiers);
    }
    void frame()
    {
        QSignalSpy swaps{m_window, &QQuickWindow::frameSwapped};
        m_window->update();
        ASSERT_TRUE(!swaps.isEmpty() || swaps.wait(kTimeoutMs));
    }
    void click(const char* name)
    {
        SCOPED_TRACE(name);
        QQuickItem* target{};
        ASSERT_TRUE(QTest::qWaitFor([&] {
            target = item(name);
            return target && target->isEnabled() && target->isVisible() && !target->size().isEmpty();
        }, kTimeoutMs)) << state();
        ASSERT_NO_FATAL_FAILURE(frame());
        const QPoint point{center(target)};
        QSignalSpy clicks{target, SIGNAL(clicked())};
        QTest::mouseMove(m_window, point);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, point);
        EXPECT_EQ(clicks.count(), 1) << state();
    }
    void openMedia(bool pause = true)
    {
        ASSERT_TRUE(m_controller->openFocused(m_clip));
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->playing() && m_controller->seekable(); }, kTimeoutMs))
            << m_controller->errorMessage().toStdString();
        if (pause)
        {
            m_controller->pauseAllPanes();
            ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->paused(); }, kTimeoutMs));
        }
    }
    void shown() const
    {
        EXPECT_TRUE(flag("controlsVisible")) << state();
        EXPECT_TRUE(m_bar->isVisible()) << state();
        EXPECT_TRUE(m_bar->isEnabled()) << state();
    }
    void waiting() const
    {
        shown();
        EXPECT_TRUE(flag("canHide")) << state();
        EXPECT_FALSE(flag("controlsInhibited")) << state();
        EXPECT_TRUE(flag("hideTimerRunning")) << state();
    }
    void held() const
    {
        shown();
        EXPECT_TRUE(flag("controlsInhibited")) << state();
        EXPECT_FALSE(flag("canHide")) << state();
        EXPECT_FALSE(flag("hideTimerRunning")) << state();
        EXPECT_FALSE(flag("cursorHidden"));
    }
    void holdForDelay()
    {
        held();
        QSignalSpy targets{m_window, SIGNAL(controlsVisibleChanged())};
        QSignalSpy starts{m_window, SIGNAL(hideTimerRunningChanged())};
        EXPECT_TRUE(targets.isValid());
        EXPECT_TRUE(starts.isValid());
        QTest::qWait(m_delay + kFrameToleranceMs);
        EXPECT_EQ(targets.count(), 0);
        EXPECT_EQ(starts.count(), 0);
        held();
    }
    void entry()
    {
        ASSERT_TRUE(QTest::qWaitFor([&] { return flag("fullscreen") && m_window->isActive(); }, kTimeoutMs)) << state();
        EXPECT_FALSE(item("titleBar")->isVisible());
        EXPECT_FALSE(m_handles->isVisible());
        shown();
        ASSERT_FALSE(flag("contextOpen"));
        ASSERT_NO_FATAL_FAILURE(frame());
        away();
        waiting();
    }
    void fullscreen()
    {
        key(Qt::Key_F);
        ASSERT_NO_FATAL_FAILURE(entry());
    }
    void hidden() const
    {
        EXPECT_FALSE(flag("controlsVisible")) << state();
        EXPECT_FALSE(m_bar->isVisible()) << state();
        EXPECT_FALSE(m_bar->isEnabled()) << state();
        EXPECT_EQ(m_bar->opacity(), 0.0);
        EXPECT_FALSE(flag("hideTimerRunning"));
        EXPECT_TRUE(flag("canHide")) << state();
        EXPECT_EQ(m_stage->property("controlsInset").toReal(), 0.0);
    }
    // Measure from the actual event. A late reset must fail even if the bar eventually disappears.
    void expire(bool fading = false, bool fresh = true)
    {
        waiting();
        QElapsedTimer elapsed{};
        elapsed.start();
        ASSERT_TRUE(QTest::qWaitFor([&] { return !flag("controlsVisible"); }, m_delay + kSchedulingMs)) << state();
        if (fresh)
            EXPECT_GE(elapsed.elapsed(), m_delay - kFrameToleranceMs) << state();
        EXPECT_FALSE(m_bar->isEnabled());
        EXPECT_FALSE(flag("hideTimerRunning"));
        EXPECT_FALSE(item("progressBubble")->isVisible());
        if (fading)
        {
            EXPECT_TRUE(m_bar->isVisible()) << state();
            EXPECT_GT(m_bar->opacity(), 0.0);
            EXPECT_EQ(m_stage->property("controlsInset").toReal(), kBarHeight);
            return;
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return !m_bar->isVisible(); }, m_animation + kSchedulingMs)) << state();
        hidden();
    }
    void popup(const char* name)
    {
        SCOPED_TRACE(name);
        held();
        ASSERT_TRUE(QTest::qWaitFor([&] {
            QObject* dialog{m_window->findChild<QObject*>(name)};
            return dialog && dialog->property("opened").toBool();
        }, kTimeoutMs)) << state();
        held();
    }
    void context()
    {
        QTest::mouseClick(m_window, Qt::RightButton, Qt::NoModifier, stagePoint());
        ASSERT_NO_FATAL_FAILURE(popup("stageContextMenu"));
    }
    void tabIntoBar()
    {
        for (int step{}; step < kTabLimit && !barFlag("keyboardNavigating"); ++step)
            key(Qt::Key_Tab);
        ASSERT_TRUE(barFlag("keyboardNavigating")) << state();
    }
    void windowed(QWindow::Visibility mode) const
    {
        EXPECT_EQ(m_window->visibility(), mode) << state();
        EXPECT_FALSE(flag("fullscreen"));
        EXPECT_TRUE(item("titleBar")->isVisible());
        EXPECT_EQ(m_handles->isVisible(), mode == QWindow::Windowed);
        for (QQuickItem* handle : m_handles->childItems())
            EXPECT_EQ(handle->isVisible(), mode == QWindow::Windowed);
        EXPECT_FALSE(flag("canHide"));
        EXPECT_FALSE(flag("hideTimerRunning"));
        shown();
        EXPECT_EQ(m_bar->opacity(), 1.0);
    }

    inline static std::unique_ptr<QTemporaryDir> m_mediaDirectory{};
    inline static QString m_clip{};
    stage_b::DummyAudio m_audio{};
    QStringList m_warnings{};
    std::unique_ptr<I18nManager> m_i18n{};
    std::unique_ptr<MultiPaneController> m_controller{};
    std::unique_ptr<QQmlApplicationEngine> m_engine{};
    std::unique_ptr<QSignalSpy> m_cursorChanges{};
    QQuickWindow* m_window{};
    QQuickItem* m_stage{};
    QQuickItem* m_bar{};
    QQuickItem* m_handles{};
    QObject* m_theme{};
    int m_delay{};
    int m_animation{};
};

TEST_F(FullscreenControlsTest, WindowedAndMaximizedAlwaysVisible)
{
    for (const QWindow::Visibility mode : {QWindow::Windowed, QWindow::Maximized})
    {
        SCOPED_TRACE(mode);
        m_window->setVisibility(mode);
        ASSERT_NO_FATAL_FAILURE(frame());
        away();
        const auto observe{[&](int rounds = 1) {
            windowed(mode);
            QSignalSpy visibility{m_window, SIGNAL(controlsVisibleChanged())};
            EXPECT_TRUE(visibility.isValid());
            QTest::qWait(m_delay * rounds + kFrameToleranceMs);
            windowed(mode);
            EXPECT_EQ(visibility.count(), 0);
        }};
        EXPECT_EQ(m_controller->stateName(), PlayerKeys::kIdle);
        observe();
        ASSERT_NO_FATAL_FAILURE(openMedia(false));
        constexpr int kPlayingRounds{2};
        observe(kPlayingRounds);
        EXPECT_TRUE(m_controller->playing());
        key(Qt::Key_Space);
        ASSERT_TRUE(m_controller->paused());
        observe();
        m_controller->stop();
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->stateName() == PlayerKeys::kStopped; }, kTimeoutMs));
        observe();
        key(Qt::Key_2, Qt::AltModifier);
        ASSERT_EQ(m_controller->layoutCount(), kQuad);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, center(item("pane_1")));
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->focusPane() == kSecond; }, kTimeoutMs));
        observe();
        m_controller->closeAllPanes();
        m_controller->setLayoutCount(kSingle);
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->stateName() == PlayerKeys::kIdle; }, kTimeoutMs));
    }
    ASSERT_NO_FATAL_FAILURE(fullscreen());
}

TEST_F(FullscreenControlsTest, FullscreenEntryExitAllPathsAndRestoreMode)
{
    enum class Path { Key, Button, DoubleClick, Menu, System };
    for (const QWindow::Visibility mode : {QWindow::Windowed, QWindow::Maximized})
    {
        for (const Path path : {Path::Key, Path::Button, Path::DoubleClick, Path::Menu, Path::System})
        {
            SCOPED_TRACE(mode);
            SCOPED_TRACE(static_cast<int>(path));
            m_window->setVisibility(mode);
            ASSERT_NO_FATAL_FAILURE(frame());
            away();
            windowed(mode);
            switch (path)
            {
            case Path::Key: key(Qt::Key_F); break;
            case Path::Button:
                ASSERT_NO_FATAL_FAILURE(tabIntoBar());
                ASSERT_NO_FATAL_FAILURE(click("btnFullscreen"));
                break;
            case Path::DoubleClick: QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, stagePoint()); break;
            case Path::Menu:
                ASSERT_NO_FATAL_FAILURE(context());
                ASSERT_NO_FATAL_FAILURE(click("menuFullscreen"));
                break;
            case Path::System: m_window->showFullScreen(); break;
            }
            ASSERT_NO_FATAL_FAILURE(entry());
            EXPECT_TRUE(flag("stageKeys")) << state();
            EXPECT_EQ(flag("restoreMaximized"), mode == QWindow::Maximized);
            ASSERT_NO_FATAL_FAILURE(expire());
            switch (path)
            {
            case Path::Key: key(Qt::Key_Escape); break;
            case Path::Button:
                QTest::mouseMove(m_window, center(item("btnFullscreen")));
                ASSERT_NO_FATAL_FAILURE(click("btnFullscreen"));
                break;
            case Path::DoubleClick: QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, stagePoint()); break;
            case Path::Menu:
                ASSERT_NO_FATAL_FAILURE(context());
                ASSERT_NO_FATAL_FAILURE(click("menuFullscreen"));
                break;
            case Path::System:
                if (mode == QWindow::Maximized)
                    m_window->showMaximized();
                else
                    m_window->showNormal();
                break;
            }
            EXPECT_TRUE(QTest::qWaitFor([&] { return m_window->visibility() == mode; }, kTimeoutMs)) << state();
            windowed(mode);
            away();
            QTest::qWait(m_delay + kFrameToleranceMs);
            windowed(mode);
        }
        ASSERT_NO_FATAL_FAILURE(fullscreen());
        ASSERT_NO_FATAL_FAILURE(expire(true));
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_bar->opacity() > 0.0 && m_bar->opacity() < 1.0; },
                                    m_animation + kSchedulingMs));
        key(Qt::Key_F);
        windowed(mode);
        for (int round{}; round < kRapidCycles; ++round)
        {
            key(Qt::Key_F);
            EXPECT_TRUE(flag("fullscreen"));
            key(Qt::Key_F);
            windowed(mode);
        }
        QTest::qWait(m_delay + kFrameToleranceMs);
        windowed(mode);
    }
}

TEST_F(FullscreenControlsTest, ActivityRevealDeduplicationWheelAndShortcuts)
{
    ASSERT_NO_FATAL_FAILURE(openMedia(false));
    m_controller->setOsdVisible(true);
    QSignalSpy summaries{m_controller.get(), &MultiPaneController::osdSummaryChanged};
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    const QPoint shifted{stagePoint() + QPoint{kPointerShift, 0}};
    const double initialPosition{m_controller->positionSec()};
    QTest::qWait(m_delay - kActivityMarginMs);
    waiting();
    QTest::mouseMove(m_window, shifted);
    QSignalSpy targets{m_window, SIGNAL(controlsVisibleChanged())};
    QElapsedTimer reset{};
    reset.start();
    constexpr int kRepeats{6};
    const auto samePosition{[&] {
        QMouseEvent event{QEvent::MouseMove, shifted, m_window->mapToGlobal(shifted),
                          Qt::NoButton, Qt::NoButton, Qt::NoModifier};
        QCoreApplication::sendEvent(m_window, &event);
    }};
    for (int count{}; count < kRepeats; ++count)
    {
        QTest::qWait((m_delay - kActivityMarginMs) / kRepeats);
        samePosition();
        waiting();
    }
    ASSERT_NO_FATAL_FAILURE(expire(false, false));
    EXPECT_GE(reset.elapsed(), m_delay - kFrameToleranceMs);
    EXPECT_LE(reset.elapsed(), m_delay + m_animation + kSchedulingMs);
    for (int count{}; count < kRepeats; ++count)
    {
        samePosition();
        hidden();
    }
    constexpr int kQuietRounds{2};
    QTest::qWait(kQuietRounds * m_delay + kFrameToleranceMs);
    hidden();
    EXPECT_EQ(targets.count(), 1);
    EXPECT_GT(m_controller->positionSec(), initialPosition);
    EXPECT_GT(summaries.count(), 0);
    QTest::mouseMove(m_window, stagePoint());
    ASSERT_NO_FATAL_FAILURE(expire());

    const auto wheel{[&](QPoint angle, QPoint pixel = {}) {
        QWheelEvent event{stagePoint(), m_window->mapToGlobal(stagePoint()), pixel, angle, Qt::NoButton,
                          Qt::NoModifier, Qt::NoScrollPhase, false};
        QCoreApplication::sendEvent(m_window, &event);
    }};
    const double step{m_theme->property("volumeStep").toDouble()};
    ASSERT_GT(step, 0.0);
    m_controller->setFocusedVolume(kHalf);
    wheel({kWheelStep, 0});
    EXPECT_DOUBLE_EQ(m_controller->volume(), kHalf);
    hidden();
    wheel({0, kWheelStep});
    EXPECT_NEAR(m_controller->volume(), kHalf + step, kGainTolerance);
    waiting();
    QTest::qWait(m_delay - kActivityMarginMs);
    waiting();
    wheel({}, {0, -kWheelStep});
    EXPECT_NEAR(m_controller->volume(), kHalf, kGainTolerance);
    ASSERT_NO_FATAL_FAILURE(expire());
    for (const bool upper : {true, false})
    {
        const double limit{upper ? m_controller->maximumGain() : m_controller->minimumGain()};
        m_controller->setFocusedVolume(limit);
        const double bound{m_controller->volume()};
        wheel({0, upper ? kWheelStep : -kWheelStep});
        EXPECT_DOUBLE_EQ(m_controller->volume(), bound);
        waiting();
    }
    m_controller->setFocusedVolume(kHalf);
    m_controller->pauseAllPanes();
    m_controller->seekAccurate(kSeekStartSec);
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return m_controller->paused() && std::abs(m_controller->positionSec() - kSeekStartSec) <= kSeekToleranceSec;
    }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(expire(false, false));

    const double seekStep{m_theme->property("seekStepSec").toDouble()};
    ASSERT_GT(seekStep, 0.0);
    for (Qt::Key code : {Qt::Key_Space, Qt::Key_Left, Qt::Key_Right, Qt::Key_Up, Qt::Key_Down,
                          Qt::Key_M, Qt::Key_R, Qt::Key_O, Qt::Key_2, Qt::Key_1})
    {
        SCOPED_TRACE(code);
        for (bool fromHidden : {true, false})
        {
            SCOPED_TRACE(fromHidden);
            if (code == Qt::Key_1 || code == Qt::Key_2)
            {
                const int initialLayout{code == Qt::Key_2 ? kSingle : kQuad};
                m_controller->setLayoutCount(initialLayout);
                ASSERT_EQ(m_controller->layoutCount(), initialLayout);
            }
            if (fromHidden)
                hidden();
            else
            {
                QTest::qWait(m_delay - kActivityMarginMs);
                waiting();
            }
            const double position{m_controller->positionSec()};
            const double gain{m_controller->volume()};
            const bool muted{m_controller->muted()};
            const bool osd{m_controller->osdVisible()};
            const bool paused{m_controller->paused()};
            ASSERT_TRUE(flag("stageKeys")) << state();
            key(code, code == Qt::Key_1 || code == Qt::Key_2 ? Qt::AltModifier : Qt::NoModifier);
            waiting();
            switch (code)
            {
            case Qt::Key_Space: EXPECT_EQ(m_controller->playing(), paused); break;
            case Qt::Key_Left:
            case Qt::Key_Right:
                EXPECT_TRUE(QTest::qWaitFor([&] {
                    return std::abs(m_controller->positionSec() - position -
                        (code == Qt::Key_Left ? -seekStep : seekStep)) <= kSeekToleranceSec;
                }, kTimeoutMs)) << position << " -> " << m_controller->positionSec();
                break;
            case Qt::Key_Up:
            case Qt::Key_Down:
                EXPECT_NEAR(m_controller->volume(), gain + (code == Qt::Key_Up ? step : -step), kGainTolerance);
                break;
            case Qt::Key_M: EXPECT_NE(m_controller->muted(), muted); break;
            case Qt::Key_R:
                EXPECT_TRUE(QTest::qWaitFor([&] {
                    return m_controller->playing() && m_controller->positionSec() < position;
                }, kTimeoutMs)) << state();
                break;
            case Qt::Key_O: EXPECT_NE(m_controller->osdVisible(), osd); break;
            case Qt::Key_2: EXPECT_EQ(m_controller->layoutCount(), kQuad); break;
            case Qt::Key_1: EXPECT_EQ(m_controller->layoutCount(), kSingle); break;
            default: FAIL();
            }
        }
        ASSERT_NO_FATAL_FAILURE(expire());
    }
}

TEST_F(FullscreenControlsTest, BottomBandHoverStaleFocusAndDragProtection)
{
    ASSERT_NO_FATAL_FAILURE(openMedia());
    m_window->showMaximized();
    ASSERT_NO_FATAL_FAILURE(frame());
    ASSERT_NO_FATAL_FAILURE(tabIntoBar());
    QSignalSpy interactions{m_bar, SIGNAL(pointerInteraction())};
    ASSERT_NO_FATAL_FAILURE(click("btnFullscreen"));
    ASSERT_TRUE(flag("fullscreen"));
    EXPECT_EQ(interactions.count(), 1);
    EXPECT_TRUE(flag("stageKeys")) << state();
    EXPECT_FALSE(barFlag("keyboardNavigating"));
    EXPECT_TRUE(flag("pointerOverControls")) << state();
    holdForDelay();
    away();
    ASSERT_NO_FATAL_FAILURE(expire());
    const int edgeX{qRound(m_window->width() * kStageFraction)};
    for (const QPoint point : {QPoint{edgeX, qRound(m_bar->y())}, QPoint{edgeX, m_window->height() - 1},
                               center(item("playbackTime")), center(item("btnMute")), center(item("progressSlider")),
                               center(item("volumeSlider"))})
    {
        SCOPED_TRACE(point.y());
        QTest::mouseMove(m_window, point);
        EXPECT_TRUE(flag("pointerOverControls")) << state();
        EXPECT_TRUE(barFlag("interacting"));
        holdForDelay();
        away();
        EXPECT_FALSE(barFlag("interacting"));
        ASSERT_NO_FATAL_FAILURE(expire());
    }
    for (const QString& name : {QStringLiteral("btnPlay"), QStringLiteral("btnMute"), QStringLiteral("btnLoop")})
    {
        SCOPED_TRACE(name.toStdString());
        ASSERT_NO_FATAL_FAILURE(tabIntoBar());
        const bool wasMuted{m_controller->muted()};
        const int loop{m_controller->loopMode()};
        const bool playing{m_controller->playing()};
        interactions.clear();
        ASSERT_NO_FATAL_FAILURE(click(name.toLatin1().constData()));
        EXPECT_EQ(interactions.count(), 1);
        EXPECT_TRUE(flag("stageKeys")) << state();
        EXPECT_FALSE(barFlag("keyboardNavigating"));
        EXPECT_EQ(m_controller->playing() != playing, name == "btnPlay");
        EXPECT_EQ(m_controller->muted() != wasMuted, name == "btnMute");
        EXPECT_EQ(m_controller->loopMode() != loop, name == "btnLoop");
        away();
        ASSERT_NO_FATAL_FAILURE(expire());
    }
    m_controller->pauseAllPanes();
    ASSERT_TRUE(m_controller->paused());
    for (const bool progress : {true, false})
    {
        SCOPED_TRACE(progress);
        QQuickItem* slider{item(progress ? "progressSlider" : "volumeSlider")};
        QTest::mouseMove(m_window, center(slider));
        ASSERT_TRUE(slider->isEnabled());
        const double travel{slider->property("travel").toDouble()};
        const double from{slider->property("from").toDouble()};
        const double range{slider->property("to").toDouble() - from};
        ASSERT_GT(travel, 0.0);
        ASSERT_GT(range, 0.0);
        constexpr double kTargetRatio{0.32};
        const double inset{(slider->width() - travel) * kHalf};
        const QPoint start{slider->mapToScene({slider->property("thumbCenter").toDouble(),
                                               slider->height() * kHalf}).toPoint()};
        QPoint end{slider->mapToScene({inset + kTargetRatio * travel, slider->height() * kHalf}).toPoint()};
        end.setY(qRound(m_bar->y()) - kPointerShift);
        QTest::mouseMove(m_window, start);
        QTest::mousePress(m_window, Qt::LeftButton, Qt::NoModifier, start);
        EXPECT_TRUE(barFlag("dragging"));
        QTest::mouseMove(m_window, {end.x(), start.y()});
        QTest::mouseMove(m_window, end);
        EXPECT_TRUE(barFlag("dragging"));
        EXPECT_TRUE(barFlag("interacting"));
        holdForDelay();
        const double target{slider->property("value").toDouble()};
        EXPECT_NEAR(target, from + range * kTargetRatio, range / travel + slider->property("stepSize").toDouble());
        QTest::mouseRelease(m_window, Qt::LeftButton, Qt::NoModifier, end);
        EXPECT_FALSE(barFlag("dragging"));
        std::cout << "[fs] release slider=" << slider->objectName().toStdString() << " y=" << end.y()
                  << " top=" << m_bar->y() << " value=" << target << state() << std::endl;
        // Qt Quick refreshes hover after the exclusive slider grab ends, during frame delivery.
        ASSERT_NO_FATAL_FAILURE(frame());
        std::cout << "[fs] post-grab frame" << state() << std::endl;
        EXPECT_FALSE(flag("pointerOverControls")) << state();
        ASSERT_NO_FATAL_FAILURE(expire());
        EXPECT_NEAR(progress ? m_controller->positionSec() : m_controller->volume(),
                    target, progress ? kSeekToleranceSec : kGainTolerance);
        EXPECT_TRUE(m_controller->paused());
    }
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
    HttpFlvLoopbackServer server{media::liveFlv(), kLiveLifetime};
    ASSERT_TRUE(server.start());
    ASSERT_TRUE(m_controller->openFocused(QString::fromStdString(media::liveUrl(server.port()))));
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->playing() && m_controller->isLive(); }, kTimeoutMs));
    away();
    shown();
    EXPECT_FALSE(item("progressSlider")->isEnabled());
    EXPECT_FALSE(item("btnPlaybackRate")->isEnabled());
    EXPECT_TRUE(item("volumeSlider")->isEnabled());
    ASSERT_NO_FATAL_FAILURE(expire());
#endif
}

TEST_F(FullscreenControlsTest, KeyboardTabNavigationFromHiddenAndFading)
{
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    for (const bool seekable : {false, true})
    {
        if (seekable)
        {
            ASSERT_NO_FATAL_FAILURE(openMedia());
            away();
        }
        for (const bool fading : {false, true})
        {
            for (const Qt::Key navigation : {Qt::Key_Tab, Qt::Key_Backtab})
            {
                SCOPED_TRACE(seekable);
                SCOPED_TRACE(fading);
                SCOPED_TRACE(navigation);
                ASSERT_NO_FATAL_FAILURE(expire(fading));
                ASSERT_TRUE(flag("stageKeys")) << state();
                if (navigation == Qt::Key_Backtab && fading)
                    key(Qt::Key_Tab, Qt::ShiftModifier);
                else
                    key(navigation);
                QQuickItem* expected{item(navigation == Qt::Key_Backtab ? "btnFullscreen"
                                                : seekable ? "progressSlider" : "btnPlay")};
                EXPECT_EQ(m_window->activeFocusItem(), expected) << state();
                EXPECT_TRUE(expected->property("visualFocus").toBool()) << state();
                EXPECT_TRUE(barFlag("keyboardNavigating")) << state();
                EXPECT_FALSE(flag("stageKeys"));
                QTest::mouseMove(m_window, stagePoint() + QPoint{kPointerShift, 0});
                holdForDelay();
                EXPECT_EQ(m_window->activeFocusItem(), expected) << state();
                if (seekable && navigation == Qt::Key_Tab)
                {
                    const double before{m_controller->positionSec()};
                    const double step{m_theme->property("seekStepSec").toDouble()};
                    key(Qt::Key_Right);
                    EXPECT_TRUE(QTest::qWaitFor([&] {
                        return std::abs(m_controller->positionSec() - before - step) <= kSeekToleranceSec;
                    }, kTimeoutMs)) << state();
                    key(Qt::Key_Tab);
                    EXPECT_EQ(m_window->activeFocusItem(), item("btnPlay")) << state();
                    QSignalSpy clicks{item("btnPlay"), SIGNAL(clicked())};
                    const bool playing{m_controller->playing()};
                    key(Qt::Key_Space);
                    EXPECT_EQ(clicks.count(), 1);
                    EXPECT_NE(m_controller->playing(), playing);
                }
                if (navigation == Qt::Key_Backtab)
                {
                    key(Qt::Key_Tab);
                    EXPECT_FALSE(barFlag("keyboardNavigating")) << state();
                    EXPECT_TRUE(flag("stageKeys")) << state();
                }
                else
                {
                    ASSERT_NO_FATAL_FAILURE(click("btnMute"));
                    EXPECT_TRUE(flag("stageKeys")) << state();
                }
                away();
                waiting();
            }
        }
    }
    ASSERT_NO_FATAL_FAILURE(expire());

    QQuickItem* volume{item("volumeSlider")};
    m_controller->setFocusedVolume(kHalf);
    for (int step{}; step < kTabLimit && !volume->hasActiveFocus(); ++step)
        key(Qt::Key_Tab);
    ASSERT_TRUE(volume->hasActiveFocus()) << state();
    ASSERT_TRUE(barFlag("keyboardNavigating"));
    const double before{m_controller->volume()};
    const double step{m_theme->property("volumeStep").toDouble()};
    ASSERT_GT(step, 0.0);
    QTest::keyPress(m_window, Qt::Key_Right);
    EXPECT_FLOAT_EQ(m_controller->volume(), before + step);
    EXPECT_FALSE(volume->property("pressed").toBool());
    std::cout << "[fs-A2] before=" << before << " step=" << step << " after=" << m_controller->volume()
              << " pressed=" << volume->property("pressed").toBool() << state() << std::endl;
    key(Qt::Key_Tab);
    EXPECT_FALSE(volume->hasActiveFocus()) << state();
    QTest::keyRelease(m_window, Qt::Key_Right);
    for (int index{}; index < kTabLimit && m_bar->hasActiveFocus(); ++index)
        key(Qt::Key_Tab);
    away();
    EXPECT_FALSE(m_bar->hasActiveFocus());
    EXPECT_FALSE(volume->property("pressed").toBool());
    EXPECT_FALSE(barFlag("dragging"));
    EXPECT_FALSE(barFlag("interacting"));
    EXPECT_TRUE(flag("hideTimerRunning"));
    std::cout << "[fs-A2] after_tab pressed=" << volume->property("pressed").toBool()
              << " interacting=" << barFlag("interacting") << state() << std::endl;
    ASSERT_NO_FATAL_FAILURE(expire());
}

TEST_F(FullscreenControlsTest, AllOverlayInhibitorsAndEscLayering)
{
    ASSERT_NO_FATAL_FAILURE(openMedia());
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    const auto dismiss{[&](const char* flagName) {
        key(Qt::Key_Escape);
        ASSERT_TRUE(QTest::qWaitFor([&] { return !flag(flagName); }, kTimeoutMs)) << flagName << state();
        ASSERT_NO_FATAL_FAILURE(expire());
    }};
    const auto speed{[&] {
        QTest::mouseMove(m_window, center(item("btnPlaybackRate")));
        ASSERT_NO_FATAL_FAILURE(click("btnPlaybackRate"));
        ASSERT_NO_FATAL_FAILURE(popup("playbackRatePopup"));
        away();
        EXPECT_TRUE(barFlag("speedPopupOpen"));
        EXPECT_TRUE(barFlag("interacting"));
        EXPECT_TRUE(flag("popupActive"));
        holdForDelay();
    }};
    ASSERT_NO_FATAL_FAILURE(speed());
    ASSERT_NO_FATAL_FAILURE(dismiss("popupActive"));

    ASSERT_NO_FATAL_FAILURE(context());
    holdForDelay();
    ASSERT_NO_FATAL_FAILURE(dismiss("contextOpen"));
    for (const bool fonts : {true, false})
    {
        SCOPED_TRACE(fonts);
        // The title button is unavailable in fullscreen. Use the documented Loader request.
        ASSERT_TRUE(m_window->setProperty("toolsOpen", true));
        ASSERT_NO_FATAL_FAILURE(popup("toolsPopup"));
        holdForDelay();
        QSignalSpy changes{m_window, SIGNAL(controlsInhibitedChanged())};
        QSignalSpy starts{m_window, SIGNAL(hideTimerRunningChanged())};
        EXPECT_TRUE(changes.isValid());
        EXPECT_TRUE(starts.isValid());
        QQuickItem* entry{item("fontSettingsEntry")};
        ASSERT_NE(entry, nullptr);
        QQuickItem* target{fonts ? entry : entry->property("nextEntry").value<QQuickItem*>()};
        ASSERT_NE(target, nullptr);
        QTest::mouseMove(m_window, center(target));
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, center(target));
        ASSERT_NO_FATAL_FAILURE(popup(fonts ? "fontSettingsPopup" : "shortcutsPopup"));
        EXPECT_FALSE(flag("toolsOpen"));
        EXPECT_EQ(changes.count(), 0);
        EXPECT_EQ(starts.count(), 0);
        away();
        holdForDelay();
        ASSERT_NO_FATAL_FAILURE(dismiss(fonts ? "fontSettingsOpen" : "shortcutsOpen"));
    }

    ASSERT_NO_FATAL_FAILURE(context());
    QQuickItem* open{item("menuOpenFile")};
    ASSERT_NE(open, nullptr);
    QQuickItem* stream{open->property("nextEntry").value<QQuickItem*>()};
    ASSERT_NE(stream, nullptr);
    QSignalSpy handoff{m_window, SIGNAL(controlsInhibitedChanged())};
    EXPECT_TRUE(handoff.isValid());
    QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, center(stream));
    ASSERT_NO_FATAL_FAILURE(popup("openStreamDialog"));
    EXPECT_EQ(handoff.count(), 0);
    ASSERT_TRUE(flag("streamOpen"));
    EXPECT_FALSE(flag("playbackKeys"));
    ASSERT_NE(item("streamUrlField"), nullptr);
    EXPECT_EQ(m_window->activeFocusItem(), item("streamUrlField"));
    const double gain{m_controller->volume()};
    const double position{m_controller->positionSec()};
    for (Qt::Key code : {Qt::Key_F, Qt::Key_Space, Qt::Key_Left, Qt::Key_Right, Qt::Key_Up, Qt::Key_Down})
        key(code);
    EXPECT_EQ(item("streamUrlField")->property("text").toString(), QStringLiteral("f "));
    EXPECT_TRUE(flag("fullscreen"));
    EXPECT_TRUE(m_controller->paused());
    EXPECT_DOUBLE_EQ(m_controller->volume(), gain);
    EXPECT_NEAR(m_controller->positionSec(), position, kSeekToleranceSec);
    holdForDelay();
    ASSERT_NO_FATAL_FAILURE(dismiss("streamOpen"));

    const auto console{[&] {
        key(Qt::Key_M, Qt::ControlModifier | Qt::ShiftModifier);
        ASSERT_NO_FATAL_FAILURE(popup("concurrencyConsole"));
        EXPECT_FALSE(flag("consoleFocused"));
        EXPECT_FALSE(flag("popupActive"));
    }};
    ASSERT_NO_FATAL_FAILURE(console());
    holdForDelay();
    ASSERT_NO_FATAL_FAILURE(speed());
    key(Qt::Key_Escape);
    EXPECT_TRUE(flag("consoleOpen"));
    EXPECT_FALSE(flag("popupActive"));
    held();
    ASSERT_NO_FATAL_FAILURE(dismiss("consoleOpen"));

    const auto drawer{[&] {
        QTest::mouseMove(m_window, center(item("btnPlaylist")));
        ASSERT_NO_FATAL_FAILURE(click("btnPlaylist"));
        ASSERT_TRUE(flag("drawerOpen"));
        away();
        holdForDelay();
    }};
    key(Qt::Key_2, Qt::AltModifier);
    QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, stagePoint());
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->zoomedPane() == kFirst; }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(drawer());
    ASSERT_NO_FATAL_FAILURE(console());
    ASSERT_NO_FATAL_FAILURE(frame());
    QQuickItem* field{item("streamUrlField")};
    ASSERT_NE(field, nullptr);
    QTest::mouseMove(m_window, center(field));
    QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, center(field));
    std::cout << "[fs] console text field" << state() << std::endl;
    EXPECT_TRUE(flag("consoleFocused")) << state();
    EXPECT_FALSE(flag("playbackKeys"));
    holdForDelay();
    key(Qt::Key_Escape);
    EXPECT_FALSE(flag("consoleOpen"));
    EXPECT_TRUE(flag("drawerOpen"));
    QQuickItem* pathField{item("playlistPathField")};
    ASSERT_NE(pathField, nullptr);
    EXPECT_TRUE(QTest::qWaitFor([&] { return m_window->activeFocusItem() == pathField; }, kTimeoutMs)) << state();
    QQuickItem* afterEsc{m_window->activeFocusItem()};
    std::cout << "[fs-console] afterEsc drawer=" << flag("drawerOpen") << " fieldFocus=" << pathField->hasFocus()
              << " focusClass=" << (afterEsc ? afterEsc->metaObject()->className() : "null")
              << " contentItem=" << (afterEsc == m_window->contentItem()) << state() << std::endl;
    EXPECT_EQ(m_window->activeFocusItem(), pathField) << state();
    EXPECT_FALSE(flag("playbackKeys"));
    held();
    ASSERT_NO_FATAL_FAILURE(console());
    key(Qt::Key_Escape);
    EXPECT_FALSE(flag("drawerOpen"));
    EXPECT_TRUE(flag("consoleOpen"));
    held();
    key(Qt::Key_Escape);
    EXPECT_FALSE(flag("consoleOpen"));
    EXPECT_EQ(m_controller->zoomedPane(), kFirst);
    ASSERT_NO_FATAL_FAILURE(expire());
    key(Qt::Key_Escape);
    EXPECT_EQ(m_controller->zoomedPane(), kNoZoom);
    EXPECT_TRUE(flag("fullscreen"));
    ASSERT_NO_FATAL_FAILURE(expire());
    key(Qt::Key_Escape);
    windowed(QWindow::Windowed);

#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
    key(Qt::Key_1, Qt::AltModifier);
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    HttpFlvLoopbackServer server{media::liveFlv(), kLiveLifetime};
    ASSERT_TRUE(server.start());
    ASSERT_NO_FATAL_FAILURE(speed());
    ASSERT_TRUE(m_controller->openFocused(QString::fromStdString(media::liveUrl(server.port()))));
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->isLive() && m_controller->playing(); }, kTimeoutMs));
    EXPECT_FALSE(item("btnPlaybackRate")->isEnabled());
    EXPECT_FALSE(barFlag("speedPopupOpen"));
    EXPECT_FALSE(flag("popupActive"));
    ASSERT_NO_FATAL_FAILURE(expire(false, false));
#endif
    if (!flag("fullscreen"))
        ASSERT_NO_FATAL_FAILURE(fullscreen());
    m_controller->setLayoutCount(kSingle);
    ASSERT_NO_FATAL_FAILURE(drawer());
    QObject* files{m_window->findChild<QObject*>("localFileDialog")};
    ASSERT_NE(files, nullptr);
    QTemporaryDir picker{};
    ASSERT_TRUE(picker.isValid());
    const QString selection{picker.filePath("selection.mp4")};
    ASSERT_TRUE(QFile::copy(m_clip, selection));
    ASSERT_TRUE(files->setProperty("currentFolder", QUrl::fromLocalFile(picker.path())));
    const auto choose{[&](bool withDrawer, bool accept) {
        SCOPED_TRACE(withDrawer);
        SCOPED_TRACE(accept);
        const bool viaMenu{!withDrawer && accept};
        const int previousCount{m_controller->playlistModel()->count()};
        ASSERT_EQ(flag("drawerOpen"), withDrawer);
        ASSERT_FALSE(flag("consoleOpen"));
        if (viaMenu)
            ASSERT_NO_FATAL_FAILURE(context());
        // Observe synchronous request and handoff edges, before Qt.callLater opens the picker.
        bool pendingSeen{}, closedMenuSeen{};
        QSignalMapper edges{};
        edges.setMapping(files, files);
        edges.setMapping(m_window, m_window);
        ASSERT_TRUE(QObject::connect(files, SIGNAL(openPendingChanged()), &edges, SLOT(map())));
        ASSERT_TRUE(QObject::connect(m_window, SIGNAL(contextOpenChanged()), &edges, SLOT(map())));
        QObject::connect(&edges, &QSignalMapper::mappedObject, &edges, [&](QObject* sender) {
            const bool requested{files->property("openPending").toBool()};
            if (sender == files && requested)
            {
                pendingSeen = true;
                EXPECT_FALSE(files->property("visible").toBool());
            }
            if (sender == m_window && !flag("contextOpen"))
            {
                closedMenuSeen = true;
                EXPECT_TRUE(requested);
            }
            std::cout << "[fs-picker] edge=" << (sender == files ? "pending" : "menu")
                      << " pending=" << requested << " visible=" << files->property("visible").toBool()
                      << " menu=" << flag("contextOpen") << " active=" << flag("fileDialogActive")
                      << " playbackKeys=" << flag("playbackKeys") << state() << std::endl;
            EXPECT_TRUE(flag("fileDialogActive"));
            EXPECT_FALSE(flag("playbackKeys"));
            held();
        });
        QSignalSpy pending{files, SIGNAL(openPendingChanged())};
        QSignalSpy active{m_window, SIGNAL(fileDialogActiveChanged())};
        QSignalSpy starts{m_window, SIGNAL(hideTimerRunningChanged())};
        EXPECT_TRUE(starts.isValid());
        QSignalMapper timerEdges{};
        timerEdges.setMapping(m_window, m_window);
        ASSERT_TRUE(QObject::connect(m_window, SIGNAL(hideTimerRunningChanged()), &timerEdges, SLOT(map())));
        QObject::connect(&timerEdges, &QSignalMapper::mappedObject, &timerEdges, [&](QObject*) {
            std::cout << "[fs-picker] timerEdge fileActive=" << flag("fileDialogActive")
                      << " pending=" << files->property("openPending").toBool()
                      << " dialogVisible=" << files->property("visible").toBool()
                      << " context=" << flag("contextOpen") << state() << std::endl;
            EXPECT_FALSE(flag("fileDialogActive"));
            EXPECT_FALSE(files->property("openPending").toBool());
            EXPECT_FALSE(files->property("visible").toBool());
            EXPECT_FALSE(flag("contextOpen"));
            EXPECT_FALSE(flag("drawerOpen"));
        });
        QSignalSpy result{files, accept ? SIGNAL(accepted()) : SIGNAL(rejected())};
        if (withDrawer)
            ASSERT_NO_FATAL_FAILURE(click("btnPlaylistAddFiles"));
        else if (viaMenu)
            ASSERT_NO_FATAL_FAILURE(click("menuOpenFile"));
        else
            key(Qt::Key_O, Qt::ControlModifier);
        EXPECT_TRUE(pendingSeen);
        EXPECT_EQ(closedMenuSeen, viaMenu);
        EXPECT_TRUE(flag("fileDialogActive"));
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return files->property("visible").toBool() && !files->property("openPending").toBool();
        }, kTimeoutMs));
        constexpr int kBothEdges{2};
        EXPECT_EQ(pending.count(), kBothEdges);
        EXPECT_EQ(active.count(), 1);
        EXPECT_EQ(starts.count(), 0);
        EXPECT_TRUE(flag("fileDialogActive"));
        EXPECT_FALSE(flag("playbackKeys"));
        holdForDelay();
        QQuickItem* row{};
        ASSERT_TRUE(QTest::qWaitFor([&] {
            for (QWindow* window : QGuiApplication::allWindows())
            {
                QQuickWindow* quick{qobject_cast<QQuickWindow*>(window)};
                if (!quick || !quick->isExposed())
                    continue;
                row = visual(quick->contentItem(), "fileDialogDelegate0");
                if (row && row->isVisible() && !row->size().isEmpty()
                    && QFileInfo{row->property("fileUrl").toUrl().toLocalFile()} == QFileInfo{selection})
                    return true;
            }
            return false;
        }, kTimeoutMs));
        const QPointer<QWindow> dialogWindow{row->window()};
        const bool separateWindow{dialogWindow != m_window};
        QSignalSpy eligibility{m_window, SIGNAL(canHideChanged())};
        EXPECT_TRUE(eligibility.isValid());
        if (accept)
            QTest::mouseDClick(row->window(), Qt::LeftButton, Qt::NoModifier, center(row));
        else
            QTest::keyClick(row->window(), Qt::Key_Escape);
        ASSERT_TRUE(QTest::qWaitFor([&] { return result.count() == 1 && !flag("fileDialogActive"); }, kTimeoutMs));
        EXPECT_EQ(active.count(), kBothEdges);
        EXPECT_EQ(flag("drawerOpen"), withDrawer);
        EXPECT_EQ(flag("hideTimerRunning"), flag("canHide"));
        QQuickItem* expected{withDrawer ? pathField : m_stage};
        ASSERT_TRUE(expected->hasFocus()) << state();
        if (withDrawer)
        {
            ASSERT_TRUE(item("playlistDrawer")->hasFocus());
            ASSERT_EQ(item("playlistDrawer")->scopedFocusItem(), pathField);
        }
        const bool reactivate{QGuiApplication::platformName() == QStringLiteral("offscreen")
                              && separateWindow && QGuiApplication::focusWindow() != m_window};
        std::cout << "[fs-picker] before_activation drawer=" << withDrawer << " accept=" << accept
                  << " separateWindow=" << separateWindow << " reactivate=" << reactivate
                  << " logicalFocus=" << expected->objectName().toStdString() << state() << std::endl;
        if (reactivate)
        {
            m_window->requestActivate();
            ASSERT_TRUE(QTest::qWaitFor([&] { return QGuiApplication::focusWindow() == m_window; }, kTimeoutMs));
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return m_window->activeFocusItem() == expected; }, kTimeoutMs)) << state();
        std::cout << "[fs-picker] accept=" << accept << " pendingEdges=" << pending.count()
                  << " activeEdges=" << active.count() << " timerEdges=" << starts.count()
                  << " canHideEdges=" << eligibility.count()
                  << " mainFocusWindow=" << (QGuiApplication::focusWindow() == m_window)
                  << " drawerFocus=" << item("playlistDrawer")->hasActiveFocus() << state() << std::endl;
        if (withDrawer)
        {
            EXPECT_TRUE(item("playlistDrawer")->hasActiveFocus()) << state();
            EXPECT_EQ(m_window->activeFocusItem(), pathField);
            EXPECT_EQ(starts.count(), 0);
            EXPECT_FALSE(flag("playbackKeys"));
            EXPECT_EQ(m_controller->playlistModel()->count(), previousCount + static_cast<int>(accept));
            if (accept)
                EXPECT_EQ(m_controller->playlistModel()->pathAt(previousCount), selection);
            held();
        }
        else
        {
            EXPECT_EQ(m_window->activeFocusItem(), m_stage);
            EXPECT_TRUE(flag("playbackKeys"));
            EXPECT_TRUE(flag("stageKeys"));
            // The returning pointer can restart the timer. Every edge must follow dismissal.
            EXPECT_GT(starts.count(), 0);
            EXPECT_TRUE(flag("hideTimerRunning"));
            EXPECT_TRUE(flag("canHide"));
            ASSERT_NO_FATAL_FAILURE(expire());
            if (accept)
                EXPECT_EQ(m_controller->currentPath(), selection);
        }
    }};
    ASSERT_NO_FATAL_FAILURE(choose(true, false));
    ASSERT_NO_FATAL_FAILURE(choose(true, true));
    away();
    ASSERT_NO_FATAL_FAILURE(dismiss("drawerOpen"));
    ASSERT_NO_FATAL_FAILURE(choose(false, false));
    ASSERT_NO_FATAL_FAILURE(choose(false, true));
}

TEST_F(FullscreenControlsTest, HiddenAndFadingClickThroughAndNoGhostTooltip)
{
    ASSERT_NO_FATAL_FAILURE(openMedia());
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    QQuickItem* playButton{item("btnPlay")};
    QObject* attached{};
    for (QObject* child : playButton->children())
        if (child->inherits("QQuickToolTipAttached"))
            attached = child;
    ASSERT_NE(attached, nullptr);
    const QPointer<QObject> tooltip{attached->property("toolTip").value<QObject*>()};
    ASSERT_NE(tooltip, nullptr);
    ASSERT_TRUE(tooltip->inherits("QQuickToolTip"));
    ASSERT_NO_FATAL_FAILURE(frame());
    const auto hover{[&](QQuickItem* target) {
        const QPoint point{center(target)};
        QTest::mouseMove(m_window, point - QPoint{kMicroMotionPx, 0});
        QTest::mouseMove(m_window, point);
        std::cout << "[fs-T2] hover=" << target->objectName().toStdString() << " x=" << point.x()
                  << " y=" << point.y() << " enabled=" << target->property("hoverEnabled").toBool()
                  << " hovered=" << target->property("hovered").toBool() << state() << std::endl;
    }};
    hover(playButton);
    EXPECT_TRUE(QTest::qWaitFor([&] {
        return tooltip && attached->property("visible").toBool() && tooltip->property("visible").toBool();
    }, kTimeoutMs)) << " hovered=" << playButton->property("hovered").toBool()
                    << " attachedVisible=" << attached->property("visible").toBool()
                    << " visible=" << (tooltip && tooltip->property("visible").toBool()) << state();
    ASSERT_NE(tooltip, nullptr);
    EXPECT_EQ(tooltip->property("text").toString(), playButton->property("tooltipText").toString());
    EXPECT_TRUE(tooltip->property("visible").toBool());
    std::cout << "[fs-T2] tooltip=" << tooltip->metaObject()->className()
              << " visible=" << tooltip->property("visible").toBool() << std::endl;
    hover(item("progressSlider"));
    EXPECT_TRUE(QTest::qWaitFor([&] {
        return item("progressBubble")->isVisible() && tooltip && !tooltip->property("visible").toBool();
    }, kTimeoutMs)) << " hovered=" << item("progressSlider")->property("hovered").toBool() << state();
    std::cout << "[fs-T2] progressBubble=" << item("progressBubble")->isVisible() << std::endl;
    enum class Gesture { Single, Double, Right, MicroMove };
    QElapsedTimer clock{};
    clock.start();
    const auto perform{[&](const char* name, Gesture gesture, bool fading, bool grid) {
        SCOPED_TRACE(name);
        SCOPED_TRACE(static_cast<int>(gesture));
        SCOPED_TRACE(fading);
        SCOPED_TRACE(grid);
        if (!flag("fullscreen"))
            ASSERT_NO_FATAL_FAILURE(fullscreen());
        if (m_controller->playing())
            m_controller->pauseAllPanes();
        ASSERT_TRUE(m_controller->paused());
        away();
        const QPoint point{center(item(name))};
        ASSERT_NO_FATAL_FAILURE(expire(fading));
        QSignalSpy play{item("btnPlay"), SIGNAL(clicked())};
        QSignalSpy full{item("btnFullscreen"), SIGNAL(clicked())};
        QSignalSpy seeks{item("progressSlider"), SIGNAL(pressedChanged())};
        QSignalSpy moves{item("progressSlider"), SIGNAL(moved())};
        QSignalSpy taps{m_stage, SIGNAL(stageTapped())};
        EXPECT_TRUE(play.isValid());
        EXPECT_TRUE(full.isValid());
        EXPECT_TRUE(seeks.isValid());
        EXPECT_TRUE(moves.isValid());
        EXPECT_TRUE(taps.isValid());
        const double before{m_controller->positionSec()};
        const auto noHints{[&] {
            EXPECT_FALSE(item("progressBubble")->isVisible());
            EXPECT_FALSE(item(name)->property("hoverEnabled").toBool());
            EXPECT_NE(tooltip, nullptr);
            if (tooltip)
                EXPECT_FALSE(tooltip->property("visible").toBool());
        }};
        noHints();
        EXPECT_FALSE(flag("controlsVisible"));
        EXPECT_FALSE(m_bar->isEnabled());
        EXPECT_EQ(m_bar->isVisible(), fading);
        std::cout << "[fs] press target=" << name << " gesture=" << static_cast<int>(gesture)
                  << " point=" << point.x() << ',' << point.y() << state() << std::endl;
        // Direct window delivery avoids QPA synthesizing a preliminary move at a new point.
        const Qt::MouseButton button{gesture == Gesture::Right ? Qt::RightButton : Qt::LeftButton};
        constexpr int kDoubleTaps{2};
        const int count{gesture == Gesture::Double ? kDoubleTaps : 1};
        for (int tap{}; tap < count; ++tap)
        {
            QMouseEvent press{QEvent::MouseButtonPress, point, m_window->mapToGlobal(point), button, button, Qt::NoModifier};
            press.setTimestamp(clock.elapsed());
            QCoreApplication::sendEvent(m_window, &press);
            EXPECT_FALSE(m_bar->isEnabled()) << state();
            noHints();
            QPoint end{point};
            if (gesture == Gesture::MicroMove)
            {
                end.rx() += kMicroMotionPx;
                QMouseEvent move{QEvent::MouseMove, end, m_window->mapToGlobal(end),
                                 Qt::NoButton, Qt::LeftButton, Qt::NoModifier};
                move.setTimestamp(clock.elapsed());
                QCoreApplication::sendEvent(m_window, &move);
                ASSERT_NO_FATAL_FAILURE(frame());
                EXPECT_FALSE(flag("controlsVisible")) << state();
                EXPECT_FALSE(m_bar->isEnabled());
                EXPECT_EQ(play.count(), 0);
                EXPECT_EQ(taps.count(), 0);
                noHints();
                std::cout << "[fs-A1] pressed motion=" << kMicroMotionPx << " fading=" << fading
                          << " clicks=" << play.count() << " taps=" << taps.count() << state() << std::endl;
            }
            QMouseEvent release{QEvent::MouseButtonRelease, end, m_window->mapToGlobal(end),
                                button, Qt::NoButton, Qt::NoModifier};
            release.setTimestamp(clock.elapsed());
            QCoreApplication::sendEvent(m_window, &release);
            if (!flag("controlsVisible"))
                noHints();
        }
        EXPECT_TRUE(QTest::qWaitFor([&] { return !taps.isEmpty(); }, kTimeoutMs)) << state();
        EXPECT_EQ(taps.count(), 1);
        EXPECT_EQ(play.count(), 0);
        EXPECT_EQ(full.count(), 0);
        EXPECT_EQ(seeks.count(), 0);
        EXPECT_EQ(moves.count(), 0);
        EXPECT_NEAR(m_controller->positionSec(), before, kSeekToleranceSec);
        std::cout << "[fs] release stageTapped=" << taps.count() << " play=" << play.count()
                  << " full=" << full.count() << " seek=" << moves.count() << state() << std::endl;
        shown();
        if (gesture == Gesture::Single || gesture == Gesture::MicroMove)
            EXPECT_TRUE(m_controller->playing());
        else if (gesture == Gesture::Double)
        {
            EXPECT_TRUE(m_controller->pane(kFirst)->paused());
            EXPECT_EQ(flag("fullscreen"), grid);
            if (grid)
            {
                constexpr int kBottomRight{kQuad - 1};
                EXPECT_EQ(m_controller->focusPane(), kBottomRight);
                EXPECT_EQ(m_controller->zoomedPane(), kBottomRight);
            }
        }
        else
        {
            ASSERT_NO_FATAL_FAILURE(popup("stageContextMenu"));
            EXPECT_TRUE(m_controller->paused());
            key(Qt::Key_Escape);
            EXPECT_FALSE(flag("contextOpen"));
        }
    }};
    for (bool fading : {true, false})
    {
        ASSERT_NO_FATAL_FAILURE(perform("btnPlay", Gesture::MicroMove, fading, false));
        for (const char* name : {"btnPlay", "btnFullscreen", "progressSlider"})
            for (const Gesture gesture : {Gesture::Single, Gesture::Double, Gesture::Right})
                ASSERT_NO_FATAL_FAILURE(perform(name, gesture, fading, false));
    }
    key(Qt::Key_2, Qt::AltModifier);
    ASSERT_EQ(m_controller->layoutCount(), kQuad);
    ASSERT_NO_FATAL_FAILURE(perform("btnFullscreen", Gesture::Double, false, true));
}

TEST_F(FullscreenControlsTest, MediaStatesMultiPaneZoomAndDynamicInsets)
{
    const QSize normal{m_window->property("normalWidth").toInt(), m_window->property("normalHeight").toInt()};
    ASSERT_NO_FATAL_FAILURE(fullscreen());
    m_controller->setOsdVisible(true);
    QQuickItem* osd{item("osdPanel")};
    const double margin{m_theme->property("space6").toDouble()};
    ASSERT_GT(margin, 0.0);
    const auto layout{[&] {
        const int count{m_controller->layoutCount()};
        const int zoom{m_controller->zoomedPane()};
        SCOPED_TRACE(count);
        SCOPED_TRACE(zoom);
        SCOPED_TRACE(m_controller->stateName().toStdString());
        away();
        ASSERT_NO_FATAL_FAILURE(frame());
        const auto checkInset{[&](int inset) {
            EXPECT_EQ(m_stage->property("controlsInset").toReal(), inset);
            EXPECT_TRUE(osd->isVisible());
            EXPECT_EQ(osd->height(), std::min(osd->implicitHeight(), std::max(0.0, m_stage->height() - inset - margin)));
        }};
        const auto scene{[](QQuickItem* target) { return target->mapRectToScene(target->boundingRect()); }};
        QList<QRectF> panes{}, videos{};
        QList<double> centers{};
        for (int index{}; index < count; ++index)
        {
            QQuickItem* pane{item(QStringLiteral("pane_%1").arg(index))};
            ASSERT_NE(pane, nullptr);
            QQuickItem* video{visual(pane, "videoItem")};
            QQuickItem* area{visual(pane, QStringLiteral("paneCenter_%1").arg(index))};
            ASSERT_NE(video, nullptr);
            ASSERT_NE(area, nullptr);
            panes.append(scene(pane));
            videos.append(scene(video));
            centers.append(area->height());
        }
        checkInset(kBarHeight);
        const auto compare{[&](bool hidden) {
            checkInset(hidden ? 0 : kBarHeight);
            for (int index{}; index < count; ++index)
            {
                SCOPED_TRACE(index);
                QQuickItem* pane{item(QStringLiteral("pane_%1").arg(index))};
                EXPECT_EQ(scene(pane), panes.at(index));
                EXPECT_EQ(scene(visual(pane, "videoItem")), videos.at(index));
                const double height{visual(pane, QStringLiteral("paneCenter_%1").arg(index))->height()};
                EXPECT_EQ(height - centers.at(index), hidden && (count == kSingle || index == zoom) ? kBarHeight : 0);
            }
        }};
        std::cout << "[fs] layout=" << count << " zoom=" << zoom << state() << std::endl;
        ASSERT_NO_FATAL_FAILURE(expire(true));
        compare(false);
        ASSERT_TRUE(QTest::qWaitFor([&] { return !m_bar->isVisible(); }, m_animation + kSchedulingMs));
        hidden();
        compare(true);
        QTest::mouseMove(m_window, stagePoint() + QPoint{kPointerShift, 0});
        waiting();
        compare(false);
    }};
    ASSERT_EQ(m_controller->stateName(), PlayerKeys::kIdle);
    ASSERT_NE(item("btnWelcomeOpenFile"), nullptr);
    EXPECT_TRUE(item("btnWelcomeOpenFile")->isVisible());
    ASSERT_NO_FATAL_FAILURE(layout());
    ASSERT_TRUE(m_controller->openFocused(m_mediaDirectory->filePath("missing.mp4")));
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->hasError(); }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(layout());
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
    HttpFlvLoopbackServer server{media::liveFlv(), kLiveLifetime};
    server.holdMedia();
    ASSERT_TRUE(server.start());
    // The push protocol backend reports Playing before the first response. FFmpeg waits for probing.
    m_controller->setStreamBackend(m_controller->ffmpegKey());
    ASSERT_TRUE(m_controller->openFocused(QString::fromStdString(media::liveUrl(server.port()))));
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->opening() && server.acceptedConnections(); }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(layout());
    EXPECT_TRUE(m_controller->opening());
    server.allowMedia();
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->playing() && m_controller->isLive(); }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(layout());
#endif
    ASSERT_NO_FATAL_FAILURE(openMedia(false));
    ASSERT_NO_FATAL_FAILURE(layout());
    EXPECT_TRUE(m_controller->playing());
    m_controller->pauseAllPanes();
    ASSERT_TRUE(m_controller->paused());
    ASSERT_NO_FATAL_FAILURE(layout());
    m_controller->stop();
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->stateName() == PlayerKeys::kStopped; }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(layout());
    const QString audio{m_mediaDirectory->filePath("audio.wav")};
    ASSERT_NO_FATAL_FAILURE(encodeMedia({"-f", "lavfi", "-i", "anullsrc", "-t", QString::number(kAudioSec),
                                         "-c:a", "pcm_s16le", audio}));
    ASSERT_TRUE(m_controller->openFocused(audio));
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->playing() && m_controller->hasAudio(); }, kTimeoutMs));
    EXPECT_FALSE(m_controller->hasVideo());
    bool audioCard{};
    for (QQuickItem* child : item("paneCenter_0")->childItems())
        for (QQuickItem* card : child->childItems())
            audioCard |= card->isVisible() && card->property("hudVisible").isValid()
                         && card->property("title").toString() == m_controller->title();
    EXPECT_TRUE(audioCard);
    ASSERT_NO_FATAL_FAILURE(layout());
    ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->stateName() == PlayerKeys::kEndOfFile; }, kTimeoutMs));
    ASSERT_NO_FATAL_FAILURE(layout());
    for (const int count : PlayerKeys::kLayouts)
    {
        m_controller->setLayoutCount(count);
        ASSERT_EQ(m_controller->layoutCount(), count);
        ASSERT_NO_FATAL_FAILURE(layout());
        if (count == kQuad)
        {
            QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, stagePoint());
            ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->zoomedPane() == kFirst; }, kTimeoutMs));
            ASSERT_NO_FATAL_FAILURE(layout());
            QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, stagePoint());
            ASSERT_TRUE(QTest::qWaitFor([&] { return m_controller->zoomedPane() == kNoZoom; }, kTimeoutMs));
            ASSERT_NO_FATAL_FAILURE(layout());
        }
    }
    waiting();
    ASSERT_TRUE(m_i18n->setLanguage("zh"));
    const QString translated{item("btnFullscreen")->property("tooltipText").toString()};
    ASSERT_TRUE(m_i18n->setLanguage("en"));
    EXPECT_NE(item("btnFullscreen")->property("tooltipText").toString(), translated);
    QStringList families{SystemFonts::selectableFamilies()};
    families.removeAll(m_controller->fontFamily());
    ASSERT_FALSE(families.isEmpty());
    m_controller->setFontFamily(families.first());
    EXPECT_EQ(m_theme->property("preferredFont").toString(), families.first());
    EXPECT_EQ(m_window->property("normalWidth").toInt(), normal.width());
    EXPECT_EQ(m_window->property("normalHeight").toInt(), normal.height());
    away();
    waiting();
    ASSERT_TRUE(m_window->close());
    EXPECT_FALSE(flag("hideTimerRunning"));
    EXPECT_EQ(m_controller->windowWidth(), normal.width());
    EXPECT_EQ(m_controller->windowHeight(), normal.height());
}

} // namespace
