#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#endif
#include "integration/stage_b_media.h"
#include "integration/stage_b_audio.h"
#include "host_d3d11.h"
#include "multi_pane_controller.h"
#include <QFileInfo>
#include <QQmlComponent>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <mutex>
#include <gtest/gtest.h>
#include <QQmlExtensionPlugin>

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)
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
#include <QUrl>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include "app_config_store.h"
#include "i18n_manager.h"
#include "qt_test_helper.h"
#include "system_fonts.h"

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
constexpr int kQuad{4};
constexpr int kFocus{1};
constexpr int kOther{0};
constexpr int kNoZoom{-1};
constexpr std::array<int, 6> kLayouts{1, 4, 9, 16, 32, 64};
constexpr auto kStateTimeout{5s};
constexpr auto kSettle{100ms};
constexpr int kFocusOnly{static_cast<int>(AudioMixMode::FocusOnly)};
constexpr int kMixAll{static_cast<int>(AudioMixMode::MixAll)};

void pump(std::chrono::milliseconds duration)
{
    QEventLoop loop{};
    QTimer::singleShot(duration, &loop, &QEventLoop::quit);
    loop.exec();
}

// The controller exposes only callback timing to QML. Observe its actual router
// through a test-only member pointer without changing the production class or ABI.
struct RuntimeMember
{
    using Pointer = std::unique_ptr<EngineRuntime> MultiPaneController::*;
    friend Pointer runtimeMember(RuntimeMember);
};

template<RuntimeMember::Pointer Member>
struct ObserveRuntime
{
    friend RuntimeMember::Pointer runtimeMember(RuntimeMember) { return Member; }
};
template struct ObserveRuntime<&MultiPaneController::m_runtime>;

// Expose the private pane array through the same test-only friend injection
// used for m_runtime, without changing the production class or header.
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

template<class Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout = kStateTimeout)
{
    constexpr auto kPollSlice{20ms};
    const auto deadline{std::chrono::steady_clock::now() + timeout};
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
            return true;
        pump(kPollSlice);
    }
    return predicate();
}

constexpr int kSingle{1};
constexpr int kSixteen{16};
constexpr int kStopAtEnd{0};
constexpr int kLoopPlaylist{1};
constexpr int kLoopSingle{2};
constexpr int kFirst{0};
constexpr int kSecond{1};
constexpr int kThird{2};
constexpr auto kRefresh{std::chrono::milliseconds{MultiPaneController::kMetricsRefreshIntervalMs} + kSettle};
constexpr auto kPreviewInterval{std::chrono::milliseconds{MultiPaneController::kSeekPreviewThrottleMs}};
constexpr auto kBeforeCancel{150ms};
constexpr auto kCancelLimit{1500ms};
constexpr auto kOpenDispatchLimit{250ms};
constexpr auto kLoopWaitTimeout{5s};
constexpr auto kPlaybackWaitTimeout{4s};
constexpr auto kSeekWaitTimeout{3s};
constexpr double kGeneratedMediaDurationSec{1.1};
constexpr double kSeekTargetSec{0.7};
constexpr double kSeekToleranceSec{0.18};
constexpr double kLoopProgressThresholdSec{0.4};
constexpr double kLoopRestartThresholdSec{0.3};
constexpr std::array<double, 5> kSeekDragTargets{0.1, 0.2, 0.3, 0.4, 0.5};
constexpr double kPersistedVolume{0.42};
constexpr int kPersistedWindowWidth{1440};
constexpr int kPersistedWindowHeight{900};

template<class Predicate>
bool allPanes(const MultiPaneController& controller, Predicate predicate)
{
    for (int index{}; index < controller.layoutCount(); ++index)
        if (!predicate(*controller.pane(index)))
            return false;
    return true;
}

bool allPlaying(const MultiPaneController& controller)
{
    return allPanes(controller, [](const PaneObject& pane) { return pane.playing() && pane.hasMedia(); });
}

PlaybackSession* sessionAt(MultiPaneController& controller, int index)
{
    return (controller.*panesMember(PanesMember{}))[static_cast<std::size_t>(index)].m_session.get();
}

class MultiPaneControllerTest : public testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_NE(ensureGuiApplication(), nullptr);
        ASSERT_NO_FATAL_FAILURE(m_audio.initialize());
        ASSERT_TRUE(m_directory.isValid());
    }

    void generateShortMedia()
    {
        constexpr int kSuccess{0};
        const QString duration{QString::number(kGeneratedMediaDurationSec)};
        ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
            {"-nostdin", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc=size=160x120:rate=15",
             "-f", "lavfi", "-i", "sine=frequency=800", "-t", duration, "-pix_fmt", "yuv420p",
             "-c:v", "mpeg4", "-c:a", "aac", "-y", m_videoPath}), kSuccess);
        ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
            {"-nostdin", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "sine=frequency=400",
             "-t", duration, "-c:a", "pcm_s16le", "-y", m_audioPath}), kSuccess);
    }

    stage_b::DummyAudio m_audio{};
    QTemporaryDir m_directory{};
    QString m_videoPath{m_directory.filePath(QStringLiteral("sample.mp4"))};
    QString m_audioPath{m_directory.filePath(QStringLiteral("sample.wav"))};
};

TEST_F(MultiPaneControllerTest, TC_CTRL_01_VideoAndAudioLifecycleAndMetadata)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    controller.setOsdVisible(true);
    for (const QString& path : {m_videoPath, m_audioPath})
    {
        SCOPED_TRACE(path.toStdString());
        ASSERT_TRUE(controller.openFile(path));
        EXPECT_TRUE(waitUntil([&] { return controller.playing(); }, kPlaybackWaitTimeout))
            << controller.stateName().toStdString() << " " << controller.errorMessage().toStdString();
        EXPECT_TRUE(controller.hasMedia());
        EXPECT_EQ(controller.hasVideo(), path == m_videoPath);
        EXPECT_TRUE(controller.hasAudio());
        EXPECT_GT(controller.durationSec(), 0.0);
        EXPECT_EQ(controller.title(), QFileInfo{path}.fileName());
        EXPECT_FALSE(controller.isLive());
        EXPECT_TRUE(controller.seekable());
        controller.togglePlayPause();
        ASSERT_TRUE(waitUntil([&] { return controller.paused(); }));
        if (path == m_videoPath)
        {
            pump(kRefresh);
            EXPECT_TRUE(controller.osdSummary().contains("mpeg4")) << controller.osdSummary().toStdString();
        }
        controller.togglePlayPause();
        ASSERT_TRUE(waitUntil([&] { return controller.playing(); }));
        controller.stop();
        EXPECT_EQ(controller.stateName().toStdString(), "Stopped");
        pump(kSettle);
        EXPECT_EQ(controller.stateName().toStdString(), "Stopped");
    }
}

