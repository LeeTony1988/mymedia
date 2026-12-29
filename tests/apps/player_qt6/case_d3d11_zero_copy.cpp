#include "host_d3d11.h"
#include "integration/stage_b_media.h"
#include "video_item.h"
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <gtest/gtest.h>
#include <limits>

#if defined(Q_OS_WIN)
#include "qt_test_helper.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImage>
#include <QProcess>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QTest>
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#endif

namespace
{
using namespace mymedia::engine;
constexpr uint32_t kExpectedPoolSize{26U};
constexpr uint32_t kExpectedCap{64U};
constexpr uint32_t kDpbRefFrames{16U};
constexpr uint32_t kReorderFrames{4U};
constexpr uint32_t kDisplayInFlight{2U};
constexpr uint32_t kDeferredRelease{2U};
constexpr uint32_t kSurfaceMargin{2U};

TEST(D3D11ZeroCopyTest, SurfacePoolSizeFormulaMatchesDesignContract)
{
    EXPECT_EQ(kDefaultDpbRefFrames, kDpbRefFrames);
    EXPECT_EQ(kDefaultReorderFrames, kReorderFrames);
    EXPECT_EQ(kDefaultDisplayInFlight, kDisplayInFlight);
    EXPECT_EQ(kDefaultDeferredRelease, kDeferredRelease);
    EXPECT_EQ(kDefaultSurfaceMargin, kSurfaceMargin);
    EXPECT_EQ(computeHwSurfacePoolSize(), kExpectedPoolSize);
    EXPECT_EQ(kMaxHwSurfacePoolSize, kExpectedCap);
    EXPECT_EQ(computeHwSurfacePoolSize(kExpectedCap), kExpectedCap);
    EXPECT_EQ(computeHwSurfacePoolSize(std::numeric_limits<uint32_t>::max()), kExpectedCap);
    std::cout << "[D3D11] pool=" << computeHwSurfacePoolSize() << " cap=" << kMaxHwSurfacePoolSize << std::endl;
}

#if defined(Q_OS_WIN)
using Microsoft::WRL::ComPtr;
using stage_b::Session;
using stage_b::kWidth;
using stage_b::kHeight;
constexpr int kClipSeconds{2};
constexpr int kEncodeTimeoutMs{30000};
constexpr int kWarmupMs{5000};
constexpr int kFourRouteMs{1600};
constexpr int kPollMs{8};
constexpr int kRequiredSwaps{2};
constexpr quint64 kMinimumFrames{5U};
// Keep the complete video inside the client area on high-DPI desktops.
constexpr int kWindowWidth{960};
constexpr int kWindowHeight{540};
constexpr std::size_t kGridSide{2U};
constexpr std::size_t kRouteCount{kGridSide * kGridSide};
constexpr int kExpectedCodedHeight{1088};
constexpr int kBottomRows{2};
constexpr int kGreenDominance{40};
constexpr int kColorTolerance{45};
constexpr int kBottomChannelTolerance{12};
constexpr int kResumePlaybackMs{650};
constexpr int kFullRed{255};

EngineRuntimeConfig hostConfig(bool enableP010 = true)
{
    EngineRuntimeConfig config{};
    config.hwDecodePreference = HwDecodePreference::PreferD3D11VA;
    config.enableZeroCopy = true;
    config.enableZeroCopyP010 = enableP010;
    return config;
}

void initializeHost(HostD3D11Device& host, EngineRuntime& runtime)
{
    ASSERT_TRUE(host.initialize());
    ASSERT_TRUE(host.isValid());
    ASSERT_NE(host.nativeDevice(), nullptr);
    ASSERT_NE(host.nativeContext(), nullptr);
    ASSERT_NE(host.adapterLuid(), 0U);
    ComPtr<ID3D10Multithread> multithread{};
    ASSERT_EQ(static_cast<ID3D11Device*>(host.nativeDevice())->QueryInterface(IID_PPV_ARGS(&multithread)), S_OK);
    ASSERT_EQ(multithread->GetMultithreadProtected(), TRUE);
    runtime.configureHostD3D11Device(host.nativeDevice(), host.nativeContext(), host.adapterLuid());
    std::cout << "[D3D11] adapter=" << host.adapterName().toStdString() << " multithread=1" << std::endl;
}

void start(Session& session, EngineRuntime& runtime, const std::string& path)
{
    session = runtime.createSession();
    ASSERT_NE(session, nullptr);
    const mymedia::base::Status opened{session->open(path)};
    ASSERT_TRUE(opened.ok()) << opened.message;
    const mymedia::base::Status started{session->start()};
    ASSERT_TRUE(started.ok()) << started.message;
}

PolledVideoFrame nextFrame(const Session& session)
{
    const stage_b::Clock::time_point deadline{stage_b::Clock::now() + std::chrono::milliseconds{kWarmupMs}};
    do
    {
        PolledVideoFrame frame{session->pollDueFrame(stage_b::nowSec())};
        if (frame.result != FramePollResult::NoChange || !session->status().ok())
            return frame;
        std::this_thread::sleep_for(stage_b::kPollInterval);
    } while (stage_b::Clock::now() < deadline);
    return {};
}

void checkClosed(const EngineRuntime& runtime)
{
    const EngineRuntimeStats stats{runtime.stats()};
    std::cout << "[D3D11] closed leases=" << stats.outstandingLeases << " activeHw=" << stats.activeHwSessions << std::endl;
    EXPECT_EQ(stats.outstandingLeases, 0U);
    EXPECT_EQ(stats.activeHwSessions, 0U);
}

HwDecodeTelemetry telemetry(const Session& session)
{
    const HwDecodeTelemetry hw{session->hwDecodeTelemetry()};
    std::cout << " state=" << static_cast<int>(hw.state) << " path=" << static_cast<int>(hw.activeOutputPath)
              << " pool=" << hw.configuredPoolSize << " hw=" << hw.hwFramesDecoded << " sw=" << hw.swFramesDecoded
              << " zeroCopy=" << hw.zeroCopyFrames << " cpuReadback=" << hw.cpuReadbackFrames
              << " leases=" << hw.outstandingLeases << " reason=" << hw.fallbackReason << std::endl;
    EXPECT_TRUE(session->status().ok()) << session->status().message;
    EXPECT_EQ(hw.cpuReadbackFrames, 0U);
    return hw;
}

void checkNv12(const Session& session)
{
    const HwDecodeTelemetry hw{telemetry(session)};
    EXPECT_EQ(hw.state, HwDecodeState::HwActive);
    EXPECT_GE(hw.configuredPoolSize, kExpectedPoolSize);
    EXPECT_GT(hw.zeroCopyFrames, 0U);
    EXPECT_EQ(hw.activeOutputPath, HwOutputPath::ZeroCopyNv12);
}

TEST(D3D11ZeroCopyTest, SameHostDeviceOutputsNativeTextureArrayWithoutCpuReadback)
{
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    Session session{};
    ASSERT_NO_FATAL_FAILURE(start(session, runtime, stage_b::samplePath()));
    PolledVideoFrame held{};
    for (quint64 index{}; index < kMinimumFrames; ++index)
    {
        held = nextFrame(session);
        ASSERT_EQ(held.result, FramePollResult::FrameReady) << session->status().message;
        const GpuVideoFrame& gpu{held.gpuFrame};
        ASSERT_TRUE(gpu.valid());
        EXPECT_EQ(gpu.kind, GpuFrameKind::NativeD3D11Texture);
        EXPECT_NE(gpu.nativeTexture, nullptr);
        EXPECT_NE(gpu.frameLease, nullptr);
        EXPECT_GE(gpu.arraySize, kExpectedPoolSize);
        EXPECT_LT(gpu.arraySlice, gpu.arraySize);
        ID3D11Texture2D* texture{static_cast<ID3D11Texture2D*>(gpu.nativeTexture)};
        ComPtr<ID3D11Device> owner{};
        texture->GetDevice(&owner);
        EXPECT_EQ(owner.Get(), host.nativeDevice());
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        EXPECT_NE(desc.BindFlags & D3D11_BIND_DECODER, 0U);
        EXPECT_NE(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE, 0U);
        EXPECT_EQ(desc.Format, DXGI_FORMAT_NV12);
        EXPECT_EQ(gpu.arraySize, desc.ArraySize);
        EXPECT_EQ(gpu.codedWidth, static_cast<int>(desc.Width));
        EXPECT_EQ(gpu.codedHeight, static_cast<int>(desc.Height));
        EXPECT_EQ(gpu.codedWidth, kWidth);
        EXPECT_EQ(gpu.codedHeight, kExpectedCodedHeight);
        EXPECT_EQ(gpu.width, kWidth);
        EXPECT_EQ(gpu.height, kHeight);
        std::cout << "[D3D11] coded=" << gpu.codedWidth << 'x' << gpu.codedHeight
                  << " arraySize=" << gpu.arraySize << " slice=" << gpu.arraySlice
                  << " device=" << owner.Get() << " host=" << host.nativeDevice() << std::endl;
    }
    std::cout << "[D3D11] H264 held=" << runtime.stats().outstandingLeases;
    checkNv12(session);
    EXPECT_GE(runtime.stats().outstandingLeases, 1U);
    held = {};
    session->close();
    checkClosed(runtime);
}

void generateClip(const QString& path, bool main10)
{
    const QString ffmpeg{QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE)};
    const QString mediaDir{qEnvironmentVariable("MYMEDIA_REAL_MEDIA_DIR",
        QStringLiteral("D:/learnspace/git/xmediaplayer/test/media"))};
    const QString source{QDir{mediaDir}.filePath(QStringLiteral("Audio_Video_Sync_29,97_HEVC_1080p-by_PhotoJoseph.mov"))};
    QStringList arguments{QStringLiteral("-nostdin"), QStringLiteral("-v"), QStringLiteral("error")};
    // Some local libx265 builds silently convert 10-bit inputs to Main (8-bit).
    if (main10 && QFileInfo::exists(source))
    {
        arguments << QStringLiteral("-i") << source << QStringLiteral("-map") << QStringLiteral("0:v:0")
                  << QStringLiteral("-c:v") << QStringLiteral("copy");
    }
    else
    {
        const QString red{QStringLiteral("color=c=red:size=%1x%2:rate=%3").arg(kWidth).arg(kHeight).arg(stage_b::kFps)};
        arguments << QStringLiteral("-f") << QStringLiteral("lavfi") << QStringLiteral("-i") << red
                  << QStringLiteral("-c:v") << (main10 ? QStringLiteral("libx265") : QStringLiteral("libx264"))
                  << QStringLiteral("-preset") << QStringLiteral("ultrafast") << QStringLiteral("-pix_fmt")
                  << (main10 ? QStringLiteral("yuv420p10le") : QStringLiteral("yuv420p"));
    }
    arguments << QStringLiteral("-an") << QStringLiteral("-t") << QString::number(kClipSeconds) << path;
    QProcess process{};
    process.start(ffmpeg, arguments);
    ASSERT_TRUE(process.waitForFinished(kEncodeTimeoutMs)) << process.errorString().toStdString();
    ASSERT_EQ(process.exitStatus(), QProcess::NormalExit);
    ASSERT_EQ(process.exitCode(), EXIT_SUCCESS) << process.readAllStandardError().toStdString();
    if (!main10)
        return;
    process.start(QFileInfo{ffmpeg}.dir().filePath(QStringLiteral("ffprobe.exe")),
        {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("v:0"),
         QStringLiteral("-show_entries"), QStringLiteral("stream=codec_name,profile,pix_fmt"),
         QStringLiteral("-of"), QStringLiteral("default=noprint_wrappers=1"), path});
    ASSERT_TRUE(process.waitForFinished(kEncodeTimeoutMs)) << process.errorString().toStdString();
    ASSERT_EQ(process.exitCode(), EXIT_SUCCESS) << process.readAllStandardError().toStdString();
    const QByteArray probe{process.readAllStandardOutput()};
    std::cout << "[D3D11] " << probe.simplified().toStdString() << std::endl;
    ASSERT_TRUE(probe.contains("codec_name=hevc") && probe.contains("profile=Main 10") && probe.contains("pix_fmt=yuv420p10le"))
        << "Need a Main10-capable libx265 or the HEVC fixture in MYMEDIA_REAL_MEDIA_DIR";
}

