#if MYMEDIA_TEST_PROTOCOL
#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#endif
#include "d3d11_adapter.h"
#include "host_d3d11.h"
#include "hw_device_context.h"
#include "i18n_manager.h"
#include "integration/stage_b_audio.h"
#include "integration/stage_b_media.h"
#include "multi_pane_controller.h"
#include "system_fonts.h"
#include "video_geometry.h"
#include "vsync_scheduler.h"

#include <QCursor>
#include <QDir>
#include <QDragEnterEvent>
#include <QMimeData>
#include <QEventLoop>
#include <QGuiApplication>
#include <QImage>
#include <QList>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlExtensionPlugin>
#include <QQuickWindow>
#include <QScreen>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;
using mymedia::engine::PlaybackSessionStats;

constexpr int kFirst{0};
constexpr int kSecond{1};
constexpr int kThird{2};
constexpr int kFourth{3};
constexpr int kNoZoom{-1};
constexpr int kSingle{1};
constexpr int kQuad{4};
constexpr int kNine{9};
constexpr int kSixteen{16};
constexpr std::array kLayouts{kSingle, kQuad, kNine, kSixteen};
constexpr int kWindowTimeoutMs{5000};
constexpr Milliseconds kPlaybackTimeout{8s};
constexpr Milliseconds kPoll{5ms};
constexpr Milliseconds kHeartbeat{10ms};
constexpr double kMaxStallMs{50.0};
constexpr double kP99DelayMs{25.0};
constexpr double kHalf{0.5};
constexpr double kSeekSec{4.5};
constexpr double kSeekToleranceSec{0.1};
constexpr double kGainTolerance{0.015};
constexpr int kNonBlackChannel{60};
constexpr quint64 kFramesToVerify{6};
constexpr double kMinTickSwapRatio{0.85};
constexpr double kMaxTickSwapRatio{1.15};
constexpr double kMinMixedTickSwapRatio{0.25};
// Continuous 60 Hz playback should keep p99 swap gaps within four frames.
constexpr double kMaxP99SwapGapMs{66.0};
// Minimize/restore excludes the intentional suspension interval from pacing.
constexpr double kMaxSuspendedP99SwapGapMs{100.0};
constexpr int kMinPrimary{210};
constexpr int kMaxSecondary{55};