TEST_F(MultiPaneControllerTest, TC_CTRL_01_MissingMediaAndRetry)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    const QString missing{m_directory.filePath("missing.mp4")};
    controller.openFocused(missing);
    ASSERT_TRUE(waitUntil([&] { return controller.hasError(); }));
    EXPECT_EQ(controller.stateName(), QStringLiteral("Error"));
    EXPECT_FALSE(controller.errorMessage().isEmpty());
    EXPECT_FALSE(controller.opening());
    ASSERT_TRUE(QFile::copy(m_videoPath, missing));
    ASSERT_TRUE(controller.retryOpen());
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.errorMessage().toStdString();
    EXPECT_FALSE(controller.hasError());
    EXPECT_EQ(controller.currentPath(), missing);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_01_AudioOnlyActivatesFocusedTrack)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    ASSERT_TRUE(controller.openFile(m_audioPath));
    ASSERT_TRUE(waitUntil([&] { return controller.hasMedia(); }));
    ASSERT_NE(sessionAt(controller, kFirst), nullptr);
    pump(kSettle);
    EXPECT_TRUE(controller.playing()) << controller.stateName().toStdString();
    EXPECT_TRUE(controller.hasAudio());
    EXPECT_FALSE(controller.hasVideo());
    EXPECT_EQ(controller.title(), QFileInfo{m_audioPath}.fileName());
    EXPECT_GT(controller.durationSec(), 0.0);
    EXPECT_NE(sessionAt(controller, kFirst)->audioTrackId(), kInvalidAudioTrackId);
    EXPECT_GT(sessionAt(controller, kFirst)->stats().decodedAudioFrames, 0U);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_01_PersistenceExcludesLayoutAndMixMode)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    const QString configPath{m_directory.filePath("persistent")};
    const QStringList fonts{SystemFonts::selectableFamilies()};
    ASSERT_FALSE(fonts.isEmpty());
    {
        AppConfigStore store{configPath};
        I18nManager i18n{nullptr};
        MultiPaneController controller{&store, &i18n};
        ASSERT_TRUE(i18n.setLanguage("zh"));
        controller.setFontFamily(fonts.front());
        controller.setFocusedVolume(kPersistedVolume);
        controller.setFocusedMuted(true);
        controller.setLoopMode(kLoopSingle);
        controller.saveWindowSize(kPersistedWindowWidth, kPersistedWindowHeight);
        ASSERT_TRUE(controller.openFile(m_audioPath));
        ASSERT_TRUE(waitUntil([&] { return controller.hasMedia(); }));
        EXPECT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.stateName().toStdString();
        controller.setLayoutCount(kSixteen);
        controller.setAudioMixMode(kMixAll);
        EXPECT_EQ(controller.layoutCount(), kSixteen);
        EXPECT_EQ(controller.audioMixMode(), kMixAll);
        controller.shutdown();
        ASSERT_TRUE(QFile::exists(store.filePath()));
        const AppConfig saved{store.load()};
        EXPECT_EQ(saved.language, i18n.language());
        EXPECT_FLOAT_EQ(saved.volume, static_cast<float>(kPersistedVolume));
        EXPECT_TRUE(saved.muted);
        EXPECT_EQ(saved.playlist.join('|').toStdString(), m_audioPath.toStdString());
    }
    AppConfigStore store{configPath};
    I18nManager i18n{nullptr};
    MultiPaneController restored{&store, &i18n};
    EXPECT_TRUE(i18n.isChinese());
    EXPECT_EQ(restored.fontFamily(), fonts.front());
    EXPECT_FLOAT_EQ(restored.volume(), static_cast<float>(kPersistedVolume));
    EXPECT_TRUE(restored.muted());
    EXPECT_EQ(restored.loopMode(), kLoopSingle);
    EXPECT_EQ(restored.windowWidth(), kPersistedWindowWidth);
    EXPECT_EQ(restored.windowHeight(), kPersistedWindowHeight);
    EXPECT_EQ(restored.playlistModel()->paths().join('|').toStdString(), m_audioPath.toStdString());
    EXPECT_EQ(restored.layoutCount(), kSingle);
    EXPECT_EQ(restored.audioMixMode(), kFocusOnly);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_02_ThrottlesDragSeekAndCompletesAccurateSeek)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); }));
    controller.setPanePaused(kFirst, true);
    pump(kSettle);
    ASSERT_TRUE(controller.paused());
    PlaybackSession* session{sessionAt(controller, kFirst)};
    ASSERT_NE(session, nullptr);
    const StreamEpoch initial{session->stats().streamEpoch};
    controller.beginSeekDrag();
    pump(kPreviewInterval + kSettle);
    for (const double target : kSeekDragTargets)
        controller.seekDragTo(target);
    const StreamEpoch preview{session->stats().streamEpoch};
    EXPECT_EQ(preview, initial + 1);
    controller.endSeekDrag(kSeekTargetSec);
    pump(kRefresh);
    EXPECT_GT(session->stats().streamEpoch, preview);
    EXPECT_TRUE(waitUntil([&] { return std::abs(controller.positionSec() - kSeekTargetSec) < kSeekToleranceSec; },
        kSeekWaitTimeout));
    EXPECT_NEAR(controller.positionSec(), kSeekTargetSec, kSeekToleranceSec);
    EXPECT_TRUE(controller.paused());
    EXPECT_EQ(session->state(), PlayerState::Paused);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_03_StopAtEndAndAutoExit)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    int autoExitCount{};
    MultiPaneController controller{nullptr, nullptr, nullptr, true};
    controller.attachPaneVideoItem(kFirst, &item);
    QObject::connect(&controller, &MultiPaneController::autoExitRequested, [&] { ++autoExitCount; });
    EXPECT_EQ(controller.loopMode(), kStopAtEnd);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    EXPECT_TRUE(waitUntil([&] { return controller.stateName() == "EndOfFile"; }, kPlaybackWaitTimeout))
        << controller.stateName().toStdString();
    EXPECT_GE(autoExitCount, 1);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_03_LoopSingle)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    controller.setLoopMode(kLoopSingle);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.positionSec() >= kLoopProgressThresholdSec; }, kLoopWaitTimeout));
    EXPECT_TRUE(waitUntil([&] {
        return controller.playing() && controller.positionSec() < kLoopRestartThresholdSec;
    }, kLoopWaitTimeout)) << controller.stateName().toStdString();
    EXPECT_TRUE(waitUntil([&] {
        return controller.playing() && controller.positionSec() >= kLoopProgressThresholdSec;
    }, kLoopWaitTimeout));
}

TEST_F(MultiPaneControllerTest, TC_CTRL_03_PlaylistAdvanceAndWrap)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    const QString secondPath{m_directory.filePath("second.mp4")};
    ASSERT_TRUE(QFile::copy(m_videoPath, secondPath));
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    controller.cycleLoopMode();
    EXPECT_EQ(controller.loopMode(), kLoopPlaylist);
    ASSERT_TRUE(controller.openFiles({QUrl::fromLocalFile(m_videoPath), QUrl::fromLocalFile(secondPath)}));
    EXPECT_EQ(controller.playlistModel()->paths().join('|').toStdString(),
              (QStringList{m_videoPath, secondPath}).join('|').toStdString());
    EXPECT_EQ(controller.playlistModel()->currentIndex(), kFirst);
    ASSERT_TRUE(waitUntil([&] {
        return controller.playlistModel()->currentIndex() == kSecond && controller.currentPath() == secondPath
            && controller.playing();
    }, kPlaybackWaitTimeout)) << controller.playlistModel()->currentIndex();
    EXPECT_TRUE(waitUntil([&] {
        return controller.playlistModel()->currentIndex() == kFirst && controller.currentPath() == m_videoPath
            && controller.playing();
    }, kPlaybackWaitTimeout));
}

TEST_F(MultiPaneControllerTest, TC_CTRL_03_ExistingPlaylistWrapsAfterLastItem)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    const QString last{m_directory.filePath("last.mp4")};
    ASSERT_TRUE(QFile::copy(m_videoPath, last));
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    controller.playlistModel()->setPaths({m_videoPath, last});
    controller.setLoopMode(kLoopPlaylist);
    ASSERT_TRUE(controller.playPlaylistIndex(kSecond));
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && controller.currentPath() == last; }));
    EXPECT_TRUE(waitUntil([&] {
        return controller.playlistModel()->currentIndex() == kFirst && controller.currentPath() == m_videoPath
            && controller.playing();
    }, kPlaybackWaitTimeout)) << controller.stateName().toStdString() << " " << controller.playlistModel()->currentIndex();
}

TEST_F(MultiPaneControllerTest, TC_CTRL_03_PlaylistTargetsFocusedPane)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    controller.playlistModel()->setPaths({m_videoPath, m_audioPath});
    controller.setFocusPane(kSecond);
    EXPECT_EQ(controller.focusedPaneObject(), controller.pane(kSecond));
    ASSERT_TRUE(controller.playPlaylistIndex(kFirst));
    ASSERT_TRUE(waitUntil([&] { return controller.pane(kSecond)->playing(); }));
    EXPECT_EQ(controller.currentPath(), m_videoPath);
    EXPECT_FALSE(controller.pane(kFirst)->hasMedia());
    ASSERT_TRUE(controller.playNext());
    EXPECT_TRUE(waitUntil([&] { return controller.playing() && !controller.hasVideo(); }))
        << controller.stateName().toStdString();
    EXPECT_EQ(controller.currentPath(), m_audioPath);
    ASSERT_TRUE(controller.playPrevious());
    EXPECT_TRUE(waitUntil([&] { return controller.playing() && controller.hasVideo(); }));
    EXPECT_EQ(controller.currentPath(), m_videoPath);
}

