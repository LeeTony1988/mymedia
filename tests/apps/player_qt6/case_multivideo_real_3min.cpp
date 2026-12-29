#include "app_config_store.h"
#include "host_d3d11.h"
#include "hw_device_context.h"
#include "i18n_manager.h"
#include "multi_pane_controller.h"
#include "pane_object.h"
#include "system_fonts.h"
#include "video_geometry.h"
#include "video_item.h"
#include "vsync_scheduler.h"
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QMetaObject>
#include <QMatrix4x4>
#include <QProcess>
#include <QQuickWindow>
#include <QQmlApplicationEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVector4D>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include <QtQml/QQmlExtensionPlugin>

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)

namespace
{
constexpr int kPaneCount{4};
constexpr int kWindowWidth{1920};
constexpr int kWindowHeight{1080};
constexpr int kWarmupMilliseconds{3000};
constexpr int kOpenTimeoutMilliseconds{30000};
constexpr int kPumpMilliseconds{20};
constexpr std::chrono::seconds kCloseTimeout{5};
constexpr int kSegmentSeconds{10};
constexpr int kPaneTopPixels{64};
constexpr int kPaneBorderPixels{10};
constexpr int kPixelSampleStride{8};
constexpr int kAnomalyFollowupDelayMilliseconds{1000};
constexpr int kSwapSamplesToSkipAfterCapture{4};
constexpr int kLoopSingle{2};
constexpr int kAccuracyWindowWidth{1280};
constexpr int kAccuracyWindowHeight{720};
constexpr int kAccuracyTitleBarPixels{38};
constexpr int kAccuracyControlBarPixels{68};
constexpr int kAccuracySampleColumns{48};
constexpr int kAccuracySampleRows{28};
constexpr int kAccuracyMinimumSamples{200};
constexpr int kAccuracySettleMilliseconds{400};
constexpr int kAccuracyScanTimeoutMilliseconds{6000};
constexpr int kAccuracyWarmupTimeoutMilliseconds{20000};
constexpr int kPreflightTimeoutMilliseconds{30000};
constexpr std::size_t kAccuracyMinimumRenderedFrames{30U};
constexpr double kAccuracyEdgeMargin{0.04};
constexpr double kAccuracyCenterExclusionPixels{140.0};
constexpr double kAccuracySeekLeadSeconds{0.5};
constexpr double kAccuracyScanTailSeconds{0.15};
constexpr double kAccuracyMinimumPsnrDb{30.0};
constexpr double kAccuracyMaximumMeanAbsError{5.0};
constexpr double kAccuracyMaximumSignedChannelDelta{3.0};
constexpr double kAccuracyFlatRegionThreshold{8.0};
constexpr std::size_t kAccuracyMinimumFlatSamples{100U};
constexpr double kAccuracySampleUnitScale{255.0};
constexpr double kAccuracyHalf{0.5};
constexpr double kAccuracyDbFactor{10.0};
constexpr double kMillisecondsPerNanosecond{1.0e-6};
constexpr double kMillisecondsPerMicrosecond{1.0e-3};
constexpr double kMillisecondsPerSecond{1000.0};
constexpr double kBlackFrameFraction{0.995};
constexpr int kMinimumPlaybackFps{15};
constexpr int kStopMediaSeconds{120};
constexpr double kDarkPixelThreshold{8.0};
constexpr double kColorDominance{1.25};
constexpr double kGreenAnomalyFraction{0.20};
constexpr double kMagentaAnomalyFraction{0.10};
constexpr double kHighFrequencyAnomalyFraction{0.55};
constexpr double kChangeAnomalyFraction{0.70};
constexpr int kHighFrequencyColorDifference{150};
constexpr std::size_t kMinimumFrameSamples{10U};

const QString kDefaultMediaDirectory{QStringLiteral("D:/learnspace/git/xmediaplayer/test/media")};
const QStringList kHevcMediaNames{
    QStringLiteral("Audio_Video_Sync_23,98_HEVC_1080p-by_PhotoJoseph.mov"),
    QStringLiteral("Audio_Video_Sync_29,97_HEVC_1080p-by_PhotoJoseph.mov"),
    QStringLiteral("Audio_Video_Sync_50,00_HEVC_1080p-by_PhotoJoseph.mov"),
    QStringLiteral("Audio_Video_Sync_59,94_HEVC_1080p-by_PhotoJoseph.mov")};
const QStringList kH264MediaNames{
    QStringLiteral("online_audio_video_sync_test_1080p.mp4"),
    QStringLiteral("online_audio_video_sync_test_1080p.mp4"),
    QStringLiteral("online_audio_video_sync_test_1080p.mp4"),
    QStringLiteral("online_audio_video_sync_test_1080p.mp4")};

struct RunScenario
{
    QString name{};
    QStringList mediaNames{};
    int durationSeconds{};
    bool loopSingle{};
    bool captureDuringPlayback{};
    QList<int> screenshotSeconds{};
};

struct SwapSample
{
    double elapsedMs{};
    double intervalMs{};
};

struct SwapSummary
{
    double p50{};
    double p95{};
    double p99{};
    double maximum{};
    std::size_t over50{};
    std::size_t over100{};
    std::size_t over250{};
};

struct PaneSample
{
    double elapsedSec{};
    uint64_t decoded{};
    uint64_t presented{};
    uint64_t rendered{};
    uint64_t dropped{};
    std::size_t queuedItems{};
    std::size_t queuedBytes{};
    int64_t queuedDurationUs{};
    double clockSec{};
    double workingSetMiB{};
    int hwSessions{};
    int decodeTier{};
    uint64_t sharedRingFrames{};
    uint64_t vpBlitFrames{};
    uint64_t cpuReadbackFrames{};
    uint64_t keyedMutexTimeouts{};
    uint64_t keyedMutexAbandoned{};
    uint64_t outstandingLeases{};
    int activeOutputPath{};
};

QString outputPathName(mymedia::engine::HwOutputPath path)
{
    using mymedia::engine::HwOutputPath;
    switch (path)
    {
    case HwOutputPath::SharedP010:
        return QStringLiteral("P010");
    case HwOutputPath::SharedNv12:
        return QStringLiteral("NV12");
    case HwOutputPath::VideoProcessorBgra8:
        return QStringLiteral("VP_BGRA8");
    case HwOutputPath::CpuReadback:
        return QStringLiteral("CPU");
    case HwOutputPath::Software:
        return QStringLiteral("Software");
    }
    return QStringLiteral("Unknown");
}

QString decodeTierName(mymedia::engine::DecodeTier tier)
{
    using mymedia::engine::DecodeTier;
    switch (tier)
    {
    case DecodeTier::DropNonRef:
        return QStringLiteral("DropNonRef");
    case DecodeTier::KeyFrameOnly:
        return QStringLiteral("KeyFrameOnly");
    case DecodeTier::Suspended:
        return QStringLiteral("Suspended");
    default:
        return QStringLiteral("Full");
    }
}

struct ImageObservation
{
    double darkFraction{};
    double greenFraction{};
    double magentaFraction{};
    double highFrequencyFraction{};
    double changeFraction{};
    double meanLuma{};
    std::vector<QRgb> samples{};
};

template<typename T>
double percentile(std::vector<T> values, double fraction)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const double index{fraction * static_cast<double>(values.size() - 1U)};
    const std::size_t lower{static_cast<std::size_t>(std::floor(index))};
    const std::size_t upper{std::min(values.size() - 1U, lower + 1U)};
    const double weight{index - static_cast<double>(lower)};
    return static_cast<double>(values[lower]) +
        (static_cast<double>(values[upper]) - static_cast<double>(values[lower])) * weight;
}

SwapSummary summarize(const std::vector<double>& values)
{
    SwapSummary result{};
    if (values.empty())
        return result;
    result.p50 = percentile(values, 0.50);
    result.p95 = percentile(values, 0.95);
    result.p99 = percentile(values, 0.99);
    result.maximum = *std::max_element(values.cbegin(), values.cend());
    result.over50 = static_cast<std::size_t>(std::count_if(values.cbegin(), values.cend(), [](double value) { return value > 50.0; }));
    result.over100 = static_cast<std::size_t>(std::count_if(values.cbegin(), values.cend(), [](double value) { return value > 100.0; }));
    result.over250 = static_cast<std::size_t>(std::count_if(values.cbegin(), values.cend(), [](double value) { return value > 250.0; }));
    return result;
}

