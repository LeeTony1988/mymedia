#include "d3d11_frame_importer.h"
#include "host_d3d11.h"
#include "multi_pane_controller.h"
#include "pane_object.h"
#include "player_keys.h"
#include "integration/stage_b_media.h"
#include "video_item.h"
#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <gtest/gtest.h>
#include <limits>

#if defined(Q_OS_WIN)
#include "qt_test_helper.h"
#include <QDir>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImage>
#include <QProcess>
#include <QQuickGraphicsDevice>
#include <QQuickItemGrabResult>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <d3d11_1.h>
#include "d3d11_adapter.h"
#include "d3d11_diagnostics.h"
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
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
    constexpr uint32_t kExpectedMinimumDpb{8U};
    constexpr uint32_t kExpectedDpbMargin{4U};
    constexpr uint32_t kExpectedSharedSlots{12U};
    EXPECT_EQ(kMinDecodeDpbPoolSize, kExpectedMinimumDpb);
    EXPECT_EQ(kDecodeDpbSafetyMargin, kExpectedDpbMargin);
    EXPECT_EQ(kSharedOutputPoolSize, kExpectedSharedSlots);
    EXPECT_EQ(computeCopyOutDpbPoolSize(kDpbRefFrames), kDpbRefFrames + kExpectedDpbMargin);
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
constexpr int kSeekRouteCount{4};
constexpr int kSeekIterations{6};
constexpr int kSeekThrottleWaitMs{60};
constexpr int kSeekSettleWaitMs{120};
constexpr int kMediaSearchDepth{8};

QString locateSeekMedia()
{
    const QString fileName{QStringLiteral("jank_1080p30_h264.mp4")};
    QStringList candidates{};
    const QString configured{qEnvironmentVariable("MYMEDIA_D3D11_SEEK_MEDIA")};
    if (!configured.isEmpty())
        candidates.append(configured);
    QDir cursor{QCoreApplication::applicationDirPath()};
    for (int depth{}; depth < kMediaSearchDepth; ++depth)
    {
        candidates.append(cursor.filePath(QStringLiteral("core-jank-media/%1").arg(fileName)));
        candidates.append(cursor.filePath(QStringLiteral("build/core-jank-media/%1").arg(fileName)));
        if (!cursor.cdUp())
            break;
    }
    for (const QString& candidate : candidates)
    {
        if (QFileInfo{candidate}.isFile())
            return QFileInfo{candidate}.absoluteFilePath();
    }
    return {};
}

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
    const stage_b::Clock::time_point deadline{stage_b::Clock::now() + std::chrono::milliseconds{kWarmupMs}};
    while (runtime.outstandingLeases() && stage_b::Clock::now() < deadline)
        std::this_thread::sleep_for(stage_b::kPollInterval);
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
              << " shared=" << hw.sharedOutputPoolSize << " exhausted=" << hw.sharedPoolExhaustedDrops
              << " fallback=" << hw.hwFallbackCount << " debugIssues=" << hw.debugLayerIssues
              << " leases=" << hw.outstandingLeases << " reason=" << hw.fallbackReason << std::endl;
    EXPECT_TRUE(session->status().ok()) << session->status().message;
    EXPECT_EQ(hw.cpuReadbackFrames, 0U);
    EXPECT_EQ(hw.debugLayerIssues, 0U);
    return hw;
}

void checkNv12(const Session& session)
{
    const HwDecodeTelemetry hw{telemetry(session)};
    EXPECT_EQ(hw.state, HwDecodeState::HwActive);
    EXPECT_GE(hw.configuredPoolSize, kMinDecodeDpbPoolSize);
    EXPECT_LE(hw.configuredPoolSize, kMaxHwSurfacePoolSize);
    EXPECT_LT(hw.configuredPoolSize, kExpectedPoolSize);
    EXPECT_EQ(hw.sharedOutputPoolSize, kSharedOutputPoolSize);
    EXPECT_GT(hw.zeroCopyFrames, 0U);
    EXPECT_EQ(hw.activeOutputPath, HwOutputPath::ZeroCopyNv12);
}

TEST(D3D11ZeroCopyTest, IndependentDeviceSharesSingleSliceWithoutCpuReadback)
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
        EXPECT_EQ(gpu.arraySize, 1U);
        ASSERT_NE(gpu.sharedHandle, nullptr);
        ASSERT_NE(gpu.surfaceId, 0U);
        EXPECT_EQ(gpu.adapterLuid, host.adapterLuid());
        EXPECT_LT(gpu.arraySlice, gpu.arraySize);
        ID3D11Texture2D* texture{static_cast<ID3D11Texture2D*>(gpu.nativeTexture)};
        ComPtr<ID3D11Device> owner{};
        texture->GetDevice(&owner);
        EXPECT_NE(owner.Get(), host.nativeDevice());
        DXGI_ADAPTER_DESC adapter{};
        uint64_t luid{};
        ASSERT_EQ(D3D11Adapter::describe(owner.Get(), adapter, luid), S_OK);
        EXPECT_EQ(luid, host.adapterLuid());
        ComPtr<ID3D11Device1> importer{};
        ASSERT_EQ(static_cast<ID3D11Device*>(host.nativeDevice())->QueryInterface(IID_PPV_ARGS(&importer)), S_OK);
        ComPtr<ID3D11Texture2D> imported{};
        ASSERT_EQ(importer->OpenSharedResource1(gpu.sharedHandle, IID_PPV_ARGS(&imported)), S_OK);
        ComPtr<IDXGIKeyedMutex> mutex{};
        ASSERT_EQ(imported.As(&mutex), S_OK);
        ASSERT_EQ(mutex->AcquireSync(gpu.mutexKey, kWarmupMs), S_OK);
        ASSERT_EQ(mutex->ReleaseSync(gpu.mutexKey), S_OK);
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        EXPECT_EQ(desc.BindFlags & D3D11_BIND_DECODER, 0U);
        EXPECT_EQ(desc.MipLevels, 1U);
        EXPECT_NE(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE, 0U);
        EXPECT_NE(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, 0U);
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