#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
using mymedia::tests::HttpFlvLoopbackServer;
namespace stage_c = mymedia::tests::stage_c;
constexpr auto kConnectionLifetime{12s};
constexpr auto kNetworkTimeout{8s};

TEST_F(MultiPaneControllerTest, TC_CTRL_02_LiveSeekIsIgnored)
{
    constexpr double kSeekBeyondLiveEdge{60.0};
    HttpFlvLoopbackServer server{stage_c::liveFlv(), kConnectionLifetime};
    ASSERT_TRUE(server.start());
    MultiPaneController controller{};
    ASSERT_TRUE(controller.openFocused(QString::fromStdString(stage_c::liveUrl(server.port()))));
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.errorMessage().toStdString();
    EXPECT_TRUE(controller.isLive());
    EXPECT_FALSE(controller.seekable());
    PlaybackSession* session{sessionAt(controller, kFirst)};
    ASSERT_NE(session, nullptr);
    const StreamEpoch epoch{session->stats().streamEpoch};
    const double position{controller.positionSec()};
    controller.seekAccurate(kSeekBeyondLiveEdge);
    EXPECT_DOUBLE_EQ(controller.positionSec(), position);
    controller.seekRelative(kSeekBeyondLiveEdge);
    EXPECT_DOUBLE_EQ(controller.positionSec(), position);
    pump(kRefresh);
    EXPECT_EQ(session->stats().streamEpoch, epoch);
    EXPECT_TRUE(controller.playing());
    EXPECT_FALSE(controller.hasError());
}

TEST_F(MultiPaneControllerTest, TC_CTRL_04_CancelAndReplaceInFlightOpen)
{
    const QString local{QString::fromStdString(stage_b::samplePath())};
    for (const bool replace : {false, true})
    {
        SCOPED_TRACE(replace ? "replace" : "cancel");
        HttpFlvLoopbackServer server{{}, stage_c::kWaitLimit, HttpFlvLoopbackServer::Ending::Silent};
        ASSERT_TRUE(server.start());
        MultiPaneController controller{};
        controller.setStreamBackend("ffmpeg");
        const QString url{QString::fromStdString(stage_c::liveUrl(server.port()))};
        const auto start{stage_c::Clock::now()};
        ASSERT_TRUE(controller.openPane(kFirst, url));
        EXPECT_LT(stage_c::Clock::now() - start, kOpenDispatchLimit);
        PaneObject* pane{controller.pane(kFirst)};
        EXPECT_TRUE(pane->opening());
        EXPECT_EQ(pane->stateName(), QStringLiteral("Opening"));
        ASSERT_TRUE(waitUntil([&] { return server.acceptedConnections() == 1U; }, kCancelLimit));
        pump(kBeforeCancel);
        ASSERT_TRUE(pane->opening());
        if (replace)
        {
            ASSERT_TRUE(controller.openPane(kFirst, local));
            ASSERT_TRUE(waitUntil([&] { return pane->playing(); })) << pane->errorMessage().toStdString();
        }
        else
        {
            controller.cancelPaneOpen(kFirst);
            EXPECT_FALSE(pane->opening());
            EXPECT_TRUE(pane->stateName() == "Stopped" || pane->stateName() == "Idle");
        }
        // Even an implementation ignoring cancellation must receive its stale failure before the last assertions.
        server.stop();
        pump(kRefresh);
        EXPECT_FALSE(pane->opening());
        EXPECT_FALSE(pane->hasError()) << pane->errorMessage().toStdString();
        if (replace)
        {
            EXPECT_TRUE(pane->playing());
            EXPECT_EQ(controller.currentPath(), local);
            EXPECT_EQ(pane->displaySource(), local);
            EXPECT_EQ(controller.runtimeActiveSessions(), kSingle);
        }
        else
        {
            EXPECT_TRUE(pane->stateName() == "Stopped" || pane->stateName() == "Idle");
            EXPECT_EQ(controller.runtimeActiveSessions(), 0);
        }
    }
}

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

TEST_F(MultiPaneControllerTest, TC_CTRL_05_LiveFanoutAndBackendIsolation)
{
    constexpr std::size_t kBothBackends{2};
    HttpFlvLoopbackServer server{stage_c::liveFlv(), kConnectionLifetime};
    ASSERT_TRUE(server.start());
    const QString url{QString::fromStdString(stage_c::liveUrl(server.port()))};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    controller.setOsdVisible(true);
    ASSERT_EQ(controller.streamBackend(), QStringLiteral("protocol"));
    ASSERT_EQ(controller.fillCurrentGrid(url), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }, kNetworkTimeout))
        << controller.osdSummary().toStdString() << controller.errorMessage().toStdString();
    EXPECT_TRUE(allPanes(controller, [](const PaneObject& pane) { return pane.isLive() && !pane.seekable(); }));
    const SourceManager& protocol{*(controller.*protocolManager(ProtocolManagerMember{}))};
    const SourceManagerStats stats{protocol.stats()};
    EXPECT_EQ(server.acceptedConnections(), 1U);
    EXPECT_EQ(stats.totalUpstreamOpens, 1U);
    EXPECT_EQ(stats.activeLiveHubs, 1U);
    EXPECT_EQ(stats.activeLiveSubscribers, kQuad);
    EXPECT_GT(stats.totalLiveReuses + stats.mergedWaiters, 0U);
    EXPECT_TRUE(controller.recentUrls().contains(url));
    const QString masked{QString::fromStdString(redactUrlForLog(url.toStdString()))};
    EXPECT_TRUE(masked.contains("***"));
    pump(kRefresh);
    const QString summary{controller.osdSummary()};
    std::cout << summary.toStdString() << std::endl;
    EXPECT_TRUE(summary.contains(masked)) << summary.toStdString();
    EXPECT_FALSE(summary.contains("secret"));
    EXPECT_FALSE(controller.title().contains("secret")) << controller.title().toStdString();
    EXPECT_EQ(controller.focusedPaneObject()->displaySource(), masked);
    controller.setStreamBackend("ffmpeg");
    EXPECT_EQ(controller.streamBackend(), QStringLiteral("ffmpeg"));
    EXPECT_TRUE(allPlaying(controller));
    controller.setLayoutCount(kSixteen);
    constexpr int kFfmpegPane{kQuad};
    ASSERT_TRUE(controller.openPane(kFfmpegPane, url));
    PaneObject* direct{controller.pane(kFfmpegPane)};
    ASSERT_TRUE(waitUntil([&] { return direct->playing(); }, kNetworkTimeout)) << direct->errorMessage().toStdString();
    EXPECT_TRUE(direct->isLive());
    EXPECT_EQ(server.acceptedConnections(), kBothBackends);
    EXPECT_EQ(protocol.stats().totalUpstreamOpens, 1U);
    EXPECT_EQ(protocol.stats().activeLiveSubscribers, kQuad);
    for (int index{}; index < kQuad; ++index)
        EXPECT_TRUE(controller.pane(index)->playing());
}
#endif