SwapSummary summarizeMicroseconds(const std::vector<std::int64_t>& values)
{
    std::vector<double> milliseconds{};
    milliseconds.reserve(values.size());
    for (const std::int64_t value : values)
        milliseconds.push_back(static_cast<double>(value) * kMillisecondsPerMicrosecond);
    return summarize(milliseconds);
}

void pump(int milliseconds)
{
    QEventLoop loop{};
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}

QString mediaDirectory()
{
    const QByteArray configured{qgetenv("MYMEDIA_REAL_MEDIA_DIR")};
    return configured.isEmpty() ? kDefaultMediaDirectory : QString::fromUtf8(configured);
}

QString artifactDirectory(const QString& scenarioName)
{
    const QByteArray configuredRoot{qgetenv("MYMEDIA_REPRO_ARTIFACT_ROOT")};
    const QByteArray configuredDirectory{qgetenv("MYMEDIA_REPRO_ARTIFACT_DIR")};
    const QString root{configuredRoot.isEmpty() ? QString::fromUtf8(configuredDirectory) : QString::fromUtf8(configuredRoot)};
    const QString base{root.isEmpty() ? QDir{QCoreApplication::applicationDirPath()}.filePath(QStringLiteral("repro-postfix-artifacts")) : root};
    const QString path{QDir{base}.filePath(scenarioName)};
    QDir{}.mkpath(path);
    return path;
}

bool allPlaying(const MultiPaneController& controller)
{
    for (int index{}; index < kPaneCount; ++index)
    {
        const PaneObject* pane{controller.pane(index)};
        if (pane == nullptr || !pane->playing() || !pane->hasMedia() || !pane->hasVideo())
            return false;
    }
    return true;
}