TEST(D3D11ZeroCopyTest, SharedPoolTransientExhaustionDropsWithoutSoftwareFallback)
{
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    Session session{};
    ASSERT_NO_FATAL_FAILURE(start(session, runtime, stage_b::samplePath()));
    std::array<std::shared_ptr<const void>, kSharedOutputPoolSize> leases{};
    std::set<uint64_t> surfaces{};
    const double origin{stage_b::nowSec()};
    const stage_b::Clock::time_point deadline{stage_b::Clock::now() + std::chrono::milliseconds{kWarmupMs}};
    for (std::size_t index{}; index < leases.size(); ++index)
    {
        // Advance by one PTS per pull so decode cannot run to EOF while the last
        // few leased frames are waiting for presentation in the playback ring.
        const double due{origin + static_cast<double>(index) / stage_b::kFps};
        PolledVideoFrame frame{};
        do
        {
            frame = session->pollDueFrame(due);
            if (frame.result != FramePollResult::NoChange)
                break;
            std::this_thread::yield();
        } while (stage_b::Clock::now() < deadline);
        ASSERT_TRUE(frame.hasGpuFrame()) << index << " " << session->status().message;
        ASSERT_TRUE(surfaces.insert(frame.gpuFrame.surfaceId).second);
        leases[index] = frame.gpuFrame.frameLease;
    }
    ASSERT_EQ(runtime.outstandingLeases(), kSharedOutputPoolSize);
    constexpr uint64_t kAdditionalDrops{3U};
    const uint64_t initialDrops{session->hwDecodeTelemetry().sharedPoolExhaustedDrops};
    while (session->hwDecodeTelemetry().sharedPoolExhaustedDrops < initialDrops + kAdditionalDrops
           && !session->isFinished() && stage_b::Clock::now() < deadline)
        std::this_thread::yield();
    const HwDecodeTelemetry busy{telemetry(session)};
    EXPECT_EQ(busy.state, HwDecodeState::HwActive);
    EXPECT_EQ(busy.hwFallbackCount, 0U);
    EXPECT_GE(busy.sharedPoolExhaustedDrops, initialDrops + kAdditionalDrops);
    EXPECT_EQ(busy.sharedMutexTimeouts, 0U);
    leases = {};
    for (quint64 index{}; index < kMinimumFrames; ++index)
        ASSERT_TRUE(nextFrame(session).hasGpuFrame()) << session->status().message;
    const HwDecodeTelemetry resumed{telemetry(session)};
    EXPECT_EQ(resumed.state, HwDecodeState::HwActive);
    EXPECT_GE(resumed.zeroCopyFrames, busy.zeroCopyFrames + kMinimumFrames);
    EXPECT_EQ(resumed.hwFallbackCount, 0U);
    EXPECT_EQ(resumed.deviceRemovedErrors, 0U);
    session->close();
    checkClosed(runtime);
}

TEST(D3D11ZeroCopyTest, H264FlushAndSeekPreserveLeasedSharedSurface)
{
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    Session session{};
    ASSERT_NO_FATAL_FAILURE(start(session, runtime, stage_b::samplePath()));
    // The original surface must stay pinned across decoder flushes.
    PolledVideoFrame first{nextFrame(session)};
    ASSERT_TRUE(first.hasGpuFrame());
    checkNv12(session);
    const uint32_t originalDpb{session->hwDecodeTelemetry().configuredPoolSize};
    ASSERT_TRUE(session->pause().ok());
    constexpr double kSeekTargets[]{2.0, 5.0, 1.0};
    for (double target : kSeekTargets)
    {
        ASSERT_TRUE(session->seek(target, SeekMode::Accurate).ok());
        const PolledVideoFrame landing{nextFrame(session)};
        ASSERT_TRUE(landing.hasGpuFrame()) << session->status().message;
        EXPECT_EQ(landing.frame.epoch, session->stats().streamEpoch);
        EXPECT_NE(landing.gpuFrame.nativeTexture, first.gpuFrame.nativeTexture);
        EXPECT_NE(landing.gpuFrame.surfaceId, first.gpuFrame.surfaceId);
        EXPECT_NE(landing.gpuFrame.sharedHandle, first.gpuFrame.sharedHandle);
        EXPECT_EQ(landing.gpuFrame.adapterLuid, first.gpuFrame.adapterLuid);
        EXPECT_EQ(landing.gpuFrame.arraySize, first.gpuFrame.arraySize);
        checkNv12(session);
        EXPECT_EQ(session->hwDecodeTelemetry().configuredPoolSize, originalDpb);
    }
    first = {};
    session->close();
    checkClosed(runtime);
}

void generateClip(const QString& path, bool main10, QSize size = QSize{kWidth, kHeight})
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
        const QString red{QStringLiteral("color=c=red:size=%1x%2:rate=%3").arg(size.width()).arg(size.height()).arg(stage_b::kFps)};
        arguments << QStringLiteral("-f") << QStringLiteral("lavfi") << QStringLiteral("-i") << red
                  << QStringLiteral("-c:v") << (main10 ? QStringLiteral("libx265") : QStringLiteral("libx264"))
                  << QStringLiteral("-preset") << QStringLiteral("ultrafast") << QStringLiteral("-pix_fmt")
                  << (main10 ? QStringLiteral("yuv420p10le") : QStringLiteral("yuv420p"));
    }
    if (!main10)
        arguments << QStringLiteral("-g") << QString::number(stage_b::kFps * kClipSeconds)
                  << QStringLiteral("-sc_threshold") << QStringLiteral("0");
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

