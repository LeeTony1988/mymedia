#include "host_d3d11.h"
#include "multi_pane_controller.h"
#include "pane_object.h"
#include "video_item.h"
#include "vsync_scheduler.h"
#include "hw_device_context.h"
#include <QElapsedTimer>
#include <QEventLoop>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QProcess>
#include <QTimer>
#include <QUrl>
#include <QTest>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <gtest/gtest.h>
#include <QtQml/QQmlExtensionPlugin>
#include "app_config_store.h"
#include "i18n_manager.h"
#include "system_fonts.h"

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)

namespace
{
using mymedia::engine::HwDecodeState;
using mymedia::engine::PlaybackSession;

constexpr int kWindowWidth{1920};
constexpr int kWindowHeight{1080};
constexpr int kSourceWidth{1920};
constexpr int kSourceHeight{1080};
constexpr int kSource4kWidth{3840};
constexpr int kSource4kHeight{2160};
constexpr int kSourceRate{30};
constexpr int kSourceRate60{60};
constexpr int kSourceDurationSeconds{25};
constexpr int kWarmupMs{2000};
constexpr int kWatchdogIntervalMs{10};
constexpr int kDefaultSampleMs{8000};
constexpr int kOpenTimeoutMs{15000};
constexpr int kPumpSliceMs{20};
constexpr std::size_t kMinimumSamples{10U};
constexpr double kStableFrameRateFactor{0.95};
constexpr double kMaxSilentDropRatio{0.02};
constexpr double kFrameSwapP99Limit30Ms{42.0};
constexpr double kFrameSwapP99Limit60Ms{26.0};
constexpr uint64_t kMaxDropped60{2U};
constexpr double kTenBitRenderP95LimitMs{1.0};
constexpr double kBaselineReadbackP95Ms{7.37};
constexpr double kReadbackImprovementFactor{0.8};
constexpr double kStallMs{50.0};
constexpr double kLongStallMs{100.0};
constexpr double kMicrosPerMs{1000.0};
constexpr double kNanosPerMs{1.0e6};
constexpr int kForceSoftware{2};
constexpr int kMinimumMediaBytes{1024};
constexpr int kEncodeTimeoutMs{75000};
constexpr int kSuccess{0};
constexpr int kFourPanes{4};
constexpr int kFivePanes{5};
constexpr int kNinePanes{9};

struct Scenario
{
    QString name{};
    int paneCount{};
    QString mediaName{};
    bool forceSoftware{};
    bool opengl{};
    int sourceRate{kSourceRate};
    int sourceWidth{kSourceWidth};
    int sourceHeight{kSourceHeight};
    bool fastPreset{};
};

struct SwapSamples
{
    std::mutex m_mutex{};
    QElapsedTimer m_clock{};
    std::vector<double> m_intervals{};
};

struct Summary
{
    double p50{};
    double p95{};
    double p99{};
    double maximum{};
    std::size_t over50{};
    std::size_t over100{};
};

double percentile(std::vector<double> values, double fraction)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const double index{fraction * static_cast<double>(values.size() - 1U)};
    const std::size_t lower{static_cast<std::size_t>(std::floor(index))};
    const std::size_t upper{std::min(values.size() - 1U, lower + 1U)};
    const double weight{index - static_cast<double>(lower)};
    return values[lower] + (values[upper] - values[lower]) * weight;
}

Summary summarize(const std::vector<double>& values)
{
    Summary result{};
    if (values.empty())
        return result;
    result.p50 = percentile(values, 0.50);
    result.p95 = percentile(values, 0.95);
    result.p99 = percentile(values, 0.99);
    result.maximum = *std::max_element(values.cbegin(), values.cend());
    result.over50 = static_cast<std::size_t>(std::count_if(values.cbegin(), values.cend(), [](double value) { return value > kStallMs; }));
    result.over100 = static_cast<std::size_t>(std::count_if(values.cbegin(), values.cend(), [](double value) { return value > kLongStallMs; }));
    return result;
}

void pump(int durationMs)
{
    QEventLoop loop{};
    QTimer::singleShot(durationMs, &loop, &QEventLoop::quit);
    loop.exec();
}

bool allPlaying(const MultiPaneController& controller, int count)
{
    for (int index{}; index < count; ++index)
    {
        const PaneObject* pane{controller.pane(index)};
        if (!pane || !pane->playing() || !pane->hasMedia() || !pane->hasVideo())
            return false;
    }
    return true;
}