void playMain10(HostD3D11Device& host, const std::string& path, bool enabled, bool supported)
{
    EngineRuntime runtime{hostConfig(enabled)};
    runtime.configureHostD3D11Device(host.nativeDevice(), host.nativeContext(), host.adapterLuid());
    Session session{};
    ASSERT_NO_FATAL_FAILURE(start(session, runtime, path));
    PolledVideoFrame frame{nextFrame(session)};
    std::cout << "[D3D11] P010 supported=" << supported << " enabled=" << enabled;
    const HwDecodeTelemetry hw{telemetry(session)};
    EXPECT_EQ(frame.result, FramePollResult::FrameReady);
    if (enabled && (supported || frame.hasGpuFrame()))
    {
        EXPECT_TRUE(frame.hasGpuFrame());
        EXPECT_EQ(frame.gpuFrame.nativeFormat, NativePixelFormat::P010);
        EXPECT_EQ(hw.state, HwDecodeState::HwActive);
        EXPECT_EQ(hw.activeOutputPath, HwOutputPath::ZeroCopyP010);
        EXPECT_GT(hw.zeroCopyFrames, 0U);
    }
    else
    {
        EXPECT_EQ(hw.state, HwDecodeState::SwFallbackActive);
        EXPECT_EQ(hw.activeOutputPath, HwOutputPath::Software);
        EXPECT_EQ(hw.zeroCopyFrames, 0U);
        EXPECT_GT(hw.swFramesDecoded, 0U);
        EXPECT_FALSE(frame.hasGpuFrame());
        EXPECT_FALSE(frame.frame.gpuFrame.valid());
        EXPECT_TRUE(frame.frame.valid());
        EXPECT_NE(frame.frame.data.front(), nullptr);
    }
    frame = {};
    session->close();
    checkClosed(runtime);
}