QString runPreflight(const QString& executable, const QString& media, const QString& outputPath)
{
    QProcess process{};
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start(executable, {QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-xerror"), QStringLiteral("-i"), media, QStringLiteral("-map"), QStringLiteral("0:v:0"),
        QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
    if (!process.waitForStarted(kPreflightTimeoutMilliseconds))
    {
        return QStringLiteral("ffmpeg could not be started: ") + process.errorString();
    }
    const bool finished{process.waitForFinished(kPreflightTimeoutMilliseconds)};
    if (!finished)
    {
        process.kill();
        process.waitForFinished();
    }
    QString errors{QString::fromUtf8(process.readAllStandardError())};
    if (!finished)
        errors += QStringLiteral("ffmpeg decode timed out");
    else if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != EXIT_SUCCESS)
        errors += QStringLiteral("ffmpeg decode failed with code %1").arg(process.exitCode());
    QFile output{outputPath};
    if (output.open(QIODevice::WriteOnly | QIODevice::Text))
    {
        QTextStream stream{&output};
        stream << "exit_code=" << process.exitCode() << "\n" << errors;
    }
    return errors;
}

ImageObservation inspectPaneImage(const QImage& source, const ImageObservation* baseline)
{
    const QImage image{source.convertToFormat(QImage::Format_RGB888)};
    ImageObservation result{};
    if (image.isNull())
        return result;
    std::size_t samples{};
    std::size_t dark{};
    std::size_t green{};
    std::size_t magenta{};
    std::size_t highFrequency{};
    double luma{};
    for (int y{}; y < image.height(); y += kPixelSampleStride)
    {
        for (int x{}; x < image.width(); x += kPixelSampleStride)
        {
            const QRgb pixel{image.pixel(x, y)};
            const double red{static_cast<double>(qRed(pixel))};
            const double greenValue{static_cast<double>(qGreen(pixel))};
            const double blue{static_cast<double>(qBlue(pixel))};
            const double pixelLuma{0.2126 * red + 0.7152 * greenValue + 0.0722 * blue};
            ++samples;
            dark += pixelLuma < kDarkPixelThreshold ? 1U : 0U;
            green += (greenValue > red * kColorDominance && greenValue > blue * kColorDominance) ? 1U : 0U;
            magenta += (red > greenValue * kColorDominance && blue > greenValue * kColorDominance
                && red + blue > 200.0) ? 1U : 0U;
            luma += pixelLuma;
            result.samples.push_back(pixel);
            if (x + kPixelSampleStride < image.width())
            {
                const QRgb right{image.pixel(x + kPixelSampleStride, y)};
                highFrequency += std::abs(qRed(pixel) - qRed(right)) + std::abs(qGreen(pixel) - qGreen(right))
                    + std::abs(qBlue(pixel) - qBlue(right)) > kHighFrequencyColorDifference ? 1U : 0U;
            }
            if (y + kPixelSampleStride < image.height())
            {
                const QRgb below{image.pixel(x, y + kPixelSampleStride)};
                highFrequency += std::abs(qRed(pixel) - qRed(below)) + std::abs(qGreen(pixel) - qGreen(below))
                    + std::abs(qBlue(pixel) - qBlue(below)) > kHighFrequencyColorDifference ? 1U : 0U;
            }
        }
    }
    const std::size_t sampledWidth{static_cast<std::size_t>((image.width() + kPixelSampleStride - 1) / kPixelSampleStride)};
    const std::size_t sampledHeight{static_cast<std::size_t>((image.height() + kPixelSampleStride - 1) / kPixelSampleStride)};
    const std::size_t edgeCount{sampledWidth * (sampledHeight - 1U) + (sampledWidth - 1U) * sampledHeight};
    result.darkFraction = static_cast<double>(dark) / static_cast<double>(samples);
    result.greenFraction = static_cast<double>(green) / static_cast<double>(samples);
    result.magentaFraction = static_cast<double>(magenta) / static_cast<double>(samples);
    result.highFrequencyFraction = edgeCount == 0U ? 0.0 : static_cast<double>(highFrequency) / static_cast<double>(edgeCount);
    result.meanLuma = luma / static_cast<double>(samples);
    if (baseline != nullptr && baseline->samples.size() == result.samples.size())
    {
        std::size_t changed{};
        for (std::size_t index{}; index < result.samples.size(); ++index)
        {
            const QRgb current{result.samples[index]};
            const QRgb prior{baseline->samples[index]};
            const int difference{std::abs(qRed(current) - qRed(prior)) + std::abs(qGreen(current) - qGreen(prior))
                + std::abs(qBlue(current) - qBlue(prior))};
            changed += difference > kHighFrequencyColorDifference ? 1U : 0U;
        }
        result.changeFraction = static_cast<double>(changed) / static_cast<double>(result.samples.size());
    }
    return result;
}

QRect paneRect(int index, const QSize& size, qreal dpr)
{
    const int column{index % 2};
    const int row{index / 2};
    const int halfWidth{size.width() / 2};
    const int topPixels{qRound(static_cast<qreal>(kPaneTopPixels) * dpr)};
    const int borderPixels{qRound(static_cast<qreal>(kPaneBorderPixels) * dpr)};
    const int contentHeight{size.height() - topPixels};
    const int halfHeight{contentHeight / 2};
    return {column * halfWidth + borderPixels, topPixels + row * halfHeight + borderPixels,
        halfWidth - 2 * borderPixels, halfHeight - 2 * borderPixels};
}

struct PanesMember
{
    friend auto panesMember(PanesMember);
};

template<auto Member>
struct ObservePanes
{
    friend auto panesMember(PanesMember) { return Member; }
};

template struct ObservePanes<&MultiPaneController::m_panes>;

VideoItem* videoItemAt(MultiPaneController& controller, int index)
{
    return (controller.*panesMember(PanesMember{}))[static_cast<std::size_t>(index)].m_item.data();
}

void runScenario(const RunScenario& scenario)
{
#if !defined(Q_OS_WIN)
    GTEST_SKIP() << "The real-window repro harness requires Windows D3D11";
#else
    qputenv("QT_QPA_PLATFORM", QByteArray{"windows"});
    qputenv("SDL_AUDIODRIVER", QByteArray{"dummy"});
    qputenv("QSG_RHI_BACKEND", QByteArray{"d3d11"});
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
    SystemFonts::preparePlatform();
    int argc{1};
    char appName[]{"mymedia_qt6_real_3min_tests"};
    char* argv[]{appName, nullptr};
    QGuiApplication application{argc, argv};
    const QString artifacts{artifactDirectory(scenario.name)};
    const QString mediaRoot{mediaDirectory()};
    const QString ffmpeg{QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE)};
    const int durationOverride{qEnvironmentVariableIntValue("MYMEDIA_ISOLATION_DURATION_SEC")};
    const int effectiveDuration{durationOverride > 0 ? durationOverride : scenario.durationSeconds};
    QFile report{QDir{artifacts}.filePath(QStringLiteral("run_report.txt"))};
    ASSERT_TRUE(report.open(QIODevice::WriteOnly | QIODevice::Text));
    QTextStream reportStream{&report};
    reportStream << "scenario=" << scenario.name << "\nduration_sec=" << effectiveDuration
        << "\nloop_single=" << (scenario.loopSingle ? 1 : 0) << "\nmedia_root=" << mediaRoot << "\n";
    QStringList mediaPaths{};
    for (const QString& name : scenario.mediaNames)
    {
        const QString path{QDir{mediaRoot}.filePath(name)};
        if (!QFileInfo::exists(path))
            GTEST_SKIP() << "Required media file is unavailable: " << path.toStdString();
        mediaPaths.append(path);
        const QString errors{runPreflight(ffmpeg, path, QDir{artifacts}.filePath(name + QStringLiteral(".decode.log")))};
        reportStream << "preflight=" << name << " errors=" << errors.size() << "\n";
        EXPECT_TRUE(errors.isEmpty()) << name.toStdString() << "\n" << errors.toStdString();
    }
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device is unavailable";
    QTemporaryDir configDirectory{};
    ASSERT_TRUE(configDirectory.isValid());
    AppConfigStore store{configDirectory.filePath(QStringLiteral("config"))};
    I18nManager i18n{nullptr};
    MultiPaneController controller{&store, &i18n, &host, false};
    const auto shutdown{qScopeGuard([&controller] { controller.shutdown(); })};
    controller.setLayoutCount(kPaneCount);
    if (scenario.loopSingle)
        controller.setLoopMode(kLoopSingle);
    controller.setAudioMixMode(static_cast<int>(mymedia::engine::AudioMixMode::FocusOnly));
    QQmlApplicationEngine engine{};
    QObject::connect(&engine, &QQmlApplicationEngine::warnings, &engine, [](const QList<QQmlError>& warnings) {
        for (const QQmlError& warning : warnings)
            std::cerr << "qml_warning=" << warning.toString().toStdString() << '\n';
    });
    engine.setInitialProperties({{QStringLiteral("visible"), false}, {QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine.loadFromModule("MyMedia.Player", "Main");
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().front())};
    ASSERT_NE(window, nullptr);
    window->resize(kWindowWidth, kWindowHeight);
    ASSERT_TRUE(host.configureWindow(window));
    controller.attachWindow(window);
    window->show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(window, kOpenTimeoutMilliseconds));
    QList<QUrl> urls{};
    for (const QString& path : mediaPaths)
        urls.append(QUrl::fromLocalFile(path));
    ASSERT_TRUE(controller.openFilesFromPane(0, urls));
    QElapsedTimer openTimer{};
    openTimer.start();
    while (!allPlaying(controller) && openTimer.elapsed() < kOpenTimeoutMilliseconds)
        pump(kPumpMilliseconds);
    ASSERT_TRUE(allPlaying(controller));
    if (!scenario.loopSingle && controller.playlistModel() != nullptr)
        controller.playlistModel()->clear();
    std::atomic<int> eofCount{};
    std::atomic<int> errorCount{};
    std::array<int, kPaneCount> paneEnds{};
    QObject eventContext{};
    for (int index{}; index < kPaneCount; ++index)
    {
        PaneObject* pane{controller.pane(index)};
        ASSERT_NE(pane, nullptr);
        QObject::connect(pane, &PaneObject::stateChanged, &eventContext, [pane, index, &paneEnds, &eofCount, &errorCount] {
            if (pane->stateName() == QStringLiteral("EndOfFile"))
            {
                ++paneEnds[index];
                eofCount.fetch_add(1, std::memory_order_relaxed);
            }
            if (pane->hasError())
                errorCount.fetch_add(1, std::memory_order_relaxed);
        });
    }
    pump(kWarmupMilliseconds);
    VideoItem::resetRenderTelemetry();
    VsyncScheduler::resetTelemetry();
    mymedia::engine::HwDeviceContext::resetLockTelemetry();
    const qulonglong baselineAudioUnderruns{controller.audioUnderrunCount()};
    const double baselineMemory{controller.workingSetMiB()};
    std::mutex swapMutex{};
    QElapsedTimer elapsed{};
    elapsed.start();
    QElapsedTimer swapClock{};
    std::vector<SwapSample> swaps{};
    bool captureActive{};
    int skipSwapAfterCapture{};
    const QMetaObject::Connection swapConnection{QObject::connect(window, &QQuickWindow::frameSwapped, window, [&] {
        std::lock_guard<std::mutex> lock{swapMutex};
        const double nowMs{static_cast<double>(elapsed.nsecsElapsed()) * kMillisecondsPerNanosecond};
        const double intervalMs{swapClock.isValid() ? static_cast<double>(swapClock.nsecsElapsed()) * kMillisecondsPerNanosecond : 0.0};
        swapClock.restart();
        if (captureActive)
        {
            swapClock.restart();
            return;
        }
        if (skipSwapAfterCapture)
        {
            --skipSwapAfterCapture;
            return;
        }
        if (intervalMs > 0.0)
            swaps.push_back({nowMs, intervalMs});
    }, Qt::DirectConnection)};
    std::vector<std::vector<PaneSample>> paneSamples(static_cast<std::size_t>(kPaneCount));
    std::array<ImageObservation, kPaneCount> baselines{};
    std::array<bool, kPaneCount> baselineValid{};
    std::vector<QString> imageFiles{};
    std::vector<double> captureDurations{};
    std::size_t imageAnomalies{};
    std::array<bool, kPaneCount> anomalyCaptured{};
    const std::size_t segmentCount{static_cast<std::size_t>((effectiveDuration + kSegmentSeconds - 1) / kSegmentSeconds)};
    uint64_t previousEpoch[kPaneCount]{};
    double previousPosition[kPaneCount]{};
    uint64_t baselineRendered[kPaneCount]{};
    for (int index{}; index < kPaneCount; ++index)
    {
        const std::optional<mymedia::engine::PlaybackSessionStats> stats{controller.paneSessionStats(index)};
        const VideoItem* item{videoItemAt(controller, index)};
        baselineRendered[index] = item == nullptr ? 0U : item->renderedFrames();
        previousEpoch[index] = stats ? stats->streamEpoch : 0U;
        previousPosition[index] = stats ? stats->masterClockSec : 0.0;
    }
    std::size_t cycleBoundaries{};
    std::function<void(int, bool)> captureAt;
    std::vector<std::future<bool>> imageWriters{};
    captureAt = [&](int second, bool followup) {
        {
            std::lock_guard<std::mutex> lock{swapMutex};
            captureActive = true;
        }
        QElapsedTimer captureClock{};
        captureClock.start();
        const QImage image{window->grabWindow()};
        captureDurations.push_back(static_cast<double>(captureClock.nsecsElapsed()) * kMillisecondsPerNanosecond);
        {
            std::lock_guard<std::mutex> lock{swapMutex};
            captureActive = false;
            skipSwapAfterCapture = kSwapSamplesToSkipAfterCapture;
        }
        ASSERT_FALSE(image.isNull());
        const qreal dpr{image.devicePixelRatio()};
        ASSERT_GT(dpr, 0.0);
        const QString suffix{followup ? QStringLiteral("_plus1s") : QString{}};
        const QString file{QDir{artifacts}.filePath(QStringLiteral("window_%1s%2.png").arg(second).arg(suffix))};
        // PNG encoding must never stall the GUI thread that drives playback;
        // the artifact is written from a dedicated writer thread.
        QImage encoded{image.copy()};
        imageWriters.emplace_back(std::async(std::launch::async,
            [encoded = std::move(encoded), file]() mutable {
                const bool saved{encoded.save(file)};
                encoded = {};
                return saved;
            }));
        imageFiles.push_back(file);
        std::array<ImageObservation, kPaneCount> observations{};
        for (int pane{}; pane < kPaneCount; ++pane)
        {
            const ImageObservation* baseline{baselineValid[pane] ? &baselines[pane] : nullptr};
            const QRect rect{paneRect(pane, image.size(), dpr)};
            ASSERT_FALSE(rect.isEmpty());
            ASSERT_TRUE(image.rect().contains(rect));
            const QImage paneImage{image.copy(rect)};
            ASSERT_FALSE(paneImage.isNull());
            observations[pane] = inspectPaneImage(paneImage, baseline);
            if (!baselineValid[pane])
            {
                baselines[pane] = observations[pane];
                baselineValid[pane] = true;
            }
            const ImageObservation& observation{observations[pane]};
            const bool suspicious{observation.darkFraction >= kBlackFrameFraction
                || observation.greenFraction >= kGreenAnomalyFraction
                || observation.magentaFraction >= kMagentaAnomalyFraction
                || observation.highFrequencyFraction >= kHighFrequencyAnomalyFraction
                || (observation.changeFraction >= kChangeAnomalyFraction
                    && observation.greenFraction + observation.magentaFraction >= 0.10)};
            imageAnomalies += suspicious ? 1U : 0U;
            reportStream << "pane_image=" << second << ",pane=" << pane << ",dark=" << observation.darkFraction
                << ",green=" << observation.greenFraction << ",magenta=" << observation.magentaFraction
                << ",hf_noise=" << observation.highFrequencyFraction << ",change=" << observation.changeFraction
                << ",suspicious=" << (suspicious ? 1 : 0) << '\n';
            if (suspicious && !anomalyCaptured[pane] && !followup)
            {
                anomalyCaptured[pane] = true;
                pump(kAnomalyFollowupDelayMilliseconds);
                captureAt(second + 1, true);
            }
        }
    };
    std::size_t nextScreenshot{};
    for (std::size_t segment{}; segment < segmentCount && elapsed.elapsed() < effectiveDuration * 1000; ++segment)
    {
        const int targetMs{std::min(effectiveDuration * 1000,
            static_cast<int>((segment + 1U) * static_cast<std::size_t>(kSegmentSeconds) * 1000U))};
        while (elapsed.elapsed() < targetMs)
            pump(kPumpMilliseconds);
        const double elapsedSeconds{static_cast<double>(elapsed.elapsed()) / kMillisecondsPerSecond};
        for (int index{}; index < kPaneCount; ++index)
        {
            const VideoItem* item{videoItemAt(controller, index)};
            const uint64_t rendered{item == nullptr ? 0U : item->renderedFrames() - baselineRendered[index]};
            // The old session is released before the asynchronous reopen completes.
            const std::optional<mymedia::engine::PlaybackSessionStats> statsOpt{controller.paneSessionStats(index)};
            const std::optional<mymedia::engine::HwDecodeTelemetry> hardwareOpt{controller.paneHardwareTelemetry(index)};
            if (!statsOpt || !hardwareOpt)
            {
                reportStream << "pane_empty=" << index << ",elapsed_sec=" << elapsedSeconds << ",rendered=" << rendered << '\n';
                continue;
            }
            const mymedia::engine::PlaybackSessionStats& stats{*statsOpt};
            const mymedia::engine::HwDecodeTelemetry& hardware{*hardwareOpt};
            reportStream << "pane_device=" << index << ",elapsed_sec=" << elapsedSeconds
                << ",gpu_zero_copy=" << (item && item->gpuZeroCopyActive()) << ",hw_frames=" << hardware.hwFramesDecoded
                << ",sw_frames=" << hardware.swFramesDecoded
                << ",activeOutputPath=" << outputPathName(hardware.activeOutputPath)
                << ",sharedRingFrames=" << hardware.sharedRingFrames << ",vpBlitFrames=" << hardware.vpBlitFrames
                << ",cpuReadbackFrames=" << hardware.cpuReadbackFrames
                << ",keyedMutexTimeouts=" << hardware.keyedMutexTimeouts
                << ",keyedMutexAbandoned=" << hardware.keyedMutexAbandoned
                << ",outstandingLeases=" << hardware.outstandingLeases
                << ",decodeTier=" << static_cast<int>(stats.decodeTier) << '\n';
            paneSamples[static_cast<std::size_t>(index)].push_back({elapsedSeconds, stats.decodedVideoFrames,
                stats.presentedVideoFrames, rendered, stats.droppedVideoFrames, stats.queuedPacketItems, stats.queuedPacketBytes,
                stats.queuedDurationUs, stats.masterClockSec, controller.workingSetMiB(), controller.runtimeHwSessions(),
                static_cast<int>(stats.decodeTier), hardware.sharedRingFrames, hardware.vpBlitFrames,
                hardware.cpuReadbackFrames, hardware.keyedMutexTimeouts, hardware.keyedMutexAbandoned,
                hardware.outstandingLeases, static_cast<int>(hardware.activeOutputPath)});
            if (stats.streamEpoch != previousEpoch[index] || stats.masterClockSec + 1.0 < previousPosition[index])
                ++cycleBoundaries;
            previousEpoch[index] = stats.streamEpoch;
            previousPosition[index] = stats.masterClockSec;
        }
        while (scenario.captureDuringPlayback && nextScreenshot < static_cast<std::size_t>(scenario.screenshotSeconds.size())
            && elapsed.elapsed() >= scenario.screenshotSeconds.at(static_cast<qsizetype>(nextScreenshot)) * 1000)
        {
            captureAt(scenario.screenshotSeconds.at(static_cast<qsizetype>(nextScreenshot)), false);
            ++nextScreenshot;
        }
    }
    if (!scenario.captureDuringPlayback)
        captureAt(effectiveDuration, false);
    QObject::disconnect(swapConnection);
    std::size_t savedCount{};
    for (std::size_t index{}; index < imageWriters.size(); ++index)
    {
        const bool saved{imageWriters[index].get()};
        EXPECT_TRUE(saved) << imageFiles[index].toStdString();
        if (saved)
            ++savedCount;
    }
    const std::size_t expectedCaptureCount{scenario.captureDuringPlayback
        ? static_cast<std::size_t>(scenario.screenshotSeconds.size()) : 1U};
    EXPECT_EQ(savedCount, expectedCaptureCount);
    std::vector<double> intervals{};
    {
        std::lock_guard<std::mutex> lock{swapMutex};
        intervals.reserve(swaps.size());
        for (const SwapSample& sample : swaps)
            intervals.push_back(sample.intervalMs);
    }
    const SwapSummary summary{summarize(intervals)};
    const VideoItem::RenderTelemetry renderTelemetry{VideoItem::renderTelemetry()};
    const VsyncScheduler::Telemetry schedulerTelemetry{VsyncScheduler::telemetry()};
    const mymedia::engine::HwDeviceContext::LockTelemetry lockTelemetry{mymedia::engine::HwDeviceContext::lockTelemetry()};
    const SwapSummary renderSummary{summarizeMicroseconds(renderTelemetry.renderUs)};
    const SwapSummary lockWaitSummary{summarizeMicroseconds(lockTelemetry.waitUs)};
    const SwapSummary lockHoldSummary{summarizeMicroseconds(lockTelemetry.holdUs)};
    reportStream << "swap_count=" << intervals.size() << " p50_ms=" << summary.p50 << " p95_ms=" << summary.p95
        << " p99_ms=" << summary.p99 << " max_ms=" << summary.maximum << " over50=" << summary.over50
        << " over100=" << summary.over100 << " over250=" << summary.over250 << '\n';
    QFile swapFile{QDir{artifacts}.filePath(QStringLiteral("swap_samples.csv"))};
    if (swapFile.open(QIODevice::WriteOnly | QIODevice::Text))
    {
        QTextStream swapStream{&swapFile};
        swapStream << "elapsed_ms,interval_ms\n";
        for (const SwapSample& sample : swaps)
            swapStream << sample.elapsedMs << ',' << sample.intervalMs << '\n';
        for (int segment{}; segment < effectiveDuration; segment += kSegmentSeconds)
        {
            std::vector<double> values{};
            for (const SwapSample& sample : swaps)
                if (sample.elapsedMs >= static_cast<double>(segment) * kMillisecondsPerSecond
                    && sample.elapsedMs < static_cast<double>(segment + kSegmentSeconds) * kMillisecondsPerSecond)
                    values.push_back(sample.intervalMs);
            const SwapSummary segmentSummary{summarize(values)};
            reportStream << "swap_segment=" << segment << '-' << std::min(segment + kSegmentSeconds, effectiveDuration)
                << "s count=" << values.size() << " p50_ms=" << segmentSummary.p50 << " p95_ms=" << segmentSummary.p95
                << " p99_ms=" << segmentSummary.p99 << " max_ms=" << segmentSummary.maximum << " over50=" << segmentSummary.over50
                << " over100=" << segmentSummary.over100 << " over250=" << segmentSummary.over250 << '\n';
        }
    }
    reportStream << "eof_events=" << eofCount.load() << " cycle_boundaries=" << cycleBoundaries << " state_errors=" << errorCount.load()
        << " image_anomalies=" << imageAnomalies << " audio_underruns=" << controller.audioUnderrunCount() - baselineAudioUnderruns
        << " memory_baseline_mib=" << baselineMemory << " memory_end_mib=" << controller.workingSetMiB()
        << " workingSetMiB=" << controller.workingSetMiB()
        << " degraded_sessions=" << controller.runtimeDegradedSessions()
        << " outstandingLeases=" << controller.outstandingLeases() << '\n';
    reportStream << "capture_count=" << savedCount << " capture_ms=";
    for (const double captureMs : captureDurations)
        reportStream << captureMs << ',';
    reportStream << "\nrender_ms_p99=" << renderSummary.p99 << " hw_lock_wait_ms_p95=" << lockWaitSummary.p95
        << " hw_lock_hold_ms_p95=" << lockHoldSummary.p95 << " render_samples=" << renderTelemetry.renderUs.size()
        << " vsync_samples=" << schedulerTelemetry.tickUs.size() << '\n';
    for (int index{}; index < kPaneCount; ++index)
    {
        const std::vector<PaneSample>& samples{paneSamples[static_cast<std::size_t>(index)]};
        const PaneSample last{samples.empty() ? PaneSample{} : samples.back()};
        const std::optional<mymedia::engine::PlaybackSessionStats> statsOpt{controller.paneSessionStats(index)};
        const std::optional<mymedia::engine::HwDecodeTelemetry> hardwareOpt{controller.paneHardwareTelemetry(index)};
        const mymedia::engine::PlaybackSessionStats stats{statsOpt ? *statsOpt : mymedia::engine::PlaybackSessionStats{}};
        const mymedia::engine::HwDecodeTelemetry hardware{hardwareOpt ? *hardwareOpt : mymedia::engine::HwDecodeTelemetry{}};
        const int playbackSeconds{scenario.loopSingle ? effectiveDuration : std::min(effectiveDuration, kStopMediaSeconds)};
        const uint64_t minimumFrames{static_cast<uint64_t>(playbackSeconds * kMinimumPlaybackFps)};
        EXPECT_GE(paneEnds[index], 1) << "pane=" << index;
        EXPECT_GE(stats.decodedVideoFrames, minimumFrames) << "pane=" << index;
        EXPECT_GE(stats.presentedVideoFrames, minimumFrames) << "pane=" << index;
        const VideoItem* paneItem{videoItemAt(controller, index)};
        ASSERT_NE(paneItem, nullptr);
        EXPECT_GE(paneItem->renderedFrames(), baselineRendered[index] + minimumFrames) << "pane=" << index;
        reportStream << "pane=" << index << " samples=" << samples.size() << " eof=" << paneEnds[index] << " decoded=" << last.decoded
            << " presented=" << last.presented << " rendered=" << last.rendered << " dropped=" << last.dropped
            << " fps=" << last.rendered / std::max(1.0, last.elapsedSec) << " queue_items=" << last.queuedItems
            << " queue_bytes=" << last.queuedBytes << " queue_duration_us=" << last.queuedDurationUs
            << " activeOutputPath=" << outputPathName(hardware.activeOutputPath)
            << " sharedRingFrames=" << hardware.sharedRingFrames << " vpBlitFrames=" << hardware.vpBlitFrames
            << " cpuReadbackFrames=" << hardware.cpuReadbackFrames
            << " keyedMutexTimeouts=" << hardware.keyedMutexTimeouts
            << " keyedMutexAbandoned=" << hardware.keyedMutexAbandoned
            << " outstandingLeases=" << hardware.outstandingLeases
            << " decodeTier=" << static_cast<int>(stats.decodeTier)
            << " degraded_sessions=" << controller.runtimeDegradedSessions()
            << " workingSetMiB=" << controller.workingSetMiB()
            << " hw_sessions=" << last.hwSessions << '\n';
        for (const PaneSample& sample : samples)
            reportStream << "pane_segment=" << index << ',' << sample.elapsedSec << ',' << sample.decoded << ',' << sample.presented
                << ',' << sample.rendered << ',' << sample.dropped << ',' << sample.queuedItems << ',' << sample.queuedBytes << ','
            << sample.queuedDurationUs << ',' << sample.clockSec << ',' << sample.workingSetMiB << ',' << sample.hwSessions
            << ',' << sample.decodeTier << '\n';
    }
    const uint32_t onlineLeases{controller.outstandingLeases()};
    reportStream.flush();
    EXPECT_EQ(errorCount.load(), 0);
    EXPECT_GE(eofCount.load(), kPaneCount);
    if (scenario.loopSingle)
        EXPECT_GE(cycleBoundaries, 1U);
    EXPECT_EQ(imageAnomalies, 0U);
    EXPECT_EQ(controller.audioUnderrunCount(), baselineAudioUnderruns);
    EXPECT_EQ(controller.runtimeDegradedSessions(), 0);
    std::cout << "artifact_report=" << QDir{artifacts}.filePath(QStringLiteral("run_report.txt")).toStdString() << '\n';
    std::cout << "swap_count=" << intervals.size() << " p50_ms=" << summary.p50 << " p95_ms=" << summary.p95 << " p99_ms=" << summary.p99
        << " max_ms=" << summary.maximum << " stalls_over_50ms=" << summary.over50 << " stalls_over_100ms=" << summary.over100
        << " stalls_over_250ms=" << summary.over250 << '\n';
    std::cout << "eof_events=" << eofCount.load() << " cycle_boundaries=" << cycleBoundaries << " image_anomalies=" << imageAnomalies
        << " state_errors=" << errorCount.load() << " audio_underruns=" << controller.audioUnderrunCount() - baselineAudioUnderruns << '\n';
    std::cout << "degraded_sessions=" << controller.runtimeDegradedSessions()
        << " workingSetMiB=" << controller.workingSetMiB()
        << " outstandingLeases=" << onlineLeases
        << " render_ms_p99=" << renderSummary.p99
        << " hw_lock_wait_ms_p95=" << lockWaitSummary.p95
        << " hw_lock_hold_ms_p95=" << lockHoldSummary.p95 << '\n';
    for (int index{}; index < kPaneCount; ++index)
    {
        const std::optional<mymedia::engine::PlaybackSessionStats> statsOpt{controller.paneSessionStats(index)};
        const std::optional<mymedia::engine::HwDecodeTelemetry> hardwareOpt{controller.paneHardwareTelemetry(index)};
        if (!statsOpt || !hardwareOpt)
        {
            std::cout << "pane=" << index << " missing_session\n";
            continue;
        }
        const mymedia::engine::PlaybackSessionStats& stats{*statsOpt};
        const mymedia::engine::HwDecodeTelemetry& telemetry{*hardwareOpt};
        const VideoItem* item{videoItemAt(controller, index)};
        std::cout << "pane=" << index << " decoded=" << stats.decodedVideoFrames << " presented=" << stats.presentedVideoFrames
            << " rendered=" << (item == nullptr ? 0U : item->renderedFrames() - baselineRendered[index]) << " dropped=" << stats.droppedVideoFrames
            << " hw_frames=" << telemetry.hwFramesDecoded << " sw_frames=" << telemetry.swFramesDecoded << " hw_state=" << static_cast<int>(telemetry.state)
            << " activeOutputPath=" << outputPathName(telemetry.activeOutputPath).toStdString()
            << " sharedRingFrames=" << telemetry.sharedRingFrames << " vpBlitFrames=" << telemetry.vpBlitFrames
            << " cpuReadbackFrames=" << telemetry.cpuReadbackFrames
            << " keyedMutexTimeouts=" << telemetry.keyedMutexTimeouts
            << " keyedMutexAbandoned=" << telemetry.keyedMutexAbandoned
            << " outstandingLeases=" << telemetry.outstandingLeases
            << " decodeTier=" << decodeTierName(stats.decodeTier).toStdString()
            << " degraded_sessions=" << controller.runtimeDegradedSessions()
            << " workingSetMiB=" << controller.workingSetMiB() << '\n';
    }
    controller.closeAllPanes();
    uint32_t leasesAfterClose{onlineLeases};
    const std::chrono::steady_clock::time_point closeDeadline{
        std::chrono::steady_clock::now() + kCloseTimeout};
    while (std::chrono::steady_clock::now() < closeDeadline)
    {
        leasesAfterClose = controller.outstandingLeases();
        if (leasesAfterClose == 0U && controller.runtimeActiveSessions() == 0)
            break;
        pump(kPumpMilliseconds);
    }
    std::cout << "outstandingLeasesAfterClose=" << leasesAfterClose
        << " activeSessionsAfterClose=" << controller.runtimeActiveSessions() << '\n';
    reportStream << "post_close_outstanding_leases=" << leasesAfterClose
        << " post_close_active_sessions=" << controller.runtimeActiveSessions() << '\n';
    reportStream.flush();
    EXPECT_EQ(reportStream.status(), QTextStream::Ok);
    EXPECT_EQ(leasesAfterClose, 0U);
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
    ASSERT_GE(intervals.size(), kMinimumFrameSamples);
#endif
}