QString mediaPath(const QTemporaryDir& directory, const QString& name)
{
    const QByteArray configured{qgetenv("MYMEDIA_JANK_MEDIA_DIR")};
    if (!configured.isEmpty())
        return QDir{QString::fromUtf8(configured)}.filePath(name);
    return directory.filePath(name);
}

bool generateMedia(const QString& executable, const QString& path, bool tenBit, bool sixtyFps,
    int width, int height, bool fastPreset)
{
    if (QFileInfo::exists(path) && QFileInfo{path}.size() > kMinimumMediaBytes)
        return true;
    const QString rate{QString::number(sixtyFps ? kSourceRate60 : kSourceRate)};
    QStringList arguments{
        QStringLiteral("-nostdin"), QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
        QStringLiteral("testsrc2=size=%1x%2:rate=%3").arg(width).arg(height).arg(rate),
        QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=640"),
        QStringLiteral("-t"), QString::number(kSourceDurationSeconds), QStringLiteral("-pix_fmt"),
        tenBit ? QStringLiteral("yuv420p10le") : QStringLiteral("yuv420p"),
        QStringLiteral("-c:v"), QStringLiteral("libx264"),
        QStringLiteral("-preset"), fastPreset ? QStringLiteral("fast") : QStringLiteral("medium"),
        QStringLiteral("-crf"), tenBit ? QStringLiteral("22") : QStringLiteral("20"),
        QStringLiteral("-profile:v"), tenBit ? QStringLiteral("high10") : QStringLiteral("high"),
        QStringLiteral("-c:a"), QStringLiteral("aac"), QStringLiteral("-b:a"), QStringLiteral("160k"),
        QStringLiteral("-y"), path};
    QProcess process{};
    process.start(executable, arguments);
    if (!process.waitForFinished(kEncodeTimeoutMs))
    {
        process.kill();
        process.waitForFinished();
        return false;
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == kSuccess && QFileInfo{path}.size() > kMinimumMediaBytes;
}

QString probeMedia(const QString& ffprobe, const QString& path)
{
    QProcess process{};
    process.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("v:0"),
        QStringLiteral("-show_entries"), QStringLiteral("stream=codec_name,width,height,pix_fmt,r_frame_rate"),
        QStringLiteral("-of"), QStringLiteral("default=noprint_wrappers=1"), path});
    if (!process.waitForFinished(kOpenTimeoutMs))
        return QStringLiteral("ffprobe_timeout");
    return QString::fromUtf8(process.readAllStandardOutput()).simplified();
}