void pump(Milliseconds duration)
{
    QEventLoop loop{};
    QTimer::singleShot(duration, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    loop.exec();
}

template<class Predicate>
bool waitUntil(Predicate ready, Milliseconds timeout = kPlaybackTimeout)
{
    const Clock::time_point deadline{Clock::now() + timeout};
    while (!ready())
    {
        if (Clock::now() >= deadline)
            return false;
        pump(kPoll);
    }
    return true;
}

double elapsedMs(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>{end - start}.count();
}

double p99(std::vector<double> samples)
{
    constexpr double kQuantile{0.99};
    if (samples.empty())
        return 0.0;
    std::sort(samples.begin(), samples.end());
    return samples[static_cast<std::size_t>(std::ceil(samples.size() * kQuantile)) - 1];
}

class EventLoopStallWatchdog
{
    struct Heartbeat
    {
        Clock::time_point m_sent{};
        std::string m_phase{};
    };

    struct State
    {
        std::mutex m_mutex{};
        std::condition_variable m_wake{};
        bool m_stop{};
        std::string m_phase{};
        std::deque<Heartbeat> m_pending{};
        std::vector<double> m_delays{};
        double m_maxStallMs{};
        std::string m_worstPhase{};
        std::optional<Clock::time_point> m_pauseStart{};
        Clock::duration m_excluded{};

        Clock::time_point activeNow() const
        {
            return m_pauseStart.value_or(Clock::now()) - m_excluded;
        }

        double sampleOldest()
        {
            const Heartbeat& oldest{m_pending.front()};
            const double delay{elapsedMs(oldest.m_sent, activeNow())};
            if (delay > m_maxStallMs)
            {
                m_maxStallMs = delay;
                m_worstPhase = oldest.m_phase;
            }
            return delay;
        }
    };

public:
    class ScopedPause
    {
    public:
        explicit ScopedPause(EventLoopStallWatchdog& owner) : m_state{*owner.m_state}
        {
            std::lock_guard lock{m_state.m_mutex};
            m_state.m_pauseStart = Clock::now();
        }

        ~ScopedPause()
        {
            const Clock::time_point end{Clock::now()};
            std::lock_guard lock{m_state.m_mutex};
            m_state.m_excluded += end - *m_state.m_pauseStart;
            m_state.m_pauseStart.reset();
        }

    private:
        State& m_state;
        Q_DISABLE_COPY_MOVE(ScopedPause)
    };

    void setPhase(std::string_view phase)
    {
        std::unique_lock lock{m_state->m_mutex};
        m_state->m_phase = phase;
        if (m_worker.joinable())
            return;

        // Wait for the first post so even the first synchronous click is covered.
        m_worker = std::thread{[state = m_state, app = qGuiApp] {
            // Qt's precise timer avoids rounding 10 ms up to a Windows timer tick.
            QEventLoop loop{};
            QTimer timer{};
            bool reported{};
            const auto post{[&] {
                std::unique_lock guard{state->m_mutex};
                if (state->m_stop)
                {
                    loop.quit();
                    return;
                }
                if (state->m_pauseStart)
                    return;
                if (!state->m_pending.empty() && state->sampleOldest() > kMaxStallMs && !reported)
                {
                    reported = true;
                    std::cerr << "[ui] heartbeat still pending phase=" << state->m_worstPhase
                              << " elapsedMs=" << state->m_maxStallMs << std::endl;
                }
                state->m_pending.push_back({state->activeNow(), state->m_phase});
                QMetaObject::invokeMethod(app, [state] {
                    std::lock_guard callbackLock{state->m_mutex};
                    state->m_delays.push_back(state->sampleOldest());
                    state->m_pending.pop_front();
                }, Qt::QueuedConnection);
                state->m_wake.notify_one();
            }};
            QObject::connect(&timer, &QTimer::timeout, &loop, post);
            timer.setTimerType(Qt::PreciseTimer);
            timer.start(kHeartbeat);
            post();
            loop.exec();
        }};
        m_state->m_wake.wait(lock, [&] { return !m_state->m_pending.empty(); });
    }

    void finish()
    {
        if (!m_worker.joinable())
            return;
        {
            std::lock_guard lock{m_state->m_mutex};
            m_state->m_stop = true;
            if (!m_state->m_pending.empty())
                m_state->sampleOldest();
        }
        QCoreApplication::sendPostedEvents(qGuiApp, QEvent::MetaCall);
        m_worker.join();
        const double delay{p99(m_state->m_delays)};
        std::cout << "[ui] maxStallMs=" << m_state->m_maxStallMs << " worstPhase=" << m_state->m_worstPhase
                  << " p99DelayMs=" << delay << " samples=" << m_state->m_delays.size() << std::endl;
        EXPECT_TRUE(m_state->m_pending.empty());
        EXPECT_FALSE(m_state->m_delays.empty());
        EXPECT_LE(m_state->m_maxStallMs, kMaxStallMs) << m_state->m_worstPhase;
        EXPECT_LE(delay, kP99DelayMs);
    }

    double maximumStallMs() const
    {
        std::lock_guard lock{m_state->m_mutex};
        return m_state->m_maxStallMs;
    }

    ~EventLoopStallWatchdog() { finish(); }

private:
    std::shared_ptr<State> m_state{std::make_shared<State>()};
    std::thread m_worker{};
};

class SwapPacingMonitor
{
    struct State
    {
        std::mutex m_mutex{};
        Clock::time_point m_last{};
        std::size_t m_count{};
        std::vector<double> m_gaps{};
        bool m_paused{};
        bool m_skipGap{};
    };

public:
    class ScopedPause
    {
    public:
        explicit ScopedPause(SwapPacingMonitor& owner) : m_state{*owner.m_state}
        {
            std::lock_guard lock{m_state.m_mutex};
            m_state.m_paused = true;
        }

        ~ScopedPause()
        {
            std::lock_guard lock{m_state.m_mutex};
            m_state.m_paused = false;
            m_state.m_skipGap = true;
        }

    private:
        State& m_state;
        Q_DISABLE_COPY_MOVE(ScopedPause)
    };

    void start(QQuickWindow* window, bool continuousPlayback = true,
        double maxP99SwapGapMs = kMaxP99SwapGapMs)
    {
        m_continuousPlayback = continuousPlayback;
        m_maxP99SwapGapMs = maxP99SwapGapMs;
        VsyncScheduler::resetTelemetry();
        m_connection = QObject::connect(window, &QQuickWindow::frameSwapped, window, [state = m_state] {
            const Clock::time_point now{Clock::now()};
            std::lock_guard lock{state->m_mutex};
            if (state->m_paused)
            {
                ++state->m_count;
                state->m_skipGap = true;
                return;
            }
            const bool hadLast{state->m_count > 0};
            ++state->m_count;
            if (!hadLast || state->m_skipGap)
            {
                state->m_last = now;
                state->m_skipGap = false;
                return;
            }
            state->m_gaps.push_back(elapsedMs(state->m_last, now));
            state->m_last = now;
        }, Qt::DirectConnection);
    }

    std::size_t swapCount() const
    {
        std::lock_guard lock{m_state->m_mutex};
        return m_state->m_count;
    }

    void finish()
    {
        if (!m_connection)
            return;
        QObject::disconnect(m_connection);
        const VsyncScheduler::Telemetry data{VsyncScheduler::telemetry()};
        VsyncScheduler::resetTelemetry(false);
        std::lock_guard lock{m_state->m_mutex};
        const std::vector<double>& gaps{m_state->m_gaps};
        const double swapP99{p99(gaps)};
        const double ratio{data.swapCount
            ? static_cast<double>(data.tickCount) / static_cast<double>(data.swapCount) : 0.0};
        EXPECT_FALSE(gaps.empty());
        EXPECT_GT(data.tickCount, 0U);
        EXPECT_GT(data.swapCount, 0U);
        EXPECT_LE(swapP99, m_maxP99SwapGapMs) << "p99SwapGapMs=" << swapP99;
        if (m_continuousPlayback)
        {
            EXPECT_GE(ratio, kMinTickSwapRatio) << "tick/swap=" << ratio;
            EXPECT_LE(ratio, kMaxTickSwapRatio) << "tick/swap=" << ratio;
        }
        else
        {
            EXPECT_GE(ratio, kMinMixedTickSwapRatio) << "tick/swap=" << ratio;
            EXPECT_LE(ratio, kMaxTickSwapRatio) << "tick/swap=" << ratio;
        }
        std::cout << "[ui] swapCount=" << m_state->m_count
                  << " maxSwapGapMs=" << (gaps.empty() ? 0.0 : *std::max_element(gaps.begin(), gaps.end()))
                  << " p99SwapGapMs=" << swapP99
                  << " ticks=" << data.tickCount << " swaps=" << data.swapCount
                  << " tick/swap=" << ratio
                  << std::endl;
    }

private:
    QMetaObject::Connection m_connection{};
    std::shared_ptr<State> m_state{std::make_shared<State>()};
    bool m_continuousPlayback{true};
    double m_maxP99SwapGapMs{kMaxP99SwapGapMs};
};

QQuickItem* findItem(QQuickItem* root, const QString& name)
{
    if (!root)
        return nullptr;
    for (QQuickItem* child : root->childItems())
    {
        if (child->objectName() == name)
            return child;
        if (QQuickItem* match{findItem(child, name)})
            return match;
    }
    return nullptr;
}

QRect pixelBounds(const QImage& image, QQuickItem* item)
{
    const qreal dpr{item->window()->effectiveDevicePixelRatio()};
    const QRectF bounds{item->mapToScene(QPointF{}) * dpr, item->size() * dpr};
    return bounds.toRect().intersected(image.rect());
}

QRect videoBounds(const QImage& image, VideoItem* item)
{
    const QRect pixels{pixelBounds(image, item)};
    const QSize video{item->frameWidth(), item->frameHeight()};
    return VideoGeometry::letterbox(pixels.size(), video).translated(pixels.topLeft()).toRect().intersected(pixels);
}

QColor sampleColor(const QImage& image, const QRect& bounds, bool wide = false)
{
    // Stay clear of the centered pause badge, the transport bar and pane borders.
    constexpr double kInset{0.15};
    constexpr double kNarrowExtent{0.20};
    constexpr double kWideExtent{0.70};
    const double extent{wide ? kWideExtent : kNarrowExtent};
    constexpr int kSteps{12};
    int red{}, green{}, blue{};
    for (int y{}; y < kSteps; ++y)
    {
        for (int x{}; x < kSteps; ++x)
        {
            const QPoint offset{int(bounds.width() * (kInset + x * extent / kSteps)),
                                int(bounds.height() * (kInset + y * extent / kSteps))};
            const QColor pixel{image.pixelColor(bounds.topLeft() + offset)};
            red += pixel.red();
            green += pixel.green();
            blue += pixel.blue();
        }
    }
    constexpr int kSamples{kSteps * kSteps};
    return {red / kSamples, green / kSamples, blue / kSamples};
}

int greenEdgePixels(const QImage& image, const QRect& video)
{
    constexpr int kBottomRows{2};
    constexpr int kGreenThreshold{80};
    constexpr int kGreenDominance{40};
    int count{};
    for (int row{}; row < kBottomRows; ++row)
    {
        for (int x{video.left()}; x <= video.right(); ++x)
        {
            const QColor pixel{image.pixelColor(x, video.bottom() - row)};
            if (pixel.green() > kGreenThreshold && pixel.green() > pixel.red() + kGreenDominance
                && pixel.green() > pixel.blue() + kGreenDominance)
                ++count;
        }
    }
    return count;
}

class UiVisualInteractionTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        constexpr int kArgumentCount{1};
        static int argc{kArgumentCount};
        static char name[]{"mymedia_qt6_ui_visual_tests"};
        static char* argv[]{name, nullptr};
        SystemFonts::preparePlatform();
        m_app = std::make_unique<QGuiApplication>(argc, argv);
        ASSERT_EQ(QGuiApplication::platformName(), QStringLiteral("windows"));
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
        QGuiApplication::setQuitOnLastWindowClosed(false);
    }

    static void TearDownTestSuite()
    {
        m_app.reset();
    }

    void SetUp() override
    {
        ASSERT_TRUE(m_directory.isValid());
        if (!m_captureDir.isEmpty())
            ASSERT_TRUE(QDir{}.mkpath(m_captureDir));
    }

    void showMain(int layout, bool checkQmlWarnings = false)
    {
        // Extra height leaves the bottom of the letterboxed video above the transport bar.
        constexpr QSize kWindowSize{832, 720};
        ASSERT_NO_FATAL_FAILURE(m_audio.initialize());
        ASSERT_TRUE(m_host.initialize());
        m_engine = std::make_unique<QQmlApplicationEngine>();
        if (checkQmlWarnings)
            QObject::connect(m_engine.get(), &QQmlEngine::warnings, m_engine.get(), [](const QList<QQmlError>& errors) {
                for (const QQmlError& error : errors)
                    ADD_FAILURE() << error.toString().toStdString();
            });
        m_i18n = std::make_unique<I18nManager>(m_engine.get());
        m_controller = std::make_unique<MultiPaneController>(&m_store, m_i18n.get(), &m_host);
        m_controller->setLayoutCount(layout);
        m_engine->setInitialProperties({{"visible", false}, {"controller", QVariant::fromValue(m_controller.get())},
                                        {"i18n", QVariant::fromValue(m_i18n.get())}});
        m_engine->loadFromModule("MyMedia.Player", "Main");
        ASSERT_FALSE(m_engine->rootObjects().isEmpty());
        m_window = qobject_cast<QQuickWindow*>(m_engine->rootObjects().first());
        ASSERT_NE(m_window, nullptr);
        ASSERT_EQ(m_window->objectName(), QStringLiteral("mainWindow"));
        ASSERT_TRUE(m_host.configureWindow(m_window));
        m_controller->attachWindow(m_window);
        m_window->resize(kWindowSize);
        m_window->show();
        m_window->requestActivate();
        ASSERT_TRUE(QTest::qWaitForWindowExposed(m_window, kWindowTimeoutMs));
        ASSERT_EQ(m_window->rendererInterface()->graphicsApi(), QSGRendererInterface::Direct3D11);
        ASSERT_NE(item("titleBar"), nullptr);
        ASSERT_NE(item("multiPaneStage"), nullptr);
        ASSERT_NE(item("controlBar"), nullptr);
        ASSERT_NO_FATAL_FAILURE(nextSwap());
        VideoItem::resetRenderTelemetry(true);
        mymedia::engine::HwDeviceContext::resetLockTelemetry(true);
        std::cout << "[ui] adapter=" << m_host.adapterName().toStdString()
                  << " dpr=" << m_window->effectiveDevicePixelRatio() << std::endl;
    }

    void TearDown() override
    {
        m_watchdog.finish();
        m_pacing.finish();
        if (!m_controller)
            return;
        const HRESULT deviceStatus{static_cast<ID3D11Device*>(m_host.nativeDevice())->GetDeviceRemovedReason()};
        std::cout << "[ui] d3dDeviceStatus=0x" << std::hex << deviceStatus << std::dec << std::endl;
        EXPECT_EQ(deviceStatus, S_OK);
        const VideoItem::RenderTelemetry timing{VideoItem::renderTelemetry()};
        const mymedia::engine::HwDeviceContext::LockTelemetry locks{mymedia::engine::HwDeviceContext::lockTelemetry()};
        const auto maximumUs{[](const std::vector<std::int64_t>& samples) {
            return samples.empty() ? std::int64_t{} : *std::max_element(samples.begin(), samples.end());
        }};
        std::cout << "[ui] renderTiming synchronizeUs=" << maximumUs(timing.synchronizeUs)
                  << " snapshotCaptureUs=" << maximumUs(timing.snapshotCaptureUs)
                  << " renderUs=" << maximumUs(timing.renderUs)
                  << " d3dLockWaitUs=" << maximumUs(locks.waitUs)
                  << " d3dLockHoldUs=" << maximumUs(locks.holdUs) << std::endl;
        VideoItem::resetRenderTelemetry(false);
        mymedia::engine::HwDeviceContext::resetLockTelemetry(false);
        m_controller->closeAllPanes();
        EXPECT_TRUE(waitUntil([&] {
            return !m_controller->runtimeActiveSessions() && !m_controller->outstandingLeases();
        })) << "active=" << m_controller->runtimeActiveSessions();
        std::cout << "[ui] before shutdown outstandingLeases=" << m_controller->outstandingLeases() << std::endl;
        EXPECT_EQ(m_controller->outstandingLeases(), 0U);
        m_controller->shutdown();
        m_engine.reset();
        std::cout << "[ui] shutdown outstandingLeases=" << m_controller->outstandingLeases() << std::endl;
        EXPECT_EQ(m_controller->outstandingLeases(), 0U);
        m_controller.reset();
        // PNG encoding is test-only I/O. Keep it out of the monitored UI loop.
        for (const auto& [path, image] : m_captures)
            EXPECT_TRUE(image.save(path)) << path.toStdString();
    }

    void generateClip(const QString& path, bool twoColors = false)
    {
        constexpr int kSegmentSec{3};
        constexpr int kGridDurationSec{20};
        constexpr QSize kGridSize{640, 360};
        constexpr int kEncodeTimeoutMs{30000};
        const QSize size{twoColors ? QSize{stage_b::kWidth, stage_b::kHeight} : kGridSize};
        const QString format{QStringLiteral("size=%1x%2:rate=%3").arg(size.width()).arg(size.height()).arg(stage_b::kFps)};
        const QString source{twoColors
            ? QStringLiteral("color=c=red:%1:d=%2[r];color=c=blue:%1:d=%2[b];[r][b]concat=n=2:v=1:a=0")
                  .arg(format).arg(kSegmentSec)
            : QStringLiteral("testsrc2=%1:duration=%2").arg(format).arg(kGridDurationSec)};
        QProcess encoder{};
        encoder.start(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
            {"-nostdin", "-v", "error", "-f", "lavfi", "-i", source, "-f", "lavfi", "-i",
             QStringLiteral("sine=frequency=%1:sample_rate=%2").arg(stage_b::kToneHz).arg(mymedia::engine::kDefaultAudioSampleRate),
             "-shortest", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-bf", "0",
             "-colorspace", "smpte170m",
             "-g", QString::number(stage_b::kGopFrames), "-c:a", "aac", path});
        ASSERT_TRUE(encoder.waitForFinished(kEncodeTimeoutMs)) << encoder.errorString().toStdString();
        ASSERT_EQ(encoder.exitStatus(), QProcess::NormalExit);
        ASSERT_EQ(encoder.exitCode(), EXIT_SUCCESS) << encoder.readAllStandardError().toStdString();
    }

    QQuickItem* item(const QString& name) const
    {
        return findItem(m_window->contentItem(), name);
    }

    QQuickItem* pane(int index) const
    {
        return item(QStringLiteral("pane_%1").arg(index));
    }

    VideoItem* video(int index) const
    {
        return qobject_cast<VideoItem*>(findItem(pane(index), "videoItem"));
    }

    QImage captureWindow(QQuickWindow* window, const QString& stepName)
    {
        const Clock::time_point start{Clock::now()};
        QImage image{};
        {
            // Exclude only the test's synchronous readback. In-flight heartbeats
            // keep all time accrued before and after the grab.
            const EventLoopStallWatchdog::ScopedPause pause{m_watchdog};
            image = window->grabWindow();
        }
        std::cout << "[ui] grab " << stepName.toStdString() << " ms=" << elapsedMs(start, Clock::now()) << std::endl;
        EXPECT_FALSE(image.isNull()) << stepName.toStdString();
        if (!m_captureDir.isEmpty())
            m_captures.emplace_back(QDir{m_captureDir}.filePath(stepName + ".png"), image);
        QCoreApplication::processEvents();
        return image;
    }

    void nextSwap()
    {
        bool swapped{};
        QObject receiver{};
        QObject::connect(m_window, &QQuickWindow::frameSwapped, &receiver, [&] { swapped = true; },
                         Qt::QueuedConnection);
        m_window->update();
        ASSERT_TRUE(waitUntil([&] { return swapped; }, Milliseconds{kWindowTimeoutMs}));
    }

    void click(const QString& name, QQuickItem* parent = nullptr)
    {
        SCOPED_TRACE(name.toStdString());
        QQuickItem* target{};
        ASSERT_TRUE(waitUntil([&] {
            target = parent ? findItem(parent, name) : item(name);
            return target && target->isEnabled() && target->isVisible() && !target->size().isEmpty();
        }));
        const QPoint point{target->mapToScene(target->boundingRect().center()).toPoint()};
        ASSERT_TRUE(m_window->contentItem()->boundingRect().contains(point));
        QSignalSpy clicks{target, SIGNAL(clicked())};
        QTest::mouseMove(m_window, point);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, point);
        ASSERT_EQ(clicks.count(), 1) << point.x() << ',' << point.y();
    }

    void clickMenuItem(const QString& name)
    {
        SCOPED_TRACE(name.toStdString());
        QQuickItem* target{};
        ASSERT_TRUE(waitUntil([&] {
            target = item(name);
            return target && target->isEnabled() && target->isVisible() && !target->size().isEmpty();
        }));
        const QPoint point{target->mapToScene(target->boundingRect().center()).toPoint()};
        ASSERT_TRUE(m_window->contentItem()->boundingRect().contains(point));
        QTest::mouseMove(m_window, point);
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, point);
    }

    QObject* openedStageMenu() const
    {
        const QList<QObject*> menus{m_window->findChildren<QObject*>(QStringLiteral("stageContextMenu"))};
        for (QObject* menu : menus)
            if (menu->property("opened").toBool())
                return menu;
        return nullptr;
    }

    void closePaneFromContextMenu(int index)
    {
        m_watchdog.setPhase("context_menu_open");
        QQuickItem* target{pane(index)};
        ASSERT_NE(target, nullptr);
        ASSERT_TRUE(target->isVisible());
        const QPoint center{target->mapToScene(target->boundingRect().center()).toPoint()};
        ASSERT_TRUE(m_window->contentItem()->boundingRect().contains(center));
        QTest::mouseMove(m_window, center);
        QTest::mouseClick(m_window, Qt::RightButton, Qt::NoModifier, center);
        ASSERT_TRUE(waitUntil([&] {
            return m_controller->focusPane() == index && openedStageMenu() != nullptr
                && item("menuClosePane") != nullptr;
        }));
        ASSERT_NO_FATAL_FAILURE(nextSwap());
        m_watchdog.setPhase("context_menu_close_click");
        ASSERT_NO_FATAL_FAILURE(clickMenuItem("menuClosePane"));
        ASSERT_TRUE(waitUntil([&] {
            return openedStageMenu() == nullptr && !m_window->property("contextOpen").toBool()
                && item("menuClosePane") == nullptr;
        }));
    }

    void typeStreamUrl(const QString& url)
    {
        m_watchdog.setPhase("stream_url_enter");
        QQuickItem* field{};
        ASSERT_TRUE(waitUntil([&] {
            field = item("streamUrlField");
            return field && field->isVisible() && field->isEnabled() && !field->size().isEmpty();
        }));
        const QPoint center{field->mapToScene(field->boundingRect().center()).toPoint()};
        ASSERT_TRUE(m_window->contentItem()->boundingRect().contains(center));
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, center);
        ASSERT_TRUE(waitUntil([&] { return field->hasActiveFocus(); }));
        for (const QChar character : url)
            QTest::keyClick(m_window, character.toLatin1());
        ASSERT_TRUE(waitUntil([&] { return field->property("text").toString() == url; }))
            << field->property("text").toString().toStdString();
        QQuickItem* openFocused{item("btnOpenFocusedStream")};
        ASSERT_NE(openFocused, nullptr);
        EXPECT_TRUE(openFocused->isEnabled());
        ASSERT_NE(item("btnFillGridStream"), nullptr);
    }

    void openConsole()
    {
        ASSERT_NO_FATAL_FAILURE(click("btnTools"));
        ASSERT_TRUE(waitUntil([&] {
            QObject* popup{m_window->findChild<QObject*>("toolsPopup")};
            return popup && popup->property("opened").toBool();
        }));
        ASSERT_NO_FATAL_FAILURE(click("concurrencyEntry"));
        ASSERT_NO_FATAL_FAILURE(waitForConsole());
    }

    void waitForConsole()
    {
        ASSERT_TRUE(waitUntil([&] {
            QObject* popup{m_window->property("consoleInstance").value<QObject*>()};
            return popup && popup->objectName() == "concurrencyConsole" && popup->property("opened").toBool()
                && item("consoleLayoutBar");
        }));
        ASSERT_TRUE(waitUntil([&] { return !m_window->property("popupActive").toBool(); }));
        // Popup.opened can precede the Row positioner's first polish pass.
        ASSERT_TRUE(waitUntil([&] {
            QQuickItem* bar{item("consoleLayoutBar")};
            QQuickItem* last{findItem(bar, "segment_3")};
            return last && last->width() > 0.0 && last->x() >= bar->width() * kHalf;
        }));
        ASSERT_NO_FATAL_FAILURE(nextSwap());
    }

    void hideConsole()
    {
        QTest::keyClick(m_window, Qt::Key_Escape);
        ASSERT_TRUE(waitUntil([&] { return !m_window->property("consoleOpen").toBool() && !item("consoleLayoutBar"); }));
        ASSERT_NO_FATAL_FAILURE(nextSwap());
    }

    void switchLayout(int layout)
    {
        const std::string phase{"layout_" + std::to_string(m_controller->layoutCount()) + "_to_" + std::to_string(layout)};
        m_watchdog.setPhase(phase);
        if (!m_window->property("consoleOpen").toBool())
        {
            QTest::keyClick(m_window, Qt::Key_M, Qt::ControlModifier | Qt::ShiftModifier);
            ASSERT_NO_FATAL_FAILURE(waitForConsole());
        }
        QQuickItem* bar{item("consoleLayoutBar")};
        ASSERT_NE(bar, nullptr);
        const auto segment{std::find(kLayouts.begin(), kLayouts.end(), layout)};
        ASSERT_NE(segment, kLayouts.end());
        ASSERT_NO_FATAL_FAILURE(click(QStringLiteral("segment_%1").arg(segment - kLayouts.begin()), bar));
        ASSERT_EQ(m_controller->layoutCount(), layout);
        ASSERT_NO_FATAL_FAILURE(hideConsole());
    }

    bool playing(int index) const
    {
        VideoItem* view{video(index)};
        return m_controller->pane(index)->playing() && view && view->isVisible()
            && view->hasFrame() && view->renderedFrames() > 0;
    }

    void checkGrid(const QString& step, int streams)
    {
        SCOPED_TRACE(step.toStdString());
        const int zoom{m_controller->zoomedPane()};
        const int start{zoom == kNoZoom ? kFirst : zoom};
        const int end{zoom == kNoZoom ? streams : zoom + kSingle};
        ASSERT_TRUE(waitUntil([&] {
            for (int i{start}; i < end; ++i)
                if (!playing(i))
                    return false;
            return true;
        })) << m_controller->errorMessage().toStdString() << " active=" << m_controller->runtimeActiveSessions();
        // A retained frame alone does not prove that the resized delegates
        // resumed presenting. Require fresh frames from every active pane.
        std::array<quint64, kSixteen> baseline{};
        for (int i{start}; i < end; ++i)
            baseline[i] = video(i)->renderedFrames();
        ASSERT_TRUE(waitUntil([&] {
            for (int i{start}; i < end; ++i)
            {
                VideoItem* view{video(i)};
                if (!view || view->renderedFrames() < baseline[i] + kFramesToVerify)
                    return false;
            }
            return true;
        }));
        ASSERT_NO_FATAL_FAILURE(nextSwap());
        const QImage image{captureWindow(m_window, step)};
        ASSERT_FALSE(image.isNull());
        std::cout << "[ui] step=" << step.toStdString() << " paneRGB=";
        for (int i{start}; i < end; ++i)
        {
            VideoItem* view{video(i)};
            ASSERT_NE(view, nullptr);
            const QRect bounds{videoBounds(image, view)};
            ASSERT_FALSE(bounds.isEmpty()) << i;
            const QColor color{sampleColor(image, bounds, true)};
            std::cout << color.name().toStdString() << ' ';
            EXPECT_GT(color.value(), kNonBlackChannel) << i;
        }
        std::cout << std::endl;
    }

    void closeAll(const QString& step)
    {
        m_watchdog.setPhase("close_all_click");
        ASSERT_NO_FATAL_FAILURE(click("btnCloseAll"));
        ASSERT_TRUE(waitUntil([&] {
            return !m_controller->runtimeActiveSessions() && !m_controller->outstandingLeases();
        })) << "active=" << m_controller->runtimeActiveSessions() << " leases=" << m_controller->outstandingLeases();
        ASSERT_NO_FATAL_FAILURE(hideConsole());
        ASSERT_TRUE(m_window->isExposed());
        ASSERT_TRUE(m_window->isSceneGraphInitialized());
        ASSERT_EQ(static_cast<ID3D11Device*>(m_host.nativeDevice())->GetDeviceRemovedReason(), S_OK);
        const QImage image{captureWindow(m_window, step)};
        ASSERT_FALSE(image.isNull());
        for (int i{}; i < m_controller->layoutCount(); ++i)
        {
            ASSERT_NE(pane(i), nullptr);
            ASSERT_NE(video(i), nullptr);
            EXPECT_FALSE(video(i)->hasFrame());
            EXPECT_FALSE(m_controller->pane(i)->hasMedia());
            const QRect bounds{pixelBounds(image, pane(i))};
            ASSERT_FALSE(bounds.isEmpty());
            const QColor color{sampleColor(image, bounds)};
            EXPECT_EQ(color.rgb(), m_window->color().rgb()) << i << ' ' << color.name().toStdString();
            std::cout << "[ui] closed pane=" << i << " RGB=" << color.name().toStdString() << std::endl;
        }
        EXPECT_EQ(m_controller->runtimeActiveSessions(), 0);
        EXPECT_EQ(m_controller->outstandingLeases(), 0U);
        std::cout << "[ui] activeSessionCount=" << m_controller->runtimeActiveSessions()
                  << " outstandingLeases=" << m_controller->outstandingLeases() << std::endl;
    }

    inline static std::unique_ptr<QGuiApplication> m_app{};
    QTemporaryDir m_directory{QStringLiteral(MYMEDIA_TEST_TEMP_DIR "/ui-XXXXXX")};
    const QString m_clip{m_directory.filePath("clip.mp4")};
    const QString m_captureDir{qEnvironmentVariable("MYMEDIA_UI_TEST_CAPTURE_DIR")};
    std::vector<std::pair<QString, QImage>> m_captures{};
    stage_b::DummyAudio m_audio{};
    HostD3D11Device m_host{};
    AppConfigStore m_store{m_directory.path()};
    std::unique_ptr<I18nManager> m_i18n{};
    std::unique_ptr<MultiPaneController> m_controller{};
    std::unique_ptr<QQmlApplicationEngine> m_engine{};
    QQuickWindow* m_window{};
    EventLoopStallWatchdog m_watchdog{};
    SwapPacingMonitor m_pacing{};
};