TEST(D3D11ZeroCopyTest, P010DisabledFallsBackCleanlyToSoftwareWithoutDualTrackCopy)
{
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("main10.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, true));
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    ComPtr<ID3D11VideoDevice> video{};
    ASSERT_EQ(static_cast<ID3D11Device*>(host.nativeDevice())->QueryInterface(IID_PPV_ARGS(&video)), S_OK);
    BOOL supported{};
    ASSERT_EQ(video->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10, DXGI_FORMAT_P010, &supported), S_OK);
    for (const bool enabled : {true, false})
    {
        SCOPED_TRACE(enabled);
        playMain10(host, path.toStdString(), enabled, supported == TRUE);
    }
}

bool hasDesktopD3D11()
{
    // Leave offscreen application initialization to the shared Qt test helper.
    if (qgetenv("QT_QPA_PLATFORM") == "offscreen")
        return false;
    if (!QCoreApplication::instance() && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "windows");
    return ensureGuiApplication() && QGuiApplication::platformName() != QStringLiteral("offscreen")
        && QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11;
}

void showWindow(HostD3D11Device& host, QQuickWindow& window)
{
    ASSERT_TRUE(host.configureWindow(&window));
    window.resize(kWindowWidth, kWindowHeight);
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window, kWarmupMs));
    ASSERT_EQ(window.size(), QSize(kWindowWidth, kWindowHeight));
    ASSERT_EQ(window.rendererInterface()->graphicsApi(), QSGRendererInterface::Direct3D11);
}