QString stateName(HwDecodeState state)
{
    switch (state)
    {
    case HwDecodeState::HwActive:
        return QStringLiteral("HwActive");
    case HwDecodeState::SwFallbackActive:
        return QStringLiteral("SwFallbackActive");
    default:
        return QStringLiteral("SwOnly");
    }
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

Summary printTiming(const QString& label, const std::vector<std::int64_t>& samples)
{
    std::vector<double> values{};
    values.reserve(samples.size());
    for (const std::int64_t sample : samples)
        values.push_back(static_cast<double>(sample) / kMicrosPerMs);
    const Summary summary{summarize(values)};
    std::cout << label.toStdString() << " count=" << values.size() << " p50_ms=" << summary.p50
              << " p95_ms=" << summary.p95 << " p99_ms=" << summary.p99 << " max_ms=" << summary.maximum << std::endl;
    return summary;
}

Scenario selectScenario()
{
    const QString selected{QString::fromUtf8(qgetenv("MYMEDIA_JANK_SCENARIO")).trimmed().toLower()};
    if (selected == QStringLiteral("4") || selected == QStringLiteral("four"))
        return {QStringLiteral("4x1080p30"), kFourPanes, QStringLiteral("jank_1080p30_h264.mp4"), false, false, kSourceRate};
    if (selected == QStringLiteral("10bit") || selected == QStringLiteral("hevc"))
        return {QStringLiteral("5x1080p30_10bit"), kFivePanes, QStringLiteral("jank_1080p30_10bit_hevc.mp4"), false, false, kSourceRate};
    if (selected == QStringLiteral("4k") || selected == QStringLiteral("5x4k30"))
        return {QStringLiteral("5x4k30"), kFivePanes, QStringLiteral("jank_4k30_h264.mp4"), false, false, kSourceRate,
            kSource4kWidth, kSource4kHeight, true};
    if (selected == QStringLiteral("sw") || selected == QStringLiteral("force-sw"))
        return {QStringLiteral("5x1080p30_force_sw"), kFivePanes, QStringLiteral("jank_1080p30_h264.mp4"), true, false, kSourceRate};
    if (selected == QStringLiteral("opengl"))
        return {QStringLiteral("5x1080p30_opengl_readback"), kFivePanes, QStringLiteral("jank_1080p30_h264.mp4"), false, true, kSourceRate};
    if (selected == QStringLiteral("60") || selected == QStringLiteral("60fps"))
        return {QStringLiteral("5x1080p60"), kFivePanes, QStringLiteral("jank_1080p60_h264.mp4"), false, false, kSourceRate60};
    return {QStringLiteral("5x1080p30"), kFivePanes, QStringLiteral("jank_1080p30_h264.mp4"), false, false, kSourceRate};
}

TEST(MultiVideoPlaybackJank, RedBaseline)
{
#if !defined(Q_OS_WIN)
    GTEST_SKIP() << "The jank harness requires the Windows D3D11 presentation path";
#else
    const Scenario scenario{selectScenario()};
    qputenv("QT_QPA_PLATFORM", QByteArray{"windows"});
    qputenv("SDL_AUDIODRIVER", QByteArray{"dummy"});
    qputenv("QSG_RHI_BACKEND", scenario.opengl ? QByteArray{"opengl"} : QByteArray{"d3d11"});
    QQuickWindow::setGraphicsApi(scenario.opengl ? QSGRendererInterface::OpenGL : QSGRendererInterface::Direct3D11);
    SystemFonts::preparePlatform();
    int argc{1};
    char appName[]{"mymedia_qt6_jank_tests"};
    char* argv[]{appName, nullptr};
    QGuiApplication application{argc, argv};

    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString ffmpeg{QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE)};
    const QString ffprobe{QFileInfo{ffmpeg}.dir().filePath(QStringLiteral("ffprobe.exe"))};
    if (!QFileInfo{ffprobe}.isExecutable())
        GTEST_SKIP() << "ffprobe unavailable: " << ffprobe.toStdString();
    const bool tenBit{scenario.mediaName.contains(QStringLiteral("10bit"))};
    const bool sixty{scenario.sourceRate == kSourceRate60};
    const QString path{mediaPath(directory, scenario.mediaName)};
    if (!qgetenv("MYMEDIA_JANK_MEDIA_DIR").isEmpty() && !QFileInfo{path}.isFile())
        GTEST_SKIP() << "External media unavailable: " << path.toStdString();
    ASSERT_TRUE(generateMedia(ffmpeg, path, tenBit, sixty, scenario.sourceWidth, scenario.sourceHeight, scenario.fastPreset))
        << path.toStdString();
    const QString media{probeMedia(ffprobe, path)};
    std::cout << "media_probe=" << media.toStdString() << std::endl;
    const QStringList fields{media.split(' ')};
    ASSERT_TRUE(fields.contains(QStringLiteral("width=%1").arg(scenario.sourceWidth)));
    ASSERT_TRUE(fields.contains(QStringLiteral("height=%1").arg(scenario.sourceHeight)));
    ASSERT_TRUE(fields.contains(QStringLiteral("r_frame_rate=%1/1").arg(scenario.sourceRate)));
    ASSERT_TRUE(fields.contains(tenBit ? QStringLiteral("pix_fmt=yuv420p10le") : QStringLiteral("pix_fmt=yuv420p")));

    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    AppConfigStore store{directory.filePath(QStringLiteral("config"))};
    I18nManager i18n{nullptr};
    MultiPaneController controller{&store, &i18n, &host, false};
    QQmlApplicationEngine engine{};
    const auto shutdown{qScopeGuard([&controller] { controller.shutdown(); })};
    controller.setLayoutCount(scenario.paneCount == kFourPanes ? kFourPanes : kNinePanes);
    controller.setAudioMixMode(static_cast<int>(mymedia::engine::AudioMixMode::FocusOnly));
    if (scenario.forceSoftware)
        controller.setAllPanesHwDecodePreference(kForceSoftware);
    engine.setInitialProperties({{QStringLiteral("visible"), false},
        {QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine.loadFromModule("MyMedia.Player", "Main");
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().front())};
    ASSERT_NE(window, nullptr);
    window->resize(kWindowWidth, kWindowHeight);
    if (!scenario.opengl)
        ASSERT_TRUE(host.configureWindow(window));
    controller.attachWindow(window);
    window->show();
    EXPECT_TRUE(QTest::qWaitForWindowExposed(window, kOpenTimeoutMs));

    QList<QUrl> urls{};
    for (int index{}; index < scenario.paneCount; ++index)
        urls.append(QUrl::fromLocalFile(path));
    ASSERT_TRUE(controller.openFilesFromPane(0, urls));
    QElapsedTimer openTimer{};
    openTimer.start();
    while (!allPlaying(controller, scenario.paneCount) && openTimer.elapsed() < kOpenTimeoutMs)
        pump(kPumpSliceMs);
    ASSERT_TRUE(allPlaying(controller, scenario.paneCount));
    QList<VideoItem*> videoItems{};
    const auto& panes{controller.*panesMember(PanesMember{})};
    for (int index{}; index < scenario.paneCount; ++index)
    {
        VideoItem* item{panes.at(static_cast<std::size_t>(index)).m_item.data()};
        ASSERT_NE(item, nullptr);
        ASSERT_TRUE(item->isVisible());
        videoItems.append(item);
    }

    pump(kWarmupMs);
    EXPECT_TRUE(VideoItem::renderTelemetry().renderUs.empty());
    EXPECT_TRUE(VsyncScheduler::telemetry().tickUs.empty());
    const mymedia::engine::HwDeviceContext::LockTelemetry warmupLocks{mymedia::engine::HwDeviceContext::lockTelemetry()};
    EXPECT_TRUE(warmupLocks.waitUs.empty());
    EXPECT_TRUE(warmupLocks.holdUs.empty());
    const qulonglong audioUnderrunBaseline{controller.audioUnderrunCount()};

    struct PaneBaseline
    {
        uint64_t decoded{};
        uint64_t presented{};
        uint64_t rendered{};
        uint64_t dropped{};
    };
    std::vector<PaneBaseline> before{};
    before.reserve(static_cast<std::size_t>(scenario.paneCount));
    for (int index{}; index < scenario.paneCount; ++index)
    {
        const std::optional<mymedia::engine::PlaybackSessionStats> stats{controller.paneSessionStats(index)};
        ASSERT_TRUE(stats.has_value());
        before.push_back({stats->decodedVideoFrames, stats->presentedVideoFrames,
            videoItems.at(index)->renderedFrames(), stats->droppedVideoFrames});
    }

    const auto stopTelemetry{qScopeGuard([] {
        mymedia::engine::HwDeviceContext::resetLockTelemetry(false);
        VsyncScheduler::resetTelemetry(false);
        VideoItem::resetRenderTelemetry(false);
    })};
    VideoItem::resetRenderTelemetry();
    VsyncScheduler::resetTelemetry();
    mymedia::engine::HwDeviceContext::resetLockTelemetry();
    auto swaps{std::make_shared<SwapSamples>()};
    std::vector<double> watchdogMs{};
    QElapsedTimer elapsed{};
    QElapsedTimer watchdogClock{};
    elapsed.start();
    watchdogClock.start();
    // Timestamp the actual swaps, independently of GUI event delivery latency.
    const QMetaObject::Connection swapConnection{QObject::connect(window, &QQuickWindow::frameSwapped, window, [swaps] {
        std::lock_guard lock{swaps->m_mutex};
        if (swaps->m_clock.isValid())
            swaps->m_intervals.push_back(static_cast<double>(swaps->m_clock.nsecsElapsed()) / kNanosPerMs);
        swaps->m_clock.start();
    }, Qt::DirectConnection)};
    QTimer watchdog{};
    watchdog.setInterval(kWatchdogIntervalMs);
    QObject::connect(&watchdog, &QTimer::timeout, &watchdog, [&] {
        const qint64 elapsedNs{watchdogClock.nsecsElapsed()};
        watchdogClock.restart();
        watchdogMs.push_back(static_cast<double>(elapsedNs) / kNanosPerMs);
    });
    watchdog.start();
    const int sampleMs{qEnvironmentVariableIntValue("MYMEDIA_JANK_SAMPLE_MS") > 0
        ? qEnvironmentVariableIntValue("MYMEDIA_JANK_SAMPLE_MS") : kDefaultSampleMs};
    while (elapsed.elapsed() < sampleMs)
        pump(kPumpSliceMs);
    const double elapsedSec{std::chrono::duration<double>{elapsed.durationElapsed()}.count()};
    watchdog.stop();
    QObject::disconnect(swapConnection);
    std::vector<double> frameSwapMs{};
    {
        std::lock_guard lock{swaps->m_mutex};
        frameSwapMs.swap(swaps->m_intervals);
    }
    const Summary frameSummary{summarize(frameSwapMs)};
    const Summary watchdogSummary{summarize(watchdogMs)};
    const VideoItem::RenderTelemetry renderTelemetry{VideoItem::renderTelemetry()};
    const VsyncScheduler::Telemetry schedulerTelemetry{VsyncScheduler::telemetry()};
    const mymedia::engine::HwDeviceContext::LockTelemetry lockTelemetry{mymedia::engine::HwDeviceContext::lockTelemetry()};
    const qulonglong audioUnderruns{controller.audioUnderrunCount()};
    ASSERT_GE(audioUnderruns, audioUnderrunBaseline);
    const qulonglong audioUnderrunDelta{audioUnderruns - audioUnderrunBaseline};
    std::cout << "scenario=" << scenario.name.toStdString() << " sample_ms=" << sampleMs
              << " frame_swapped_count=" << frameSwapMs.size() << " frame_swapped_p50_ms=" << frameSummary.p50
              << " frame_swapped_p95_ms=" << frameSummary.p95 << " frame_swapped_p99_ms=" << frameSummary.p99
              << " frame_swapped_max_ms=" << frameSummary.maximum << " stalls_over_50ms=" << frameSummary.over50
              << " stalls_over_100ms=" << frameSummary.over100 << std::endl;
    std::cout << "watchdog_count=" << watchdogMs.size() << " watchdog_p95_ms=" << watchdogSummary.p95
              << " watchdog_p99_ms=" << watchdogSummary.p99 << " watchdog_max_ms=" << watchdogSummary.maximum << std::endl;
    printTiming(QStringLiteral("synchronize"), renderTelemetry.synchronizeUs);
    printTiming(QStringLiteral("snapshot_capture"), renderTelemetry.snapshotCaptureUs);
    const Summary readback{printTiming(QStringLiteral("decoder_readback"), lockTelemetry.readbackUs)};
    const Summary render{printTiming(QStringLiteral("render"), renderTelemetry.renderUs)};
    printTiming(QStringLiteral("vsync_tick"), schedulerTelemetry.tickUs);
    printTiming(QStringLiteral("hw_lock_wait"), lockTelemetry.waitUs);
    printTiming(QStringLiteral("hw_lock_hold"), lockTelemetry.holdUs);
    EXPECT_GE(renderTelemetry.renderUs.size(), kMinimumSamples);
    EXPECT_GE(schedulerTelemetry.tickUs.size(), kMinimumSamples);
    std::cout << "audio_underruns_delta=" << audioUnderrunDelta << std::endl;

    for (int index{}; index < scenario.paneCount; ++index)
    {
        const std::optional<mymedia::engine::PlaybackSessionStats> statsOpt{controller.paneSessionStats(index)};
        const std::optional<mymedia::engine::HwDecodeTelemetry> telemetryOpt{controller.paneHardwareTelemetry(index)};
        ASSERT_TRUE(statsOpt.has_value());
        ASSERT_TRUE(telemetryOpt.has_value());
        const mymedia::engine::PlaybackSessionStats& stats{*statsOpt};
        const mymedia::engine::HwDecodeTelemetry& telemetry{*telemetryOpt};
        SCOPED_TRACE(index);
        const VideoItem* item{videoItems.at(index)};
        const PaneBaseline& baseline{before.at(static_cast<std::size_t>(index))};
        const quint64 rendered{item->renderedFrames() - baseline.rendered};
        const uint64_t presented{stats.presentedVideoFrames - baseline.presented};
        const uint64_t decoded{stats.decodedVideoFrames - baseline.decoded};
        const uint64_t dropped{stats.droppedVideoFrames - baseline.dropped};
        const double renderedFps{static_cast<double>(rendered) / elapsedSec};
        const double silentDropRatio{presented == 0U ? 0.0
            : static_cast<double>(presented > rendered ? presented - rendered : 0U) / static_cast<double>(presented)};
        EXPECT_EQ(stats.decodeTier, mymedia::engine::DecodeTier::Full);
        EXPECT_GT(presented, 0U);
        if (sixty)
            EXPECT_LE(dropped, kMaxDropped60);
        if (scenario.forceSoftware)
            EXPECT_EQ(telemetry.state, HwDecodeState::SwOnly);
        if (scenario.opengl)
        {
            EXPECT_EQ(item->rhiBackendName(), QStringLiteral("OpenGL"));
            EXPECT_EQ(dropped, 0U);
        }
        std::cout << "pane=" << index << " decoded=" << decoded << " presented=" << presented
                  << " rendered=" << rendered << " dropped=" << dropped << " rendered_fps=" << renderedFps
                  << " silent_drop_ratio=" << silentDropRatio << " decode_tier=" << controller.pane(index)->decodeTierName().toStdString()
                  << " hw_state=" << stateName(telemetry.state).toStdString() << " hw_frames=" << telemetry.hwFramesDecoded
                  << " sw_frames=" << telemetry.swFramesDecoded << " fallback_reason=" << telemetry.fallbackReason
                  << " zeroCopyFrames=" << telemetry.zeroCopyFrames
                  << " cpuReadbackFrames=" << telemetry.cpuReadbackFrames
                  << " outstandingLeases=" << telemetry.outstandingLeases
                  << " gpu_zero_copy=" << (item->gpuZeroCopyActive() ? 1 : 0)
                  << " rhi_backend=" << item->rhiBackendName().toStdString()
                  << " audio_underruns_delta=" << audioUnderrunDelta
                  << " audio_callback_p99_us=" << controller.audioCallbackP99Us()
                  << " working_set_mib=" << controller.workingSetMiB() << std::endl;
        if (!scenario.opengl && !scenario.forceSoftware && telemetry.state == HwDecodeState::HwActive)
        {
            EXPECT_GT(telemetry.zeroCopyFrames, 0U);
            EXPECT_EQ(telemetry.cpuReadbackFrames, 0U);
            EXPECT_TRUE(item->gpuZeroCopyActive());
        }
        EXPECT_GE(renderedFps, kStableFrameRateFactor * static_cast<double>(scenario.sourceRate));
        EXPECT_LE(silentDropRatio, kMaxSilentDropRatio);
    }
    if (tenBit)
    {
        EXPECT_LT(render.p95, kTenBitRenderP95LimitMs);
        if (controller.runtimeHwSessions() == 0)
        {
            EXPECT_TRUE(lockTelemetry.waitUs.empty());
            EXPECT_TRUE(lockTelemetry.holdUs.empty());
        }
    }
    if (scenario.opengl)
    {
        EXPECT_GE(lockTelemetry.waitUs.size(), kMinimumSamples);
        EXPECT_GE(lockTelemetry.holdUs.size(), kMinimumSamples);
        EXPECT_GE(lockTelemetry.readbackUs.size(), kMinimumSamples);
        EXPECT_LE(readback.p95, kBaselineReadbackP95Ms * kReadbackImprovementFactor);
    }
    EXPECT_EQ(audioUnderrunDelta, 0U);
    EXPECT_LE(frameSummary.p99, sixty ? kFrameSwapP99Limit60Ms : kFrameSwapP99Limit30Ms);
    EXPECT_EQ(frameSummary.over50, 0U);
    EXPECT_EQ(frameSummary.over100, 0U);
    EXPECT_GE(frameSwapMs.size(), kMinimumSamples);
    if (!scenario.opengl && !scenario.forceSoftware && !tenBit)
        EXPECT_GT(controller.runtimeHwSessions(), 0);
    if (!scenario.opengl && !scenario.forceSoftware && qgetenv("MYMEDIA_JANK_MEDIA_DIR").isEmpty())
    {
        EXPECT_TRUE(renderTelemetry.snapshotCaptureUs.empty());
        const QImage image{window->grabWindow()};
        ASSERT_FALSE(image.isNull());
        constexpr double kProbeX{0.3};
        constexpr double kProbeY{0.35};
        constexpr int kMinimumColorSpread{80};
        for (const VideoItem* item : videoItems)
        {
            const QPointF point{item->mapToScene({kProbeX * item->width(), kProbeY * item->height()})};
            const QColor pixel{image.pixelColor((point * image.devicePixelRatio()).toPoint())};
            EXPECT_GT(std::max({pixel.red(), pixel.green(), pixel.blue()})
                - std::min({pixel.red(), pixel.green(), pixel.blue()}), kMinimumColorSpread);
        }
    }
    for (int index{}; index < scenario.paneCount; ++index)
        controller.closePane(index);
    QElapsedTimer closeTimer{};
    closeTimer.start();
    while (controller.outstandingLeases() && closeTimer.elapsed() < kOpenTimeoutMs)
        pump(kPumpSliceMs);
    std::cout << "post_close_outstandingLeases=" << controller.outstandingLeases() << std::endl;
    EXPECT_EQ(controller.outstandingLeases(), 0U);
#endif
}
} // namespace