void dragSlider(QQuickItem* slider, double target, QQuickItem* linked = nullptr)
{
    constexpr int kSteps{12};
    constexpr Milliseconds kStepTime{12ms};
    ASSERT_NE(slider, nullptr);
    ASSERT_TRUE(slider->isVisible() && slider->isEnabled());
    QQuickWindow* window{slider->window()};
    const double from{slider->property("from").toDouble()};
    const double to{slider->property("to").toDouble()};
    const double travel{slider->property("travel").toDouble()};
    ASSERT_GT(to, from);
    ASSERT_GT(travel, 0.0);
    const double start{slider->property("thumbCenter").toDouble()};
    const double inset{(slider->width() - travel) * kHalf};
    const double end{inset + (target - from) / (to - from) * travel};
    const auto point{[&](double x) {
        return slider->mapToScene(QPointF{x, slider->height() * kHalf}).toPoint();
    }};
    QTest::mouseMove(window, point(start));
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, point(start));
    EXPECT_TRUE(slider->property("pressed").toBool());
    double previous{slider->property("value").toDouble()};
    for (int step{1}; step <= kSteps; ++step)
    {
        QTest::mouseMove(window, point(start + (end - start) * step / kSteps));
        pump(kStepTime);
        const double value{slider->property("value").toDouble()};
        EXPECT_GE(value, from);
        EXPECT_LE(value, to);
        EXPECT_GE((value - previous) * (end - start), 0.0) << step;
        if (linked)
            EXPECT_NEAR(value, linked->property("value").toDouble(), kGainTolerance) << step;
        previous = value;
    }
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, point(end));
    EXPECT_FALSE(slider->property("pressed").toBool());
    // QTest sends integer logical coordinates. On a narrow gain slider half
    // a pixel can represent several percent of its range.
    const double releaseX{slider->mapFromScene(point(end)).x()};
    const double expected{from + (releaseX - inset) * (to - from) / travel};
    EXPECT_NEAR(slider->property("value").toDouble(), expected, linked ? kGainTolerance : kSeekToleranceSec);
}

void checkPrimary(const QImage& image, VideoItem* view, bool red)
{
    const QRect bounds{videoBounds(image, view)};
    ASSERT_FALSE(bounds.isEmpty());
    const QColor color{sampleColor(image, bounds)};
    const int green{greenEdgePixels(image, bounds)};
    std::cout << "[ui] " << (red ? "red" : "blue") << " RGB=" << color.name().toStdString()
              << " greenEdgePixels=" << green << " bottomRow=" << bounds.bottom() << std::endl;
    EXPECT_GT(red ? color.red() : color.blue(), kMinPrimary);
    EXPECT_LT(red ? color.blue() : color.red(), kMaxSecondary);
    EXPECT_LT(color.green(), kMaxSecondary);
    EXPECT_EQ(green, 0);
}