void waitForSwaps(QQuickWindow& window)
{
    int swaps{};
    QObject receiver{};
    QObject::connect(&window, &QQuickWindow::frameSwapped, &receiver, [&swaps] { ++swaps; }, Qt::QueuedConnection);
    QElapsedTimer timer{};
    timer.start();
    while (timer.elapsed() < kWarmupMs && swaps < kRequiredSwaps)
    {
        window.update();
        QTest::qWait(kPollMs);
    }
    std::cout << "[D3D11] swaps=" << swaps << std::endl;
    EXPECT_GE(swaps, kRequiredSwaps);
}

void checkRed(const QImage& image, const char* phase)
{
    SCOPED_TRACE(phase);
    ASSERT_FALSE(image.isNull());
    ASSERT_GE(image.height(), kBottomRows);
    ASSERT_EQ(image.size(), QSize(kWidth, kHeight));
    const int xCenter{image.width() / 2};
    const QRgb center{image.pixel(xCenter, image.height() / 2)};
    const auto red = [](QRgb pixel) {
        return qRed(pixel) >= kFullRed - kColorTolerance && qGreen(pixel) <= kColorTolerance && qBlue(pixel) <= kColorTolerance;
    };
    EXPECT_TRUE(red(center));
    std::cout << "[D3D11] " << phase << " size=" << image.width() << 'x' << image.height()
              << " center=" << qRed(center) << ',' << qGreen(center) << ',' << qBlue(center);
    for (int row{image.height() - kBottomRows}; row < image.height(); ++row)
    {
        int greenPixels{};
        int unexpected{};
        for (int x{}; x < image.width(); ++x)
        {
            const QRgb pixel{image.pixel(x, row)};
            if (qGreen(pixel) > qRed(pixel) + kGreenDominance && qGreen(pixel) > qBlue(pixel) + kGreenDominance)
                ++greenPixels;
            if (!red(pixel))
                ++unexpected;
        }
        const QRgb bottom{image.pixel(xCenter, row)};
        const int deltaRed{std::abs(qRed(bottom) - qRed(center))};
        const int deltaGreen{std::abs(qGreen(bottom) - qGreen(center))};
        const int deltaBlue{std::abs(qBlue(bottom) - qBlue(center))};
        std::cout << " row" << row << '=' << qRed(bottom) << ',' << qGreen(bottom) << ',' << qBlue(bottom)
                  << " deltaRGB=" << deltaRed << ',' << deltaGreen << ',' << deltaBlue
                  << " green=" << greenPixels;
        EXPECT_LE(deltaRed, kBottomChannelTolerance) << row;
        EXPECT_LE(deltaGreen, kBottomChannelTolerance) << row;
        EXPECT_LE(deltaBlue, kBottomChannelTolerance) << row;
        EXPECT_EQ(greenPixels, 0) << row;
        EXPECT_EQ(unexpected, 0) << row;
    }
    std::cout << std::endl;
}