RunScenario hevcLoopScenario()
{
    return {QStringLiteral("Hevc10BitLoop180s"), kHevcMediaNames, 180, true, true, {30, 60, 90, 115, 125, 135, 150, 180}};
}

RunScenario hevcStopScenario()
{
    return {QStringLiteral("Hevc10BitStopAtEnd135s"), kHevcMediaNames, 135, false, true, {30, 60, 90, 115, 125, 135}};
}

RunScenario h264LoopScenario()
{
    return {QStringLiteral("H2648BitZeroCopyLoop145s"), kH264MediaNames, 145, true, true, {30, 55, 70, 95, 120, 135, 145}};
}

RunScenario hevcNoGrabScenario()
{
    return {QStringLiteral("Hevc10BitLoopNoMidGrab145s"), kHevcMediaNames, 145, true, false, {}};
}

TEST(MultiVideoRealIsolation, Hevc10BitLoop180s)
{
    runScenario(hevcLoopScenario());
}

TEST(MultiVideoRealIsolation, Hevc10BitStopAtEnd135s)
{
    runScenario(hevcStopScenario());
}

TEST(MultiVideoRealIsolation, H2648BitZeroCopyLoop145s)
{
    runScenario(h264LoopScenario());
}

TEST(MultiVideoRealIsolation, Hevc10BitLoopNoMidGrab145s)
{
    runScenario(hevcNoGrabScenario());
}