TEST_F(UiVisualInteractionTest, PlaybackSpeedUi01PopupCycleAndPlayback)
{
    constexpr std::array<double, kQuad> kRates{kHalf, 1.0, 1.5, 2.0};
    constexpr std::array<int, kQuad> kSelection{kFourth, kFirst, kThird, kSecond};
    const std::array<QString, kQuad> labels{"0.5x", "1x", "1.5x", "2x"};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip));
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle));
    ASSERT_TRUE(m_controller->openPane(kFirst, m_clip));
    ASSERT_TRUE(waitUntil([&] { return playing(kFirst) && m_controller->hasAudio(); }));
    QQuickItem* const bar{item("controlBar")};
    QQuickItem* const button{item("btnPlaybackRate")};
    QObject* const popup{m_window->findChild<QObject*>("playbackRatePopup")};
    ASSERT_NE(bar, nullptr);
    ASSERT_NE(button, nullptr);
    ASSERT_NE(popup, nullptr);
    ASSERT_TRUE(button->isVisible());
    ASSERT_TRUE(button->isEnabled());
    EXPECT_EQ(button->property("text").toString(), QStringLiteral("1x"));
    EXPECT_FALSE(popup->property("opened").toBool());
    for (int index : kSelection)
    {
        SCOPED_TRACE(labels[index].toStdString());
        m_watchdog.setPhase("speed_popup_open");
        ASSERT_NO_FATAL_FAILURE(click("btnPlaybackRate"));
        ASSERT_TRUE(waitUntil([&] { return popup->property("opened").toBool(); }));
        EXPECT_TRUE(bar->property("interacting").toBool());
        EXPECT_TRUE(bar->property("speedPopupOpen").toBool());
        EXPECT_TRUE(m_window->property("popupActive").toBool());
        std::array<QQuickItem*, kQuad> options{};
        for (int i{}; i < kQuad; ++i)
        {
            options[i] = item("speedOption_" + labels[i]);
            ASSERT_NE(options[i], nullptr);
            EXPECT_TRUE(options[i]->isVisible());
            EXPECT_TRUE(options[i]->isEnabled());
            EXPECT_EQ(options[i]->property("text").toString(), labels[i]);
        }
        options.front()->forceActiveFocus(Qt::TabFocusReason);
        for (int i{}; i < kQuad; ++i)
        {
            QQuickItem* const next{options[(i + 1) % kQuad]};
            ASSERT_EQ(options[i]->property("nextEntry").value<QQuickItem*>(), next);
            QTest::keyClick(m_window, Qt::Key_Down);
            EXPECT_EQ(m_window->activeFocusItem(), next);
        }
        m_watchdog.setPhase("speed_popup_select");
        ASSERT_NO_FATAL_FAILURE(clickMenuItem("speedOption_" + labels[index]));
        ASSERT_TRUE(waitUntil([&] { return !popup->property("visible").toBool(); }));
        EXPECT_FALSE(popup->property("opened").toBool());
        EXPECT_FALSE(bar->property("speedPopupOpen").toBool());
        EXPECT_FALSE(m_window->property("popupActive").toBool());
        EXPECT_EQ(button->property("text").toString(), labels[index]);
        EXPECT_EQ(m_controller->playbackRate(), kRates[index]);
        const std::optional<PlaybackSessionStats> stats{m_controller->paneSessionStats(kFirst)};
        ASSERT_TRUE(stats.has_value());
        EXPECT_EQ(stats->playbackRate, kRates[index]);
        const quint64 baseline{video(kFirst)->renderedFrames()};
        m_watchdog.setPhase("speed_video_progress");
        ASSERT_TRUE(waitUntil([&] {
            return playing(kFirst) && video(kFirst)->renderedFrames() >= baseline + kFramesToVerify;
        }));
        std::cout << "[UI01] button=" << button->property("text").toString().toStdString()
                  << " sessionRate=" << stats->playbackRate
                  << " freshFrames=" << video(kFirst)->renderedFrames() - baseline << '\n';
    }
    m_watchdog.finish();
    EXPECT_LT(m_watchdog.maximumStallMs(), kMaxStallMs);
}

TEST_F(UiVisualInteractionTest, PlaybackSpeedUi02MinimumGeometry)
{
    constexpr QSize kMinimum{640, 400};
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle));
    ASSERT_EQ(m_window->minimumSize(), kMinimum);
    m_window->resize(kMinimum);
    ASSERT_TRUE(waitUntil([&] { return m_window->size() == kMinimum; }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    QQuickItem* const bar{item("controlBar")};
    ASSERT_NE(bar, nullptr);
    const QRectF barRect{bar->mapRectToScene(bar->boundingRect())};
    const QRectF windowRect{m_window->contentItem()->boundingRect()};
    const std::array<QString, kQuad> names{"playbackTime", "transportControls", "playbackOptions", "btnPlaybackRate"};
    std::array<QRectF, kQuad> bounds{};
    for (int i{}; i < kQuad; ++i)
    {
        QQuickItem* const target{item(names[i])};
        ASSERT_NE(target, nullptr) << names[i].toStdString();
        ASSERT_TRUE(target->isVisible());
        bounds[i] = target->mapRectToScene(target->boundingRect());
        EXPECT_FALSE(bounds[i].isEmpty());
        EXPECT_TRUE(barRect.contains(bounds[i])) << names[i].toStdString();
        EXPECT_TRUE(windowRect.contains(bounds[i]));
        std::cout << "[UI02] " << names[i].toStdString() << " x=" << bounds[i].left() << ".." << bounds[i].right()
                  << " bar=" << barRect.left() << ".." << barRect.right() << '\n';
    }
    EXPECT_LT(bounds[kFirst].right(), bounds[kSecond].left());
    EXPECT_LT(bounds[kSecond].right(), bounds[kThird].left());
    EXPECT_TRUE(bounds[kThird].contains(bounds[kFourth]));
    ASSERT_NO_FATAL_FAILURE(click("btnPlaybackRate"));
    QObject* const popup{m_window->findChild<QObject*>("playbackRatePopup")};
    ASSERT_NE(popup, nullptr);
    ASSERT_TRUE(waitUntil([&] { return popup->property("opened").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    QQuickItem* const background{popup->property("background").value<QQuickItem*>()};
    ASSERT_NE(background, nullptr);
    const QRectF rect{background->mapRectToScene(background->boundingRect())};
    EXPECT_FALSE(rect.isEmpty());
    EXPECT_TRUE(windowRect.contains(rect));
    EXPECT_GE(rect.left(), barRect.left());
    EXPECT_LE(rect.right(), barRect.right());
    EXPECT_LT(rect.bottom(), bounds[kFourth].top());
    std::cout << "[UI02] window=" << m_window->width() << 'x' << m_window->height()
              << " popup x=" << rect.left() << ".." << rect.right() << " y=" << rect.top() << ".." << rect.bottom() << '\n';
    QTest::keyClick(m_window, Qt::Key_Escape);
    EXPECT_TRUE(waitUntil([&] { return !popup->property("visible").toBool(); }));
}

TEST_F(UiVisualInteractionTest, PlaybackSpeedUi03TranslationAndLiveDisable)
{
#if MYMEDIA_TEST_PROTOCOL
    namespace media = mymedia::tests::stage_c;
    constexpr Milliseconds kLifetime{30s};
    mymedia::tests::HttpFlvLoopbackServer server{media::liveFlv(), kLifetime};
    ASSERT_TRUE(server.start());
#endif
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle));
    QQuickItem* const button{item("btnPlaybackRate")};
    ASSERT_NE(button, nullptr);
    ASSERT_TRUE(button->isEnabled());
    ASSERT_TRUE(m_i18n->setLanguage("en"));
    EXPECT_EQ(button->property("tooltipText").toString(), QStringLiteral("Playback speed"));
    ASSERT_TRUE(m_i18n->setLanguage("zh"));
    EXPECT_EQ(button->property("tooltipText").toString(), QStringLiteral("\u64ad\u653e\u500d\u901f"));
#if MYMEDIA_TEST_PROTOCOL
    constexpr double kInitialRate{1.5};
    ASSERT_TRUE(m_controller->setPlaybackRate(kInitialRate));
    ASSERT_TRUE(m_controller->openFocused(QString::fromStdString(media::liveUrl(server.port()))));
    ASSERT_TRUE(waitUntil([&] { return m_controller->isLive() && playing(kFirst); }))
        << m_controller->errorMessage().toStdString();
    EXPECT_FALSE(button->isEnabled());
    EXPECT_EQ(button->property("text").toString(), QStringLiteral("1x"));
#endif
}

TEST_F(UiVisualInteractionTest, RealMainQmlPlaybackControlsAndPausedSeekVisualCheck)
{
    constexpr Milliseconds kPlayingSample{600ms};
    constexpr Milliseconds kObserveSeek{400ms};
    constexpr double kIdealRatio{1.0};
    constexpr double kRatioTolerance{0.1};
    constexpr double kVolumeTarget{0.35};
    constexpr double kGainTarget{0.75};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip, true));
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle));
    ASSERT_TRUE(m_controller->openPane(kFirst, m_clip));
    ASSERT_TRUE(waitUntil([&] { return playing(kFirst) && m_controller->seekable() && m_controller->hasAudio(); }));
    VideoItem* view{video(kFirst)};
    ASSERT_EQ(view->frameWidth(), stage_b::kWidth);
    ASSERT_EQ(view->frameHeight(), stage_b::kHeight);
    // This case intentionally pauses for seek and console drag phases.
    m_pacing.start(m_window, false, kMaxSuspendedP99SwapGapMs);
    m_watchdog.setPhase("playing_sample");
    pump(kPlayingSample);
    const VsyncScheduler::Telemetry playback{VsyncScheduler::telemetry()};
    ASSERT_GT(playback.swapCount, 0U);
    const double ratio{static_cast<double>(playback.tickCount) / playback.swapCount};
    EXPECT_NEAR(ratio, kIdealRatio, kRatioTolerance);
    const std::optional<mymedia::engine::HwDecodeTelemetry> hw{m_controller->paneHardwareTelemetry(kFirst)};
    ASSERT_TRUE(hw);
    std::cout << "[ui] playing tick/swap=" << ratio << " zeroCopyFrames=" << hw->zeroCopyFrames
              << " cpuReadbackFrames=" << hw->cpuReadbackFrames << std::endl;
    EXPECT_GT(hw->zeroCopyFrames, 0U);
    EXPECT_EQ(hw->cpuReadbackFrames, 0U);
    ASSERT_NO_FATAL_FAILURE(checkPrimary(captureWindow(m_window, "playing_red"), view, true));
    const SwapPacingMonitor::ScopedPause pausedPacing{m_pacing};

    m_watchdog.setPhase("play_pause_click");
    ASSERT_NO_FATAL_FAILURE(click("btnPlay"));
    ASSERT_TRUE(waitUntil([&] { return m_controller->paused() && !m_controller->outstandingLeases(); }));
    std::cout << "[ui] paused outstandingLeases=" << m_controller->outstandingLeases() << std::endl;
    m_watchdog.setPhase("space_resume");
    ASSERT_TRUE(m_window->property("stageKeys").toBool());
    const quint64 pausedFrames{view->renderedFrames()};
    QTest::keyClick(m_window, Qt::Key_Space);
    ASSERT_TRUE(waitUntil([&] { return m_controller->playing() && view->renderedFrames() > pausedFrames; }));
    m_watchdog.setPhase("space_pause");
    QTest::keyClick(m_window, Qt::Key_Space);
    ASSERT_TRUE(waitUntil([&] { return m_controller->paused() && !m_controller->outstandingLeases(); }));
    ASSERT_NO_FATAL_FAILURE(checkPrimary(captureWindow(m_window, "paused_red"), view, true));

    m_watchdog.setPhase("paused_seek_drag");
    QQuickItem* progress{item("progressSlider")};
    ASSERT_NE(progress, nullptr);
    const quint64 beforeSeek{view->renderedFrames()};
    ASSERT_NO_FATAL_FAILURE(dragSlider(progress, kSeekSec));
    double minimum{progress->property("value").toDouble()};
    QObject observer{};
    QObject::connect(m_controller->pane(kFirst), &PaneObject::positionChanged, &observer, [&] {
        minimum = std::min({minimum, m_controller->positionSec(), progress->property("value").toDouble()});
    });
    const Clock::time_point released{Clock::now()};
    ASSERT_TRUE(waitUntil([&] {
        minimum = std::min(minimum, progress->property("value").toDouble());
        return Clock::now() - released >= kObserveSeek && view->renderedFrames() > beforeSeek
            && view->pausedFrame().slot && !m_controller->outstandingLeases();
    }));
    EXPECT_TRUE(m_controller->paused());
    EXPECT_NEAR(minimum, kSeekSec, kSeekToleranceSec);
    EXPECT_NEAR(progress->property("value").toDouble(), kSeekSec, kSeekToleranceSec);
    EXPECT_NEAR(m_controller->positionSec(), kSeekSec, kSeekToleranceSec);
    std::cout << "[ui] seek=" << m_controller->positionSec() << " minimum=" << minimum
              << " outstandingLeases=" << m_controller->outstandingLeases() << std::endl;
    ASSERT_NO_FATAL_FAILURE(checkPrimary(captureWindow(m_window, "paused_seek_blue"), view, false));
    const std::optional<mymedia::engine::HwDecodeTelemetry> landed{m_controller->paneHardwareTelemetry(kFirst)};
    ASSERT_TRUE(landed);
    EXPECT_GT(landed->zeroCopyFrames, hw->zeroCopyFrames);
    EXPECT_EQ(landed->cpuReadbackFrames, 0U);

    m_watchdog.setPhase("tools_console_click");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    QQuickItem* volume{item("volumeSlider")};
    QQuickItem* gain{item("consoleGain")};
    for (QQuickItem* slider : {volume, gain})
    {
        ASSERT_NE(slider, nullptr);
        EXPECT_DOUBLE_EQ(slider->property("from").toDouble(), 0.0);
        EXPECT_DOUBLE_EQ(slider->property("to").toDouble(), 1.0);
    }
    m_watchdog.setPhase("volume_drag");
    ASSERT_NO_FATAL_FAILURE(dragSlider(volume, kVolumeTarget, gain));
    EXPECT_NEAR(m_controller->volume(), kVolumeTarget, kGainTolerance);
    m_watchdog.setPhase("gain_drag");
    ASSERT_NO_FATAL_FAILURE(dragSlider(gain, kGainTarget, volume));
    const double raw{m_controller->volume()};
    EXPECT_GT(raw, kVolumeTarget);
    m_watchdog.setPhase("gain_boost_click");
    for (bool boost : {true, false})
    {
        ASSERT_NO_FATAL_FAILURE(click("btnGainBoost"));
        ASSERT_NO_FATAL_FAILURE(nextSwap());
        EXPECT_EQ(m_controller->pane(kFirst)->gainBoost(), boost);
        EXPECT_DOUBLE_EQ(m_controller->volume(), raw);
        EXPECT_NEAR(volume->property("value").toDouble(), raw, kGainTolerance);
        EXPECT_NEAR(gain->property("value").toDouble(), raw, kGainTolerance);
        std::cout << "[ui] boost=" << boost << " gain=" << gain->property("value").toDouble()
                  << " volume=" << volume->property("value").toDouble() << std::endl;
        if (boost)
            captureWindow(m_window, "gain_boost");
    }
    EXPECT_TRUE(m_controller->paused());
    EXPECT_EQ(m_controller->outstandingLeases(), 0U);
}