TEST(D3D11ZeroCopyTest, SoftwareFallbackReplaysOnlyIdrInFinalGop)
{
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("single-gop.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, false));
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    const Session session{runtime.createSession()};
    ASSERT_TRUE(session);
    ASSERT_TRUE(session->open(path.toStdString()).ok());
    ASSERT_TRUE(session->stats().hardwareDecode);
    // Invalidate after codec open, before the only IDR reaches sendPacket.
    runtime.invalidateHostD3D11Device();
    ASSERT_TRUE(session->start().ok());
    const PolledVideoFrame landing{nextFrame(session)};
    ASSERT_EQ(landing.result, FramePollResult::FrameReady) << session->status().message;
    EXPECT_FALSE(landing.hasGpuFrame());
    EXPECT_TRUE(landing.frame.valid());
    EXPECT_EQ(landing.frame.epoch, kInitialEpoch);
    const HwDecodeTelemetry hw{telemetry(session)};
    EXPECT_EQ(hw.state, HwDecodeState::SwFallbackActive);
    EXPECT_EQ(hw.deviceRemovedErrors, 1U);
    EXPECT_GT(hw.swFramesDecoded, 0U);
    session->close();
    checkClosed(runtime);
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

TEST(D3D11ZeroCopyTest, GetFormatFallbackPreservesCodecDeviceOwnershipAcrossCloseAndReopen)
{
    constexpr int kOpenCycles{2};
    constexpr double kSeekSec{1.0};
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("main10-reopen.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, true));
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig(false)};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    const Session session{runtime.createSession()};
    ASSERT_TRUE(session);
    for (int cycle{}; cycle < kOpenCycles; ++cycle)
    {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(session->open(path.toStdString()).ok());
        ASSERT_TRUE(session->stats().hardwareDecode);
        ASSERT_TRUE(session->start().ok());
        for (const bool seek : {false, true})
        {
            if (seek)
                ASSERT_TRUE(session->seek(kSeekSec, SeekMode::Accurate).ok());
            const StreamEpoch epoch{session->stats().streamEpoch};
            for (quint64 index{}; index < kMinimumFrames; ++index)
            {
                const PolledVideoFrame frame{nextFrame(session)};
                ASSERT_EQ(frame.result, FramePollResult::FrameReady) << session->status().message;
                EXPECT_EQ(frame.frame.epoch, epoch);
                EXPECT_FALSE(frame.hasGpuFrame());
                EXPECT_TRUE(frame.frame.valid());
                EXPECT_NE(frame.frame.data.front(), nullptr);
            }
            const HwDecodeTelemetry hw{telemetry(session)};
            EXPECT_EQ(hw.state, HwDecodeState::SwFallbackActive);
            EXPECT_EQ(hw.activeOutputPath, HwOutputPath::Software);
            EXPECT_GT(hw.hwFallbackCount, 0U);
            EXPECT_EQ(hw.zeroCopyFrames, 0U);
            EXPECT_GE(hw.swFramesDecoded, kMinimumFrames);
            EXPECT_EQ(runtime.stats().activeHwSessions, 0U);
            EXPECT_EQ(runtime.outstandingLeases(), 0U);
        }
        session->close();
        checkClosed(runtime);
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

constexpr int kPrimaryPane{};
constexpr int kForceSw{2};

class ObservedVideoItem final : public VideoItem
{
public:
    using VideoItem::VideoItem;
    void onVideoFrame(VideoFrame frame) override
    {
        if (frame.gpuFrame.valid())
        {
            m_surfaces.insert(frame.gpuFrame.surfaceId);
            if (m_inspect)
                m_inspect(frame.gpuFrame);
        }
        VideoItem::onVideoFrame(std::move(frame));
    }

    std::set<uint64_t> m_surfaces{};
    std::function<void(const GpuVideoFrame&)> m_inspect{};
};

std::string routeDetails(MultiPaneController& controller, int index, VideoItem& item)
{
    const PlaybackSessionStats stats{controller.paneSessionStats(index).value_or(PlaybackSessionStats{})};
    const HwDecodeTelemetry hw{controller.paneHardwareTelemetry(index).value_or(HwDecodeTelemetry{})};
    return QStringLiteral("state=%1 error=%2 rendered=%3 gpuActive=%4 decoded=%5 presented=%6 zeroCopy=%7 reason=%8 visible=%9 hw=%10 packets=%11 epoch=%12")
        .arg(controller.pane(index)->stateName(), controller.pane(index)->errorMessage())
        .arg(item.renderedFrames()).arg(item.gpuZeroCopyActive()).arg(stats.decodedVideoFrames)
        .arg(stats.presentedVideoFrames).arg(hw.zeroCopyFrames).arg(QString::fromStdString(hw.fallbackReason))
        .arg(stats.visible).arg(stats.hardwareDecode).arg(stats.queuedPacketItems).arg(stats.streamEpoch).toStdString();
}

void startDesktopRoute(HostD3D11Device& host, MultiPaneController& controller, QQuickWindow& window, VideoItem& item)
{
    item.setSize(QSizeF{kWindowWidth, kWindowHeight});
    controller.attachWindow(&window);
    controller.attachPaneVideoItem(kPrimaryPane, &item);
    ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
    waitForSwaps(window);
    ASSERT_TRUE(controller.openPane(kPrimaryPane, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return controller.playing() && item.renderedFrames() && item.gpuZeroCopyActive();
    }, kWarmupMs)) << routeDetails(controller, kPrimaryPane, item);
}

void checkDesktopHardware(MultiPaneController& controller, HostD3D11Device& host)
{
    ASSERT_NE(controller.pane(kPrimaryPane), nullptr);
    EXPECT_NE(controller.pane(kPrimaryPane)->hwDecodePreference(), kForceSw);
    const std::optional<HwDecodeTelemetry> hw{controller.paneHardwareTelemetry(kPrimaryPane)};
    ASSERT_TRUE(hw);
    EXPECT_NE(hw->requestedMode, HwDecodePreference::Disabled);
    EXPECT_EQ(hw->state, HwDecodeState::HwActive) << hw->fallbackReason;
    EXPECT_EQ(hw->hwFallbackCount, 0U);
    EXPECT_EQ(hw->deviceRemovedErrors, 0U);
    EXPECT_EQ(hw->cpuReadbackFrames, 0U);
    EXPECT_EQ(hw->debugLayerIssues, 0U);
    EXPECT_EQ(host.deviceRemovedReason(), S_OK);
}

void closeDesktopRoutes(MultiPaneController& controller)
{
    controller.closeAllPanes();
    EXPECT_TRUE(QTest::qWaitFor([&] {
        return !controller.runtimeActiveSessions() && !controller.outstandingLeases();
    }, kWarmupMs));
    EXPECT_EQ(controller.outstandingLeases(), 0U);
    std::cout << "[D3D11] closed leases=" << controller.outstandingLeases() << std::endl;
}

TEST(D3D11ZeroCopyTest, RendererCachesQtAdapterLuidPerRhiAcrossFramesAndSurfaces)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr quint64 kRequiredFrames{20U};
    constexpr double kTargets[]{3.0, 1.0};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    QQuickWindow window{};
    ObservedVideoItem item{window.contentItem()};
    VideoItem::resetRenderTelemetry(true);
    const auto stopTiming{qScopeGuard([] { VideoItem::resetRenderTelemetry(false); })};
    ASSERT_NO_FATAL_FAILURE(startDesktopRoute(host, controller, window, item));
    ASSERT_TRUE(QTest::qWaitFor([&] { return item.renderedFrames() >= kRequiredFrames; }, kWarmupMs));
    for (const double target : kTargets)
    {
        const std::optional<PlaybackSessionStats> previous{controller.paneSessionStats(kPrimaryPane)};
        ASSERT_TRUE(previous);
        const quint64 rendered{item.renderedFrames()};
        controller.seekAccurate(target);
        ASSERT_TRUE(QTest::qWaitFor([&] {
            const std::optional<PlaybackSessionStats> stats{controller.paneSessionStats(kPrimaryPane)};
            return stats && stats->streamEpoch > previous->streamEpoch && controller.playing()
                && item.renderedFrames() >= rendered + kMinimumFrames && item.gpuZeroCopyActive();
        }, kWarmupMs));
    }
    checkDesktopHardware(controller, host);
    const std::optional<HwDecodeTelemetry> hw{controller.paneHardwareTelemetry(kPrimaryPane)};
    ASSERT_TRUE(hw);
    const VideoItem::RenderTelemetry timing{VideoItem::renderTelemetry()};
    std::cout << "[D3D11] rendered=" << item.renderedFrames() << " zeroCopy=" << hw->zeroCopyFrames
              << " surfaces=" << item.m_surfaces.size() << " adapterDescribeCalls=" << timing.adapterDescribeCalls << std::endl;
    EXPECT_GE(item.renderedFrames(), kRequiredFrames);
    EXPECT_GE(hw->zeroCopyFrames, kRequiredFrames);
    EXPECT_GT(item.m_surfaces.size(), 1U);
    EXPECT_EQ(timing.adapterDescribeCalls, 1U);
    closeDesktopRoutes(controller);
}

TEST(D3D11ZeroCopyTest, ContinuousTimeoutRecoversOncePerRouteUntilSuccessfulPresentation)
{
    using Result = D3D11FrameImporter::ReadResult;
    constexpr std::chrono::seconds kStall{1};
    const D3D11FrameImporter::Clock::time_point start{};
    D3D11FrameImporter stalled{}, healthy{};
    EXPECT_EQ(stalled.timeout(false, start), Result::Skip);
    stalled.newPublication();
    EXPECT_EQ(stalled.timeout(false, start + kStall), Result::Recover);
    EXPECT_EQ(healthy.timeout(false, start + kStall), Result::Skip);
    EXPECT_EQ(stalled.timeout(false, start + kStall + kStall), Result::Skip);
    stalled.presented();
    EXPECT_EQ(stalled.timeout(false, start + kStall + kStall), Result::Skip);
    EXPECT_EQ(stalled.timeout(false, start + kStall + kStall + kStall), Result::Recover);
    EXPECT_EQ(healthy.timeout(true, start), Result::Retry);
}

TEST(D3D11ZeroCopyTest, RendererAcquireSyncTimeoutSkipsFrameWithoutPermanentFallback)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    VideoItem::resetRenderTelemetry(true);
    const auto stopTiming{qScopeGuard([] { VideoItem::resetRenderTelemetry(false); })};
    constexpr int kHoldMs{25};
    constexpr uint64_t kAvailableKey{};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    QQuickWindow window{};
    ObservedVideoItem item{window.contentItem()};
    ASSERT_NO_FATAL_FAILURE(startDesktopRoute(host, controller, window, item));
    const quint64 generation{host.generation()};
    ComPtr<ID3D11Device1> importer{};
    ASSERT_EQ(static_cast<ID3D11Device*>(host.nativeDevice())->QueryInterface(IID_PPV_ARGS(&importer)), S_OK);
    ComPtr<IDXGIKeyedMutex> mutex{};
    std::weak_ptr<const void> blockedLease{};
    quint64 before{};
    QElapsedTimer hold{};
    int failures{};
    int losses{};
    QObject::connect(&item, &VideoItem::sharedImportFailed, &item, [&] { ++failures; });
    QObject::connect(&item, &VideoItem::graphicsDeviceLost, &item, [&] { ++losses; });
    // Take the producer's mutex before the GUI mailbox hands this exact frame to QRhi.
    item.m_inspect = [&](const GpuVideoFrame& gpu) {
        if (hold.isValid())
            return;
        ASSERT_EQ(gpu.mutexKey, kAvailableKey);
        ComPtr<ID3D11Texture2D> imported{};
        ASSERT_EQ(importer->OpenSharedResource1(gpu.sharedHandle, IID_PPV_ARGS(&imported)), S_OK);
        ASSERT_EQ(imported.As(&mutex), S_OK);
        ASSERT_EQ(mutex->AcquireSync(kAvailableKey, kWarmupMs), S_OK);
        before = item.renderedFrames();
        blockedLease = gpu.frameLease;
        hold.start();
    };
    ASSERT_TRUE(QTest::qWaitFor([&] { return hold.isValid(); }, kWarmupMs));
    const bool skipped{QTest::qWaitFor([&] {
        return blockedLease.expired() && !item.hasPendingGpuFrame() && !item.gpuZeroCopyActive();
    }, kWarmupMs)};
    const quint64 after{item.renderedFrames()};
    if (hold.elapsed() < kHoldMs)
        QTest::qWait(kHoldMs - static_cast<int>(hold.elapsed()));
    ASSERT_EQ(mutex->ReleaseSync(kAvailableKey), S_OK);
    item.m_inspect = {};
    EXPECT_TRUE(skipped);
    EXPECT_GT(VideoItem::renderTelemetry().readTimeouts, 0U);
    EXPECT_EQ(VideoItem::renderTelemetry().syncFailures, 0U);
    EXPECT_EQ(after, before);
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return item.renderedFrames() >= before + kMinimumFrames && item.gpuZeroCopyActive();
    }, kWarmupMs));
    std::cout << "[D3D11] blocked=" << before << " skipped=" << skipped << " resumed=" << item.renderedFrames()
              << " importFailures=" << failures << " losses=" << losses << std::endl;
    EXPECT_EQ(failures, 0);
    EXPECT_EQ(losses, 0);
    EXPECT_EQ(host.generation(), generation);
    checkDesktopHardware(controller, host);
    closeDesktopRoutes(controller);
}