TEST(D3D11ZeroCopyTest, ZeroCopyRender1080pCropHasNoBottomGreenEdgeAndPausedSnapshotReleasesLease)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("red.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, false));
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    QQuickWindow window{};
    VideoItem item{window.contentItem()};
    item.setSize(QSizeF{kWindowWidth, kWindowHeight});
    ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
    // Match one physical pixel per source pixel when sampling the chroma boundary.
    const QSize logicalSize{QSize{kWidth, kHeight} / window.devicePixelRatio()};
    window.resize(logicalSize);
    item.setSize(logicalSize);
    Session session{};
    ASSERT_NO_FATAL_FAILURE(start(session, runtime, path.toStdString()));
    QElapsedTimer timer{};
    timer.start();
    quint64 submitted{};
    std::weak_ptr<const void> lastLease{};
    while (timer.elapsed() < kWarmupMs && (submitted < kMinimumFrames || item.renderedFrames() < kMinimumFrames
                                           || !item.gpuZeroCopyActive()))
    {
        const PolledVideoFrame frame{session->pollDueFrame(stage_b::nowSec())};
        if (frame.result == FramePollResult::FrameReady)
        {
            ASSERT_TRUE(frame.hasGpuFrame());
            EXPECT_EQ(frame.gpuFrame.width, kWidth);
            EXPECT_EQ(frame.gpuFrame.height, kHeight);
            EXPECT_EQ(frame.gpuFrame.codedWidth, kWidth);
            EXPECT_EQ(frame.gpuFrame.codedHeight, kExpectedCodedHeight);
            lastLease = frame.gpuFrame.frameLease;
            item.onVideoFrame(frame.frame);
            ++submitted;
        }
        QTest::qWait(kPollMs);
    }
    std::cout << "[D3D11] submitted=" << submitted << " rendered=" << item.renderedFrames();
    checkNv12(session);
    EXPECT_TRUE(item.gpuZeroCopyActive());
    EXPECT_GE(item.renderedFrames(), kMinimumFrames);
    EXPECT_GE(submitted, kMinimumFrames);
    checkRed(window.grabWindow(), "playing");
    EXPECT_FALSE(lastLease.expired());
    const uint32_t before{runtime.stats().outstandingLeases};
    EXPECT_GT(before, 0U);
    item.setPausedSnapshot(true);
    ASSERT_TRUE(session->pause().ok());
    waitForSwaps(window);
    const uint32_t paused{runtime.stats().outstandingLeases};
    const PlaybackSessionStats stats{session->stats()};
    std::cout << "[D3D11] beforePause=" << before << " afterPause=" << paused
              << " snapshot=" << static_cast<bool>(item.pausedFrame().slot) << " itemLease=" << item.hasGpuLease()
              << " lastLeaseExpired=" << lastLease.expired()
              << " decoded=" << stats.decodedVideoFrames << " presented=" << stats.presentedVideoFrames
              << " dropped=" << stats.droppedVideoFrames << std::endl;
    EXPECT_TRUE(item.pausedFrame().slot);
    EXPECT_FALSE(item.hasGpuLease());
    EXPECT_TRUE(lastLease.expired());
    EXPECT_EQ(paused, 0U);
    checkRed(window.grabWindow(), "paused");

    const PlaybackSessionStats beforeResume{session->stats()};
    const quint64 renderedBeforeResume{item.renderedFrames()};
    item.setPausedSnapshot(false);
    const mymedia::base::Status resumeStatus{session->resume()};
    ASSERT_TRUE(resumeStatus.ok()) << resumeStatus.message;
    timer.restart();
    while (timer.elapsed() < kResumePlaybackMs)
    {
        const PolledVideoFrame frame{session->pollDueFrame(stage_b::nowSec())};
        if (frame.result == FramePollResult::FrameReady)
        {
            EXPECT_TRUE(frame.hasGpuFrame());
            EXPECT_EQ(frame.frame.epoch, beforeResume.streamEpoch);
            item.onVideoFrame(frame.frame);
        }
        QTest::qWait(kPollMs);
    }
    const PlaybackSessionStats resumed{session->stats()};
    std::cout << "[D3D11] resume_ms=" << timer.elapsed() << " afterResumeLeases=" << runtime.stats().outstandingLeases
              << " epoch=" << beforeResume.streamEpoch << "->" << resumed.streamEpoch
              << " presented=" << beforeResume.presentedVideoFrames << "->" << resumed.presentedVideoFrames
              << " rendered=" << renderedBeforeResume << "->" << item.renderedFrames()
              << " decoded=" << resumed.decodedVideoFrames << " dropped=" << resumed.droppedVideoFrames;
    checkNv12(session);
    EXPECT_GT(resumed.presentedVideoFrames, beforeResume.presentedVideoFrames);
    EXPECT_EQ(resumed.streamEpoch, beforeResume.streamEpoch);
    EXPECT_GT(item.renderedFrames(), renderedBeforeResume);
    EXPECT_TRUE(item.gpuZeroCopyActive());
    session->close();
    item.clear();
    waitForSwaps(window);
    checkClosed(runtime);
}