struct AccuracySample
{
    QRgb gpuRgb{};
    double u{};
    double v{};
};

struct AccuracyMetrics
{
    double psnrDb{};
    double meanAbsError{};
    std::array<double, 3> meanSignedDelta{};
    std::size_t samples{};
};

double bilinearPlane(const uint8_t* data, int stride, int width, int height, double x, double y)
{
    if (!data || width <= 0 || height <= 0)
        return 0.0;
    const double clampedX{std::clamp(x, 0.0, static_cast<double>(width - 1))};
    const double clampedY{std::clamp(y, 0.0, static_cast<double>(height - 1))};
    const int x0{static_cast<int>(std::floor(clampedX))};
    const int y0{static_cast<int>(std::floor(clampedY))};
    const int x1{std::min(x0 + 1, width - 1)};
    const int y1{std::min(y0 + 1, height - 1)};
    const double fx{clampedX - static_cast<double>(x0)};
    const double fy{clampedY - static_cast<double>(y0)};
    const double row0{data[static_cast<qsizetype>(y0) * stride + x0] * (1.0 - fx)
        + data[static_cast<qsizetype>(y0) * stride + x1] * fx};
    const double row1{data[static_cast<qsizetype>(y1) * stride + x0] * (1.0 - fx)
        + data[static_cast<qsizetype>(y1) * stride + x1] * fx};
    return row0 * (1.0 - fy) + row1 * fy;
}