void checkHiddenRecovery(bool singleGop)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr int kEofPane{1};
    constexpr int kNoLoop{};
    constexpr int kTileWidth{kWindowWidth / kGridSide};
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString clip{singleGop ? directory.filePath(QStringLiteral("eof.mp4")) : QString::fromStdString(stage_b::samplePath())};
    if (singleGop)
        ASSERT_NO_FATAL_FAILURE(generateClip(clip, false));
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    controller.setLoopMode(kNoLoop);
    controller.setLayoutCount(kSeekRouteCount);
    QQuickWindow window{};
    VideoItem playing{window.contentItem()};
    VideoItem finished{window.contentItem()};
    ASSERT_NO_FATAL_FAILURE(startDesktopRoute(host, controller, window, playing));
    playing.setWidth(kTileWidth);
    finished.setSize(QSizeF{kTileWidth, kWindowHeight});
    finished.setX(kTileWidth);
    controller.attachPaneVideoItem(kEofPane, &finished);
    ASSERT_TRUE(controller.openPane(kEofPane, clip));
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return finished.gpuZeroCopyActive() && finished.renderedFrames();
    }, kWarmupMs)) << routeDetails(controller, kEofPane, finished);
    if (!singleGop)
    {
        controller.setFocusPane(kEofPane);
        constexpr double kRemainingSec{1.0};
        controller.seekAccurate(stage_b::kClipSeconds - kRemainingSec);
        controller.setFocusPane(kPrimaryPane);
    }
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return controller.pane(kEofPane)->stateName() == PlayerKeys::kEndOfFile;
    }, kWarmupMs)) << routeDetails(controller, kEofPane, finished);
    std::cout << "[D3D11] EOF " << routeDetails(controller, kEofPane, finished) << std::endl;
    ASSERT_TRUE(playing.gpuZeroCopyActive());
    ASSERT_GT(controller.outstandingLeases(), 0U);
    const quint64 generation{host.generation()};
    window.hide();
    ASSERT_FALSE(window.isVisible());
    ASSERT_EQ(host.deviceRemovedReason(), S_OK);
    playing.graphicsDeviceLost(DXGI_ERROR_DEVICE_REMOVED);
    ASSERT_TRUE(controller.graphicsRecoveryActive());
    const bool drained{QTest::qWaitFor([&] {
        return !controller.graphicsRecoveryActive() && !controller.outstandingLeases() && !controller.runtimeHwSessions();
    }, kWarmupMs)};
    std::cout << "[D3D11] hidden EOF drained=" << drained << " leases=" << controller.outstandingLeases()
              << " activeHw=" << controller.runtimeHwSessions() << " generation=" << generation << "->" << host.generation()
              << std::endl;
    EXPECT_TRUE(drained);
    EXPECT_EQ(controller.outstandingLeases(), 0U);
    EXPECT_EQ(controller.runtimeHwSessions(), 0);
    EXPECT_TRUE(host.isValid());
    EXPECT_EQ(host.generation(), generation + 1U);
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window, kWarmupMs));
    ASSERT_TRUE(QTest::qWaitFor([&] { return playing.gpuZeroCopyActive(); }, kWarmupMs));
    checkDesktopHardware(controller, host);
    closeDesktopRoutes(controller);
}