TEST_F(MultiPaneControllerTest, TC_CTRL_06_LayoutsAndDoubleClickZoomVisibility)
{
    std::array<VideoItem, kQuad> items;
    HostD3D11Device host{};
#ifdef _WIN32
    ASSERT_TRUE(host.initialize());
#endif
    MultiPaneController controller{&host};
    for (const int count : kLayouts)
    {
        controller.setLayoutCount(count);
        EXPECT_EQ(controller.layoutCount(), count);
    }
    constexpr std::array<int, 5> kInvalidLayouts{-1, 0, 2, 3, 128};
    for (const int invalid : kInvalidLayouts)
    {
        controller.setLayoutCount(invalid);
        EXPECT_EQ(controller.layoutCount(), kLayouts.back());
    }
    controller.setLayoutCount(kQuad);
    for (int index{}; index < kQuad; ++index)
    {
        controller.attachPaneVideoItem(index, &items[index]);
        ASSERT_TRUE(controller.openPane(index, QString::fromStdString(stage_b::samplePath())));
    }
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    controller.setAudioMixMode(kMixAll);
    AudioRouter& router{*(controller.*runtimeMember(RuntimeMember{}))->audioRouter()};
    EXPECT_EQ(router.stats().activeTrackCount, kQuad);
    EXPECT_EQ(controller.hiddenActiveCount(), 0);
    ASSERT_TRUE(waitUntil([&] {
        return std::all_of(items.begin(), items.end(), [](const VideoItem& item) {
            return item.hasFrame() || item.hasGpuLease();
        });
    }));
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);
    for (const VideoItem& item : items)
        EXPECT_TRUE(item.hasFrame() || item.hasGpuLease());
    std::cout << "[B3] HW=" << controller.runtimeHwSessions() << " leases before zoom="
              << std::count_if(items.begin(), items.end(), [](const VideoItem& item) { return item.hasGpuLease(); }) << std::endl;
#ifdef _WIN32
    for (const VideoItem& item : items)
        EXPECT_TRUE(item.hasGpuLease());
#endif
    controller.toggleZoomPane(kFocus);
    EXPECT_EQ(controller.zoomedPane(), kFocus);
    EXPECT_EQ(controller.hiddenActiveCount(), kQuad - kSingle);
    for (int index{}; index < kQuad; ++index)
        EXPECT_EQ(controller.pane(index)->visibleInGrid(), index == kFocus);
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), 1);
    for (int index{}; index < kQuad; ++index)
    {
        if (index != kFocus)
            EXPECT_FALSE(items[index].hasGpuLease()) << index;
    }
    pump(kSettle);
    for (int index{}; index < kQuad; ++index)
    {
        if (index != kFocus)
            EXPECT_FALSE(items[index].hasGpuLease()) << index;
    }
    controller.toggleZoomPane(kFocus);
    pump(kSettle);
    EXPECT_EQ(controller.zoomedPane(), kNoZoom);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);
    controller.setLayoutCount(kSingle);
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kSingle);
    EXPECT_EQ(controller.hiddenActiveCount(), kQuad - kSingle);
    EXPECT_EQ(router.stats().activeTrackCount, kSingle);
    pump(kSettle);
    for (int index{kSecond}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        ASSERT_NE(sessionAt(controller, index), nullptr);
        EXPECT_FALSE(controller.pane(index)->visibleInGrid());
        EXPECT_FALSE(sessionAt(controller, index)->stats().visible);
        EXPECT_EQ(sessionAt(controller, index)->audioTrackId(), kInvalidAudioTrackId);
        EXPECT_FALSE(items[index].hasGpuLease());
    }
    controller.setLayoutCount(kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);
    EXPECT_EQ(controller.hiddenActiveCount(), 0);
    controller.setLayoutCount(kSingle);
    controller.clearHiddenPanes();
    EXPECT_EQ(controller.runtimeActiveSessions(), kSingle);
    EXPECT_EQ(controller.hiddenActiveCount(), 0);
    for (int index{kSecond}; index < kQuad; ++index)
        EXPECT_EQ(sessionAt(controller, index), nullptr);
    controller.shutdown();
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}