std::array<double, 3> referenceRgb(const mymedia::engine::VideoFrame& frame, const QMatrix4x4& matrix,
    double u, double v)
{
    const int width{frame.width};
    const int height{frame.height};
    const int chromaWidth{(width + 1) / 2};
    const int chromaHeight{(height + 1) / 2};
    const double luma{bilinearPlane(frame.data[0], frame.linesize[0], width, height,
        u * width - kAccuracyHalf, v * height - kAccuracyHalf) / kAccuracySampleUnitScale};
    const double cb{bilinearPlane(frame.data[1], frame.linesize[1], chromaWidth, chromaHeight,
        u * chromaWidth - kAccuracyHalf, v * chromaHeight - kAccuracyHalf) / kAccuracySampleUnitScale};
    const double cr{bilinearPlane(frame.data[2], frame.linesize[2], chromaWidth, chromaHeight,
        u * chromaWidth - kAccuracyHalf, v * chromaHeight - kAccuracyHalf) / kAccuracySampleUnitScale};
    const auto component{[&](int row) {
        const QVector4D coefficients{matrix.row(row)};
        const double value{static_cast<double>(coefficients.x()) * luma
            + static_cast<double>(coefficients.y()) * cb
            + static_cast<double>(coefficients.z()) * cr
            + static_cast<double>(coefficients.w())};
        return std::clamp(value, 0.0, 1.0) * kAccuracySampleUnitScale;
    }};
    return {component(0), component(1), component(2)};
}