TEST_F(UiVisualInteractionTest, RealMainQmlGridSwitchingZoomAndRapidCloseStressNoStall)
{
    constexpr std::array kSequence{kNine, kSixteen, kQuad, kSingle, kNine, kQuad};
    constexpr int kSwitchCount{5};
    constexpr Milliseconds kSwitchInterval{20ms};
    const QString replacement{m_directory.filePath("alternate.mp4")};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip));
    ASSERT_NO_FATAL_FAILURE(generateClip(replacement, true));
    ASSERT_NO_FATAL_FAILURE(showMain(kQuad));
    ASSERT_EQ(m_controller->fillCurrentGrid(m_clip), kQuad);
    ASSERT_NO_FATAL_FAILURE(checkGrid("grid_initial", kQuad));
    m_pacing.start(m_window);
    m_watchdog.setPhase("open_console");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    int opened{kQuad};
    int step{};
    for (int layout : kSequence)
    {
        ASSERT_NO_FATAL_FAILURE(switchLayout(layout));
        for (; opened < layout; ++opened)
            ASSERT_TRUE(m_controller->openPane(opened, m_clip));
        ASSERT_NO_FATAL_FAILURE(checkGrid(QStringLiteral("grid_%1_layout_%2").arg(++step).arg(layout), layout));
    }

    for (const int zoom : {kSecond, kNoZoom})
    {
        m_watchdog.setPhase(zoom == kSecond ? "double_click_zoom" : "double_click_restore");
        QQuickItem* target{pane(kSecond)};
        ASSERT_NE(target, nullptr);
        const QPoint center{target->mapToScene(target->boundingRect().center()).toPoint()};
        QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, center);
        ASSERT_TRUE(waitUntil([&] { return m_controller->zoomedPane() == zoom; }));
        ASSERT_EQ(m_controller->focusPane(), kSecond);
        ASSERT_NO_FATAL_FAILURE(checkGrid(zoom == kSecond ? "zoom" : "zoom_restored", kQuad));
    }

    m_watchdog.setPhase("open_batch_controls");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    m_watchdog.setPhase("pause_all_click");
    ASSERT_NO_FATAL_FAILURE(click("btnPauseAll"));
    ASSERT_TRUE(waitUntil([&] {
        for (int i{}; i < opened; ++i)
            if (!m_controller->pane(i)->paused())
                return false;
        return !m_controller->outstandingLeases();
    }));
    m_watchdog.setPhase("play_all_click");
    ASSERT_NO_FATAL_FAILURE(click("btnPlayAll"));
    for (int i{}; i < opened; ++i)
        EXPECT_TRUE(m_controller->pane(i)->playing()) << i;

    QQuickItem* target{pane(kSecond)};
    ASSERT_NE(target, nullptr);
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    const QPointF center{target->mapToScene(target->boundingRect().center())};
#else
    const QPoint center{target->mapToScene(target->boundingRect().center()).toPoint()};
#endif
    m_watchdog.setPhase("rapid_source_drop");
    bool alternate{true};
    for (int i{}; i < kSwitchCount; ++i)
    {
        const QString& path{alternate ? replacement : m_clip};
        QMimeData data{};
        data.setUrls({QUrl::fromLocalFile(path)});
        QDragEnterEvent enter{center, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier};
        QCoreApplication::sendEvent(m_window, &enter);
        ASSERT_TRUE(enter.isAccepted());
        QDropEvent drop{center, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier};
        QCoreApplication::sendEvent(m_window, &drop);
        ASSERT_TRUE(drop.isAccepted());
        EXPECT_EQ(m_controller->currentPath(), path);
        alternate = !alternate;
        pump(kSwitchInterval);
    }

    m_watchdog.setPhase("single_close_click");
    ASSERT_NO_FATAL_FAILURE(hideConsole());
    const int paneToClose{kFourth};
    ASSERT_TRUE(m_controller->pane(paneToClose)->playing());
    const int activeBeforeClose{m_controller->runtimeActiveSessions()};
    ASSERT_GT(activeBeforeClose, 0);
    ASSERT_NO_FATAL_FAILURE(closePaneFromContextMenu(paneToClose));
    ASSERT_TRUE(waitUntil([&] {
        return m_controller->runtimeActiveSessions() == activeBeforeClose - 1
            && !video(paneToClose)->hasPendingGpuFrame();
    })) << "active=" << m_controller->runtimeActiveSessions();
    EXPECT_FALSE(m_controller->pane(paneToClose)->hasMedia());
    ASSERT_NE(video(paneToClose), nullptr);
    EXPECT_FALSE(video(paneToClose)->hasFrame());
    EXPECT_FALSE(video(paneToClose)->isVisible());
    EXPECT_TRUE(m_controller->pane(kSecond)->hasMedia());
    std::array<quint64, kQuad> baseline{};
    for (int i : {kFirst, kThird})
        baseline[i] = video(i)->renderedFrames();
    ASSERT_TRUE(waitUntil([&] {
        for (int i : {kFirst, kThird})
            if (video(i)->renderedFrames() < baseline[i] + kFramesToVerify)
                return false;
        return true;
    }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage singleClosedImage{captureWindow(m_window, "grid_single_closed")};
    ASSERT_FALSE(singleClosedImage.isNull());
    const QColor closedPaneColor{sampleColor(singleClosedImage, pixelBounds(singleClosedImage, pane(paneToClose)))};
    EXPECT_EQ(closedPaneColor.name().toStdString(), "#111113");
    EXPECT_EQ(closedPaneColor.rgb(), m_window->color().rgb());
    for (int i : {kFirst, kThird})
    {
        ASSERT_TRUE(playing(i)) << i;
        VideoItem* view{video(i)};
        ASSERT_NE(view, nullptr);
        const QColor color{sampleColor(singleClosedImage, videoBounds(singleClosedImage, view), true)};
        EXPECT_GT(color.value(), kNonBlackChannel) << i << ' ' << color.name().toStdString();
    }
    m_watchdog.setPhase("single_close_reopen_console");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    ASSERT_NO_FATAL_FAILURE(closeAll("grid_closed"));
}

TEST_F(UiVisualInteractionTest, RealMainQmlMinimizeAndRestoreVisualAndAudioContinuity)
{
    constexpr double kWarmPositionSec{0.5};
    constexpr Milliseconds kDrain{200ms};
    constexpr Milliseconds kMinimized{600ms};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip));
    ASSERT_NO_FATAL_FAILURE(showMain(kQuad));
    ASSERT_EQ(m_controller->fillCurrentGrid(m_clip), kQuad);
    ASSERT_NO_FATAL_FAILURE(checkGrid("before_minimize", kQuad));
    ASSERT_TRUE(waitUntil([&] {
        const std::optional<PlaybackSessionStats> stats{m_controller->paneSessionStats(kFirst)};
        return stats && stats->decodedAudioFrames && m_controller->positionSec() >= kWarmPositionSec;
    }));
    const VsyncScheduler* scheduler{m_controller->findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    m_pacing.start(m_window, true, kMaxSuspendedP99SwapGapMs);
    m_watchdog.setPhase("audio_before_minimize");
    const qulonglong underruns{m_controller->audioUnderrunCount()};
    const std::optional<PlaybackSessionStats> warm{m_controller->paneSessionStats(kFirst)};
    ASSERT_TRUE(warm);
    ASSERT_TRUE(waitUntil([&] {
        const std::optional<PlaybackSessionStats> current{m_controller->paneSessionStats(kFirst)};
        return current && current->decodedAudioFrames > warm->decodedAudioFrames && m_pacing.swapCount() > 0;
    }));
    {
        // The suspension gap is intentional and excluded from swap pacing.
        const SwapPacingMonitor::ScopedPause pacingPause{m_pacing};
        m_watchdog.setPhase("minimize_window");
        m_window->showMinimized();
        ASSERT_TRUE(waitUntil([&] { return scheduler->isWindowSuspended() && m_window->visibility() == QWindow::Minimized; }));
        pump(kDrain);
        std::array<PlaybackSessionStats, kQuad> before{};
        std::array<quint64, kQuad> rendered{};
        for (int i{}; i < kQuad; ++i)
        {
            const std::optional<PlaybackSessionStats> stats{m_controller->paneSessionStats(i)};
            ASSERT_TRUE(stats);
            before[i] = *stats;
            rendered[i] = video(i)->renderedFrames();
        }
        const std::size_t swaps{m_pacing.swapCount()};
        m_watchdog.setPhase("minimized_audio");
        pump(kMinimized);
        EXPECT_TRUE(scheduler->isWindowSuspended());
        EXPECT_EQ(m_pacing.swapCount(), swaps);
        EXPECT_EQ(m_controller->audioUnderrunCount(), underruns);
        for (int i{}; i < kQuad; ++i)
        {
            const std::optional<PlaybackSessionStats> stats{m_controller->paneSessionStats(i)};
            ASSERT_TRUE(stats);
            EXPECT_EQ(stats->decodedVideoFrames, before[i].decodedVideoFrames) << i;
            EXPECT_EQ(stats->presentedVideoFrames, before[i].presentedVideoFrames) << i;
            EXPECT_EQ(video(i)->renderedFrames(), rendered[i]) << i;
            if (i == m_controller->focusPane())
            {
                EXPECT_GT(stats->decodedAudioFrames, before[i].decodedAudioFrames);
                EXPECT_GT(stats->masterClockSec, before[i].masterClockSec);
                std::cout << "[ui] minimized video=" << before[i].decodedVideoFrames << "->" << stats->decodedVideoFrames
                          << " audio=" << before[i].decodedAudioFrames << "->" << stats->decodedAudioFrames
                          << " swapDelta=" << m_pacing.swapCount() - swaps
                          << " underrunDelta=" << m_controller->audioUnderrunCount() - underruns << std::endl;
            }
        }

        m_watchdog.setPhase("restore_window");
        const Clock::time_point start{Clock::now()};
        m_window->showNormal();
        std::cout << "[ui] showNormal ms=" << elapsedMs(start, Clock::now()) << std::endl;
        ASSERT_TRUE(waitUntil([&] {
            if (!m_window->isExposed() || scheduler->isWindowSuspended() || m_pacing.swapCount() <= swaps)
                return false;
            for (int i{}; i < kQuad; ++i)
            {
                const std::optional<PlaybackSessionStats> stats{m_controller->paneSessionStats(i)};
                if (!stats || stats->decodedVideoFrames <= before[i].decodedVideoFrames
                    || stats->presentedVideoFrames <= before[i].presentedVideoFrames
                    || video(i)->renderedFrames() <= rendered[i])
                    return false;
            }
            return true;
        }));
    }
    m_watchdog.setPhase("restore_pixels");
    ASSERT_NO_FATAL_FAILURE(checkGrid("after_restore", kQuad));
    const quint64 restored{video(kFirst)->renderedFrames()};
    pump(kMinimized);
    EXPECT_GT(video(kFirst)->renderedFrames(), restored);
    EXPECT_EQ(m_controller->audioUnderrunCount(), underruns);
}