TEST_F(MultiPaneControllerTest, VideoItemPausedSnapshotAndInactiveReleaseGpuLease)
{
    VideoItem item{};
    auto lease{std::make_shared<int>()};
    const auto submit{[&] {
        GpuVideoFrame frame{};
        frame.textureHandle = lease.get();
        frame.width = stage_b::kWidth;
        frame.height = stage_b::kHeight;
        frame.lease = lease;
        item.submitGpuFrame(frame);
    }};
    submit();
    pump(kSettle);
    ASSERT_TRUE(item.hasGpuLease());
    EXPECT_GT(lease.use_count(), 1);
    item.setPausedSnapshot(true);
    EXPECT_FALSE(item.hasGpuLease());
    EXPECT_EQ(lease.use_count(), 1);
    item.setPausedSnapshot(false);
    submit();
    ASSERT_TRUE(item.hasGpuLease());
    item.setPaneActive(false);
    EXPECT_FALSE(item.hasGpuLease());
    EXPECT_EQ(lease.use_count(), 1);
    pump(kSettle);
    EXPECT_FALSE(item.hasGpuLease());
    EXPECT_EQ(lease.use_count(), 1);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_07_BatchFillTransportAndClose)
{
    const QString first{QDir::fromNativeSeparators(QString::fromStdString(stage_b::samplePath()))};
    const QString second{m_directory.filePath("second.mp4")};
    ASSERT_TRUE(QFile::copy(first, second));
    const QList<QUrl> urls{QUrl::fromLocalFile(first), QUrl::fromLocalFile(second)};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    ASSERT_TRUE(controller.openFilesFromPane(kSecond, urls));
    ASSERT_TRUE(waitUntil([&] { return controller.pane(kSecond)->playing() && controller.pane(kThird)->playing(); }));
    EXPECT_FALSE(controller.pane(kFirst)->hasMedia());
    EXPECT_EQ(controller.pane(kSecond)->displaySource(), first);
    EXPECT_EQ(controller.pane(kThird)->displaySource(), second);
    EXPECT_EQ(controller.playlistModel()->paths(), (QStringList{first, second}));
    ASSERT_EQ(controller.fillCurrentGrid(first), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    EXPECT_TRUE(allPanes(controller, [&](const PaneObject& pane) { return pane.displaySource() == first; }));
    ASSERT_EQ(controller.fillCurrentGridWithUrls(urls), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    for (int index{}; index < kQuad; ++index)
        EXPECT_EQ(controller.pane(index)->displaySource(), urls.at(index % urls.size()).toLocalFile());
    controller.pauseAllPanes();
    pump(kSettle);
    EXPECT_TRUE(allPanes(controller, [](const PaneObject& pane) { return pane.paused(); }));
    controller.playAllPanes();
    pump(kSettle);
    EXPECT_TRUE(allPlaying(controller));
    controller.stopAllPanes();
    pump(kSettle);
    for (int index{}; index < kQuad; ++index)
        EXPECT_EQ(controller.pane(index)->stateName().toStdString(), "Stopped") << index;
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
    ASSERT_EQ(controller.fillCurrentGrid(first), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    controller.closeAllPanes();
    pump(kSettle);
    EXPECT_TRUE(allPanes(controller, [](const PaneObject& pane) { return !pane.hasMedia() && !pane.playing(); }));
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_07_UiPoliciesReachPlaybackSessions)
{
    // UI values are part of the QML contract, independent of the engine enum ordinals.
    constexpr int kAuto{0};
    constexpr int kForceHw{1};
    constexpr int kForceSw{2};
    constexpr int kForceFull{1};
    constexpr int kForceKeyframes{2};
    constexpr int kForcePaused{3};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    ASSERT_EQ(controller.fillCurrentGrid(QString::fromStdString(stage_b::samplePath())), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    for (int index{}; index < kQuad; ++index)
        ASSERT_NE(sessionAt(controller, index), nullptr);
    controller.setPaneHwDecodePreference(kFocus, kForceHw);
    controller.setPaneDecodeTierPolicy(kFocus, kForceKeyframes);
    pump(kRefresh);
    EXPECT_EQ(controller.pane(kFocus)->hwDecodePreference(), kForceHw);
    EXPECT_EQ(controller.pane(kFocus)->decodeTierPolicy(), kForceKeyframes);
    EXPECT_EQ(controller.pane(kOther)->hwDecodePreference(), kAuto);
    EXPECT_EQ(controller.pane(kOther)->decodeTierPolicy(), kAuto);
    EXPECT_EQ(sessionAt(controller, kFocus)->hwDecodeTelemetry().requestedMode, HwDecodePreference::PreferD3D11VA);
    EXPECT_EQ(sessionAt(controller, kFocus)->stats().decodeTier, DecodeTier::KeyFrameOnly);
    controller.setAllPanesHwDecodePreference(kForceSw);
    controller.setAllPanesDecodeTierPolicy(kForcePaused);
    pump(kRefresh);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(controller.pane(index)->hwDecodePreference(), kForceSw);
        EXPECT_EQ(controller.pane(index)->decodeTierPolicy(), kForcePaused);
        EXPECT_EQ(sessionAt(controller, index)->hwDecodeTelemetry().requestedMode, HwDecodePreference::Disabled);
        EXPECT_EQ(sessionAt(controller, index)->stats().decodeTier, DecodeTier::Suspended);
    }
    controller.setAllPanesHwDecodePreference(kAuto);
    controller.setAllPanesDecodeTierPolicy(kForceFull);
    pump(kRefresh);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(sessionAt(controller, index)->hwDecodeTelemetry().requestedMode, HwDecodePreference::Auto);
        EXPECT_EQ(sessionAt(controller, index)->stats().decodeTier, DecodeTier::Full);
    }
}

TEST_F(MultiPaneControllerTest, TC_CTRL_08_FocusOnlyKeepsNonFocusPanesDormantAndSingleTrackSlot)
{
    constexpr int kInitialFocus{0};
    constexpr int kNewFocus{2};
    constexpr std::size_t kOneTrack{1};
    constexpr std::size_t kFourTracks{kQuad};
    MultiPaneController controller{};
    EngineRuntime& runtime{*(controller.*runtimeMember(RuntimeMember{}))};
    AudioRouter& router{*runtime.audioRouter()};
    auto& panes{controller.*panesMember(PanesMember{})};
    const auto stateOf{[&](int index) {
        return panes[static_cast<std::size_t>(index)].m_session->stats().audioState;
    }};
    const auto framesOf{[&](int index) {
        return panes[static_cast<std::size_t>(index)].m_session->stats().decodedAudioFrames;
    }};
    const auto trackOf{[&](int index) {
        return panes[static_cast<std::size_t>(index)].m_session->audioTrackId();
    }};
    const auto snapshotStates{[&] {
        QStringList states{};
        for (int index{}; index < kQuad; ++index)
            states << QString::number(static_cast<int>(stateOf(index)));
        return states.join(QStringLiteral(","));
    }};

    EXPECT_EQ(controller.audioMixMode(), kFocusOnly);
    EXPECT_EQ(controller.focusPane(), kInitialFocus);
    controller.setLayoutCount(kQuad);
    for (int index{}; index < kQuad; ++index)
        ASSERT_TRUE(controller.openPane(index, QString::fromStdString(stage_b::samplePath()))) << "pane " << index;
    EXPECT_EQ(controller.focusPane(), kInitialFocus);

    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    for (int index{}; index < kQuad; ++index)
        ASSERT_NE(sessionAt(controller, index), nullptr);

    // Default FocusOnly: only the focus pane owns a router track; the other three stay Dormant.
    const bool initialReady{waitUntil([&] {
        const AudioRouterStats stats{router.stats()};
        return stateOf(kInitialFocus) == AudioActivationState::Active && stats.activeTrackCount == kOneTrack
            && stats.audibleTrackCount == kOneTrack;
    }, kRefresh)};
    EXPECT_TRUE(initialReady) << snapshotStates().toStdString();
    pump(kSettle);
    const AudioRouterStats initial{router.stats()};
    std::cout << "[B3] focus-only default active=" << initial.activeTrackCount << " audible=" << initial.audibleTrackCount
              << " focus=" << controller.focusPane() << " states=" << snapshotStates().toStdString()
              << " slots=" << initial.activeTrackCount << "/" << kMaxAudioRouterTracks << std::endl;
    EXPECT_EQ(initial.activeTrackCount, kOneTrack);
    EXPECT_EQ(initial.audibleTrackCount, kOneTrack);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        if (index == kInitialFocus)
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Active);
            EXPECT_NE(trackOf(index), kInvalidAudioTrackId);
            EXPECT_NE(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
            EXPECT_GT(framesOf(index), 0U);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
            EXPECT_EQ(framesOf(index), 0U);
        }
    }
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);

    // Move focus to pane 2: the old owner releases gracefully and the new owner takes over.
    controller.setFocusPane(kNewFocus);
    EXPECT_EQ(controller.focusPane(), kNewFocus);
    const uint64_t releasedFrames{framesOf(kInitialFocus)};
    const bool switched{waitUntil([&] {
        const AudioRouterStats stats{router.stats()};
        return stateOf(kNewFocus) == AudioActivationState::Active && stats.activeTrackCount == kOneTrack
            && stats.audibleTrackCount == kOneTrack;
    }, kStateTimeout)};
    ASSERT_TRUE(switched) << snapshotStates().toStdString();
    pump(kSettle);
    const AudioRouterStats afterSwitch{router.stats()};
    std::cout << "[B3] focus-only switched focus=" << controller.focusPane() << " active=" << afterSwitch.activeTrackCount
              << " audible=" << afterSwitch.audibleTrackCount << " states=" << snapshotStates().toStdString()
              << " releasedFrames=" << releasedFrames << "->" << framesOf(kInitialFocus) << std::endl;
    EXPECT_EQ(afterSwitch.activeTrackCount, kOneTrack);
    EXPECT_EQ(afterSwitch.audibleTrackCount, kOneTrack);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        if (index == kNewFocus)
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Active);
            EXPECT_NE(trackOf(index), kInvalidAudioTrackId);
            EXPECT_NE(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
            EXPECT_GT(framesOf(index), 0U);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
        }
    }
    EXPECT_EQ(framesOf(kInitialFocus), releasedFrames);
    EXPECT_EQ(framesOf(1), 0U);
    EXPECT_EQ(framesOf(3), 0U);

    // MixAll: all four visible panes activate in the router.
    controller.setAudioMixMode(kMixAll);
    EXPECT_EQ(controller.audioMixMode(), kMixAll);
    const bool allActive{waitUntil([&] {
        const AudioRouterStats stats{router.stats()};
        if (stats.activeTrackCount != kFourTracks || stats.audibleTrackCount != kFourTracks)
            return false;
        for (int index{}; index < kQuad; ++index)
        {
            if (stateOf(index) != AudioActivationState::Active || trackOf(index) == kInvalidAudioTrackId)
                return false;
        }
        return true;
    }, kStateTimeout)};
    ASSERT_TRUE(allActive) << snapshotStates().toStdString();
    pump(kSettle);
    const AudioRouterStats mixed{router.stats()};
    std::cout << "[B3] mix-all active=" << mixed.activeTrackCount << " audible=" << mixed.audibleTrackCount
              << " states=" << snapshotStates().toStdString() << std::endl;
    EXPECT_EQ(mixed.activeTrackCount, kFourTracks);
    EXPECT_EQ(mixed.audibleTrackCount, kFourTracks);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(stateOf(index), AudioActivationState::Active);
        EXPECT_NE(trackOf(index), kInvalidAudioTrackId);
        EXPECT_NE(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
        EXPECT_GT(framesOf(index), 0U);
    }

    constexpr double kInitialGain{0.5};
    constexpr double kVolumeDelta{0.125};
    controller.setFocusedMuted(true);
    EXPECT_TRUE(controller.muted());
    EXPECT_TRUE(controller.pane(kNewFocus)->muted());
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks - kOneTrack);
    controller.toggleMute();
    pump(kSettle);
    EXPECT_FALSE(controller.muted());
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks);
    // Start the solo checks from an explicit unmuted state even if toggleMute failed.
    controller.setPaneMuted(kNewFocus, false);
    pump(kSettle);
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks);
    controller.setPaneSolo(kNewFocus, true);
    pump(kSettle);
    EXPECT_TRUE(controller.solo());
    EXPECT_TRUE(controller.pane(kNewFocus)->solo());
    EXPECT_EQ(router.stats().audibleTrackCount, kOneTrack);
    controller.setPaneSolo(kNewFocus, false);
    pump(kSettle);
    EXPECT_FALSE(controller.solo());
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks);
    controller.setPaneGain(kNewFocus, kInitialGain);
    EXPECT_DOUBLE_EQ(controller.volume(), kInitialGain);
    EXPECT_DOUBLE_EQ(controller.pane(kNewFocus)->gain(), kInitialGain);
    controller.adjustVolume(kVolumeDelta);
    EXPECT_DOUBLE_EQ(controller.volume(), kInitialGain + kVolumeDelta);
    EXPECT_FLOAT_EQ(panes[kNewFocus].m_gain, kInitialGain + kVolumeDelta);
    controller.setPaneMuted(kOther, true);
    pump(kSettle);
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks - kOneTrack);
    controller.setPaneMuted(kOther, false);
    pump(kSettle);
    EXPECT_EQ(router.stats().audibleTrackCount, kFourTracks);

    // Back to FocusOnly: non-focus panes retire to Dormant and free their router slots.
    controller.setAudioMixMode(kFocusOnly);
    EXPECT_EQ(controller.audioMixMode(), kFocusOnly);
    const AudioRouterStats retired{router.stats()};
    EXPECT_EQ(retired.activeTrackCount, kOneTrack);
    EXPECT_EQ(retired.audibleTrackCount, kOneTrack);
    std::array<uint64_t, kQuad> retiredFrames{};
    for (int index{}; index < kQuad; ++index)
        retiredFrames[static_cast<std::size_t>(index)] = framesOf(index);
    pump(kSettle);
    const AudioRouterStats focusAgain{router.stats()};
    std::cout << "[B3] back-to-focus active=" << focusAgain.activeTrackCount << " audible=" << focusAgain.audibleTrackCount
              << " states=" << snapshotStates().toStdString() << std::endl;
    EXPECT_EQ(focusAgain.activeTrackCount, kOneTrack);
    EXPECT_EQ(focusAgain.audibleTrackCount, kOneTrack);
    for (int index{}; index < kQuad; ++index)
    {
        SCOPED_TRACE(index);
        if (index == kNewFocus)
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Active);
            EXPECT_NE(trackOf(index), kInvalidAudioTrackId);
            EXPECT_NE(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].m_audioTrack, kInvalidAudioTrackId);
            EXPECT_EQ(framesOf(index), retiredFrames[static_cast<std::size_t>(index)]);
        }
    }
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);

    controller.shutdown();
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}
TEST_F(MultiPaneControllerTest, TC_CTRL_09_RuntimeAndFocusedOsdSwitchLanguages)
{
    QQmlEngine engine{};
    I18nManager i18n{&engine};
    VideoItem item{};
    MultiPaneController controller{nullptr, &i18n};
    ASSERT_TRUE(i18n.setLanguage(QStringLiteral("en")));
    ASSERT_EQ(i18n.language(), QStringLiteral("en"));
    controller.attachPaneVideoItem(kFirst, &item);
    controller.setOsdVisible(true);
    ASSERT_TRUE(controller.openFocused(QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); }));
    pump(kRefresh);
    EngineRuntime& runtime{*(controller.*runtimeMember(RuntimeMember{}))};
    const AudioRouterStats audio{runtime.audioRouter()->stats()};
    EXPECT_EQ(controller.runtimeHwSessions(), static_cast<int>(runtime.stats().activeHwSessions));
    EXPECT_EQ(controller.runtimeDegradedSessions(), static_cast<int>(runtime.stats().degradedSessionCount));
    EXPECT_DOUBLE_EQ(controller.audioCallbackP99Us(), audio.callbackDurationP99Us);
    EXPECT_EQ(controller.audioUnderrunCount(), audio.underrunCount);
    EXPECT_GT(controller.workingSetMiB(), 0.0);
    const QString summary{controller.osdSummary()};
    std::cout << summary.toStdString() << std::endl;
    const qsizetype split{summary.indexOf("Focus Pane #1")};
    ASSERT_GT(split, 0);
    const QString global{summary.left(split)};
    const QString focused{summary.mid(split)};
    for (const char* field : {"Global Runtime", "Layout: 1", "Active 1", "Visible 1", "Hidden 0", "HW", "SW",
             "Degraded", "FocusOnly", "P99", "Underrun", "Memory", "MiB", "Upstream 1", "Merged", "Hubs", "Reuse", "Subs"})
        EXPECT_TRUE(global.contains(QLatin1String{field})) << field;
    EXPECT_TRUE(global.contains(controller.streamBackend(), Qt::CaseInsensitive));
    EXPECT_TRUE(focused.contains(controller.focusedPaneObject()->displaySource()));
    for (const char* field : {"Source", "Playing", "Tier", "fps", "Packets", "Clock"})
        EXPECT_TRUE(focused.contains(QLatin1String{field}, Qt::CaseInsensitive)) << field;
    EXPECT_TRUE(focused.contains(controller.focusedPaneObject()->hwActive() ? "HW" : "SW"));
    EXPECT_TRUE(focused.contains(QRegularExpression{R"(\d+(?:\.\d+)?\s*(?:[KMG]i?B|bytes|B)\b)"}));
    i18n.toggleLanguage();
    ASSERT_TRUE(i18n.isChinese());
    ASSERT_EQ(i18n.language(), QStringLiteral("zh_CN"));
    pump(kRefresh);
    const QString translated{controller.osdSummary()};
    std::cout << translated.toStdString() << std::endl;
    EXPECT_FALSE(translated.contains(QChar::ReplacementCharacter));
    EXPECT_FALSE(translated.contains("Global Runtime"));
    EXPECT_FALSE(translated.contains("Focus Pane"));
    const QRegularExpression han{QStringLiteral("\\p{Han}")};
    const QStringList sections{translated.split("\n\n")};
    constexpr int kSectionCount{2};
    ASSERT_EQ(sections.size(), kSectionCount);
    const QStringList globalLines{sections.front().split('\n')};
    const QStringList focusLines{sections.back().split('\n')};
    const auto checkSection{[&](const QStringList& lines, const QString& heading, const QStringList& labels) {
        ASSERT_FALSE(lines.isEmpty());
        EXPECT_EQ(lines.front(), heading);
        EXPECT_TRUE(heading.contains(han));
        const QStringList body{lines.mid(1)};
        ASSERT_EQ(body.size(), labels.size()) << translated.toStdString();
        for (qsizetype index{}; index < body.size(); ++index)
        {
            SCOPED_TRACE(body.at(index).toStdString());
            EXPECT_TRUE(body.at(index).contains(han));
            EXPECT_FALSE(body.at(index).startsWith(labels.at(index)));
        }
    }};
    checkSection(globalLines, MultiPaneController::tr("[Global Runtime]"),
                 {"Layout:", "Decode:", "Audio:", "Memory:", "Source:"});
    checkSection(focusLines, MultiPaneController::tr("[Focus Pane #%1]").arg(kFirst + 1),
                 {"Source:", "Codec:", "State:", "Rate:", "Buffer:", "Clock:"});
    const QString layout{MultiPaneController::tr("Layout: %1 (Active %2 / Visible %3 / Hidden %4)")
                             .arg(kSingle).arg(kSingle).arg(kSingle).arg(0)};
    EXPECT_TRUE(layout.contains(han));
    EXPECT_TRUE(globalLines.contains(layout));
    const QString source{MultiPaneController::tr("Source: %1").arg(controller.focusedPaneObject()->displaySource())};
    EXPECT_TRUE(source.contains(han));
    EXPECT_TRUE(focusLines.contains(source));
    EXPECT_FALSE(translated.contains("FocusOnly"));
    EXPECT_FALSE(translated.contains("Underrun"));
    EXPECT_FALSE(translated.contains("Upstream"));
    EXPECT_FALSE(translated.contains("Packets"));
    EXPECT_FALSE(translated.contains("Epoch"));
    i18n.toggleLanguage();
    pump(kRefresh);
    EXPECT_FALSE(i18n.isChinese());
    EXPECT_TRUE(controller.osdSummary().contains("Global Runtime"));
    EXPECT_TRUE(controller.osdSummary().contains("Focus Pane #1"));
}