TEST(D3D11ZeroCopyTest, DeviceRecoveryHandlesHiddenWindowAndEofSessionWithoutDrainTimeout)
{
    checkHiddenRecovery(false);
}

TEST(D3D11ZeroCopyTest, DeviceRecoveryHandlesHiddenWindowAndSingleGopEofSession)
{
    checkHiddenRecovery(true);
}

TEST(D3D11ZeroCopyTest, HiddenEofPaneDrainsBeforeRebuildingWithHealthyProbe)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr double kRemainingSec{1.0};
    constexpr int kNoLoop{};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    controller.setLoopMode(kNoLoop);
    QQuickWindow window{};
    VideoItem item{window.contentItem()};
    ASSERT_NO_FATAL_FAILURE(startDesktopRoute(host, controller, window, item));
    controller.seekAccurate(stage_b::kClipSeconds - kRemainingSec);
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return controller.pane(kPrimaryPane)->stateName() == PlayerKeys::kEndOfFile;
    }, kWarmupMs)) << routeDetails(controller, kPrimaryPane, item);
    std::cout << "[D3D11] EOF " << routeDetails(controller, kPrimaryPane, item)
              << " leases=" << controller.outstandingLeases() << std::endl;
    ASSERT_TRUE(item.gpuZeroCopyActive());
    ASSERT_GT(controller.outstandingLeases(), 0U);
    const quint64 generation{host.generation()};
    window.hide();
    ASSERT_FALSE(window.isVisible());
    ASSERT_EQ(host.deviceRemovedReason(), S_OK);
    item.graphicsDeviceLost(DXGI_ERROR_DEVICE_REMOVED);
    ASSERT_TRUE(controller.graphicsRecoveryActive());
    ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.graphicsRecoveryActive(); }, kWarmupMs));
    EXPECT_TRUE(QTest::qWaitFor([&] {
        return !controller.runtimeHwSessions() && !controller.outstandingLeases();
    }, kWarmupMs));
    std::cout << "[D3D11] hidden EOF leases=" << controller.outstandingLeases() << " activeHw="
              << controller.runtimeHwSessions() << " generation=" << generation << "->" << host.generation()
              << " valid=" << host.isValid() << std::endl;
    EXPECT_TRUE(host.isValid());
    EXPECT_EQ(host.generation(), generation + 1U);
    closeDesktopRoutes(controller);
}

TEST(D3D11ZeroCopyTest, RecoveryCooldownAndLimitAcrossClosedRoutes)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    // Isolate controller budgeting from decoder restart and renderer lease drain.
    constexpr int kCooldownMs{60000};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    for (const bool cool : {false, true})
    {
        if (!host.isValid())
            ASSERT_TRUE(host.initialize());
        MultiPaneController controller{&host};
        QQuickWindow window{};
        VideoItem item{window.contentItem()};
        controller.attachWindow(&window);
        controller.attachPaneVideoItem(kPrimaryPane, &item);
        ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
        for (int attempt{}; attempt <= MultiPaneController::kMaxDeviceRecoveryAttempts; ++attempt)
        {
            const bool atLimit{attempt == MultiPaneController::kMaxDeviceRecoveryAttempts};
            if (atLimit && cool)
            {
                QElapsedTimer elapsed{};
                elapsed.start();
                QTest::qWait(kCooldownMs + kSeekSettleWaitMs);
                ASSERT_GT(elapsed.elapsed(), kCooldownMs);
                std::cout << "[D3D11] idle cooldownMs=" << elapsed.elapsed() << std::endl;
            }
            const quint64 previous{host.generation()};
            ASSERT_EQ(host.deviceRemovedReason(), S_OK);
            item.graphicsDeviceLost(DXGI_ERROR_DEVICE_RESET);
            ASSERT_TRUE(controller.graphicsRecoveryActive());
            ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.graphicsRecoveryActive(); }, kWarmupMs));
            const bool expectHardware{!atLimit || cool};
            std::cout << "[D3D11] idle cooled=" << cool << " attempt=" << attempt << " generation=" << previous
                      << "->" << host.generation() << " valid=" << host.isValid() << std::endl;
            EXPECT_EQ(host.isValid(), expectHardware);
            EXPECT_EQ(host.generation(), previous + static_cast<quint64>(expectHardware));
        }
        item.setSize(QSizeF{kWindowWidth, kWindowHeight});
        ASSERT_TRUE(controller.openPane(kPrimaryPane, QString::fromStdString(stage_b::samplePath())));
        EXPECT_TRUE(QTest::qWaitFor([&] {
            return controller.playing() && item.renderedFrames() && item.gpuZeroCopyActive() == cool;
        }, kWarmupMs)) << routeDetails(controller, kPrimaryPane, item);
        closeDesktopRoutes(controller);
    }
}