TEST(D3D11ZeroCopyTest, FourRouteZeroCopy1080pAndCloseReleasesAllLeases)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    QQuickWindow window{};
    std::array<std::unique_ptr<VideoItem>, kRouteCount> items{};
    std::array<Session, kRouteCount> sessions{};
    constexpr int kTileWidth{kWindowWidth / kGridSide};
    constexpr int kTileHeight{kWindowHeight / kGridSide};
    for (std::size_t index{}; index < kRouteCount; ++index)
    {
        items[index] = std::make_unique<VideoItem>(window.contentItem());
        items[index]->setSize(QSizeF{kTileWidth, kTileHeight});
        items[index]->setX((index % kGridSide) * kTileWidth);
        items[index]->setY((index / kGridSide) * kTileHeight);
    }
    ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
    ASSERT_NO_FATAL_FAILURE(stage_b::openRoutes(runtime, sessions));
    ASSERT_NO_FATAL_FAILURE(stage_b::startRoutes(sessions));
    QElapsedTimer timer{};
    timer.start();
    while (timer.elapsed() < kFourRouteMs)
    {
        const double now{stage_b::nowSec()};
        for (std::size_t index{}; index < kRouteCount; ++index)
        {
            const PolledVideoFrame frame{sessions[index]->pollDueFrame(now)};
            if (frame.result == FramePollResult::FrameReady)
                items[index]->onVideoFrame(frame.frame);
        }
        QTest::qWait(kPollMs);
    }
    std::cout << "[D3D11] four routes elapsed_ms=" << timer.elapsed() << std::endl;
    EXPECT_EQ(runtime.stats().activeHwSessions, kRouteCount);
    for (std::size_t index{}; index < kRouteCount; ++index)
    {
        SCOPED_TRACE(index);
        std::cout << "[D3D11] route=" << index << " rendered=" << items[index]->renderedFrames();
        checkNv12(sessions[index]);
        EXPECT_TRUE(items[index]->gpuZeroCopyActive());
        EXPECT_GE(items[index]->renderedFrames(), kMinimumFrames);
    }
    for (const Session& session : sessions)
        session->close();
    for (const std::unique_ptr<VideoItem>& item : items)
        item->clear();
    waitForSwaps(window);
    checkClosed(runtime);
}
#endif
} // namespace