AccuracyMetrics compareWithReference(const std::vector<AccuracySample>& samples,
    const mymedia::engine::VideoFrame& frame, double stepU, double stepV)
{
    const QMatrix4x4 matrix{VideoGeometry::yuvMatrix(true)};
    double sumSquared{};
    double sumAbs{};
    std::array<double, 3> sumDelta{};
    std::size_t accepted{};
    for (const AccuracySample& sample : samples)
    {
        const std::array<double, 3> expected{referenceRgb(frame, matrix, sample.u, sample.v)};
        const std::array<double, 3> left{referenceRgb(frame, matrix, sample.u - stepU, sample.v)};
        const std::array<double, 3> right{referenceRgb(frame, matrix, sample.u + stepU, sample.v)};
        const std::array<double, 3> top{referenceRgb(frame, matrix, sample.u, sample.v - stepV)};
        const std::array<double, 3> bottom{referenceRgb(frame, matrix, sample.u, sample.v + stepV)};
        double range{};
        for (std::size_t channel{}; channel < expected.size(); ++channel)
        {
            const double maximum{std::max({expected[channel], left[channel], right[channel], top[channel], bottom[channel]})};
            const double minimum{std::min({expected[channel], left[channel], right[channel], top[channel], bottom[channel]})};
            range = std::max(range, maximum - minimum);
        }
        // Skip high-frequency edges: texture filtering precision differences on
        // edges would dominate the shader color check.
        if (range > kAccuracyFlatRegionThreshold)
            continue;
        ++accepted;
        const std::array<double, 3> actual{static_cast<double>(qRed(sample.gpuRgb)),
            static_cast<double>(qGreen(sample.gpuRgb)), static_cast<double>(qBlue(sample.gpuRgb))};
        for (std::size_t channel{}; channel < expected.size(); ++channel)
        {
            const double delta{actual[channel] - expected[channel]};
            sumSquared += delta * delta;
            sumAbs += std::abs(delta);
            sumDelta[channel] += delta;
        }
    }
    AccuracyMetrics metrics{};
    metrics.samples = accepted;
    if (accepted == 0U)
        return metrics;
    const double channelCount{static_cast<double>(accepted * 3U)};
    const double mse{sumSquared / channelCount};
    metrics.psnrDb = mse > 0.0 ? kAccuracyDbFactor * std::log10(
        (kAccuracySampleUnitScale * kAccuracySampleUnitScale) / mse) : 99.0;
    metrics.meanAbsError = sumAbs / channelCount;
    for (std::size_t channel{}; channel < metrics.meanSignedDelta.size(); ++channel)
        metrics.meanSignedDelta[channel] = sumDelta[channel] / static_cast<double>(accepted);
    return metrics;
}