TEST(D3D11ZeroCopyTest, DeviceRecoveryResetsAttemptBudgetAfterCooldown)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr int kCooldownMs{60000};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    QQuickWindow window{};
    VideoItem item{window.contentItem()};
    ASSERT_NO_FATAL_FAILURE(startDesktopRoute(host, controller, window, item));
    for (const bool cooled : {false, true})
    {
        if (cooled)
        {
            controller.setPanePaused(kPrimaryPane, true);
            ASSERT_TRUE(QTest::qWaitFor([&] { return controller.paused() && !controller.outstandingLeases(); }, kWarmupMs));
            QElapsedTimer elapsed{};
            elapsed.start();
            QTest::qWait(kCooldownMs + kSeekSettleWaitMs);
            ASSERT_GT(elapsed.elapsed(), kCooldownMs);
            std::cout << "[D3D11] cooldownMs=" << elapsed.elapsed() << std::endl;
            controller.setPanePaused(kPrimaryPane, false);
            ASSERT_TRUE(QTest::qWaitFor([&] { return controller.playing() && item.gpuZeroCopyActive(); }, kWarmupMs));
        }
        for (int attempt{}; attempt < MultiPaneController::kMaxDeviceRecoveryAttempts; ++attempt)
        {
            const quint64 previous{host.generation()};
            const quint64 rendered{item.renderedFrames()};
            ASSERT_EQ(host.deviceRemovedReason(), S_OK);
            item.graphicsDeviceLost(DXGI_ERROR_DEVICE_RESET);
            ASSERT_TRUE(controller.graphicsRecoveryActive());
            ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.graphicsRecoveryActive(); }, kWarmupMs));
            std::cout << "[D3D11] cooled=" << cooled << " attempt=" << attempt << " generation=" << previous
                      << "->" << host.generation() << " valid=" << host.isValid() << std::endl;
            EXPECT_EQ(host.generation(), previous + 1U);
            ASSERT_TRUE(host.isValid());
            ASSERT_TRUE(QTest::qWaitFor([&] {
                return item.gpuZeroCopyActive() && item.renderedFrames() > rendered;
            }, kWarmupMs));
            checkDesktopHardware(controller, host);
        }
    }
    closeDesktopRoutes(controller);
}

TEST(D3D11ZeroCopyTest, DesktopContinuousPlaybackSeekCapturesDebugLayerDiagnostics)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    const UINT64 initialIssues{d3d11::qtDiagnosticIssues().load()};
    const QString media{locateSeekMedia()};
    if (media.isEmpty())
        GTEST_SKIP() << "Set MYMEDIA_D3D11_SEEK_MEDIA or provide build/core-jank-media/jank_1080p30_h264.mp4";
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    std::atomic<void*> qtDevice{};
    std::atomic<int> hidden{};
    QQuickWindow window{};
    QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [&] {
        qtDevice.store(window.rendererInterface()->getResource(&window, QSGRendererInterface::DeviceResource));
    }, Qt::DirectConnection);
    QObject::connect(&window, &QWindow::visibleChanged, &window, [&](bool visible) {
        if (!visible)
            ++hidden;
    });
    window.resize(kWindowWidth, kWindowHeight);
    ASSERT_TRUE(host.configureWindow(&window));
    MultiPaneController controller{&host};
    controller.setLayoutCount(qEnvironmentVariableIntValue("MYMEDIA_D3D11_SEEK_ROUTES") == kSeekRouteCount
        ? kSeekRouteCount : 1);
    std::array<std::unique_ptr<VideoItem>, kSeekRouteCount> items{};
    const int routeCount{controller.layoutCount()};
    for (int index{}; index < routeCount; ++index)
    {
        items[static_cast<std::size_t>(index)] = std::make_unique<VideoItem>(window.contentItem());
        items[static_cast<std::size_t>(index)]->setSize(QSizeF{kWindowWidth / 2.0, kWindowHeight / 2.0});
        items[static_cast<std::size_t>(index)]->setX((index % 2) * kWindowWidth / 2.0);
        items[static_cast<std::size_t>(index)]->setY((index / 2) * kWindowHeight / 2.0);
        controller.attachPaneVideoItem(index, items[static_cast<std::size_t>(index)].get());
    }
    controller.attachWindow(&window);
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window, kWarmupMs));
    for (int index{}; index < routeCount; ++index)
        ASSERT_TRUE(controller.openPane(index, media));
    ASSERT_TRUE(QTest::qWaitFor([&] {
        for (int index{}; index < routeCount; ++index)
        {
            if (!controller.pane(index)->playing())
                return false;
        }
        return true;
    }, kWarmupMs));
    ASSERT_TRUE(QTest::qWaitFor([&] { return items[0]->renderedFrames() > 0U; }, kWarmupMs));
    controller.setFocusPane(0);
    const double duration{controller.durationSec()};
    ASSERT_GT(duration, 1.0);
    const quint64 initialGeneration{host.generation()};
    void* const initialDevice{qtDevice.load()};
    ASSERT_NE(initialDevice, nullptr);
    EXPECT_NE(initialDevice, host.nativeDevice());
    DXGI_ADAPTER_DESC adapter{};
    uint64_t luid{};
    ASSERT_EQ(D3D11Adapter::describe(static_cast<ID3D11Device*>(initialDevice), adapter, luid), S_OK);
    EXPECT_EQ(luid, host.adapterLuid());
    std::cout << "[D3D11] media=" << media.toStdString() << " routes=" << routeCount
              << " qt=" << initialDevice << " luid=" << luid << std::endl;
    constexpr double kPreviewFractions[]{0.18, 0.67, 0.34, 0.82, 0.51, 0.25};
    for (int iteration{}; iteration < kSeekIterations; ++iteration)
    {
        const double target{duration * kPreviewFractions[iteration]};
        controller.beginSeekDrag();
        controller.seekDragTo(target * 0.35);
        QTest::qWait(kSeekThrottleWaitMs);
        controller.seekDragTo(target * 0.85);
        QTest::qWait(kSeekThrottleWaitMs);
        controller.endSeekDrag(target);
        QTest::qWait(kSeekSettleWaitMs);
        EXPECT_TRUE(controller.playing()) << "iteration=" << iteration;
        EXPECT_EQ(host.deviceRemovedReason(), S_OK) << "iteration=" << iteration;
        EXPECT_EQ(host.generation(), initialGeneration) << "iteration=" << iteration;
        ASSERT_EQ(qtDevice.load(), initialDevice);
        EXPECT_EQ(static_cast<ID3D11Device*>(initialDevice)->GetDeviceRemovedReason(), S_OK);
        EXPECT_EQ(hidden.load(), 0);
        for (int index{}; index < routeCount; ++index)
        {
            const std::optional<HwDecodeTelemetry> hw{controller.paneHardwareTelemetry(index)};
            ASSERT_TRUE(hw);
            EXPECT_EQ(hw->adapterLuid, luid);
            EXPECT_EQ(hw->state, HwDecodeState::HwActive) << hw->fallbackReason;
            EXPECT_EQ(hw->hwFallbackCount, 0U);
            EXPECT_EQ(hw->deviceRemovedErrors, 0U);
            EXPECT_EQ(hw->debugLayerIssues, 0U);
            EXPECT_EQ(hw->cpuReadbackFrames, 0U);
            EXPECT_GT(hw->zeroCopyFrames, 0U);
            std::cout << "[D3D11] iteration=" << iteration << " route=" << index
                      << " zeroCopy=" << hw->zeroCopyFrames << " readback=" << hw->cpuReadbackFrames
                      << " path=" << static_cast<int>(hw->activeOutputPath) << " debugIssues=" << hw->debugLayerIssues
                      << " fallback=" << hw->hwFallbackCount << " removed=" << hw->deviceRemovedErrors
                      << " rendered=" << items[static_cast<std::size_t>(index)]->renderedFrames() << std::endl;
        }
    }
    for (int index{}; index < routeCount; ++index)
        EXPECT_TRUE(items[static_cast<std::size_t>(index)]->gpuZeroCopyActive());
    host.dumpDebugMessages("seek-regression-end");
    controller.closeAllPanes();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.outstandingLeases(); }, kWarmupMs));
    EXPECT_EQ(d3d11::qtDiagnosticIssues().load(), initialIssues);
    std::cout << "[D3D11] closed leases=" << controller.outstandingLeases()
              << " qtDebugIssues=" << d3d11::qtDiagnosticIssues().load() - initialIssues << std::endl;
}