class QmlWarnings final
{
public:
    QmlWarnings()
    {
        std::lock_guard lock{m_mutex};
        m_target = &m_messages;
        m_previous = qInstallMessageHandler(capture);
    }

    void observe(QQmlEngine& engine)
    {
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError>& errors) {
            std::lock_guard lock{m_mutex};
            for (const QQmlError& error : errors)
                m_messages.append(error.toString());
        });
    }

    ~QmlWarnings()
    {
        qInstallMessageHandler(m_previous);
        std::lock_guard lock{m_mutex};
        m_target = nullptr;
        EXPECT_TRUE(m_messages.isEmpty()) << m_messages.join('\n').toStdString();
    }

private:
    static void capture(QtMsgType type, const QMessageLogContext& context, const QString& message)
    {
        if (type != QtWarningMsg && type != QtCriticalMsg && type != QtFatalMsg)
            return;
        std::lock_guard lock{m_mutex};
        if (m_target)
            m_target->append(QStringLiteral("%1:%2 %3").arg(QString::fromUtf8(context.file)).arg(context.line).arg(message));
    }

    inline static std::mutex m_mutex{};
    inline static QStringList* m_target{};
    QtMessageHandler m_previous{};
    QStringList m_messages{};
};

QVariantMap initialProperties(const QString& name, MultiPaneController& controller, I18nManager& i18n)
{
    QVariantMap properties{};
    if (name != "TitleBar" && name != "ShortcutsPopup")
        properties.insert("controller", QVariant::fromValue(&controller));
    if (name == "Main" || name == "ToolsPopup")
        properties.insert("i18n", QVariant::fromValue(&i18n));
    if (name == "Main")
        properties.insert("visible", false);
    if (name == "TitleBar")
    {
        properties.insert("mediaTitle", QString{});
        properties.insert("toolsOpen", false);
    }
    if (name == "ControlBar" || name == "StageContextMenu")
        properties.insert("fullscreen", false);
    if (name == "ControlBar" || name == "StageContextMenu" || name == "PlaylistDrawer")
        properties.insert("drawerOpen", false);
    if (name == "ControlBar")
        properties.insert("controlsVisible", true);
    return properties;
}