#if MYMEDIA_TEST_PROTOCOL
// Use the same test-only member access as case_multi_pane_controller.cpp. The
// QML controller's public OSD text is localized and refreshed on a timer.
struct ProtocolManagerMember
{
    friend auto protocolManager(ProtocolManagerMember);
};

template<auto Member>
struct ObserveProtocolManager
{
    friend auto protocolManager(ProtocolManagerMember) { return Member; }
};
template struct ObserveProtocolManager<&MultiPaneController::m_protocolSourceManager>;

TEST_F(UiVisualInteractionTest, RealMainQmlLiveHttpFlvProtocolPlaybackAndCloseNoStall)
{
    namespace stage_c = mymedia::tests::stage_c;
    constexpr Milliseconds kLifetime{30s};
    constexpr std::size_t kOneUpstream{1};
    constexpr int kClosedPane{2};
    constexpr std::size_t kRemainingSubscribers{kQuad - 1};
    mymedia::tests::HttpFlvLoopbackServer server{stage_c::liveFlv(), kLifetime};
    ASSERT_TRUE(server.start());
    ASSERT_NO_FATAL_FAILURE(showMain(kQuad));
    ASSERT_EQ(m_controller->streamBackend(), QStringLiteral("protocol"));
    ASSERT_TRUE(m_controller->protocolBackendAvailable());
    const mymedia::engine::SourceManager& manager{*((*m_controller).*protocolManager(ProtocolManagerMember{}))};
    const QString url{QString::fromStdString(stage_c::liveUrl(server.port()))};
    m_watchdog.setPhase("live_open");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    ASSERT_NO_FATAL_FAILURE(typeStreamUrl(url));
    m_watchdog.setPhase("live_fill_grid_click");
    ASSERT_NO_FATAL_FAILURE(click("btnFillGridStream"));
    ASSERT_NO_FATAL_FAILURE(hideConsole());
    ASSERT_NO_FATAL_FAILURE(checkGrid("live_initial", kQuad));
    m_pacing.start(m_window);
    for (int i{}; i < kQuad; ++i)
        EXPECT_TRUE(m_controller->pane(i)->isLive());
    EXPECT_EQ(server.acceptedConnections(), kOneUpstream);
    EXPECT_EQ(manager.stats().activeLiveHubs, kOneUpstream);
    EXPECT_EQ(manager.stats().activeLiveSubscribers, static_cast<std::size_t>(kQuad));
    m_watchdog.setPhase("live_console");
    for (int layout : {kNine, kQuad})
    {
        ASSERT_NO_FATAL_FAILURE(switchLayout(layout));
        ASSERT_NO_FATAL_FAILURE(checkGrid(QStringLiteral("live_layout_%1").arg(layout), kQuad));
    }
    m_watchdog.setPhase("live_single_close");
    ASSERT_NO_FATAL_FAILURE(closePaneFromContextMenu(kClosedPane));
    ASSERT_TRUE(waitUntil([&] {
        return !m_controller->pane(kClosedPane)->hasMedia() && !m_controller->pane(kClosedPane)->playing()
            && video(kClosedPane) && !video(kClosedPane)->hasFrame() && !video(kClosedPane)->isVisible()
            && manager.stats().activeLiveSubscribers == kRemainingSubscribers
            && m_controller->runtimeActiveSessions() == kQuad - 1 && !video(kClosedPane)->hasPendingGpuFrame();
    })) << "subscribers=" << manager.stats().activeLiveSubscribers
        << " active=" << m_controller->runtimeActiveSessions();
    ASSERT_NE(video(kClosedPane), nullptr);
    EXPECT_FALSE(video(kClosedPane)->hasFrame());
    EXPECT_FALSE(video(kClosedPane)->isVisible());
    std::array<quint64, kQuad> baseline{};
    for (int i : {0, 1, 3})
        baseline[i] = video(i)->renderedFrames();
    ASSERT_TRUE(waitUntil([&] {
        for (int i : {0, 1, 3})
            if (!playing(i) || video(i)->renderedFrames() < baseline[i] + kFramesToVerify)
                return false;
        return true;
    }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage closedImage{captureWindow(m_window, "live_single_closed")};
    ASSERT_FALSE(closedImage.isNull());
    const QColor closedColor{sampleColor(closedImage, pixelBounds(closedImage, pane(kClosedPane)))};
    EXPECT_EQ(closedColor.name().toStdString(), "#111113");
    EXPECT_EQ(closedColor.rgb(), m_window->color().rgb());
    for (int i : {0, 1, 3})
    {
        ASSERT_TRUE(playing(i)) << i;
        VideoItem* view{video(i)};
        ASSERT_NE(view, nullptr);
        const QColor color{sampleColor(closedImage, videoBounds(closedImage, view), true)};
        EXPECT_GT(color.value(), kNonBlackChannel) << i << ' ' << color.name().toStdString();
    }
    EXPECT_EQ(manager.stats().activeLiveHubs, kOneUpstream);
    EXPECT_EQ(server.acceptedConnections(), kOneUpstream);
    m_watchdog.setPhase("live_batch_controls");
    ASSERT_NO_FATAL_FAILURE(openConsole());
    ASSERT_NO_FATAL_FAILURE(closeAll("live_closed"));
    EXPECT_TRUE(waitUntil([&] { return manager.stats().activeLiveHubs == 0; }));
    EXPECT_EQ(manager.stats().activeLiveHubs, 0U);
    EXPECT_EQ(manager.stats().activeLiveSubscribers, 0U);
    EXPECT_EQ(server.acceptedConnections(), kOneUpstream);
    EXPECT_EQ(m_controller->runtimeActiveSessions(), 0);
    EXPECT_EQ(m_controller->outstandingLeases(), 0U);
    std::cout << "[ui] acceptedConnections=" << server.acceptedConnections()
              << " activeLiveHubs=" << manager.stats().activeLiveHubs << std::endl;
    m_watchdog.finish();
}
#endif

TEST_F(UiVisualInteractionTest, RealPlayerExecutableLaunchLoadAndCleanExitSmoke)
{
    constexpr int kDurationMs{2500};
    constexpr int kProcessTimeoutMs{15000};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip));
    QProcess player{};
    player.setProcessChannelMode(QProcess::SeparateChannels);
    const Clock::time_point start{Clock::now()};
    player.start(QStringLiteral(MYMEDIA_PLAYER_QT6_EXECUTABLE),
        {"--layout", QString::number(kQuad), "--fill-all", "--max-duration-ms", QString::number(kDurationMs),
         "--config-dir", m_directory.path(), m_clip});
    ASSERT_TRUE(player.waitForStarted(kWindowTimeoutMs)) << player.errorString().toStdString();
    const qint64 pid{player.processId()};
    ASSERT_GT(pid, 0);
    ASSERT_TRUE(player.waitForFinished(kProcessTimeoutMs)) << player.errorString().toStdString();
    const double elapsed{elapsedMs(start, Clock::now())};
    const QString standardOutput{QString::fromLocal8Bit(player.readAllStandardOutput())};
    const QString standardError{QString::fromLocal8Bit(player.readAllStandardError())};
    const std::string output{(standardOutput + standardError).toStdString()};
    std::cout << "[ui] pid=" << pid << " elapsedMs=" << elapsed << " exitStatus=" << player.exitStatus()
              << " exitCode=" << player.exitCode() << " running=" << (player.state() != QProcess::NotRunning)
              << " stderrBytes=" << standardError.size() << std::endl;
    EXPECT_EQ(player.exitStatus(), QProcess::NormalExit) << output;
    EXPECT_EQ(player.exitCode(), EXIT_SUCCESS) << output;
    EXPECT_EQ(player.state(), QProcess::NotRunning);
    EXPECT_LT(elapsed, kProcessTimeoutMs);
    EXPECT_TRUE(m_store.load().playlist.contains(m_clip)) << output;
    const std::vector<QString> fatalPatterns{
        QStringLiteral("could not load mymedia.player.main"),
        QStringLiteral("qqmlapplicationengine failed to load component"),
        QStringLiteral("dxgi_error_device_removed"),
        QStringLiteral("dxgi_error_device_reset"),
        QStringLiteral("device removed"),
        QStringLiteral("device lost"),
        QStringLiteral("d3d11 video device mismatch"),
        QStringLiteral("missing d3d11 native handles"),
        QStringLiteral("fatal error"),
        QStringLiteral("access violation"),
        QStringLiteral("unhandled exception"),
        QStringLiteral("assertion failed"),
    };
    const QString loweredError{standardError.toLower()};
    for (const QString& pattern : fatalPatterns)
        EXPECT_FALSE(loweredError.contains(pattern)) << pattern.toStdString() << '\n' << standardError.toStdString();
}

constexpr int kFullscreenBarHeight{68};
constexpr int kFadeBudgetMs{1000};
constexpr int kEarlyToleranceMs{100};
constexpr double kStageProbe{0.23};
constexpr int kMotionOffset{24};
constexpr QSize kHelperSize{180, 120};

class DesktopCursorGuard
{
public:
    DesktopCursorGuard() = default;
    ~DesktopCursorGuard() { QCursor::setPos(m_original); }

private:
    Q_DISABLE_COPY_MOVE(DesktopCursorGuard)
    const QPoint m_original{QCursor::pos()};
};

