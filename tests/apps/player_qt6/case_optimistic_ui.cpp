#include "host_d3d11.h"
#include "integration/stage_b_media.h"
#include "multi_pane_controller.h"
#include "qt_test_helper.h"
#include "vsync_scheduler.h"

#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <SDL.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

constexpr int kFirst{0};
constexpr int kSecond{1};
constexpr int kQuad{4};
constexpr int kSmallLoad{8};
constexpr int kSmallLayout{9};
constexpr int kLargeLoad{32};
constexpr int kWidth{640};
constexpr int kHeight{360};
constexpr int kWindowTimeoutMs{5000};
constexpr Milliseconds kTimeout{8s};
constexpr Milliseconds kPoll{5ms};
constexpr double kWarmPositionSec{0.5};
constexpr double kSeekSec{3.0};
constexpr int kRequiredSwaps{2};

bool desktop()
{
#ifdef Q_OS_WIN
    return qgetenv("QT_QPA_PLATFORM") != "offscreen";
#else
    return false;
#endif
}

void pump(Milliseconds duration)
{
    QEventLoop loop{};
    QTimer::singleShot(duration, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    loop.exec();
}

template<class Predicate>
bool waitUntil(Predicate ready, Milliseconds timeout = kTimeout)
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

class OptimisticUiTest : public testing::Test
{
protected:
    void SetUp() override
    {
        // The shared helper defaults to offscreen. Preserve CTest's explicit choice.
#ifdef Q_OS_WIN
        if (!QCoreApplication::instance() && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
            qputenv("QT_QPA_PLATFORM", "windows");
#endif
        ASSERT_NE(ensureGuiApplication(), nullptr);
        SDL_SetMainReady();
    }
};

class Presentation
{
public:
    void initialize()
    {
        if (desktop())
        {
            ASSERT_TRUE(m_host.initialize());
            m_window = std::make_unique<QQuickWindow>();
            ASSERT_TRUE(m_host.configureWindow(m_window.get()));
            m_window->resize(kWidth, kHeight);
        }
        m_item = std::make_unique<VideoItem>(m_window ? m_window->contentItem() : nullptr);
        m_item->setSize(QSizeF{kWidth, kHeight});
        m_controller = std::make_unique<MultiPaneController>(m_window ? &m_host : nullptr);
        m_controller->attachPaneVideoItem(kFirst, m_item.get());
        if (m_window)
        {
            m_controller->attachWindow(m_window.get());
            m_window->show();
            ASSERT_TRUE(QTest::qWaitForWindowExposed(m_window.get(), kWindowTimeoutMs));
            ASSERT_EQ(m_window->rendererInterface()->graphicsApi(), QSGRendererInterface::Direct3D11);
        }
    }

    HostD3D11Device m_host{};
    std::unique_ptr<QQuickWindow> m_window{};
    std::unique_ptr<VideoItem> m_item{};
    std::unique_ptr<MultiPaneController> m_controller{};
};

void generateClip(const QString& path, bool twoColors)
{
    constexpr int kSegmentSeconds{2};
    constexpr int kEncodeTimeoutMs{30000};
    const QString format{QStringLiteral("size=%1x%2:rate=%3").arg(kWidth).arg(kHeight).arg(stage_b::kFps)};
    const QString source{twoColors
        ? QStringLiteral("color=c=0xdc1414:%1:d=%2[r];color=c=0x1414dc:%1:d=%2[b];[r][b]concat=n=2:v=1:a=0")
              .arg(format).arg(kSegmentSeconds)
        : QStringLiteral("testsrc2=%1:duration=%2").arg(format).arg(stage_b::kClipSeconds)};
    QProcess encoder{};
    encoder.start(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
        {"-nostdin", "-v", "error", "-f", "lavfi", "-i", source, "-f", "lavfi", "-i",
         QStringLiteral("sine=frequency=%1:sample_rate=%2").arg(stage_b::kToneHz).arg(mymedia::engine::kDefaultAudioSampleRate),
         "-shortest", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-bf", "0",
         "-g", QString::number(stage_b::kGopFrames), "-c:a", "aac", path});
    ASSERT_TRUE(encoder.waitForFinished(kEncodeTimeoutMs)) << encoder.errorString().toStdString();
    ASSERT_EQ(encoder.exitStatus(), QProcess::NormalExit);
    ASSERT_EQ(encoder.exitCode(), EXIT_SUCCESS) << encoder.readAllStandardError().toStdString();
}

void measureControls(int streams, const QString& path, const QString& replacement)
{
    constexpr double kLimitMs{4.0};
    constexpr int kDragSteps{10};
    constexpr std::array kLayouts{kLargeLoad, 16, kSmallLayout, kQuad, 1, kLargeLoad};
    constexpr uint64_t kWarmFrames{3U};
    SCOPED_TRACE(streams);
    // Keep the same controller-only workload on both platforms. Each item consumes
    // real decoded frames through the scheduler without a QML delegate rebuild.
    std::array<std::unique_ptr<VideoItem>, kLargeLoad> items{};
    MultiPaneController controller{};
    controller.setLayoutCount(streams == kSmallLoad ? kSmallLayout : kLargeLoad);
    for (int index{}; index < streams; ++index)
    {
        items[index] = std::make_unique<VideoItem>();
        controller.attachPaneVideoItem(index, items[index].get());
        ASSERT_TRUE(controller.openPane(index, path)) << index;
    }
    const auto steady{[&] {
        for (int index{}; index < streams; ++index)
        {
            const auto stats{controller.paneSessionStats(index)};
            if (!controller.pane(index)->playing() || !stats || !stats->visible
                || stats->presentedVideoFrames < kWarmFrames || !items[index]->hasFrame())
                return false;
        }
        return controller.seekable();
    }};
    ASSERT_TRUE(waitUntil(steady)) << "active=" << controller.runtimeActiveSessions()
                                   << " error=" << controller.errorMessage().toStdString();
    std::cout << "[control] playing=" << streams << " layout=" << controller.layoutCount()
              << " dimensions=" << kWidth << 'x' << kHeight << " fps=" << stage_b::kFps << std::endl;

    double maximum{};
    std::string slowest{};
    const auto measure{[&](const std::string& operation, auto call) {
        const Clock::time_point start{Clock::now()};
        call();
        const double elapsed{std::chrono::duration<double, std::milli>{Clock::now() - start}.count()};
        std::cout << "[control] streams=" << streams << " " << operation << " ms=" << elapsed << std::endl;
        if (elapsed > maximum)
        {
            maximum = elapsed;
            slowest = operation;
        }
        EXPECT_LT(elapsed, kLimitMs) << operation;
    }};
    const auto summary{qScopeGuard([&] {
        std::cout << "[control] streams=" << streams << " max_ms=" << maximum << " slowest=" << slowest << std::endl;
    })};
    for (const int layout : kLayouts)
    {
        if (controller.layoutCount() == layout)
            continue;
        measure("layout " + std::to_string(controller.layoutCount()) + "->" + std::to_string(layout),
                [&] { controller.setLayoutCount(layout); });
        EXPECT_EQ(controller.layoutCount(), layout);
    }
    ASSERT_TRUE(waitUntil(steady));
    bool accepted{};
    measure("openPane(replace)", [&] { accepted = controller.openPane(kFirst, replacement); });
    ASSERT_TRUE(accepted);
    ASSERT_TRUE(waitUntil(steady)) << controller.errorMessage().toStdString();
    measure("pause", [&] { controller.setPanePaused(kFirst, true); });
    EXPECT_TRUE(controller.paused());
    measure("resume", [&] { controller.setPanePaused(kFirst, false); });
    EXPECT_TRUE(controller.playing());
    measure("beginSeekDrag", [&] { controller.beginSeekDrag(); });
    for (int step{1}; step <= kDragSteps; ++step)
    {
        const double target{kSeekSec * step / kDragSteps};
        measure("seekDragTo[" + std::to_string(step) + "]", [&] { controller.seekDragTo(target); });
    }
    measure("endSeekDrag", [&] { controller.endSeekDrag(kSeekSec); });
    const auto afterSeek{controller.paneSessionStats(kFirst)};
    ASSERT_TRUE(afterSeek);
    const bool recovered{waitUntil([&] {
        const auto stats{controller.paneSessionStats(kFirst)};
        return steady() && stats && stats->presentedVideoFrames > afterSeek->presentedVideoFrames;
    })};
    EXPECT_TRUE(recovered);
    measure("closeAllPanes", [&] { controller.closeAllPanes(); });
}

TEST_F(OptimisticUiTest, ControlPlaneLatencyUnder8And32StreamsBelow4Ms)
{
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("load.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, false));
    const QString replacement{QString::fromStdString(stage_b::samplePath())};
    for (const int streams : {kSmallLoad, kLargeLoad})
        measureControls(streams, path, replacement);
}

TEST_F(OptimisticUiTest, VsyncSchedulerFallbackIs33MsAndTickToSwapRatioNearOne)
{
    constexpr Milliseconds kFallbackWindow{220ms};
    constexpr double kMinimumIntervalMs{25.0};
    constexpr uint64_t kMinimumTicks{5U};
    constexpr uint64_t kMaximumTicks{8U};
    constexpr Milliseconds kPlaybackWindow{1500ms};
    constexpr uint64_t kMinimumSwaps{30U};
    constexpr double kLowRatio{0.9};
    constexpr double kHighRatio{1.1};
    const auto reset{qScopeGuard([] { VsyncScheduler::resetTelemetry(false); })};
    {
        std::vector<double> times{};
        VsyncScheduler scheduler{};
        VsyncScheduler::resetTelemetry(true);
        scheduler.registerPane(kFirst, [&](double) {
            times.push_back(std::chrono::duration<double, std::milli>{Clock::now().time_since_epoch()}.count());
        });
        pump(kFallbackWindow);
        const VsyncScheduler::Telemetry data{VsyncScheduler::telemetry()};
        std::cout << "[fallback] ticks=" << data.tickCount << " fallback=" << data.fallbackTickCount
                  << " intervals_ms=";
        for (std::size_t i{1}; i < times.size(); ++i)
        {
            const double interval{times[i] - times[i - 1]};
            std::cout << interval << ' ';
            EXPECT_GE(interval, kMinimumIntervalMs);
        }
        std::cout << std::endl;
        EXPECT_EQ(data.fallbackTickCount, times.size());
        EXPECT_GE(data.fallbackTickCount, kMinimumTicks);
        EXPECT_LE(data.fallbackTickCount, kMaximumTicks);
    }
    if (!desktop())
    {
        if (HasFailure())
            return;
        GTEST_SKIP() << "Fallback measured. Swap cadence requires a desktop D3D11 window.";
    }

    Presentation view{};
    ASSERT_NO_FATAL_FAILURE(view.initialize());
    ASSERT_TRUE(view.m_controller->openPane(kFirst, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] { return view.m_controller->playing() && view.m_item->renderedFrames() > 0U; }));
    VsyncScheduler::resetTelemetry(true);
    pump(kPlaybackWindow);
    const VsyncScheduler::Telemetry data{VsyncScheduler::telemetry()};
    const double ratio{data.swapCount ? static_cast<double>(data.tickCount) / static_cast<double>(data.swapCount)
                                      : std::numeric_limits<double>::infinity()};
    std::cout << "[vsync] ticks=" << data.tickCount << " swaps=" << data.swapCount
              << " fallback=" << data.fallbackTickCount << " ratio=" << ratio
              << " rendered=" << view.m_item->renderedFrames() << std::endl;
    EXPECT_GE(data.swapCount, kMinimumSwaps);
    EXPECT_GE(ratio, kLowRatio);
    EXPECT_LE(ratio, kHighRatio);
}

QColor centerPixel(QQuickWindow& window)
{
    const QImage image{window.grabWindow()};
    EXPECT_FALSE(image.isNull());
    return image.isNull() ? QColor{} : image.pixelColor(image.rect().center());
}

void reportPixel(const char* phase, const QColor& color)
{
    std::cout << "[seek] " << phase << " RGB=" << color.red() << ',' << color.green() << ',' << color.blue() << std::endl;
}

TEST_F(OptimisticUiTest, PausedSeekUpdatesPreviewFrameAndPreventsSliderBounce)
{
    constexpr int kDominance{80};
    constexpr double kPositionToleranceSec{0.1};
    constexpr double kMinimumPositionSec{1.5};
    constexpr Milliseconds kObserve{400ms};
    constexpr Milliseconds kLandingDeadline{1500ms};
    constexpr Milliseconds kGrabInterval{30ms};
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("red-blue.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, true));
    Presentation view{};
    ASSERT_NO_FATAL_FAILURE(view.initialize());
    MultiPaneController& controller{*view.m_controller};
    ASSERT_TRUE(controller.openPane(kFirst, path));
    ASSERT_TRUE(waitUntil([&] {
        const auto stats{controller.paneSessionStats(kFirst)};
        return controller.playing() && stats && stats->masterClockSec >= kWarmPositionSec && view.m_item->hasFrame()
            && (!view.m_window || view.m_item->renderedFrames() > 0U);
    })) << controller.errorMessage().toStdString();
    ASSERT_TRUE(controller.seekable());
    controller.setPanePaused(kFirst, true);
    ASSERT_TRUE(controller.paused());
    const auto paused{controller.paneSessionStats(kFirst)};
    ASSERT_TRUE(paused);
    std::cout << "[seek] paused_at=" << paused->masterClockSec << " ui=" << controller.positionSec()
              << " zero_copy=" << view.m_item->gpuZeroCopyActive() << std::endl;
    if (view.m_window)
    {
        const QColor before{centerPixel(*view.m_window)};
        reportPixel("before", before);
        std::cout << "[seek] before leases=" << controller.outstandingLeases() << std::endl;
        EXPECT_GT(before.red(), before.blue() + kDominance);
    }

    controller.beginSeekDrag();
    controller.seekDragTo(kSeekSec);
    controller.endSeekDrag(kSeekSec);
    const Clock::time_point start{Clock::now()};
    const double immediate{controller.positionSec()};
    EXPECT_NEAR(immediate, kSeekSec, kPositionToleranceSec);
    double minimum{immediate};
    {
        // Catch even a transient rollback within a single processEvents pass.
        QObject receiver{};
        QObject::connect(controller.pane(kFirst), &PaneObject::positionChanged, &receiver, [&] {
            minimum = std::min(minimum, controller.positionSec());
        });
        do
        {
            QCoreApplication::processEvents();
            minimum = std::min(minimum, controller.positionSec());
            QTest::qWait(kPoll);
        } while (Clock::now() - start < kObserve);
    }
    std::cout << "[seek] immediate=" << immediate << " minimum=" << minimum
              << " final=" << controller.positionSec() << std::endl;
    EXPECT_GE(minimum, kMinimumPositionSec);
    EXPECT_TRUE(controller.paused());
    if (!view.m_window)
        return;

    QQuickWindow& window{*view.m_window};
    QColor after{};
    do
    {
        after = centerPixel(window);
        if (after.blue() > after.red() + kDominance || Clock::now() + kGrabInterval >= start + kLandingDeadline)
            break;
        pump(kGrabInterval);
    } while (Clock::now() < start + kLandingDeadline);
    const Clock::duration elapsed{Clock::now() - start};
    reportPixel("after", after);
    EXPECT_LE(elapsed, kLandingDeadline);
    EXPECT_GT(after.blue(), after.red() + kDominance);
    int swaps{};
    QObject receiver{};
    QObject::connect(&window, &QQuickWindow::frameSwapped, &receiver, [&] { ++swaps; }, Qt::QueuedConnection);
    EXPECT_TRUE(waitUntil([&] {
        if (swaps >= kRequiredSwaps)
            return true;
        window.update();
        return false;
    }));
    const uint32_t leases{controller.outstandingLeases()};
    const auto stats{controller.paneSessionStats(kFirst)};
    ASSERT_TRUE(stats);
    std::cout << "[seek] sampled_ms=" << std::chrono::duration<double, std::milli>{elapsed}.count()
              << " swaps=" << swaps << " leases=" << leases << " snapshot=" << bool(view.m_item->pausedFrame().slot)
              << " epoch=" << stats->streamEpoch << " presented=" << stats->presentedVideoFrames
              << " rendered=" << view.m_item->renderedFrames() << std::endl;
    EXPECT_EQ(leases, 0U);
    EXPECT_TRUE(controller.paused());
}

struct PlaybackSample
{
    uint64_t video{};
    uint64_t audio{};
    double position{};
    qulonglong underruns{};
    uint64_t presented{};
    quint64 rendered{};
};

PlaybackSample sample(const Presentation& view, const char* phase)
{
    const MultiPaneController& controller{*view.m_controller};
    const auto stats{controller.paneSessionStats(kFirst)};
    EXPECT_TRUE(stats) << phase;
    if (!stats)
        return {};
    const PlaybackSample result{stats->decodedVideoFrames, stats->decodedAudioFrames, controller.positionSec(),
                                controller.audioUnderrunCount(), stats->presentedVideoFrames, view.m_item->renderedFrames()};
    std::cout << "[minimize] " << phase << " video=" << result.video << " audio=" << result.audio
              << " position=" << result.position << " clock=" << stats->masterClockSec
              << " underruns=" << result.underruns << " presented=" << result.presented
              << " rendered=" << result.rendered << " visible=" << stats->visible;
    if (view.m_window)
        std::cout << " exposed=" << view.m_window->isExposed()
                  << " minimized=" << (view.m_window->visibility() == QWindow::Minimized);
    std::cout << std::endl;
    return result;
}

TEST_F(OptimisticUiTest, WindowMinimizeStopsVideoDecodeAndKeepsAudioPlaying)
{
    constexpr Milliseconds kDrain{200ms};
    constexpr Milliseconds kSuspended{800ms};
    constexpr Milliseconds kResume{600ms};
    constexpr double kMinimumProgressSec{0.4};
    Presentation view{};
    ASSERT_NO_FATAL_FAILURE(view.initialize());
    MultiPaneController& controller{*view.m_controller};
    controller.setLayoutCount(kQuad);
    VsyncScheduler* const scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    ASSERT_TRUE(controller.openPane(kFirst, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] {
        const auto stats{controller.paneSessionStats(kFirst)};
        return stats && stats->decodedVideoFrames && stats->decodedAudioFrames && stats->presentedVideoFrames
            && controller.playing() && controller.positionSec() >= kWarmPositionSec
            && (!view.m_window || view.m_item->renderedFrames() > 0U);
    })) << controller.errorMessage().toStdString();
    std::cout << "[minimize] platform=" << QGuiApplication::platformName().toStdString()
              << " audio_driver=" << (SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "none") << std::endl;
    sample(view, "before");
    if (view.m_window)
    {
        QObject::connect(view.m_window.get(), &QWindow::visibilityChanged, scheduler, [&](QWindow::Visibility visibility) {
            std::cout << "[minimize] visibilityChanged minimized=" << (visibility == QWindow::Minimized)
                      << " exposed=" << view.m_window->isExposed() << " suspended=" << scheduler->isWindowSuspended()
                      << std::endl;
        });
        view.m_window->showMinimized();
    }
    else
        scheduler->setWindowSuspendedForTest(true);
    pump(kDrain);
    EXPECT_TRUE(scheduler->isWindowSuspended());
    const PlaybackSample first{sample(view, "drained")};
    pump(kSuspended);
    const PlaybackSample second{sample(view, "suspended")};
    EXPECT_TRUE(scheduler->isWindowSuspended());
    EXPECT_EQ(second.video, first.video);
    EXPECT_GT(second.audio, first.audio);
    EXPECT_GT(second.position, first.position + kMinimumProgressSec);
    EXPECT_EQ(second.underruns, first.underruns);
    if (view.m_window)
        view.m_window->showNormal();
    else
        scheduler->setWindowSuspendedForTest(false);
    pump(kResume);
    const PlaybackSample resumed{sample(view, "resumed")};
    EXPECT_FALSE(scheduler->isWindowSuspended());
    EXPECT_GT(resumed.video, second.video);
    EXPECT_GT(resumed.presented, second.presented);
    EXPECT_TRUE(view.m_item->hasFrame());
    if (view.m_window)
        EXPECT_GT(resumed.rendered, second.rendered);
}

TEST_F(OptimisticUiTest, PausedPaneSurvivesWindowMinimizeAndRestoreWithoutBlackFrameOrLeaseLeak)
{
    if (!desktop())
        GTEST_SKIP() << "Paused window restoration requires a desktop D3D11 window.";

    constexpr Milliseconds kMinimized{300ms};
    constexpr Milliseconds kRestored{500ms};
    constexpr int kRedDominance{80};
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("paused-minimize.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, true));
    Presentation view{};
    ASSERT_NO_FATAL_FAILURE(view.initialize());
    MultiPaneController& controller{*view.m_controller};
    QQuickWindow& window{*view.m_window};
    const VsyncScheduler* const scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    ASSERT_TRUE(controller.openPane(kFirst, path));
    ASSERT_TRUE(waitUntil([&] {
        const auto stats{controller.paneSessionStats(kFirst)};
        return controller.playing() && stats && stats->masterClockSec >= kWarmPositionSec
            && view.m_item->hasFrame() && view.m_item->renderedFrames() > 0U;
    })) << controller.errorMessage().toStdString();
    ASSERT_TRUE(controller.seekable());
    controller.setPanePaused(kFirst, true);
    ASSERT_TRUE(controller.pane(kFirst)->paused());
    ASSERT_TRUE(waitUntil([&] {
        if (view.m_item->pausedFrame().slot && controller.outstandingLeases() == 0U)
            return true;
        window.update();
        return false;
    })) << "leases=" << controller.outstandingLeases();
    // Observe the snapshot without extending its lifetime across suspension.
    const std::weak_ptr<VideoItem::SnapshotSlot> snapshot{view.m_item->pausedFrame().slot};
    const QColor before{centerPixel(window)};
    const uint32_t beforeLeases{controller.outstandingLeases()};
    std::cout << "[paused-minimize] before RGB=" << before.red() << ',' << before.green() << ',' << before.blue()
              << " leases=" << beforeLeases << std::endl;
    ASSERT_TRUE(before.isValid());
    ASSERT_GT(before.red(), std::max(before.green(), before.blue()) + kRedDominance);
    ASSERT_EQ(beforeLeases, 0U);

    window.showMinimized();
    pump(kMinimized);
    EXPECT_EQ(window.visibility(), QWindow::Minimized);
    EXPECT_TRUE(scheduler->isWindowSuspended());
    window.showNormal();
    pump(kRestored);
    ASSERT_TRUE(window.isExposed());
    EXPECT_FALSE(scheduler->isWindowSuspended());
    const QColor after{centerPixel(window)};
    const uint32_t afterLeases{controller.outstandingLeases()};
    const bool retained{!snapshot.expired() && view.m_item->pausedFrame().slot == snapshot.lock()};
    std::cout << "[paused-minimize] restored RGB=" << after.red() << ',' << after.green() << ',' << after.blue()
              << " leases=" << afterLeases << " retained=" << retained
              << " paused=" << controller.pane(kFirst)->paused() << std::endl;
    EXPECT_TRUE(view.m_item->hasFrame());
    EXPECT_TRUE(retained);
    EXPECT_TRUE(after.isValid());
    EXPECT_EQ(after, before);
    EXPECT_TRUE(controller.pane(kFirst)->paused());
    EXPECT_EQ(afterLeases, 0U);
}

// Follow the controller tests' member-pointer pattern to observe the actual
// request id and inject a tagged source error without changing production state.
struct PanesTag
{
    friend auto member(PanesTag);
};
struct EventTag
{
    friend auto member(EventTag);
};
struct RuntimeTag
{
    friend auto member(RuntimeTag);
};
template<class Tag, auto Pointer>
struct Observe
{
    friend auto member(Tag) { return Pointer; }
};
template struct Observe<PanesTag, &MultiPaneController::m_panes>;
template struct Observe<EventTag, &MultiPaneController::queuePaneEvent>;
template struct Observe<RuntimeTag, &MultiPaneController::m_runtime>;

TEST_F(OptimisticUiTest, RapidOpenReplaceAndCloseAsyncStressStaysUnder4MsAndCleansUp)
{
    constexpr int kRounds{20};
    constexpr int kCloseAllInterval{4};
    constexpr double kLimitMs{4.0};
    constexpr Milliseconds kCleanupTimeout{3s};
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("rapid-open.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, false));
    const QString replacement{QString::fromStdString(stage_b::samplePath())};
    Presentation view{};
    ASSERT_NO_FATAL_FAILURE(view.initialize());
    MultiPaneController& controller{*view.m_controller};
    const auto& pane{(controller.*member(PanesTag{}))[kFirst]};
    std::vector<std::weak_ptr<mymedia::engine::PlaybackSession>> sessions{};
    double maximum{};
    double maxReplace{};
    const char* slowest{};
    const auto measure{[&](const char* operation, auto call) {
        const Clock::time_point start{Clock::now()};
        call();
        const double elapsed{std::chrono::duration<double, std::milli>{Clock::now() - start}.count()};
        if (elapsed > maximum)
        {
            maximum = elapsed;
            slowest = operation;
        }
        EXPECT_LT(elapsed, kLimitMs) << operation;
        return elapsed;
    }};
    for (int round{1}; round <= kRounds; ++round)
    {
        SCOPED_TRACE(round);
        bool accepted{};
        measure("openPane", [&] { accepted = controller.openPane(kFirst, path); });
        ASSERT_TRUE(accepted);
        ASSERT_TRUE(waitUntil([&] { return controller.playing() && view.m_item->hasFrame(); }))
            << controller.errorMessage().toStdString();
        sessions.emplace_back(pane.m_session);
        measure("setPanePaused", [&] { controller.setPanePaused(kFirst, true); });
        EXPECT_TRUE(controller.pane(kFirst)->paused());
        const int layout{controller.layoutCount() == kQuad ? kSmallLayout : kQuad};
        measure("setLayoutCount", [&] { controller.setLayoutCount(layout); });
        EXPECT_EQ(controller.layoutCount(), layout);
        const double elapsed{measure("openPane(replace)", [&] { accepted = controller.openPane(kFirst, replacement); })};
        maxReplace = std::max(maxReplace, elapsed);
        ASSERT_TRUE(accepted);
        ASSERT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.errorMessage().toStdString();
        sessions.emplace_back(pane.m_session);
        measure("closePane", [&] { controller.closePane(kFirst); });
        if (round % kCloseAllInterval == 0)
        {
            // Also cancel an in-flight open while the previous session is closing.
            measure("openPane(cancel)", [&] { accepted = controller.openPane(kFirst, path); });
            ASSERT_TRUE(accepted);
            ASSERT_TRUE(controller.pane(kFirst)->opening());
            measure("closeAllPanes", [&] { controller.closeAllPanes(); });
        }
    }
    // The active count drops when close is requested, before teardown completes.
    const Clock::time_point start{Clock::now()};
    const bool cleaned{waitUntil([&] {
        return std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.expired(); })
            && controller.runtimeActiveSessions() == 0 && controller.outstandingLeases() == 0U;
    }, kCleanupTimeout)};
    const Clock::duration cleanup{Clock::now() - start};
    const int active{controller.runtimeActiveSessions()};
    const uint32_t leases{controller.outstandingLeases()};
    std::cout << "[rapid-open] rounds=" << kRounds << " sessions=" << sessions.size()
              << " replace_max_ms=" << maxReplace << " max_ms=" << maximum << " slowest=" << slowest
              << " cleanup_ms=" << std::chrono::duration<double, std::milli>{cleanup}.count()
              << " active=" << active << " leases=" << leases << std::endl;
    EXPECT_TRUE(cleaned);
    EXPECT_LE(cleanup, kCleanupTimeout);
    EXPECT_EQ(active, 0);
    EXPECT_EQ(leases, 0U);
}

TEST_F(OptimisticUiTest, MixAll16TracksCloseAndReopenNeverSilencesNewPanes)
{
    constexpr int kMixAllLayout{16};
    constexpr double kLimitMs{4.0};
    constexpr uint64_t kMinimumAudioFrames{1U};
    constexpr Milliseconds kCleanupTimeout{3s};
    const QString path{QString::fromStdString(stage_b::samplePath())};
    std::array<std::unique_ptr<VideoItem>, kMixAllLayout> items{};
    MultiPaneController controller{};
    controller.setLayoutCount(kMixAllLayout);
    controller.setAudioMixMode(static_cast<int>(mymedia::engine::AudioMixMode::MixAll));
    ASSERT_EQ(controller.audioMixMode(), static_cast<int>(mymedia::engine::AudioMixMode::MixAll));
    for (int index{}; index < kMixAllLayout; ++index)
    {
        items[static_cast<std::size_t>(index)] = std::make_unique<VideoItem>();
        controller.attachPaneVideoItem(index, items[static_cast<std::size_t>(index)].get());
    }
    const auto& panes{(controller.*member(PanesTag{}))};
    mymedia::engine::AudioRouter& router{*(controller.*member(RuntimeTag{}))->audioRouter()};
    const auto allAudioReady{[&] {
        if (router.stats().activeTrackCount != static_cast<std::size_t>(kMixAllLayout))
            return false;
        for (int index{}; index < kMixAllLayout; ++index)
        {
            const auto stats{controller.paneSessionStats(index)};
            const auto& pane{panes[static_cast<std::size_t>(index)]};
            if (!controller.pane(index)->playing() || !stats || stats->decodedAudioFrames < kMinimumAudioFrames
                || !pane.m_session || pane.m_audioTrack == mymedia::engine::kInvalidAudioTrackId
                || pane.m_session->audioTrackId() != pane.m_audioTrack)
                return false;
        }
        return true;
    }};
    for (int index{}; index < kMixAllLayout; ++index)
        ASSERT_TRUE(controller.openPane(index, path)) << index;
    ASSERT_TRUE(waitUntil(allAudioReady, kCleanupTimeout))
        << "initial active_tracks=" << router.stats().activeTrackCount;
    std::array<uint64_t, kMixAllLayout> initialAudioFrames{};
    for (int index{}; index < kMixAllLayout; ++index)
        initialAudioFrames[static_cast<std::size_t>(index)] = controller.paneSessionStats(index)->decodedAudioFrames;
    std::cout << "[mixall16] initial active_tracks=" << router.stats().activeTrackCount
              << " audio_frames=" << initialAudioFrames.front() << ".." << initialAudioFrames.back() << std::endl;

    const Clock::time_point closeStart{Clock::now()};
    controller.closeAllPanes();
    const double closeMs{std::chrono::duration<double, std::milli>{Clock::now() - closeStart}.count()};
    std::cout << "[mixall16] close_all_ms=" << closeMs << std::endl;
    EXPECT_LT(closeMs, kLimitMs);

    for (int index{}; index < kMixAllLayout; ++index)
        ASSERT_TRUE(controller.openPane(index, path)) << index;
    ASSERT_TRUE(waitUntil(allAudioReady, kCleanupTimeout))
        << "reopen active_tracks=" << router.stats().activeTrackCount;
    std::array<uint64_t, kMixAllLayout> reopenedAudioFrames{};
    for (int index{}; index < kMixAllLayout; ++index)
    {
        const auto stats{controller.paneSessionStats(index)};
        ASSERT_TRUE(stats);
        reopenedAudioFrames[static_cast<std::size_t>(index)] = stats->decodedAudioFrames;
        EXPECT_GE(reopenedAudioFrames[static_cast<std::size_t>(index)], kMinimumAudioFrames);
    }
    std::cout << "[mixall16] reopened active_tracks=" << router.stats().activeTrackCount
              << " audio_frames=" << reopenedAudioFrames.front() << ".." << reopenedAudioFrames.back() << std::endl;

    const Clock::time_point finalCloseStart{Clock::now()};
    controller.closeAllPanes();
    const double finalCloseMs{std::chrono::duration<double, std::milli>{Clock::now() - finalCloseStart}.count()};
    const bool cleaned{waitUntil([&] {
        if (controller.runtimeActiveSessions() != 0 || router.stats().activeTrackCount != 0U)
            return false;
        return std::all_of(panes.begin(), panes.end(), [](const auto& pane) {
            return pane.m_audioTrack == mymedia::engine::kInvalidAudioTrackId;
        });
    }, kCleanupTimeout)};
    std::cout << "[mixall16] final_close_ms=" << finalCloseMs
              << " active_sessions=" << controller.runtimeActiveSessions()
              << " active_tracks=" << router.stats().activeTrackCount << std::endl;
    EXPECT_TRUE(cleaned);
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
}

TEST_F(OptimisticUiTest, OpeningPauseAllThenPlayAllRespectsLatestIntentAndReplayFailureReportsError)
{
    constexpr int kLoopSingle{2};
    constexpr Milliseconds kSettle{100ms};
    constexpr Milliseconds kRetryObservation{1500ms};
    const QString path{QString::fromStdString(stage_b::samplePath())};
    VideoItem item{};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    controller.attachPaneVideoItem(kFirst, &item);
    ASSERT_TRUE(controller.openPane(kFirst, path));
    ASSERT_TRUE(controller.pane(kFirst)->opening());
    controller.pauseAllPanes();
    controller.playAllPanes();
    ASSERT_TRUE(waitUntil([&] { return !controller.pane(kFirst)->opening(); }));
    pump(kSettle);
    EXPECT_TRUE(controller.pane(kFirst)->playing());
    EXPECT_FALSE(controller.pane(kFirst)->paused());
    std::cout << "[intent] pause/play=" << controller.pane(kFirst)->stateName().toStdString() << std::endl;

    ASSERT_TRUE(controller.openPane(kSecond, path));
    ASSERT_TRUE(controller.pane(kSecond)->opening());
    controller.playAllPanes();
    controller.pauseAllPanes();
    ASSERT_TRUE(waitUntil([&] { return !controller.pane(kSecond)->opening(); }));
    pump(kSettle);
    EXPECT_TRUE(controller.pane(kSecond)->paused());
    EXPECT_FALSE(controller.pane(kSecond)->playing());
    std::cout << "[intent] play/pause=" << controller.pane(kSecond)->stateName().toStdString() << std::endl;

    controller.closePane(kSecond);
    controller.setLoopMode(kLoopSingle);
    controller.setPanePaused(kFirst, false);
    ASSERT_TRUE(controller.playing());
    controller.seekAccurate(controller.durationSec() - kWarmPositionSec);
    const auto before{controller.paneSessionStats(kFirst)};
    ASSERT_TRUE(before);
    const auto& pane{(controller.*member(PanesTag{}))[kFirst]};
    const uint64_t initialId{pane.m_openRequestId};
    bool sawEnd{};
    QObject receiver{};
    QObject::connect(controller.pane(kFirst), &PaneObject::stateChanged, &receiver, [&] {
        sawEnd |= controller.stateName() == PlayerKeys::kEndOfFile;
    });
    ASSERT_TRUE(waitUntil([&] {
        const auto stats{controller.paneSessionStats(kFirst)};
        return sawEnd && stats && stats->streamEpoch > before->streamEpoch;
    })) << controller.stateName().toStdString();
    EXPECT_EQ(pane.m_openRequestId, initialId);
    mymedia::engine::PlayerEvent error{};
    error.type = mymedia::engine::PlayerEventType::Error;
    error.epoch = controller.paneSessionStats(kFirst)->streamEpoch;
    error.error.message = "Replay source failed";
    (controller.*member(EventTag{}))(kFirst, pane.m_sessionGeneration, error);
    ASSERT_TRUE(waitUntil([&] { return controller.hasError(); })) << controller.stateName().toStdString();
    const uint64_t failedId{pane.m_openRequestId};
    pump(kRetryObservation);
    std::cout << "[replay] epoch=" << before->streamEpoch << "->" << error.epoch
              << " request=" << initialId << "->" << failedId << "->" << pane.m_openRequestId
              << " state=" << controller.stateName().toStdString()
              << " error=" << controller.errorMessage().toStdString() << std::endl;
    EXPECT_TRUE(controller.hasError());
    EXPECT_EQ(controller.errorMessage(), QString::fromStdString(error.error.message));
    EXPECT_FALSE(controller.opening());
    EXPECT_EQ(pane.m_openRequestId, failedId);
}

TEST_F(OptimisticUiTest, VolumeRangeZeroToOneAndExplicitGainBoostNoJump)
{
    constexpr double kMinimum{0.0};
    constexpr double kMaximum{1.0};
    constexpr double kVolume{0.6};
    constexpr double kLegacyVolume{2.5};
    MultiPaneController controller{};
    EXPECT_DOUBLE_EQ(controller.minimumGain(), kMinimum);
    EXPECT_DOUBLE_EQ(controller.maximumGain(), kMaximum);
    controller.setFocusedVolume(kVolume);
    const double volume{controller.volume()};
    const double gain{controller.pane(kFirst)->gain()};
    EXPECT_DOUBLE_EQ(volume, kVolume);
    EXPECT_DOUBLE_EQ(gain, kVolume);
    controller.setPaneGainBoost(kFirst, true);
    EXPECT_TRUE(controller.pane(kFirst)->gainBoost());
    EXPECT_DOUBLE_EQ(controller.volume(), kVolume);
    EXPECT_DOUBLE_EQ(controller.volume(), volume);
    EXPECT_DOUBLE_EQ(controller.pane(kFirst)->gain(), gain);

    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const AppConfigStore store{directory.path()};
    QFile file{store.filePath()};
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    const QByteArray data{QJsonDocument{QJsonObject{{QStringLiteral("volume"), kLegacyVolume}}}.toJson()};
    ASSERT_EQ(file.write(data), data.size());
    file.close();
    const AppConfig loaded{store.load()};
    const std::streamsize precision{std::cout.precision()};
    constexpr int kGainDigits{17};
    std::cout << std::setprecision(kGainDigits) << "[volume] min=" << controller.minimumGain()
              << " max=" << controller.maximumGain() << " volume=" << volume << " gain=" << gain
              << " boost=" << controller.pane(kFirst)->gainBoost() << " boosted_volume=" << controller.volume()
              << " legacy=" << kLegacyVolume << " loaded=" << loaded.volume << std::setprecision(precision) << std::endl;
    EXPECT_GE(loaded.volume, kMinimum);
    EXPECT_LE(loaded.volume, kMaximum);
}
} // namespace