TEST(D3D11ZeroCopyTest, DeviceRecoveryKeepsQtDeviceAndWindowThenStaysOnSoftware)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr int kPane{};
    constexpr double kPausedTargetSec{3.0};
    constexpr int kPauseAttempt{1};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    EXPECT_EQ(host.deviceRemovedReason(), S_OK);
    MultiPaneController controller{&host};
    std::atomic<void*> renderedDevice{};
    int hideCount{};
    QQuickWindow window{};
    QObject::connect(&window, &QWindow::visibleChanged, &window, [&](bool visible) {
        if (!visible)
            ++hideCount;
    });
    QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [&] {
        renderedDevice.store(window.rendererInterface()->getResource(&window, QSGRendererInterface::DeviceResource));
    }, Qt::DirectConnection);
    VideoItem item{window.contentItem()};
    item.setSize(QSizeF{kWindowWidth, kWindowHeight});
    window.resize(kWindowWidth, kWindowHeight);
    controller.attachWindow(&window);
    controller.attachPaneVideoItem(kPane, &item);
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window, kWarmupMs));
    ASSERT_TRUE(controller.openPane(kPane, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(QTest::qWaitFor([&] { return item.gpuZeroCopyActive() && controller.outstandingLeases(); }, kWarmupMs));
    void* const firstDevice{renderedDevice.load()};
    controller.notifyGraphicsDeviceLost(host.generation(), S_OK);
    EXPECT_FALSE(controller.graphicsRecoveryActive());
    for (int attempt{}; attempt <= MultiPaneController::kMaxDeviceRecoveryAttempts; ++attempt)
    {
        SCOPED_TRACE(attempt);
        if (attempt == kPauseAttempt)
        {
            controller.setPanePaused(kPane, true);
            controller.seekAccurate(kPausedTargetSec);
        }
        const quint64 previous{host.generation()};
        const quint64 rendered{item.renderedFrames()};
        // Exercise a driver loss notification without resetting the desktop GPU.
        controller.notifyGraphicsDeviceLost(previous, DXGI_ERROR_DEVICE_RESET);
        controller.notifyGraphicsDeviceLost(previous, DXGI_ERROR_DEVICE_REMOVED);
        ASSERT_TRUE(controller.graphicsRecoveryActive());
        ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.graphicsRecoveryActive(); }, kWarmupMs));
        ASSERT_TRUE(QTest::qWaitForWindowExposed(&window, kWarmupMs));
        controller.notifyGraphicsDeviceLost(previous, DXGI_ERROR_DEVICE_REMOVED);
        EXPECT_FALSE(controller.graphicsRecoveryActive());
        const bool hardware{attempt < MultiPaneController::kMaxDeviceRecoveryAttempts};
        EXPECT_EQ(host.generation(), previous + static_cast<quint64>(hardware));
        EXPECT_EQ(host.isValid(), hardware);
        EXPECT_TRUE(window.graphicsDevice().isNull());
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return item.renderedFrames() > rendered && item.gpuZeroCopyActive() == hardware;
        }, kWarmupMs));
        ASSERT_NE(renderedDevice.load(), nullptr);
        EXPECT_EQ(renderedDevice.load(), firstDevice);
        EXPECT_EQ(hideCount, 0);
        if (hardware)
            EXPECT_NE(renderedDevice.load(), host.nativeDevice());
        if (attempt >= kPauseAttempt)
        {
            EXPECT_TRUE(controller.paused());
            ASSERT_TRUE(QTest::qWaitFor([&] {
                const VideoItem::PausedFrame snapshot{item.pausedFrame()};
                const std::optional<PlaybackSessionStats> stats{controller.paneSessionStats(kPane)};
                return stats && snapshot.frame.epoch == stats->streamEpoch
                    && (hardware ? static_cast<bool>(snapshot.slot) : snapshot.frame.valid()) && !controller.outstandingLeases();
            }, kWarmupMs));
        }
        waitForSwaps(window);
    }
    controller.setPanePaused(kPane, false);
    ASSERT_TRUE(QTest::qWaitFor([&] {
        const std::optional<PlaybackSessionStats> stats{controller.paneSessionStats(kPane)};
        return stats && controller.playing() && !stats->hardwareDecode;
    }, kWarmupMs));
    controller.closeAllPanes();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !controller.outstandingLeases(); }, kWarmupMs));
}