void placeCursor(QQuickWindow* window, const QPoint& point)
{
    const QPoint global{window->mapToGlobal(point)};
    QCursor::setPos(global);
    ASSERT_TRUE(waitUntil([&] { return QCursor::pos() == global; }, Milliseconds{kWindowTimeoutMs}));
    QTest::mouseMove(window, point);
}

void waitForBarExit(QQuickWindow* window, QQuickItem* bar, int delay, bool fading)
{
    ASSERT_TRUE(window->property("hideTimerRunning").toBool());
    ASSERT_TRUE(waitUntil([&] { return !window->property("controlsVisible").toBool(); },
                          Milliseconds{delay + kFadeBudgetMs}));
    EXPECT_FALSE(bar->isEnabled());
    EXPECT_FALSE(window->property("hideTimerRunning").toBool());
    if (fading)
    {
        EXPECT_TRUE(bar->isVisible());
        EXPECT_GT(bar->opacity(), 0.0);
    }
    else
    {
        ASSERT_TRUE(waitUntil([&] { return !bar->isVisible(); }, Milliseconds{kFadeBudgetMs}));
        EXPECT_EQ(bar->opacity(), 0.0);
    }
}

void compareBarPixels(const QImage& visible, const QImage& hidden, VideoItem* view, QQuickItem* bar,
                      const QColor& surface)
{
    ASSERT_FALSE(hidden.isNull());
    ASSERT_EQ(visible.size(), hidden.size());
    const qreal dpr{view->window()->effectiveDevicePixelRatio()};
    const int height{qRound(kFullscreenBarHeight * dpr)};
    const QRect band{pixelBounds(hidden, bar)};
    ASSERT_EQ(bar->height(), kFullscreenBarHeight);
    ASSERT_EQ(band.height(), height);
    ASSERT_EQ(band.bottom(), hidden.rect().bottom());
    const QRect video{videoBounds(hidden, view)};
    ASSERT_FALSE(video.isEmpty());
    const QColor reference{sampleColor(hidden, video)};
    ASSERT_GT(reference.red(), kMinPrimary);
    ASSERT_LT(reference.green(), kMaxSecondary);
    ASSERT_LT(reference.blue(), kMaxSecondary);
    // VideoItemRenderer clears the video target to black before drawing the letterboxed frame.
    const QColor canvas{Qt::black};
    constexpr int kEdgeGuard{2};
    constexpr int kColorTolerance{4};
    constexpr int kChangedThreshold{7};
    constexpr double kMinChangedFraction{0.85};
    constexpr double kMinSurfaceFraction{0.50};
    constexpr int kBubbleMargin{48};
    const int border{qCeil(kEdgeGuard * dpr)};
    const int firstY{band.top() - qRound(kBubbleMargin * dpr)};
    const QRect interior{video.adjusted(border, border, -border, -border)};
    const auto difference{[](QColor a, QColor b) {
        return std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()), std::abs(a.blue() - b.blue())});
    }};
    int samples{}, changed{}, residual{}, videoSamples{}, canvasSamples{}, surfaceSamples{}, peak{};
    QPoint worst{};
    for (int y{firstY}; y <= band.bottom() - border; ++y)
    {
        for (int x{band.left() + border}; x <= band.right() - border; ++x)
        {
            const QPoint pixel{x, y};
            const bool onVideo{interior.contains(pixel)};
            if (!onVideo && video.adjusted(-border, -border, border, border).contains(pixel))
                continue;
            const QColor actual{hidden.pixelColor(pixel)};
            const int deviation{difference(actual, onVideo ? reference : canvas)};
            if (deviation > peak)
            {
                peak = deviation;
                worst = pixel;
            }
            residual += deviation > kColorTolerance;
            if (y >= band.top())
            {
                ++samples;
                const QColor drawn{visible.pixelColor(pixel)};
                changed += difference(actual, drawn) >= kChangedThreshold;
                surfaceSamples += difference(drawn, surface) <= kColorTolerance;
                if (onVideo)
                    ++videoSamples;
                else
                    ++canvasSamples;
            }
        }
        QCoreApplication::processEvents();
    }
    std::cout << "[fs-pixels] dpr=" << dpr << " band=" << band.width() << 'x' << height
              << " reference=" << reference.name().toStdString() << " canvas=" << canvas.name().toStdString()
              << " video=" << videoSamples << " canvasSamples=" << canvasSamples
              << " surface=" << surface.name().toStdString() << " surfaceSamples=" << surfaceSamples
              << " changed=" << changed << '/' << samples << " residual=" << residual << " peak=" << peak
              << " at=" << worst.x() << ',' << worst.y() << std::endl;
    EXPECT_GT(samples, 0);
    EXPECT_GE(surfaceSamples, samples * kMinSurfaceFraction);
    EXPECT_GE(changed, samples * kMinChangedFraction);
    EXPECT_EQ(residual, 0);
}