TEST_F(MultiPaneControllerTest, TC_QML_01_AllComponentsLoadWithoutWarnings)
{
    for (const QString& name : QStringList{"Main", "MultiPaneStage", "TitleBar", "ControlBar", "PlaylistDrawer",
             "ToolsPopup", "OpenStreamDialog", "ConcurrencyConsole", "StageContextMenu", "ShortcutsPopup", "FontSettingsPopup"})
    {
        SCOPED_TRACE(name.toStdString());
        QmlWarnings warnings{};
        QQmlEngine engine{};
        warnings.observe(engine);
        I18nManager i18n{&engine};
        MultiPaneController controller{nullptr, &i18n};
        QQmlComponent component{&engine};
        component.loadFromModule("MyMedia.Player", name);
        EXPECT_TRUE(component.isReady()) << component.errorString().toStdString();
        if (!component.isReady())
            continue;
        std::unique_ptr<QObject> object{component.createWithInitialProperties(initialProperties(name, controller, i18n))};
        EXPECT_NE(object, nullptr) << component.errorString().toStdString();
        pump(kSettle);
        EXPECT_TRUE(component.errors().isEmpty()) << component.errorString().toStdString();
        controller.shutdown();
        object.reset();
        pump(kSettle);
        EXPECT_EQ(controller.runtimeActiveSessions(), 0);
    }
}

// Repeater delegates and Loader items belong to the visual tree. Their QObject
// owner does not necessarily descend from the window.
template<class Item>
QList<Item*> visualItems(QQuickItem* parent, const QString& name = {})
{
    QList<Item*> matches{};
    for (QQuickItem* child : parent->childItems())
    {
        Item* item{qobject_cast<Item*>(child)};
        if (item && (name.isEmpty() || item->objectName() == name))
            matches.append(item);
        matches.append(visualItems<Item>(child, name));
    }
    return matches;
}

void checkPaneItems(QQuickWindow& window, MultiPaneController& controller, int count, bool playingVideo)
{
    const auto& panes{controller.*panesMember(PanesMember{})};
    const QList<VideoItem*> videos{visualItems<VideoItem>(window.contentItem())};
    ASSERT_EQ(videos.size(), count); // Include hidden duplicates.
    QSet<int> indices{};
    for (VideoItem* video : videos)
    {
        PaneObject* owner{};
        for (QQuickItem* parent{video->parentItem()}; parent && !owner; parent = parent->parentItem())
            owner = parent->property("dataSource").value<PaneObject*>();
        ASSERT_NE(owner, nullptr);
        const int index{owner->paneIndex()};
        SCOPED_TRACE(index);
        ASSERT_GE(index, kFirst);
        ASSERT_LT(index, count);
        EXPECT_FALSE(indices.contains(index));
        indices.insert(index);
        EXPECT_EQ(owner, controller.pane(index));
        EXPECT_TRUE(owner->visibleInGrid());
        EXPECT_EQ(panes[static_cast<std::size_t>(index)].m_item.data(), video);
        EXPECT_EQ(video->window(), &window);
        EXPECT_EQ(video->objectName(), QStringLiteral("videoItem"));
        EXPECT_EQ(video->isVisible(), playingVideo);
        if (playingVideo)
        {
            EXPECT_TRUE(owner->playing());
            EXPECT_TRUE(owner->hasVideo());
            EXPECT_GT(video->width(), 0.0);
            EXPECT_GT(video->height(), 0.0);
            for (QQuickItem* item{video}; item; item = item->parentItem())
                EXPECT_GT(item->opacity(), 0.0);
        }
    }
    EXPECT_EQ(indices.size(), count);
}

void checkToolButtons(QObject& popup, MultiPaneController& controller)
{
    QQuickItem* content{popup.property("contentItem").value<QQuickItem*>()};
    ASSERT_NE(content, nullptr);
    const QList<QQuickItem*> items{visualItems<QQuickItem>(content)};
    const auto button{[&](const QString& label) -> QQuickItem* {
        for (QQuickItem* item : items)
            if (item->property("text").toString() == label && item->metaObject()->indexOfSignal("clicked()") >= 0)
                return item;
        return nullptr;
    }};
    QQuickItem* focus{button("Focus only")};
    QQuickItem* mix{button("Mix all")};
    QQuickItem* protocol{button("Protocol")};
    QQuickItem* ffmpeg{button("FFmpeg")};
    ASSERT_NE(focus, nullptr);
    ASSERT_NE(mix, nullptr);
    ASSERT_NE(protocol, nullptr);
    ASSERT_NE(ffmpeg, nullptr);
    for (QQuickItem* item : {focus, mix, protocol, ffmpeg})
        EXPECT_TRUE(item->isVisible());
    ASSERT_TRUE(mix->isEnabled());
    ASSERT_TRUE(QMetaObject::invokeMethod(mix, "clicked"));
    EXPECT_EQ(controller.audioMixMode(), kMixAll);
    EXPECT_TRUE(mix->property("light").toBool());
    ASSERT_TRUE(focus->isEnabled());
    ASSERT_TRUE(QMetaObject::invokeMethod(focus, "clicked"));
    EXPECT_EQ(controller.audioMixMode(), kFocusOnly);
    EXPECT_TRUE(focus->property("light").toBool());
    ASSERT_TRUE(ffmpeg->isEnabled());
    ASSERT_TRUE(QMetaObject::invokeMethod(ffmpeg, "clicked"));
    EXPECT_EQ(controller.streamBackend(), QStringLiteral("ffmpeg"));
    EXPECT_TRUE(ffmpeg->property("light").toBool());
#if MYMEDIA_HAS_PROTOCOL
    ASSERT_TRUE(protocol->isEnabled());
    ASSERT_TRUE(QMetaObject::invokeMethod(protocol, "clicked"));
    EXPECT_EQ(controller.streamBackend(), QStringLiteral("protocol"));
    EXPECT_TRUE(protocol->property("light").toBool());
#else
    EXPECT_FALSE(protocol->isEnabled());
#endif
}