TEST(MultiVideoRealIsolation, P010GpuVsCpuSwsReferenceAccuracy)
{
#if !defined(Q_OS_WIN)
    GTEST_SKIP() << "The real-window repro harness requires Windows D3D11";
#else
    qputenv("QT_QPA_PLATFORM", QByteArray{"windows"});
    qputenv("SDL_AUDIODRIVER", QByteArray{"dummy"});
    qputenv("QSG_RHI_BACKEND", QByteArray{"d3d11"});
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
    SystemFonts::preparePlatform();
    int argc{1};
    char appName[]{"mymedia_qt6_real_3min_tests"};
    char* argv[]{appName, nullptr};
    QGuiApplication application{argc, argv};
    const QString artifacts{artifactDirectory(QStringLiteral("P010GpuVsCpuSwsReference"))};
    const QString mediaPath{QDir{mediaDirectory()}.filePath(kHevcMediaNames.front())};
    if (!QFileInfo::exists(mediaPath))
        GTEST_SKIP() << "Required media file is unavailable: " << mediaPath.toStdString();
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device is unavailable";
    QTemporaryDir configDirectory{};
    ASSERT_TRUE(configDirectory.isValid());
    AppConfigStore store{configDirectory.filePath(QStringLiteral("config"))};
    I18nManager i18n{nullptr};
    MultiPaneController controller{&store, &i18n, &host, false};
    const auto shutdown{qScopeGuard([&controller] { controller.shutdown(); })};
    controller.setLayoutCount(1);
    controller.setAudioMixMode(static_cast<int>(mymedia::engine::AudioMixMode::FocusOnly));
    QQmlApplicationEngine engine{};
    engine.setInitialProperties({{QStringLiteral("visible"), false},
        {QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine.loadFromModule("MyMedia.Player", "Main");
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().front())};
    ASSERT_NE(window, nullptr);
    window->resize(kAccuracyWindowWidth, kAccuracyWindowHeight);
    ASSERT_TRUE(host.configureWindow(window));
    controller.attachWindow(window);
    window->show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(window, kOpenTimeoutMilliseconds));
    ASSERT_TRUE(controller.openPane(0, mediaPath));
    bool p010Active{};
    const std::chrono::steady_clock::time_point warmupDeadline{
        std::chrono::steady_clock::now() + std::chrono::milliseconds{kAccuracyWarmupTimeoutMilliseconds}};
    while (std::chrono::steady_clock::now() < warmupDeadline)
    {
        pump(kPumpMilliseconds);
        const std::optional<mymedia::engine::PlaybackSessionStats> stats{controller.paneSessionStats(0)};
        const std::optional<mymedia::engine::HwDecodeTelemetry> hardware{controller.paneHardwareTelemetry(0)};
        const VideoItem* item{videoItemAt(controller, 0)};
        if (stats && hardware && item && stats->presentedVideoFrames > 20U
            && hardware->activeOutputPath == mymedia::engine::HwOutputPath::SharedP010
            && hardware->sharedRingFrames > 0U
            && item->renderedFrames() >= kAccuracyMinimumRenderedFrames && item->gpuZeroCopyActive())
        {
            p010Active = true;
            break;
        }
    }
    ASSERT_TRUE(p010Active) << "P010 shared-ring GPU rendering did not become active";
    pump(kAccuracySettleMilliseconds);
    controller.setPanePaused(0, true);
    const std::chrono::steady_clock::time_point pauseDeadline{
        std::chrono::steady_clock::now() + std::chrono::seconds{5}};
    while (!controller.paused() && std::chrono::steady_clock::now() < pauseDeadline)
        pump(kPumpMilliseconds);
    ASSERT_TRUE(controller.paused());
    pump(kAccuracySettleMilliseconds);
    const std::optional<mymedia::engine::PlaybackSessionStats> pausedStats{controller.paneSessionStats(0)};
    const std::optional<mymedia::engine::HwDecodeTelemetry> hwTelemetry{controller.paneHardwareTelemetry(0)};
    ASSERT_TRUE(pausedStats.has_value());
    ASSERT_TRUE(hwTelemetry.has_value());
    const double pauseClockSec{pausedStats->masterClockSec};
    VideoItem* const item{videoItemAt(controller, 0)};
    ASSERT_NE(item, nullptr);
    ASSERT_TRUE(item->hasFrame());
    const QImage image{window->grabWindow()};
    ASSERT_FALSE(image.isNull());
    ASSERT_TRUE(image.save(QDir{artifacts}.filePath(QStringLiteral("p010_gpu_paused.png"))));
    const qreal dpr{image.devicePixelRatio()};
    const QPointF itemOrigin{item->mapToScene(QPointF{0.0, 0.0}) * dpr};
    const QSize itemViewport{qRound(item->width() * dpr), qRound(item->height() * dpr)};
    const QRectF letterbox{VideoGeometry::letterbox(itemViewport, QSize{item->frameWidth(), item->frameHeight()})};
    ASSERT_FALSE(letterbox.isEmpty());
    const QPointF hudCenter{itemOrigin.x() + itemViewport.width() * kAccuracyHalf,
        itemOrigin.y() + (itemViewport.height() - kAccuracyControlBarPixels * dpr) * kAccuracyHalf};
    const QPointF controlBarTop{0.0, (kAccuracyWindowHeight - kAccuracyControlBarPixels) * dpr};
    const QPointF titleBarBottom{0.0, kAccuracyTitleBarPixels * dpr};
    std::vector<AccuracySample> samples{};
    samples.reserve(static_cast<std::size_t>(kAccuracySampleColumns * kAccuracySampleRows));
    for (int row{}; row < kAccuracySampleRows; ++row)
    {
        for (int column{}; column < kAccuracySampleColumns; ++column)
        {
            const double localU{kAccuracyEdgeMargin
                + (1.0 - 2.0 * kAccuracyEdgeMargin) * (static_cast<double>(column) + kAccuracyHalf)
                    / static_cast<double>(kAccuracySampleColumns)};
            const double localV{kAccuracyEdgeMargin
                + (1.0 - 2.0 * kAccuracyEdgeMargin) * (static_cast<double>(row) + kAccuracyHalf)
                    / static_cast<double>(kAccuracySampleRows)};
            const QPointF physical{itemOrigin.x() + letterbox.x() + localU * letterbox.width(),
                itemOrigin.y() + letterbox.y() + localV * letterbox.height()};
            const int px{static_cast<int>(std::floor(physical.x()))};
            const int py{static_cast<int>(std::floor(physical.y()))};
            if (px < 1 || py < 1 || px >= image.width() - 1 || py >= image.height() - 1)
                continue;
            if (physical.y() < titleBarBottom.y() || physical.y() >= controlBarTop.y())
                continue;
            const double exclusion{kAccuracyCenterExclusionPixels * dpr};
            if (std::abs(physical.x() - hudCenter.x()) <= exclusion
                && std::abs(physical.y() - hudCenter.y()) <= exclusion)
                continue;
            const double u{(physical.x() - (itemOrigin.x() + letterbox.x())) / letterbox.width()};
            const double v{(physical.y() - (itemOrigin.y() + letterbox.y())) / letterbox.height()};
            samples.push_back({image.pixel(px, py), u, v});
        }
    }
    ASSERT_GE(samples.size(), static_cast<std::size_t>(kAccuracyMinimumSamples));
    const double sampleStepU{(1.0 - 2.0 * kAccuracyEdgeMargin) / static_cast<double>(kAccuracySampleColumns)};
    const double sampleStepV{(1.0 - 2.0 * kAccuracyEdgeMargin) / static_cast<double>(kAccuracySampleRows)};

    mymedia::engine::EngineRuntimeConfig referenceConfig{};
    referenceConfig.hwDecodePreference = mymedia::engine::HwDecodePreference::Disabled;
    referenceConfig.enableSharedTextures = false;
    mymedia::engine::EngineRuntime referenceRuntime{referenceConfig};
    const std::shared_ptr<mymedia::engine::PlaybackSession> reference{referenceRuntime.createSession()};
    ASSERT_NE(reference, nullptr);
    ASSERT_TRUE(reference->open(mediaPath.toStdString()).ok());
    ASSERT_TRUE(reference->start().ok());
    pump(kAccuracySettleMilliseconds);
    const double seekTarget{std::max(0.0, pauseClockSec - kAccuracySeekLeadSeconds)};
    ASSERT_TRUE(reference->seek(seekTarget, mymedia::engine::SeekMode::Accurate).ok());
    AccuracyMetrics best{};
    double bestPts{};
    double scannedPts{};
    std::size_t candidates{};
    std::size_t cpuReferenceFrames{};
    const std::chrono::steady_clock::time_point scanDeadline{
        std::chrono::steady_clock::now() + std::chrono::milliseconds{kAccuracyScanTimeoutMilliseconds}};
    while (std::chrono::steady_clock::now() < scanDeadline)
    {
        const double nowSec{std::chrono::duration<double>{
            std::chrono::steady_clock::now().time_since_epoch()}.count()};
        const mymedia::engine::PolledVideoFrame polled{reference->pollDueFrame(nowSec)};
        if (polled.result == mymedia::engine::FramePollResult::FrameReady && !polled.hasGpuFrame()
            && polled.frame.valid())
        {
            EXPECT_EQ(polled.frame.format, mymedia::engine::PixelFormat::Yuv420p);
            ++cpuReferenceFrames;
            scannedPts = std::max(scannedPts, polled.frame.ptsSec);
            const AccuracyMetrics metrics{compareWithReference(samples, polled.frame, sampleStepU, sampleStepV)};
            ++candidates;
            if (metrics.psnrDb > best.psnrDb)
            {
                best = metrics;
                bestPts = polled.frame.ptsSec;
            }
            if (scannedPts > pauseClockSec + kAccuracyScanTailSeconds)
                break;
        }
        pump(kPumpMilliseconds);
    }
    QFile accuracyReport{QDir{artifacts}.filePath(QStringLiteral("p010_accuracy.txt"))};
    const bool reportOpened{accuracyReport.open(QIODevice::WriteOnly | QIODevice::Text)};
    ASSERT_TRUE(reportOpened);
    {
        QTextStream stream{&accuracyReport};
        stream << "activeOutputPath=" << outputPathName(hwTelemetry->activeOutputPath)
               << "\nsharedRingFrames=" << hwTelemetry->sharedRingFrames
               << "\ncpuReadbackFrames=" << hwTelemetry->cpuReadbackFrames
               << "\nkeyedMutexTimeouts=" << hwTelemetry->keyedMutexTimeouts
               << "\nkeyedMutexAbandoned=" << hwTelemetry->keyedMutexAbandoned
               << "\noutstandingLeases=" << hwTelemetry->outstandingLeases
               << "\npauseClockSec=" << pauseClockSec
               << "\nbestPtsSec=" << bestPts
               << "\ncandidates=" << candidates
               << "\ncpuReferenceFrames=" << cpuReferenceFrames
               << "\ngridSamples=" << samples.size()
               << "\nflatSamples=" << best.samples
               << "\npsnrDb=" << best.psnrDb
               << "\nmeanAbsError=" << best.meanAbsError
               << "\nmeanSignedDeltaR=" << best.meanSignedDelta[0]
               << "\nmeanSignedDeltaG=" << best.meanSignedDelta[1]
               << "\nmeanSignedDeltaB=" << best.meanSignedDelta[2] << '\n';
    }
    std::cout << "p010_accuracy activeOutputPath=" << outputPathName(hwTelemetry->activeOutputPath).toStdString()
              << " sharedRingFrames=" << hwTelemetry->sharedRingFrames
              << " cpuReadbackFrames=" << hwTelemetry->cpuReadbackFrames
              << " keyedMutexTimeouts=" << hwTelemetry->keyedMutexTimeouts
              << " keyedMutexAbandoned=" << hwTelemetry->keyedMutexAbandoned
              << " outstandingLeases=" << hwTelemetry->outstandingLeases
              << " pauseClockSec=" << pauseClockSec << " bestPtsSec=" << bestPts
              << " candidates=" << candidates << " gridSamples=" << samples.size()
              << " flatSamples=" << best.samples
              << " psnrDb=" << best.psnrDb << " meanAbsError=" << best.meanAbsError
              << " deltaR=" << best.meanSignedDelta[0] << " deltaG=" << best.meanSignedDelta[1]
              << " deltaB=" << best.meanSignedDelta[2] << std::endl;
    EXPECT_EQ(hwTelemetry->activeOutputPath, mymedia::engine::HwOutputPath::SharedP010);
    EXPECT_GT(hwTelemetry->sharedRingFrames, 0U);
    EXPECT_EQ(hwTelemetry->vpBlitFrames, 0U);
    EXPECT_LE(hwTelemetry->cpuReadbackFrames, std::max<uint64_t>(1U, hwTelemetry->sharedRingFrames / 10U));
    EXPECT_LE(hwTelemetry->outstandingLeases, mymedia::engine::kSharedSlotCount);
    ASSERT_GT(candidates, 0U);
    EXPECT_GE(best.samples, kAccuracyMinimumFlatSamples);
    EXPECT_GT(best.psnrDb, kAccuracyMinimumPsnrDb);
    EXPECT_LT(best.meanAbsError, kAccuracyMaximumMeanAbsError);
    for (const double delta : best.meanSignedDelta)
        EXPECT_LT(std::abs(delta), kAccuracyMaximumSignedChannelDelta);
    controller.closePane(0);
    bool leasesReleased{};
    const std::chrono::steady_clock::time_point releaseDeadline{
        std::chrono::steady_clock::now() + kCloseTimeout};
    while (std::chrono::steady_clock::now() < releaseDeadline)
    {
        pump(kPumpMilliseconds);
        if (controller.outstandingLeases() == 0U && controller.runtimeActiveSessions() == 0)
        {
            leasesReleased = true;
            break;
        }
    }
    EXPECT_TRUE(leasesReleased) << controller.outstandingLeases();
    QTextStream closeStream{&accuracyReport};
    closeStream << "post_close_outstanding_leases=" << controller.outstandingLeases()
                << " post_close_active_sessions=" << controller.runtimeActiveSessions() << '\n';
    closeStream.flush();
    EXPECT_EQ(closeStream.status(), QTextStream::Ok);
#endif
}
} // namespace