TEST_F(UiVisualInteractionTest, RealMainQmlFullscreenAutoHidePixelAndHitThroughCheck)
{
    const DesktopCursorGuard cursorGuard{};
    ASSERT_NO_FATAL_FAILURE(generateClip(m_clip, true));
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle, true));
    ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kWindowTimeoutMs));
    ASSERT_EQ(m_window->visibility(), QWindow::Windowed);
    QQuickItem* bar{item("controlBar")};
    QObject* timer{m_window->findChild<QObject*>("hideControlsTimer")};
    ASSERT_NE(timer, nullptr);
    const int delay{timer->property("interval").toInt()};
    ASSERT_GT(delay, 0);
    QObject* theme{m_engine->singletonInstance<QObject*>("MyMedia.Player", "Theme")};
    ASSERT_NE(theme, nullptr);
    const QColor background{theme->property("surface").value<QColor>()};
    ASSERT_TRUE(background.isValid());
    ASSERT_TRUE(m_controller->openPane(kFirst, m_clip));
    ASSERT_TRUE(waitUntil([&] { return playing(kFirst) && m_controller->seekable(); }));
    ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kWindowTimeoutMs));
    QTest::keyClick(m_window, Qt::Key_Space);
    ASSERT_TRUE(waitUntil([&] { return m_controller->paused() && !m_controller->outstandingLeases(); }));
    constexpr double kRedPositionSec{1.0};
    VideoItem* view{video(kFirst)};
    ASSERT_NE(view, nullptr);
    const quint64 beforeSeek{view->renderedFrames()};
    m_controller->seekAccurate(kRedPositionSec);
    ASSERT_TRUE(waitUntil([&] {
        return m_controller->paused() && view->renderedFrames() > beforeSeek && view->pausedFrame().slot
               && !m_controller->outstandingLeases()
               && std::abs(m_controller->positionSec() - kRedPositionSec) <= kSeekToleranceSec;
    }));
    std::cout << "[fs-pixels] pausedSeek=" << m_controller->positionSec() << std::endl;
    m_watchdog.setPhase("fullscreen_entry");
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_TRUE(waitUntil([&] { return m_window->isActive() && m_window->property("fullscreen").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QPoint stage{qRound(m_window->width() * kStageProbe), qRound(m_window->height() * kStageProbe)};
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_FALSE(m_window->property("pointerOverControls").toBool());
    ASSERT_TRUE(bar->isEnabled());
    ASSERT_EQ(bar->opacity(), 1.0);
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage shown{captureWindow(m_window, "fullscreen_bar_shown")};
    m_watchdog.setPhase("fullscreen_hide_and_readback");
    ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, false));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage hidden{captureWindow(m_window, "fullscreen_bar_hidden")};
    ASSERT_NO_FATAL_FAILURE(compareBarPixels(shown, hidden, view, bar, background));

    m_watchdog.setPhase("fullscreen_hover");
    const QPoint band{stage.x(), m_window->height() - 1};
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, band));
    ASSERT_TRUE(waitUntil([&] { return bar->isEnabled() && bar->opacity() == 1.0; }));
    ASSERT_TRUE(m_window->property("pointerOverControls").toBool());
    EXPECT_FALSE(m_window->property("hideTimerRunning").toBool());
    pump(Milliseconds{delay + kEarlyToleranceMs});
    EXPECT_TRUE(bar->isVisible());
    EXPECT_TRUE(bar->property("interacting").toBool());
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage revealed{captureWindow(m_window, "fullscreen_bar_revealed")};
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, false));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    const QImage hidden2{captureWindow(m_window, "fullscreen_bar_hidden_again")};
    ASSERT_NO_FATAL_FAILURE(compareBarPixels(revealed, hidden2, view, bar, background));

    m_watchdog.setPhase("fullscreen_hit_through");
    for (const bool fading : {false, true})
    {
        for (const char* name : {"btnPlay", "btnFullscreen", "progressSlider"})
        {
            SCOPED_TRACE(name);
            SCOPED_TRACE(fading);
            ASSERT_NE(item(name), nullptr);
            const QPoint point{item(name)->mapToScene(item(name)->boundingRect().center()).toPoint()};
            ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage + QPoint{kMotionOffset, 0}));
            ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
            ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, fading));
            QSignalSpy play{item("btnPlay"), SIGNAL(clicked())};
            QSignalSpy full{item("btnFullscreen"), SIGNAL(clicked())};
            QSignalSpy seek{item("progressSlider"), SIGNAL(pressedChanged())};
            QSignalSpy moves{item("progressSlider"), SIGNAL(moved())};
            QSignalSpy tapped{item("multiPaneStage"), SIGNAL(stageTapped())};
            EXPECT_TRUE(play.isValid());
            EXPECT_TRUE(full.isValid());
            EXPECT_TRUE(seek.isValid());
            EXPECT_TRUE(moves.isValid());
            const double position{m_controller->positionSec()};
            EXPECT_FALSE(item("progressBubble")->isVisible());
            EXPECT_FALSE(m_window->property("controlsVisible").toBool());
            EXPECT_FALSE(bar->isEnabled());
            EXPECT_EQ(bar->isVisible(), fading);
            std::cout << "[fs-hit] target=" << name << " point=" << point.x() << ',' << point.y()
                      << " fading=" << fading << " visible=" << bar->isVisible()
                      << " enabled=" << bar->isEnabled() << " opacity=" << bar->opacity() << std::endl;
            QMouseEvent press{QEvent::MouseButtonPress, point, m_window->mapToGlobal(point),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier};
            press.setTimestamp(static_cast<quint64>(elapsedMs(Clock::time_point{}, Clock::now())));
            QCoreApplication::sendEvent(m_window, &press);
            EXPECT_FALSE(bar->isEnabled());
            QMouseEvent release{QEvent::MouseButtonRelease, point, m_window->mapToGlobal(point),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier};
            release.setTimestamp(press.timestamp());
            QCoreApplication::sendEvent(m_window, &release);
            EXPECT_TRUE(waitUntil([&] { return !tapped.isEmpty(); }, Milliseconds{kWindowTimeoutMs}));
            std::cout << "[fs-hit] stageTapped=" << tapped.count() << " buttonClicks=" << play.count() + full.count()
                      << " seek=" << seek.count() << " moved=" << moves.count() << " before=" << position
                      << " after=" << m_controller->positionSec() << " playing=" << m_controller->playing() << std::endl;
            EXPECT_EQ(tapped.count(), 1);
            EXPECT_EQ(play.count(), 0);
            EXPECT_EQ(full.count(), 0);
            EXPECT_EQ(seek.count(), 0);
            EXPECT_EQ(moves.count(), 0);
            EXPECT_TRUE(m_window->property("fullscreen").toBool());
            EXPECT_TRUE(m_window->property("controlsVisible").toBool());
            EXPECT_TRUE(m_controller->playing());
            EXPECT_NEAR(m_controller->positionSec(), position, kSeekToleranceSec);
            m_controller->pauseAllPanes();
            ASSERT_TRUE(waitUntil([&] { return m_controller->paused(); }));
        }
    }
    m_watchdog.setPhase("fullscreen_fade_exit");
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage + QPoint{kMotionOffset, 0}));
    ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, true));
    ASSERT_TRUE(waitUntil([&] { return bar->opacity() > 0.0 && bar->opacity() < 1.0; }, Milliseconds{kFadeBudgetMs}));
    QTest::keyClick(m_window, Qt::Key_F);
    EXPECT_FALSE(m_window->property("fullscreen").toBool());
    EXPECT_EQ(bar->opacity(), 1.0);
    EXPECT_TRUE(item("titleBar")->isVisible());
    EXPECT_TRUE(bar->isEnabled());
    ASSERT_NO_FATAL_FAILURE(nextSwap());

    m_watchdog.setPhase("fullscreen_stationary_cursor");
    ASSERT_EQ(m_window->visibility(), QWindow::Windowed);
    m_window->setPosition(m_window->screen()->availableGeometry().topLeft() + QPoint{kMotionOffset, kMotionOffset});
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    QQuickItem* button{item("btnFullscreen")};
    ASSERT_NE(button, nullptr);
    const QPoint local{button->mapToScene(button->boundingRect().center()).toPoint()};
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, local));
    const QPoint stationary{QCursor::pos()};
    QSignalSpy clicks{button, SIGNAL(clicked())};
    QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, local);
    ASSERT_EQ(clicks.count(), 1);
    ASSERT_TRUE(waitUntil([&] { return m_window->isActive() && m_window->property("fullscreen").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    ASSERT_EQ(QCursor::pos(), stationary);
    const QPoint remapped{m_window->mapFromGlobal(stationary)};
    const bool over{bar->contains(bar->mapFromScene(remapped))};
    std::cout << "[fs-geometry] windowedY=" << local.y() << " fullscreenY=" << remapped.y()
              << " top=" << bar->y() << " over=" << m_window->property("pointerOverControls").toBool()
              << " expected=" << over << std::endl;
    EXPECT_EQ(m_window->property("pointerOverControls").toBool(), over);
    EXPECT_EQ(m_window->property("hideTimerRunning").toBool(), !over);
    if (over)
    {
        pump(Milliseconds{delay + kEarlyToleranceMs});
        EXPECT_TRUE(bar->isVisible());
        EXPECT_TRUE(bar->property("interacting").toBool());
    }
    else
        ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, false));
    EXPECT_EQ(QCursor::pos(), stationary);
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_TRUE(waitUntil([&] { return m_window->visibility() == QWindow::Windowed; }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
}

TEST_F(UiVisualInteractionTest, RealMainQmlFullscreenCursorHideAndRestoreCheck)
{
    const DesktopCursorGuard cursorGuard{};
    ASSERT_NO_FATAL_FAILURE(showMain(kSingle, true));
    ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kWindowTimeoutMs));
    EXPECT_EQ(QGuiApplication::overrideCursor(), nullptr);
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_TRUE(waitUntil([&] { return m_window->isActive() && m_window->property("fullscreen").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    QObject* timer{m_window->findChild<QObject*>("hideControlsTimer")};
    ASSERT_NE(timer, nullptr);
    const int delay{timer->property("interval").toInt()};
    ASSERT_GT(delay, kEarlyToleranceMs);
    QQuickItem* bar{item("controlBar")};
    QQuickItem* surface{item("controlsActivitySurface")};
    ASSERT_NE(surface, nullptr);
    QObject* motion{};
    for (QObject* child : surface->children())
        if (child->property("hovered").isValid())
            motion = child;
    ASSERT_NE(motion, nullptr);
    ASSERT_NE(item("stageCursor"), nullptr);
    const QPoint stage{qRound(m_window->width() * kStageProbe), qRound(m_window->height() * kStageProbe)};
    const auto observe{[&](const char* phase, bool hidden) {
        SCOPED_TRACE(phase);
        const Qt::CursorShape shape{m_window->cursor().shape()};
        std::cout << "[fs-cursor] phase=" << phase << " hidden=" << m_window->property("cursorHidden").toBool()
                  << " shape=" << static_cast<int>(shape) << " blank=" << static_cast<int>(Qt::BlankCursor)
                  << " localShape=" << item("stageCursor")->property("cursorShape").toInt()
                  << " override=" << (QGuiApplication::overrideCursor() != nullptr)
                  << " mode=" << m_window->visibility() << " active=" << m_window->isActive()
                  << " hovered=" << motion->property("hovered").toBool()
                  << " over=" << m_window->property("pointerOverControls").toBool()
                  << " running=" << m_window->property("hideTimerRunning").toBool()
                  << " bar=" << bar->isVisible() << std::endl;
        EXPECT_EQ(m_window->property("cursorHidden").toBool(), hidden);
        if (hidden)
        {
            EXPECT_EQ(m_window->cursor().shape(), Qt::BlankCursor);
            EXPECT_TRUE(motion->property("hovered").toBool());
            EXPECT_FALSE(m_window->property("pointerOverControls").toBool());
        }
        else
            EXPECT_NE(m_window->cursor().shape(), Qt::BlankCursor);
        EXPECT_EQ(QGuiApplication::overrideCursor(), nullptr);
    }};
    const auto hide{[&](const char* phase) {
        SCOPED_TRACE(phase);
        ASSERT_TRUE(m_window->isActive());
        ASSERT_TRUE(m_window->property("fullscreen").toBool());
        ASSERT_TRUE(waitUntil([&] {
            return motion->property("hovered").toBool()
                   && !m_window->property("pointerOverControls").toBool();
        }));
        ASSERT_NO_FATAL_FAILURE(waitForBarExit(m_window, bar, delay, false));
        observe(phase, true);
    }};

    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_TRUE(waitUntil([&] {
        return motion->property("hovered").toBool()
               && !m_window->property("pointerOverControls").toBool();
    }));
    ASSERT_NO_FATAL_FAILURE(hide("stage_idle"));
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage + QPoint{kMotionOffset, 0}));
    observe("motion", false);
    EXPECT_TRUE(bar->isEnabled());
    for (const char* layer : {"contextOpen", "drawerOpen", "consoleOpen"})
    {
        SCOPED_TRACE(layer);
        ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
        ASSERT_NO_FATAL_FAILURE(hide(layer));
        const QString name{QString::fromLatin1(layer)};
        if (name == "contextOpen")
            QTest::mouseClick(m_window, Qt::RightButton, Qt::NoModifier, stage);
        else if (name == "consoleOpen")
            QTest::keyClick(m_window, Qt::Key_M, Qt::ControlModifier | Qt::ShiftModifier);
        else
            ASSERT_TRUE(m_window->setProperty("drawerOpen", true));
        EXPECT_TRUE(m_window->property(layer).toBool());
        observe("overlay_open", false);
        EXPECT_FALSE(m_window->property("hideTimerRunning").toBool());
        if (name != "drawerOpen")
        {
            ASSERT_TRUE(waitUntil([&] {
                QObject* popup{m_window->findChild<QObject*>(name == "contextOpen" ? "stageContextMenu" : "concurrencyConsole")};
                return popup && popup->property("opened").toBool();
            }));
        }
        QTest::keyClick(m_window, Qt::Key_Escape);
        ASSERT_TRUE(waitUntil([&] { return !m_window->property(layer).toBool(); }));
    }

    ASSERT_NO_FATAL_FAILURE(hide("before_leave"));
    QQuickWindow cover{};
    cover.setColor(QColor{Qt::darkGray});
    cover.setFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::WindowDoesNotAcceptFocus);
    const QPoint coverOrigin{m_window->mapToGlobal(m_window->contentItem()->boundingRect().center().toPoint())};
    cover.setGeometry(QRect{coverOrigin, kHelperSize});
    cover.show();
    cover.raise();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&cover, kWindowTimeoutMs));
    bool swapped{};
    QObject frameReceiver{};
    QObject::connect(&cover, &QQuickWindow::frameSwapped, &frameReceiver, [&] { swapped = true; });
    cover.update();
    ASSERT_TRUE(waitUntil([&] { return swapped; }, Milliseconds{kWindowTimeoutMs}));
    ASSERT_TRUE(waitUntil([&] {
        return QGuiApplication::topLevelAt(cover.geometry().center()) == &cover;
    }, Milliseconds{kWindowTimeoutMs}));
    QCursor::setPos(cover.geometry().center());
    ASSERT_TRUE(waitUntil([&] {
        return QCursor::pos() == cover.geometry().center()
               && QGuiApplication::topLevelAt(QCursor::pos()) == &cover;
    }, Milliseconds{kWindowTimeoutMs}));
    QCoreApplication::processEvents();
    std::cout << "[fs-cursor] cover cursor=" << QCursor::pos().x() << ',' << QCursor::pos().y()
              << " top=" << QGuiApplication::topLevelAt(QCursor::pos())
              << " cover=" << &cover << " active=" << m_window->isActive()
              << " hovered=" << motion->property("hovered").toBool() << std::endl;
    ASSERT_TRUE(waitUntil([&] { return !motion->property("hovered").toBool(); }));
    EXPECT_TRUE(m_window->isActive());
    observe("pointer_outside", false);
    EXPECT_NE(cover.cursor().shape(), Qt::BlankCursor);
    cover.close();
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_TRUE(waitUntil([&] {
        return motion->property("hovered").toBool()
               && !m_window->property("pointerOverControls").toBool();
    }));
    ASSERT_NO_FATAL_FAILURE(hide("before_deactivate"));
    QWindow auxiliary{};
    auxiliary.setGeometry(QRect{m_window->mapToGlobal(m_window->contentItem()->boundingRect().center().toPoint()), kHelperSize});
    auxiliary.show();
    auxiliary.requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&auxiliary, kWindowTimeoutMs));
    ASSERT_FALSE(m_window->isActive());
    observe("deactivated", false);
    EXPECT_FALSE(m_window->property("hideTimerRunning").toBool());
    auxiliary.close();
    m_window->requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kWindowTimeoutMs));
    observe("reactivated", false);
    ASSERT_TRUE(m_window->property("hideTimerRunning").toBool());
    pump(Milliseconds{delay - kEarlyToleranceMs});
    EXPECT_TRUE(m_window->property("controlsVisible").toBool());
    ASSERT_NO_FATAL_FAILURE(hide("after_reactivation"));
    m_window->showMinimized();
    ASSERT_TRUE(waitUntil([&] { return m_window->visibility() == QWindow::Minimized; }));
    observe("minimized", false);
    EXPECT_FALSE(m_window->property("hideTimerRunning").toBool());
    m_window->showNormal();
    m_window->requestActivate();
    ASSERT_TRUE(QTest::qWaitForWindowActive(m_window, kWindowTimeoutMs));
    observe("restored", false);
    EXPECT_FALSE(m_window->property("hideTimerRunning").toBool());
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_TRUE(waitUntil([&] { return m_window->isActive() && m_window->property("fullscreen").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_NO_FATAL_FAILURE(hide("before_exit"));
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_FALSE(m_window->property("fullscreen").toBool());
    observe("windowed", false);
    QTest::keyClick(m_window, Qt::Key_F);
    ASSERT_TRUE(waitUntil([&] { return m_window->isActive() && m_window->property("fullscreen").toBool(); }));
    ASSERT_NO_FATAL_FAILURE(nextSwap());
    ASSERT_NO_FATAL_FAILURE(placeCursor(m_window, stage));
    ASSERT_NO_FATAL_FAILURE(hide("before_direct_close"));
    ASSERT_TRUE(m_window->close());
    EXPECT_EQ(QGuiApplication::overrideCursor(), nullptr);
    EXPECT_NE(m_window->cursor().shape(), Qt::BlankCursor);
    QWindow following{};
    following.setGeometry(QRect{coverOrigin, kHelperSize});
    following.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&following, kWindowTimeoutMs));
    EXPECT_NE(following.cursor().shape(), Qt::BlankCursor);
    EXPECT_EQ(QGuiApplication::overrideCursor(), nullptr);
    std::cout << "[fs-cursor] after_close shape=" << static_cast<int>(m_window->cursor().shape())
              << " next=" << static_cast<int>(following.cursor().shape())
              << " override=" << (QGuiApplication::overrideCursor() != nullptr) << std::endl;
}
} // namespace