TEST(D3D11ZeroCopyTest, SharedImportFailureFallsBackWithoutHidingWindow)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    constexpr int kPane{};
    HostD3D11Device host{};
    ASSERT_TRUE(host.initialize());
    MultiPaneController controller{&host};
    int hideCount{};
    QQuickWindow window{};
    QObject::connect(&window, &QWindow::visibleChanged, &window, [&](bool visible) {
        if (!visible)
            ++hideCount;
    });
    VideoItem item{window.contentItem()};
    item.setSize(QSizeF{kWindowWidth, kWindowHeight});
    controller.attachWindow(&window);
    controller.attachPaneVideoItem(kPane, &item);
    ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
    ASSERT_TRUE(controller.openPane(kPane, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(QTest::qWaitFor([&] { return item.gpuZeroCopyActive(); }, kWarmupMs));
    controller.setPanePaused(kPane, true);
    ASSERT_TRUE(QTest::qWaitFor([&] { return item.pausedFrame().slot && !controller.outstandingLeases(); }, kWarmupMs));
    const quint64 generation{host.generation()};
    const quint64 rendered{item.renderedFrames()};
    // Drive the same queued handoff that follows a failed OpenSharedResource1.
    item.sharedImportFailed(item.pausedFrame().frame.epoch);
    ASSERT_TRUE(QTest::qWaitFor([&] {
        const std::optional<PlaybackSessionStats> stats{controller.paneSessionStats(kPane)};
        return stats && !stats->hardwareDecode && !item.gpuZeroCopyActive() && item.renderedFrames() > rendered
            && item.pausedFrame().frame.valid() && !controller.outstandingLeases();
    }, kWarmupMs));
    EXPECT_EQ(host.generation(), generation);
    EXPECT_EQ(hideCount, 0);
    EXPECT_TRUE(window.isExposed());
    EXPECT_TRUE(controller.paused());
    controller.closeAllPanes();
}

void checkRed(const QImage& image, const char* phase, const QSize& expected)
{
    SCOPED_TRACE(phase);
    ASSERT_FALSE(image.isNull());
    ASSERT_GE(image.height(), kBottomRows);
    ASSERT_EQ(image.size(), expected);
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

void checkCropAndSnapshot(const QSize& size, int codedHeight)
{
    if (!hasDesktopD3D11())
        GTEST_SKIP() << "Requires a desktop Direct3D11 window";
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    const QString path{directory.filePath(QStringLiteral("red.mp4"))};
    ASSERT_NO_FATAL_FAILURE(generateClip(path, false, size));
    HostD3D11Device host{};
    EngineRuntime runtime{hostConfig()};
    ASSERT_NO_FATAL_FAILURE(initializeHost(host, runtime));
    std::atomic<void*> qtDevice{};
    QQuickWindow window{};
    QObject::connect(&window, &QQuickWindow::beforeRendering, &window, [&] {
        qtDevice.store(window.rendererInterface()->getResource(&window, QSGRendererInterface::DeviceResource));
    }, Qt::DirectConnection);
    VideoItem item{window.contentItem()};
    item.setSize(QSizeF{kWindowWidth, kWindowHeight});
    ASSERT_NO_FATAL_FAILURE(showWindow(host, window));
    // Match one physical pixel per source pixel when sampling the chroma boundary.
    const QSize logicalSize{size / window.devicePixelRatio()};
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
            EXPECT_EQ(frame.gpuFrame.width, size.width());
            EXPECT_EQ(frame.gpuFrame.height, size.height());
            EXPECT_EQ(frame.gpuFrame.codedWidth, size.width());
            EXPECT_EQ(frame.gpuFrame.codedHeight, codedHeight);
            ComPtr<ID3D11Device> producer{};
            static_cast<ID3D11Texture2D*>(frame.gpuFrame.nativeTexture)->GetDevice(&producer);
            ASSERT_NE(qtDevice.load(), nullptr);
            EXPECT_NE(producer.Get(), qtDevice.load());
            EXPECT_EQ(frame.gpuFrame.adapterLuid, host.adapterLuid());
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
    const auto grabFrame{[&]() -> QImage {
        if (size == QSize{kWidth, kHeight})
            return window.grabWindow();
        // Windows can clamp the top-level window to the desktop work area.
        // Capture the whole UHD item at its native pixel size, including the last row.
        const QSharedPointer<QQuickItemGrabResult> result{item.grabToImage(logicalSize)};
        if (!result || !QTest::qWaitFor([&] { return !result->image().isNull(); }, kWarmupMs))
            return {};
        return result->image();
    }};
    checkRed(grabFrame(), "playing", size);
    EXPECT_FALSE(lastLease.expired());
    const uint32_t before{runtime.stats().outstandingLeases};
    EXPECT_GT(before, 0U);
    item.setPausedSnapshot(true);
    ASSERT_TRUE(session->pause().ok());
    waitForSwaps(window);
    const uint32_t paused{runtime.stats().outstandingLeases};
    const PlaybackSessionStats stats{session->stats()};
    std::cout << "[D3D11] beforePause=" << before << " afterPause=" << paused
              << " snapshot=" << static_cast<bool>(item.pausedFrame().slot) << " itemLease=" << item.hasPendingGpuFrame()
              << " lastLeaseExpired=" << lastLease.expired()
              << " decoded=" << stats.decodedVideoFrames << " presented=" << stats.presentedVideoFrames
              << " dropped=" << stats.droppedVideoFrames << std::endl;
    EXPECT_TRUE(item.pausedFrame().slot);
    EXPECT_FALSE(item.hasPendingGpuFrame());
    EXPECT_TRUE(lastLease.expired());
    EXPECT_EQ(paused, 0U);
    checkRed(grabFrame(), "paused", size);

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

TEST(D3D11ZeroCopyTest, ZeroCopyRender1080pCropHasNoBottomGreenEdgeAndPausedSnapshotReleasesLease)
{
    checkCropAndSnapshot({kWidth, kHeight}, kExpectedCodedHeight);
}

TEST(D3D11ZeroCopyTest, ZeroCopyRender4kCropHasNoBottomGreenEdgeAndPausedSnapshotReleasesLease)
{
    constexpr QSize kUhd{3840, 2160};
    checkCropAndSnapshot(kUhd, kUhd.height());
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