QObject* loadedPopup(QQuickWindow& window)
{
    for (QObject* child : window.findChildren<QObject*>())
    {
        if (child->inherits("QQuickLoader") && child->property("active").toBool())
        {
            QObject* item{child->property("item").value<QObject*>()};
            if (item && item->metaObject()->indexOfProperty("opened") >= 0)
                return item;
        }
    }
    return nullptr;
}

TEST_F(MultiPaneControllerTest, TC_QML_02_MainRuntimeLoadersAndShutdown)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    QmlWarnings warnings{};
    QQmlEngine engine{};
    warnings.observe(engine);
    I18nManager i18n{&engine};
    MultiPaneController controller{nullptr, &i18n};
    ASSERT_TRUE(i18n.setLanguage(QStringLiteral("en")));
    QQmlComponent component{&engine};
    component.loadFromModule("MyMedia.Player", "Main");
    ASSERT_TRUE(component.isReady()) << component.errorString().toStdString();
    std::unique_ptr<QObject> root{component.createWithInitialProperties(initialProperties("Main", controller, i18n))};
    ASSERT_NE(root, nullptr) << component.errorString().toStdString();
    QQuickWindow* window{qobject_cast<QQuickWindow*>(root.get())};
    ASSERT_NE(window, nullptr);
    EXPECT_FALSE(window->isVisible());
    EXPECT_EQ(window->property("controller").value<MultiPaneController*>(), &controller);
    // A hidden window receives no platform resize event to size its scene.
    ASSERT_FALSE(window->size().isEmpty());
    window->contentItem()->setSize(window->size());
    for (const int count : {kSingle, kQuad, kSixteen, kSingle})
    {
        SCOPED_TRACE(count);
        controller.setLayoutCount(count);
        ASSERT_TRUE(waitUntil([&] { return visualItems<VideoItem>(window->contentItem()).size() == count; }, kRefresh))
            << visualItems<VideoItem>(window->contentItem()).size();
        ASSERT_NO_FATAL_FAILURE(checkPaneItems(*window, controller, count, false));
        ASSERT_EQ(controller.fillCurrentGrid(m_videoPath), count);
        ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
        ASSERT_NO_FATAL_FAILURE(checkPaneItems(*window, controller, count, true));
        controller.closeAllPanes();
        EXPECT_EQ(controller.runtimeActiveSessions(), 0);
    }
    controller.setOsdVisible(true);
    pump(kRefresh);
    QObject* osd{window->findChild<QObject*>("osdText")};
    EXPECT_NE(osd, nullptr);
    if (osd)
        EXPECT_EQ(osd->property("text").toString(), controller.osdSummary());
    for (const char* property : {"toolsOpen", "consoleOpen", "streamOpen"})
    {
        SCOPED_TRACE(property);
        EXPECT_TRUE(window->setProperty(property, true));
        ASSERT_TRUE(waitUntil([&] { return loadedPopup(*window) != nullptr; }, kCancelLimit));
        ASSERT_TRUE(waitUntil([&] {
            QObject* popup{loadedPopup(*window)};
            return popup && popup->property("opened").toBool();
        }, kRefresh));
        QObject* popup{loadedPopup(*window)};
        if (QLatin1String{property} == "toolsOpen")
            ASSERT_NO_FATAL_FAILURE(checkToolButtons(*popup, controller));
        if (QLatin1String{property} == "consoleOpen")
        {
            EXPECT_TRUE(window->property("consoleOpen").toBool());
            EXPECT_FALSE(popup->property("modal").toBool());
            ASSERT_TRUE(window->property("popupActive").isValid());
            EXPECT_FALSE(window->property("popupActive").toBool());
            // Exercise the actual Escape handler while the test window stays hidden.
            QObject* escape{};
            for (QObject* child : window->findChildren<QObject*>())
                if (child->inherits("QQuickShortcut") && child->property("sequence").toString() == "Esc")
                    escape = child;
            ASSERT_NE(escape, nullptr);
            ASSERT_TRUE(escape->property("enabled").toBool());
            ASSERT_TRUE(QMetaObject::invokeMethod(escape, "activated"));
            EXPECT_FALSE(window->property("consoleOpen").toBool());
        }
        else
            EXPECT_TRUE(window->setProperty(property, false));
        EXPECT_TRUE(waitUntil([&] { return !loadedPopup(*window); }, kRefresh));
    }
    ASSERT_TRUE(controller.openFile(m_videoPath));
    EXPECT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.errorMessage().toStdString();
    EXPECT_EQ(controller.runtimeActiveSessions(), kSingle);
    controller.shutdown();
    root.reset();
    pump(kSettle);
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}

TEST_F(MultiPaneControllerTest, TC_QML_02_KeepsTransportCenteredAndPlaybackIconsInSync)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    I18nManager i18n{nullptr};
    MultiPaneController controller{&store, &i18n};
    QmlWarnings warnings{};
    QQmlApplicationEngine engine{};
    warnings.observe(engine);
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
    const QList<QQuickItem*> badges{visualItems<QQuickItem>(window->contentItem(), QStringLiteral("playbackHudIcon"))};
    ASSERT_EQ(badges.size(), kSingle);
    QQuickItem* hud{badges.front()};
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
        ASSERT_TRUE(waitUntil([window, size] { return window->contentItem()->size() == size; }));
        EXPECT_LT(elapsedTime->x() + elapsedTime->width(), transport->x());
        EXPECT_LT(transport->x() + transport->width(), options->x());
        EXPECT_EQ(transport->mapToScene(transport->boundingRect().center()).x(), size.width() / 2);
    }
    const auto checkIcons{[play, hud](const QString& file) {
        const QUrl source{QQmlProperty::read(play, QStringLiteral("icon.source")).toUrl()};
        EXPECT_EQ(source.fileName(), file);
        EXPECT_EQ(hud->property("source").toUrl(), source);
    }};
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    ASSERT_TRUE(controller.openFile(m_audioPath));
    ASSERT_TRUE(waitUntil([&controller] { return controller.playing(); }));
    EXPECT_EQ(title->property("text").toString(), controller.title());
    controller.togglePlayPause();
    ASSERT_TRUE(waitUntil([&controller] { return controller.paused(); }));
    EXPECT_TRUE(waitUntil([&] { return hud->isVisible() && hud->opacity() > 0.0; }, kRefresh));
    EXPECT_EQ(title->property("text").toString(), controller.title());
    checkIcons(QStringLiteral("play.svg"));
    controller.togglePlayPause();
    ASSERT_TRUE(waitUntil([&controller] { return controller.playing(); }));
    checkIcons(QStringLiteral("pause.svg"));
    controller.stop();
    EXPECT_TRUE(title->property("text").toString().isEmpty());
}

TEST_F(MultiPaneControllerTest, TC_QML_02_AppliesInstalledFontAndFallsBackWhenUnavailable)
{
    AppConfigStore store{m_directory.filePath(QStringLiteral("cfg"))};
    AppConfig config{};
    config.fontFamily = QStringLiteral("Unavailable Font For MyMedia Test");
    ASSERT_TRUE(store.save(config));
    I18nManager i18n{nullptr};
    MultiPaneController controller{&store, &i18n};
    EXPECT_TRUE(controller.fontFamily().isEmpty());
    ASSERT_TRUE(i18n.setLanguage(QStringLiteral("zh")));
    QmlWarnings warnings{};
    QQmlApplicationEngine engine{};
    warnings.observe(engine);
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
    ASSERT_TRUE(waitUntil([window] {
        QObject* tools{window->findChild<QObject*>(QStringLiteral("toolsPopup"))};
        return tools && tools->property("opened").toBool();
    }));
    QObject* entry{window->findChild<QObject*>(QStringLiteral("fontSettingsEntry"))};
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(entry, "triggered"));
    ASSERT_TRUE(waitUntil([window] {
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
    MultiPaneController restored{&store, &i18n};
    EXPECT_EQ(restored.fontFamily(), family);
    restored.setFontFamily({});
    EXPECT_TRUE(restored.fontFamily().isEmpty());
}

} // namespace
