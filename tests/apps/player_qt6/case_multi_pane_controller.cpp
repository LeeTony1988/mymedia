#include <iostream>
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
#include "integration/stage_c_loopback_servers.h"
#include "integration/stage_c_media.h"
#endif
#include "integration/stage_b_media.h"
#include "integration/stage_b_audio.h"
#include "host_d3d11.h"
#include "multi_pane_controller.h"
#include "vsync_scheduler.h"
#include <QFileInfo>
#include <QQmlComponent>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <mutex>
#include <thread>
#include <QThread>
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
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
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
    using Pointer = std::shared_ptr<EngineRuntime> MultiPaneController::*;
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

struct EventMember
{
    friend auto eventMember(EventMember);
};

template<auto Member>
struct ObserveEvent
{
    friend auto eventMember(EventMember) { return Member; }
};
template struct ObserveEvent<&MultiPaneController::queuePaneEvent>;

struct ScheduledPanesMember
{
    friend auto scheduledPanesMember(ScheduledPanesMember);
};

template<auto Member>
struct ObserveScheduledPanes
{
    friend auto scheduledPanesMember(ScheduledPanesMember) { return Member; }
};
template struct ObserveScheduledPanes<&VsyncScheduler::m_panes>;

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
constexpr double kBoostTestVolume{0.6};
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

constexpr double kLocalRate{1.5};

TEST_F(MultiPaneControllerTest, PlaybackSpeedCtl01PaneIndependenceAndFocus)
{
    constexpr std::array<double, kQuad> kRates{kLocalRate, 0.5, 2.25, kDefaultPlaybackRate};
    constexpr int kOrder[]{kSecond, kThird, kFirst};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    controller.setFocusPane(kFirst);
    for (int index{kFirst}; index <= kThird; ++index)
        ASSERT_TRUE(controller.setPanePlaybackRate(index, kRates[index]));
    QSignalSpy changed{&controller, &MultiPaneController::focusedPaneChanged};
    ASSERT_TRUE(changed.isValid());
    for (int focus : kOrder)
    {
        changed.clear();
        controller.setFocusPane(focus);
        EXPECT_FALSE(changed.isEmpty());
        EXPECT_EQ(controller.focusPane(), focus);
        EXPECT_EQ(controller.playbackRate(), kRates[focus]);
        EXPECT_EQ(controller.property("playbackRate").toDouble(), kRates[focus]);
        for (int index{}; index < kQuad; ++index)
            EXPECT_EQ(controller.pane(index)->playbackRate(), kRates[index]);
    }
}

TEST_F(MultiPaneControllerTest, PlaybackSpeedCtl02BoundariesAndBatch)
{
    constexpr double kInvalidRates[]{0.0, -1.0, 100.0, std::numeric_limits<double>::quiet_NaN()};
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    EXPECT_EQ(controller.minimumPlaybackRate(), kMinPlaybackRate);
    EXPECT_EQ(controller.maximumPlaybackRate(), kMaxPlaybackRate);
    EXPECT_EQ(controller.property("minimumPlaybackRate").toDouble(), kMinPlaybackRate);
    EXPECT_EQ(controller.property("maximumPlaybackRate").toDouble(), kMaxPlaybackRate);
    ASSERT_TRUE(controller.setPlaybackRate(kMaxPlaybackRate));
    for (double invalid : kInvalidRates)
    {
        EXPECT_FALSE(controller.setPlaybackRate(invalid));
        EXPECT_EQ(controller.playbackRate(), kMaxPlaybackRate);
        EXPECT_EQ(controller.focusedPaneObject()->playbackRate(), kMaxPlaybackRate);
    }
    controller.setAllPanesPlaybackRate(kLocalRate);
    EXPECT_TRUE(allPanes(controller, [](const PaneObject& pane) { return pane.playbackRate() == kLocalRate; }));
}

TEST_F(MultiPaneControllerTest, PlaybackSpeedCtl03LocalOsdAndLiveReset)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
    namespace media = mymedia::tests::stage_c;
    constexpr std::chrono::seconds kServerLifetime{12s};
    mymedia::tests::HttpFlvLoopbackServer server{media::liveFlv(), kServerLifetime};
    ASSERT_TRUE(server.start());
#endif
    I18nManager i18n{nullptr};
    VideoItem view{};
    MultiPaneController controller{nullptr, &i18n};
    controller.attachPaneVideoItem(kFirst, &view);
    ASSERT_TRUE(i18n.setLanguage("en"));
    ASSERT_TRUE(controller.setPlaybackRate(kLocalRate));
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); })) << controller.errorMessage().toStdString();
    controller.togglePlayPause();
    ASSERT_TRUE(waitUntil([&] { return controller.paused(); }));
    ASSERT_EQ(controller.playbackRate(), kLocalRate);
    ASSERT_TRUE(controller.paneSessionStats(kFirst).has_value());
    EXPECT_EQ(controller.paneSessionStats(kFirst)->playbackRate, kLocalRate);
    controller.setOsdVisible(true);
    EXPECT_TRUE(waitUntil([&] { return controller.osdSummary().contains(QStringLiteral("Speed: 1.5x")); }))
        << controller.osdSummary().toStdString();
    ASSERT_TRUE(i18n.setLanguage("zh"));
    EXPECT_TRUE(waitUntil([&] { return controller.osdSummary().contains(QStringLiteral("\u500d\u901f\uff1a1.5x")); }))
        << controller.osdSummary().toStdString();
#if MYMEDIA_HAS_PROTOCOL && defined(_WIN32)
    constexpr double kRejectedRate{2.0};
    ASSERT_TRUE(controller.openFocused(QString::fromStdString(media::liveUrl(server.port()))));
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && controller.isLive(); }))
        << controller.errorMessage().toStdString();
    EXPECT_EQ(controller.playbackRate(), kDefaultPlaybackRate);
    EXPECT_FALSE(controller.setPlaybackRate(kRejectedRate));
    EXPECT_EQ(controller.pane(kFirst)->playbackRate(), kDefaultPlaybackRate);
    ASSERT_TRUE(controller.paneSessionStats(kFirst).has_value());
    EXPECT_EQ(controller.paneSessionStats(kFirst)->playbackRate, kDefaultPlaybackRate);
#endif
}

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

TEST_F(MultiPaneControllerTest, PlaybackErrorReleasesResourcesAndAllowsRetry)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    const auto& pane{(controller.*panesMember(PanesMember{}))[kFirst]};
    VsyncScheduler* scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    const auto& scheduled{scheduler->*scheduledPanesMember(ScheduledPanesMember{})};
    AudioRouter& router{*(controller.*runtimeMember(RuntimeMember{}))->audioRouter()};
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && item.hasFrame(); }));
    ASSERT_EQ(controller.runtimeActiveSessions(), kSingle);
    ASSERT_EQ(router.stats().activeTrackCount, kSingle);
    ASSERT_EQ(scheduled.count(kFirst), 1U);
    PlayerEvent error{};
    error.type = PlayerEventType::Error;
    error.error.message = "Playback failed";
    (controller.*eventMember(EventMember{}))(kFirst, pane.m_sessionGeneration, error);
    ASSERT_TRUE(waitUntil([&] { return controller.hasError(); }));
    EXPECT_TRUE(waitUntil([&] {
        return controller.runtimeActiveSessions() == 0 && router.stats().activeTrackCount == 0U;
    }));
    EXPECT_EQ(scheduled.count(kFirst), 0U);
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
    EXPECT_EQ(pane.m_audioTrack, kInvalidAudioTrackId);
    EXPECT_FALSE(item.hasFrame());
    EXPECT_FALSE(item.hasPendingGpuFrame());
    EXPECT_EQ(controller.currentPath(), m_videoPath);
    EXPECT_EQ(controller.stateName(), QStringLiteral("Error"));
    EXPECT_EQ(controller.errorMessage(), QString::fromStdString(error.error.message));
    ASSERT_TRUE(controller.retryOpen());
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && item.hasFrame(); }));
    EXPECT_FALSE(controller.hasError());
    EXPECT_EQ(controller.currentPath(), m_videoPath);
    EXPECT_EQ(controller.runtimeActiveSessions(), kSingle);
    EXPECT_EQ(router.stats().activeTrackCount, kSingle);
    EXPECT_EQ(scheduled.count(kFirst), 1U);
}

TEST_F(MultiPaneControllerTest, PauseAllWhileOpeningIsAppliedAfterAsyncStart)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(controller.opening());
    controller.pauseAllPanes();
    ASSERT_TRUE(waitUntil([&] { return !controller.opening(); }));
    pump(kSettle);
    ASSERT_NE(sessionAt(controller, kFirst), nullptr);
    EXPECT_EQ(sessionAt(controller, kFirst)->state(), PlayerState::Paused);
    EXPECT_TRUE(controller.paused());
    EXPECT_FALSE(controller.playing());
    controller.playAllPanes();
    EXPECT_TRUE(waitUntil([&] { return controller.playing(); }));
}

TEST_F(MultiPaneControllerTest, OpeningPauseCapturesLandingFrameWithoutResuming)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    controller.pauseAllPanes();
    ASSERT_TRUE(waitUntil([&] { return controller.paused() && item.hasFrame(); }));
    EXPECT_TRUE(item.pausedFrame().frame.valid());
    EXPECT_EQ(sessionAt(controller, kFirst)->state(), PlayerState::Paused);
}

TEST_F(MultiPaneControllerTest, PlayAllCancelsOpeningPauseWithoutChangingIdlePanes)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    const auto& panes{controller.*panesMember(PanesMember{})};
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(controller.opening());
    controller.pauseAllPanes();
    EXPECT_TRUE(panes[kFirst].m_desiredPaused);
    EXPECT_FALSE(panes[kSecond].m_desiredPaused);
    controller.playAllPanes();
    EXPECT_FALSE(panes[kFirst].m_desiredPaused);
    ASSERT_TRUE(waitUntil([&] { return !controller.opening(); }));
    EXPECT_TRUE(controller.playing());
    EXPECT_EQ(sessionAt(controller, kFirst)->state(), PlayerState::Playing);
}

TEST_F(MultiPaneControllerTest, ShortcutPersistsNormalizedVolumeWithoutBoost)
{
    constexpr double kMinimum{0.0};
    constexpr double kMaximum{1.0};
    constexpr double kStep{0.125};
    constexpr double kAdjustedVolume{kBoostTestVolume - kStep};
    AppConfigStore store{m_directory.path()};
    MultiPaneController controller{&store};
    PaneObject* const pane{controller.pane(kFirst)};
    ASSERT_NE(pane, nullptr);
    EXPECT_DOUBLE_EQ(controller.minimumGain(), kMinimum);
    EXPECT_DOUBLE_EQ(controller.maximumGain(), kMaximum);
    EXPECT_DOUBLE_EQ(controller.volume(), AppConfig::kDefaultVolume);
    controller.setPaneGain(kFirst, kMaximum + kStep);
    EXPECT_DOUBLE_EQ(controller.volume(), kMaximum);
    EXPECT_FALSE(pane->gainBoost());
    controller.setPaneGain(kFirst, kBoostTestVolume);
    controller.setPaneGainBoost(kFirst, true);
    EXPECT_TRUE(pane->gainBoost());
    EXPECT_DOUBLE_EQ(controller.volume(), kBoostTestVolume);
    EXPECT_DOUBLE_EQ(pane->gain(), kBoostTestVolume);
    controller.adjustVolume(-kStep);
    EXPECT_TRUE(pane->gainBoost());
    EXPECT_DOUBLE_EQ(controller.volume(), kAdjustedVolume);
    controller.setPaneGainBoost(kFirst, false);
    EXPECT_FALSE(pane->gainBoost());
    EXPECT_DOUBLE_EQ(controller.volume(), kAdjustedVolume);
    controller.setPaneGainBoost(kFirst, true);
    controller.shutdown();
    EXPECT_DOUBLE_EQ(store.load().volume, kAdjustedVolume);
    MultiPaneController restored{&store};
    EXPECT_DOUBLE_EQ(restored.volume(), kAdjustedVolume);
    EXPECT_FALSE(restored.pane(kFirst)->gainBoost());
    restored.setFocusedVolume(kMinimum - kStep);
    EXPECT_DOUBLE_EQ(restored.volume(), kMinimum);
}

TEST_F(MultiPaneControllerTest, SchedulerStopsAfterReentrantRemovalAndVisibilityChange)
{
    VsyncScheduler scheduler{};
    int firstCalls{};
    int secondCalls{};
    scheduler.registerPane(kFirst, [&](double) {
        ++firstCalls;
        scheduler.unregisterPane(kFirst);
        scheduler.registerPane(kSecond, [&](double) { ++secondCalls; });
        scheduler.setPaneVisible(kSecond, false);
    });
    scheduler.tick();
    pump(kSettle);
    EXPECT_EQ(firstCalls, 1);
    EXPECT_EQ(secondCalls, 0);
    scheduler.setPaneVisible(kSecond, true);
    ASSERT_TRUE(waitUntil([&] { return secondCalls > 0; }));
    scheduler.setPaneVisible(kSecond, false);
    const int stopped{secondCalls};
    pump(kSettle);
    EXPECT_EQ(secondCalls, stopped);
}

TEST_F(MultiPaneControllerTest, TC_CTRL_01_AudioOnlyActivatesFocusedTrack)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    MultiPaneController controller{};
    ASSERT_TRUE(controller.openFile(m_audioPath));
    ASSERT_TRUE(waitUntil([&] { return controller.hasMedia(); }));
    ASSERT_NE(sessionAt(controller, kFirst), nullptr);
    ASSERT_TRUE(waitUntil([&] {
        const auto session{sessionAt(controller, kFirst)};
        return controller.playing() && session && session->audioTrackId() != kInvalidAudioTrackId
            && session->stats().decodedAudioFrames > 0U;
    })) << controller.stateName().toStdString();
    EXPECT_TRUE(controller.hasAudio());
    EXPECT_FALSE(controller.hasVideo());
    EXPECT_EQ(controller.title(), QFileInfo{m_audioPath}.fileName());
    EXPECT_GT(controller.durationSec(), 0.0);
    EXPECT_NE(sessionAt(controller, kFirst)->audioTrackId(), kInvalidAudioTrackId);
    EXPECT_GT(sessionAt(controller, kFirst)->stats().decodedAudioFrames, 0U);
}

TEST_F(MultiPaneControllerTest, FocusedVideoRetriesFullAudioRouterAndRetiresTrackOnClose)
{
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    AudioRouter& router{*(controller.*runtimeMember(RuntimeMember{}))->audioRouter()};
    const auto& pane{(controller.*panesMember(PanesMember{}))[kFirst]};
    std::array<AudioTrackId, kMaxAudioRouterTracks> reserved{};
    const auto cleanup{qScopeGuard([&] {
        for (const AudioTrackId id : reserved)
            if (id != kInvalidAudioTrackId)
                router.unregisterTrack(id);
    })};
    for (AudioTrackId& id : reserved)
    {
        id = router.registerTrack({}, true);
        ASSERT_NE(id, kInvalidAudioTrackId);
    }
    ASSERT_EQ(router.stats().activeTrackCount, kMaxAudioRouterTracks);
    ASSERT_TRUE(controller.openFile(QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && item.hasFrame(); }))
        << controller.errorMessage().toStdString();
    ASSERT_TRUE(controller.hasAudio());
    const std::shared_ptr<PlaybackSession> session{pane.m_session};
    ASSERT_NE(session, nullptr);
    ASSERT_EQ(pane.m_audioTrack, kInvalidAudioTrackId);
    ASSERT_EQ(session->audioTrackId(), kInvalidAudioTrackId);
    ASSERT_EQ(router.stats().audibleTrackCount, 0U);

    // Only the periodic metrics refresh can retry this unchanged route.
    router.unregisterTrack(reserved.back());
    reserved.back() = kInvalidAudioTrackId;
    ASSERT_TRUE(waitUntil([&] {
        return pane.m_audioTrack != kInvalidAudioTrackId && pane.m_audioTrack == session->audioTrackId()
            && session->stats().audioState == AudioActivationState::Active
            && router.readTrackClockSnapshot(pane.m_audioTrack).valid;
    }));
    const AudioTrackId recovered{pane.m_audioTrack};
    ASSERT_EQ(router.stats().activeTrackCount, kMaxAudioRouterTracks);
    ASSERT_EQ(router.stats().audibleTrackCount, kSingle);

    // Inspect the router before pumping events or waiting for the close dispatcher.
    controller.closePane(kFirst);
    EXPECT_EQ(session->audioTrackId(), kInvalidAudioTrackId);
    EXPECT_EQ(pane.m_audioTrack, kInvalidAudioTrackId);
    EXPECT_FALSE(router.readTrackClockSnapshot(recovered).valid);
    EXPECT_EQ(router.stats().activeTrackCount, kMaxAudioRouterTracks - kSingle);
    EXPECT_EQ(router.stats().audibleTrackCount, 0U);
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
        EXPECT_DOUBLE_EQ(saved.volume, kPersistedVolume);
        EXPECT_TRUE(saved.muted);
        EXPECT_EQ(saved.playlist.join('|').toStdString(), m_audioPath.toStdString());
    }
    AppConfigStore store{configPath};
    I18nManager i18n{nullptr};
    MultiPaneController restored{&store, &i18n};
    EXPECT_TRUE(i18n.isChinese());
    EXPECT_EQ(restored.fontFamily(), fonts.front());
    EXPECT_DOUBLE_EQ(restored.volume(), kPersistedVolume);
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
    controller.setPanePaused(kFirst, true);
    const auto& pane{(controller.*panesMember(PanesMember{}))[kFirst]};
    EXPECT_EQ(pane.m_expectedEpoch, preview);
    ASSERT_TRUE(waitUntil([&] { return item.pausedFrame().frame.epoch == preview && !pane.m_waitForLanding; }));
    controller.endSeekDrag(kSeekTargetSec);
    pump(kRefresh);
    EXPECT_GT(session->stats().streamEpoch, preview);
    EXPECT_TRUE(waitUntil([&] { return std::abs(controller.positionSec() - kSeekTargetSec) < kSeekToleranceSec; },
        kSeekWaitTimeout));
    EXPECT_NEAR(controller.positionSec(), kSeekTargetSec, kSeekToleranceSec);
    EXPECT_EQ(item.pausedFrame().frame.epoch, session->stats().streamEpoch);
    EXPECT_TRUE(controller.paused());
    EXPECT_EQ(session->state(), PlayerState::Paused);
}

TEST_F(MultiPaneControllerTest, SynchronousMediaChangeCanCloseOrReplaceOpeningSession)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    for (const bool replace : {false, true})
    {
        MultiPaneController controller{};
        bool fired{};
        QObject::connect(controller.pane(kFirst), &PaneObject::mediaChanged, &controller, [&] {
            if (!controller.hasMedia() || std::exchange(fired, true))
                return;
            if (replace)
                EXPECT_TRUE(controller.openFocused(m_audioPath));
            else
                controller.closePane(kFirst);
        }, Qt::DirectConnection);
        ASSERT_TRUE(controller.openFocused(m_videoPath));
        ASSERT_TRUE(waitUntil([&] { return fired && !controller.opening(); }));
        if (replace)
        {
            EXPECT_EQ(controller.currentPath(), m_audioPath);
            EXPECT_TRUE(controller.playing());
            EXPECT_FALSE(controller.hasVideo());
        }
        else
        {
            EXPECT_FALSE(controller.hasMedia());
            EXPECT_FALSE(controller.playing());
            EXPECT_EQ(sessionAt(controller, kFirst), nullptr);
        }
    }
}

TEST_F(MultiPaneControllerTest, SeekFromEofPresentsPausedFrameAndResumesWithOneClick)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    ASSERT_TRUE(controller.openFocused(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.stateName() == PlayerKeys::kEndOfFile; }, kPlaybackWaitTimeout));
    controller.seekAccurate(kLoopRestartThresholdSec);
    ASSERT_TRUE(controller.paused());
    const StreamEpoch epoch{sessionAt(controller, kFirst)->stats().streamEpoch};
    ASSERT_TRUE(waitUntil([&] { return item.pausedFrame().frame.epoch == epoch; }, kSeekWaitTimeout));
    controller.togglePlayPause();
    EXPECT_TRUE(controller.playing());
    EXPECT_EQ(sessionAt(controller, kFirst)->state(), PlayerState::Playing);
}

TEST_F(MultiPaneControllerTest, NoAudioDeviceAllowsVideoEofAndRejectsAudioOnly)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    constexpr int kOverwrite{1};
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    const auto restore{qScopeGuard([] {
        SDL_setenv("SDL_AUDIODRIVER", "dummy", kOverwrite);
        EXPECT_EQ(SDL_InitSubSystem(SDL_INIT_AUDIO), 0);
    })};
    ASSERT_EQ(SDL_setenv("SDL_AUDIODRIVER", "mymedia-missing-device", kOverwrite), 0);
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    ASSERT_TRUE(controller.openFocused(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.playing(); }));
    EXPECT_EQ(sessionAt(controller, kFirst)->audioTrackId(), kInvalidAudioTrackId);
    ASSERT_TRUE(waitUntil([&] { return controller.stateName() == PlayerKeys::kEndOfFile; }, kPlaybackWaitTimeout));
    ASSERT_TRUE(controller.openFocused(m_audioPath));
    ASSERT_TRUE(waitUntil([&] { return controller.hasError(); }));
    EXPECT_FALSE(controller.errorMessage().isEmpty());
    EXPECT_EQ(sessionAt(controller, kFirst), nullptr);
}

struct FfmpegSourceManagerMember
{
    using Pointer = std::shared_ptr<SourceManager> MultiPaneController::*;
    friend Pointer ffmpegSourceManagerMember(FfmpegSourceManagerMember);
};

template<FfmpegSourceManagerMember::Pointer Member>
struct FfmpegSourceManagerAccessor
{
    friend FfmpegSourceManagerMember::Pointer ffmpegSourceManagerMember(FfmpegSourceManagerMember) { return Member; }
};

template struct FfmpegSourceManagerAccessor<&MultiPaneController::m_ffmpegSourceManager>;

TEST_F(MultiPaneControllerTest, NonzeroStartUsesRelativePositionAndAbsoluteSeek)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    constexpr int kSuccess{};
    constexpr double kOffsetSec{5.0};
    constexpr double kContentDurationSec{1.2};
    constexpr double kDurationToleranceSec{0.35};
    constexpr double kRelativeStepSec{0.25};
    constexpr double kOvershootSec{5.0};
    const QString shiftedMkv{m_directory.filePath("shifted.mkv")};
    ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
        {"-nostdin", "-loglevel", "error", "-i", m_videoPath, "-an", "-c", "copy",
         "-output_ts_offset", QString::number(kOffsetSec), "-y", shiftedMkv}), kSuccess);
    const QString shiftedTs{m_directory.filePath("shifted.ts")};
    ASSERT_EQ(QProcess::execute(QStringLiteral(MYMEDIA_FFMPEG_EXECUTABLE),
        {"-nostdin", "-loglevel", "error", "-i", m_videoPath, "-an", "-c:v", "mpeg2video", "-g", "1",
         "-output_ts_offset", QString::number(kOffsetSec), "-y", shiftedTs}), kSuccess);

    const auto verifyFile{[&](const QString& path, double minStartSec) {
        VideoItem item{};
        MultiPaneController controller{};
        controller.attachPaneVideoItem(kFirst, &item);
        ASSERT_TRUE(controller.openFocused(path));
        ASSERT_TRUE(waitUntil([&] { return controller.playing(); }));
        const PlaybackSession* session{sessionAt(controller, kFirst)};
        ASSERT_NE(session, nullptr);
        const double startSec{session->mediaInfo().startSec};
        ASSERT_GE(startSec, minStartSec - kSeekToleranceSec);
        EXPECT_NEAR(controller.durationSec(), kContentDurationSec, kDurationToleranceSec);

        constexpr double kMidSeekTargetSec{0.4};
        controller.setPanePaused(kFirst, true);
        controller.seekAccurate(kMidSeekTargetSec);
        ASSERT_TRUE(waitUntil([&] { return item.pausedFrame().frame.epoch == session->stats().streamEpoch; }));
        pump(kRefresh);
        EXPECT_NEAR(controller.positionSec(), kMidSeekTargetSec, kSeekToleranceSec);
        EXPECT_NEAR(session->stats().masterClockSec, startSec + kMidSeekTargetSec, kSeekToleranceSec);

        controller.seekRelative(kRelativeStepSec);
        ASSERT_TRUE(waitUntil([&] { return item.pausedFrame().frame.epoch == session->stats().streamEpoch; }));
        pump(kRefresh);
        EXPECT_NEAR(controller.positionSec(), kMidSeekTargetSec + kRelativeStepSec, kSeekToleranceSec);
        EXPECT_NEAR(session->stats().masterClockSec, startSec + kMidSeekTargetSec + kRelativeStepSec, kSeekToleranceSec);

        const double totalDuration{controller.durationSec()};
        constexpr double kTailMarginSec{0.1};
        const double tailTarget{std::max(0.0, totalDuration - kTailMarginSec)};
        controller.seekAccurate(tailTarget);
        ASSERT_TRUE(waitUntil([&] { return item.pausedFrame().frame.epoch == session->stats().streamEpoch; }));
        pump(kRefresh);
        EXPECT_NEAR(controller.positionSec(), tailTarget, kSeekToleranceSec);
        EXPECT_NEAR(session->stats().masterClockSec, startSec + tailTarget, kSeekToleranceSec);

        controller.seekAccurate(totalDuration + kOvershootSec);
        pump(kRefresh);
        EXPECT_LE(controller.positionSec(), totalDuration + kSeekToleranceSec);
        EXPECT_LE(session->stats().masterClockSec, startSec + totalDuration + kSeekToleranceSec);
    }};
    ASSERT_NO_FATAL_FAILURE(verifyFile(shiftedMkv, kOffsetSec));
    ASSERT_NO_FATAL_FAILURE(verifyFile(shiftedTs, kOffsetSec));

    constexpr double kNegativeStartSec{-2.0};
    constexpr double kNegativeDurationSec{4.0};
    constexpr int kNegativeWidth{160};
    constexpr int kNegativeHeight{90};
    constexpr double kNegativeFps{30.0};
    struct NegativeStartSource final : IMediaSource
    {
        NegativeStartSource(double startSec, double durationSec, int width, int height, double fps)
        {
            m_info.startSec = startSec;
            m_info.durationSec = durationSec;
            m_info.video = {0, width, height, fps, "h264"};
        }
        SourceCapabilities capabilities() const noexcept override
        {
            return {SourceDeliveryMode::PushAsync, false, true, false, m_info.durationSec};
        }
        MediaInfo mediaInfo() const override { return m_info; }
        mymedia::base::Status attachSink(IMediaPacketSink*, StreamEpoch) override { return mymedia::base::Status::Ok(); }
        void detachSink() noexcept override {}
        mymedia::base::Status pullBatch(std::size_t, StreamEpoch, bool& eof) override
        {
            eof = false;
            return mymedia::base::Status::Error(mymedia::base::ErrorCode::NotSupported, "push source");
        }
        mymedia::base::Status requestSeek(double targetSec, SeekMode, StreamEpoch) override
        {
            std::lock_guard lock{m_mutex};
            m_seeks.push_back(targetSec);
            return mymedia::base::Status::Ok();
        }
        mymedia::base::Status switchProfile(StreamProfile, StreamEpoch) override
        {
            return mymedia::base::Status::Error(mymedia::base::ErrorCode::NotSupported, "unused");
        }
        void setDemandActive(bool) noexcept override {}
        void cancel() noexcept override {}

        MediaInfo m_info{};
        std::mutex m_mutex{};
        std::vector<double> m_seeks{};
    };
    struct NegativeStartFactory final : IMediaSourceFactory
    {
        explicit NegativeStartFactory(std::shared_ptr<NegativeStartSource> source) : m_source{std::move(source)} {}
        mymedia::base::Status createSource(const std::string&, std::shared_ptr<IMediaSource>& outSource) override
        {
            outSource = m_source;
            return mymedia::base::Status::Ok();
        }
        std::shared_ptr<NegativeStartSource> m_source{};
    };

    auto negativeSource{std::make_shared<NegativeStartSource>(
        kNegativeStartSec, kNegativeDurationSec, kNegativeWidth, kNegativeHeight, kNegativeFps)};
    MultiPaneController negativeController{};
    negativeController.setStreamBackend(negativeController.ffmpegKey());
    negativeController.*ffmpegSourceManagerMember(FfmpegSourceManagerMember{}) =
        std::make_shared<SourceManager>(std::make_shared<NegativeStartFactory>(negativeSource));
    ASSERT_TRUE(negativeController.openFocused(QStringLiteral("http://negative-start.local/clip")));
    ASSERT_TRUE(waitUntil([&] { return negativeController.playing(); }));
    EXPECT_DOUBLE_EQ(negativeController.durationSec(), kNegativeDurationSec);

    constexpr double kMidRelativeSec{1.5};
    constexpr double kNegativeTolerance{1e-6};
    negativeController.seekAccurate(0.0);
    EXPECT_NEAR(negativeController.positionSec(), 0.0, kNegativeTolerance);
    negativeController.seekAccurate(kMidRelativeSec);
    EXPECT_NEAR(negativeController.positionSec(), kMidRelativeSec, kNegativeTolerance);
    negativeController.seekAccurate(kNegativeDurationSec + kOvershootSec);
    EXPECT_NEAR(negativeController.positionSec(), kNegativeDurationSec, kNegativeTolerance);
    std::lock_guard lock{negativeSource->m_mutex};
    ASSERT_EQ(negativeSource->m_seeks.size(), 3U);
    EXPECT_NEAR(negativeSource->m_seeks[0], kNegativeStartSec, kNegativeTolerance);
    EXPECT_NEAR(negativeSource->m_seeks[1], kNegativeStartSec + kMidRelativeSec, kNegativeTolerance);
    EXPECT_NEAR(negativeSource->m_seeks[2], kNegativeStartSec + kNegativeDurationSec, kNegativeTolerance);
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
    PlaybackSession* const initialSession{sessionAt(controller, kFirst)};
    ASSERT_NE(initialSession, nullptr);
    const StreamEpoch initialEpoch{initialSession->stats().streamEpoch};
    EXPECT_TRUE(waitUntil([&] {
        return controller.playing() && controller.positionSec() < kLoopRestartThresholdSec;
    }, kLoopWaitTimeout)) << controller.stateName().toStdString();
    // LoopSingle reuses the same session, decoder and renderer pipeline.
    EXPECT_EQ(sessionAt(controller, kFirst), initialSession);
    EXPECT_GT(sessionAt(controller, kFirst)->stats().streamEpoch, initialEpoch);
    EXPECT_TRUE(item.hasFrame() || item.hasPendingGpuFrame());
    VsyncScheduler* scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    const auto& scheduled{scheduler->*scheduledPanesMember(ScheduledPanesMember{})};
    ASSERT_EQ(scheduled.count(kFirst), 1U);
    EXPECT_TRUE(scheduled.at(kFirst).m_visible);
    EXPECT_TRUE(waitUntil([&] {
        return controller.playing() && controller.positionSec() >= kLoopProgressThresholdSec;
    }, kLoopWaitTimeout));
    EXPECT_EQ(sessionAt(controller, kFirst), initialSession);
    EXPECT_FALSE(controller.hasError());
}

TEST_F(MultiPaneControllerTest, LoopSingleReplayErrorSurfacesError)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    VideoItem item{};
    MultiPaneController controller{};
    controller.attachPaneVideoItem(kFirst, &item);
    controller.setLoopMode(kLoopSingle);
    ASSERT_TRUE(controller.openFile(m_videoPath));
    ASSERT_TRUE(waitUntil([&] { return controller.playing() && item.hasFrame(); }));
    PlaybackSession* const original{sessionAt(controller, kFirst)};
    ASSERT_NE(original, nullptr);
    auto& pane{(controller.*panesMember(PanesMember{}))[kFirst]};
    VsyncScheduler* const scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    const auto& scheduled{scheduler->*scheduledPanesMember(ScheduledPanesMember{})};
    AudioRouter& router{*(controller.*runtimeMember(RuntimeMember{}))->audioRouter()};
    ASSERT_EQ(scheduled.count(kFirst), 1U);
    ASSERT_NE(pane.m_audioTrack, kInvalidAudioTrackId);
    ASSERT_EQ(router.stats().activeTrackCount, kSingle);
    const StreamEpoch epoch{original->stats().streamEpoch};
    // Replay advances the stream epoch before its asynchronous seek lands.
    // A failure tagged with that epoch is surfaced to the user.
    const StreamEpoch replayEpoch{epoch + 1U};
    pane.m_expectedEpoch = replayEpoch;
    PlayerEvent error{};
    error.type = PlayerEventType::Error;
    error.epoch = replayEpoch;
    error.error.message = "Replay seek failed";
    (controller.*eventMember(EventMember{}))(kFirst, pane.m_sessionGeneration, error);
    ASSERT_TRUE(waitUntil([&] { return controller.hasError(); }));
    const uint64_t failedRequest{pane.m_openRequestId};
    EXPECT_TRUE(waitUntil([&] {
        return controller.runtimeActiveSessions() == 0 && router.stats().activeTrackCount == 0U;
    }));
    pump(kSettle);
    EXPECT_EQ(pane.m_openRequestId, failedRequest);
    EXPECT_EQ(sessionAt(controller, kFirst), nullptr);
    EXPECT_EQ(scheduled.count(kFirst), 0U);
    EXPECT_EQ(pane.m_audioTrack, kInvalidAudioTrackId);
    EXPECT_FALSE(item.hasFrame());
    EXPECT_FALSE(item.hasPendingGpuFrame());
    EXPECT_EQ(pane.m_expectedEpoch, kInvalidEpoch);
    EXPECT_TRUE(controller.hasError());
    EXPECT_EQ(controller.stateName(), PlayerKeys::kError);
    EXPECT_EQ(controller.errorMessage(), QString::fromStdString(error.error.message));
    EXPECT_FALSE(controller.opening());
    EXPECT_FALSE(controller.hasMedia());
    EXPECT_EQ(controller.currentPath(), m_videoPath);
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
            EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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
    EXPECT_FALSE(controller.recentUrls().contains(url));
    EXPECT_TRUE(controller.recentUrls().contains(controller.displayUrl(url)));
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
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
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
            return item.hasFrame() || item.hasPendingGpuFrame();
        });
    }));
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);
    for (const VideoItem& item : items)
        EXPECT_TRUE(item.hasFrame() || item.hasPendingGpuFrame());
    // Decoder leases are only transiently held in the item mailbox and must
    // be released by the renderer. Offscreen tests run the non-D3D11 CPU path.
    const bool d3d{QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11 && host.isValid()};
    std::cout << "[B3] HW=" << controller.runtimeHwSessions() << " leases before zoom="
              << std::count_if(items.begin(), items.end(), [](const VideoItem& item) { return item.hasPendingGpuFrame(); }) << std::endl;
    for (const VideoItem& item : items)
    {
        if (d3d)
            EXPECT_TRUE(item.hasPendingGpuFrame());
        else
        {
            EXPECT_FALSE(item.hasPendingGpuFrame());
            EXPECT_TRUE(item.hasFrame());
        }
    }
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
        {
            EXPECT_FALSE(items[index].hasPendingGpuFrame()) << index;
            EXPECT_FALSE(items[index].hasFrame()) << index;
        }
    }
    EXPECT_TRUE(items[kFocus].hasFrame() || items[kFocus].hasPendingGpuFrame());
    pump(kSettle);
    for (int index{}; index < kQuad; ++index)
    {
        if (index != kFocus)
        {
            EXPECT_FALSE(items[index].hasPendingGpuFrame()) << index;
            EXPECT_FALSE(items[index].hasFrame()) << index;
        }
    }
    controller.toggleZoomPane(kFocus);
    pump(kSettle);
    EXPECT_EQ(controller.zoomedPane(), kNoZoom);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);
    ASSERT_TRUE(waitUntil([&] {
        return std::all_of(items.begin(), items.end(), [](const VideoItem& item) {
            return item.hasFrame() || item.hasPendingGpuFrame();
        });
    }));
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
        EXPECT_FALSE(items[index].hasPendingGpuFrame());
        EXPECT_FALSE(items[index].hasFrame());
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
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
}

TEST_F(MultiPaneControllerTest, WindowDestroyedBeforeControllerShutdownDoesNotCrash)
{
    MultiPaneController controller{};
    auto window{std::make_unique<QQuickWindow>()};
    QPointer<QQuickWindow> observed{window.get()};
    controller.attachWindow(window.get());
    window.reset();
    ASSERT_TRUE(observed.isNull());
    EXPECT_NO_THROW(controller.shutdown());
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
}

TEST_F(MultiPaneControllerTest, VideoItemKeepsFirstGpuPublicationUntilRenderOrDeactivation)
{
    VideoItem item{};
    // This mailbox-only item is never attached to a rendering window.
    auto lease{std::make_shared<int>()};
    const auto submit{[&] {
        GpuVideoFrame frame{};
        frame.width = frame.codedWidth = stage_b::kWidth;
        frame.height = frame.codedHeight = stage_b::kHeight;
        frame.kind = GpuFrameKind::NativeD3D11Texture;
        frame.arraySize = 1U;
        frame.nativeTexture = lease.get();
        frame.sharedHandle = lease.get();
        frame.surfaceId = 1U;
        frame.frameLease = lease;
        item.submitGpuFrame(frame);
    }};
    submit();
    pump(kSettle);
    ASSERT_TRUE(item.hasPendingGpuFrame());
    EXPECT_GT(lease.use_count(), 1);
    item.setPausedSnapshot(true);
    EXPECT_TRUE(item.hasPendingGpuFrame());
    EXPECT_TRUE(item.hasFrame());
    EXPECT_GT(lease.use_count(), 1);
    const VideoItem::PausedFrame paused{item.pausedFrame()};
    EXPECT_FALSE(paused.frame.gpuFrame.frameLease);
    EXPECT_FALSE(paused.frame.valid());
    EXPECT_EQ(paused.slot, nullptr);
    VideoItem::PendingCapture capture{item.takePendingCapture()};
    ASSERT_NE(capture.slot, nullptr);
    item.clear();
    item.restorePausedFrame({{}, capture.slot});
    EXPECT_FALSE(item.hasFrame());
    item.resumeCapture(capture);
    EXPECT_TRUE(item.hasFrame());
    EXPECT_TRUE(item.hasPendingGpuFrame());
    item.setPausedSnapshot(false);
    submit();
    ASSERT_TRUE(item.hasPendingGpuFrame());
    std::atomic<QThread*> signalThread{};
    QObject::connect(&item, &VideoItem::gpuStateChanged, &item, [&] {
        signalThread.store(QThread::currentThread());
    }, Qt::DirectConnection);
    constexpr int kPixelBytes{4};
    constexpr int kOnePixel{1};
    std::array<uint8_t, kPixelBytes> pixel{};
    VideoFrame cpu{};
    cpu.width = cpu.height = kOnePixel;
    cpu.format = PixelFormat::Bgra32;
    cpu.data.front() = pixel.data();
    cpu.linesize.front() = kPixelBytes;
    std::thread producer{[&] { item.onVideoFrame(cpu); }};
    producer.join();
    EXPECT_EQ(signalThread.load(), nullptr);
    ASSERT_TRUE(waitUntil([&] { return signalThread.load() != nullptr; }));
    EXPECT_EQ(signalThread.load(), item.thread());
    submit();
    QSignalSpy gpuChanges{&item, &VideoItem::gpuStateChanged};
    item.setPaneActive(false);
    EXPECT_EQ(gpuChanges.count(), 1);
    item.clear();
    EXPECT_EQ(gpuChanges.count(), 1);
    EXPECT_FALSE(item.hasPendingGpuFrame());
    EXPECT_EQ(lease.use_count(), 1);
    pump(kSettle);
    EXPECT_FALSE(item.hasPendingGpuFrame());
    EXPECT_EQ(lease.use_count(), 1);
}

TEST_F(MultiPaneControllerTest, BgraDirectUploadPreservesAdjacentChromaAndPaddedStride)
{
    constexpr int kWidth{128};
    constexpr int kHeight{64};
    constexpr int kPaddingPixels{4};
    constexpr int kPixelBytes{4};
    constexpr int kStripePeriod{2};
    constexpr int kMaxChannel{255};
    constexpr int kTolerance{2};
    QQuickWindow window{};
    window.resize(kWidth, kHeight);
    VideoItem item{window.contentItem()};
    item.setSize(window.size());
    auto image{std::make_shared<QImage>(kWidth + kPaddingPixels, kHeight, QImage::Format_ARGB32)};
    for (int y{}; y < kHeight; ++y)
        for (int x{}; x < kWidth; ++x)
            image->setPixelColor(x, y, x % kStripePeriod == 0 ? Qt::red : Qt::blue);
    VideoFrame frame{};
    frame.width = kWidth;
    frame.height = kHeight;
    frame.format = PixelFormat::Bgra32;
    frame.linesize.front() = (kWidth + kPaddingPixels) * kPixelBytes;
    frame.data.front() = image->constBits();
    frame.owner = image;
    item.onVideoFrame(frame);
    item.setPausedSnapshot(true);
    window.show();
    ASSERT_TRUE(waitUntil([&] { return item.renderedFrames() > 0U; }));
    EXPECT_FALSE(item.gpuZeroCopyActive());
    EXPECT_EQ(item.pausedFrame().frame.format, PixelFormat::Bgra32);
    if (QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11)
    {
        const QImage result{window.grabWindow()};
        ASSERT_FALSE(result.isNull());
        // At native resolution adjacent red/blue stripes would blend through 4:2:0.
        if (result.width() == kWidth)
        {
            const int center{kWidth / 2};
            EXPECT_NEAR(result.pixelColor(center, kHeight / 2).red(), kMaxChannel, kTolerance);
            EXPECT_NEAR(result.pixelColor(center + 1, kHeight / 2).blue(), kMaxChannel, kTolerance);
        }
    }
}

TEST_F(MultiPaneControllerTest, PauseBeforeFirstSyncDrawsAndRestoresFirstFrame)
{
    HostD3D11Device host{};
    const bool d3d{QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11};
    if (d3d && !host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    MultiPaneController controller{&host};
    QQuickWindow window{};
    if (d3d)
        ASSERT_TRUE(host.configureWindow(&window));
    window.resize(stage_b::kWidth, stage_b::kHeight);
    VideoItem first{window.contentItem()};
    first.setSize(window.size());
    controller.attachPaneVideoItem(kFirst, &first);
    ASSERT_TRUE(controller.openFile(QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] { return first.hasFrame(); }));
    ASSERT_EQ(first.renderedFrames(), 0U);
    controller.setPanePaused(kFirst, true);
    if (d3d)
    {
        ASSERT_TRUE(first.hasPendingGpuFrame());
        EXPECT_FALSE(first.pausedFrame().slot);
    }
    window.show();
    ASSERT_TRUE(waitUntil([&] { return first.renderedFrames() && !first.hasPendingGpuFrame(); }));
    const VideoItem::PausedFrame saved{first.pausedFrame()};
    EXPECT_FALSE(saved.frame.gpuFrame.frameLease);
    ASSERT_TRUE(d3d ? saved.slot != nullptr : saved.frame.valid());
    VsyncScheduler* const scheduler{controller.findChild<VsyncScheduler*>()};
    ASSERT_NE(scheduler, nullptr);
    const StreamEpoch pausedEpoch{controller.paneSessionStats(kFirst)->streamEpoch};
    scheduler->setWindowSuspended(true);
    EXPECT_FALSE(first.hasFrame());
    EXPECT_FALSE(controller.paneSessionStats(kFirst)->visible);
    controller.setLayoutCount(kQuad);
    VideoItem hidden{};
    controller.attachPaneVideoItem(kSecond, &hidden);
    ASSERT_TRUE(controller.openPane(kSecond, QString::fromStdString(stage_b::samplePath())));
    ASSERT_TRUE(waitUntil([&] { return controller.pane(kSecond)->playing(); }));
    pump(kSettle);
    ASSERT_TRUE(controller.paneSessionStats(kSecond).has_value());
    EXPECT_FALSE(controller.paneSessionStats(kSecond)->visible);
    EXPECT_EQ(controller.paneSessionStats(kSecond)->decodedVideoFrames, 0U);
    EXPECT_FALSE(hidden.hasFrame());
    scheduler->setWindowSuspended(false);
    EXPECT_TRUE(first.hasFrame());
    EXPECT_TRUE(controller.paneSessionStats(kFirst)->visible);
    EXPECT_EQ(controller.paneSessionStats(kFirst)->streamEpoch, pausedEpoch);
    EXPECT_EQ(first.pausedFrame().slot, saved.slot);
    ASSERT_TRUE(waitUntil([&] { return hidden.hasFrame(); }));
    controller.closePane(kSecond);
    controller.detachPaneVideoItem(kFirst, &first);
    first.setVisible(false);
    VideoItem second{window.contentItem()};
    second.setSize(window.size());
    controller.attachPaneVideoItem(kFirst, &second);
    ASSERT_TRUE(waitUntil([&] { return second.renderedFrames() > 0U; }));
    EXPECT_TRUE(second.hasFrame());
    EXPECT_FALSE(second.hasPendingGpuFrame());
    if (d3d)
    {
        const QImage image{window.grabWindow()};
        ASSERT_FALSE(image.isNull());
        constexpr double kProbeX{0.3};
        constexpr double kProbeY{0.35};
        constexpr int kMinimumSpread{80};
        const QColor pixel{image.pixelColor(qRound(image.width() * kProbeX), qRound(image.height() * kProbeY))};
        EXPECT_GT(std::max({pixel.red(), pixel.green(), pixel.blue()})
            - std::min({pixel.red(), pixel.green(), pixel.blue()}), kMinimumSpread);
    }
    const quint64 before{second.renderedFrames()};
    controller.setPanePaused(kFirst, false);
    EXPECT_TRUE(waitUntil([&] { return second.renderedFrames() > before; }));
    EXPECT_TRUE(controller.playing());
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
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
    ASSERT_EQ(controller.fillCurrentGrid(first), kQuad);
    ASSERT_TRUE(waitUntil([&] { return allPlaying(controller); }));
    controller.closeAllPanes();
    pump(kSettle);
    EXPECT_TRUE(allPanes(controller, [](const PaneObject& pane) { return !pane.hasMedia() && !pane.playing(); }));
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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
    EXPECT_DOUBLE_EQ(panes[kNewFocus].m_gain, kInitialGain + kVolumeDelta);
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
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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
    controller.setFocusedVolume(kBoostTestVolume);
    controller.setPaneGainBoost(kFirst, true);
    pump(kRefresh);
    EngineRuntime& runtime{*(controller.*runtimeMember(RuntimeMember{}))};
    const AudioRouterStats audio{runtime.audioRouter()->stats()};
    EXPECT_EQ(controller.runtimeHwSessions(), static_cast<int>(runtime.stats().activeHwSessions));
    EXPECT_EQ(controller.runtimeDegradedSessions(), static_cast<int>(runtime.stats().degradedSessionCount));
    // The live router can advance between the metrics timer and this assertion.
    // Verify both getters against the exact sample displayed in the OSD.
    EXPECT_GT(audio.callbackCount, 0U);
    EXPECT_LE(controller.audioUnderrunCount(), audio.underrunCount);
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
    constexpr int kRatePrecision{1};
    const QString audioLine{QStringLiteral("P99 %1 us | Underrun %2")
        .arg(QString::number(controller.audioCallbackP99Us(), 'f', kRatePrecision)).arg(controller.audioUnderrunCount())};
    EXPECT_TRUE(global.contains(audioLine)) << audioLine.toStdString();
    EXPECT_TRUE(global.contains(controller.streamBackend(), Qt::CaseInsensitive));
    EXPECT_TRUE(focused.contains(controller.focusedPaneObject()->displaySource()));
    EXPECT_TRUE(focused.contains(QStringLiteral("120%")));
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
    EXPECT_FALSE(translated.contains("Playing"));
    EXPECT_FALSE(translated.contains("Full"));
    EXPECT_EQ(controller.stateName(), QStringLiteral("Playing"));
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
        if (m_targets.empty())
            m_previous = qInstallMessageHandler(capture);
        m_targets.push_back(&m_messages);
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
        {
            std::lock_guard lock{m_mutex};
            m_targets.pop_back();
            if (m_targets.empty())
                qInstallMessageHandler(m_previous);
        }
        EXPECT_TRUE(m_messages.isEmpty()) << m_messages.join('\n').toStdString();
    }

private:
    static void capture(QtMsgType type, const QMessageLogContext& context, const QString& message)
    {
        QtMessageHandler previous{};
        {
            std::lock_guard lock{m_mutex};
            previous = m_previous;
            if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg)
                for (QStringList* target : m_targets)
                    target->append(QStringLiteral("%1:%2 %3").arg(QString::fromUtf8(context.file)).arg(context.line).arg(message));
        }
        if (previous)
            previous(type, context, message);
        else
            std::cerr << qFormatLogMessage(type, context, message).toStdString() << std::endl;
    }

    inline static std::mutex m_mutex{};
    inline static std::vector<QStringList*> m_targets{};
    inline static QtMessageHandler m_previous{};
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
        EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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

void checkPausedLayoutRestore(const QString& path, HostD3D11Device* host)
{
    I18nManager i18n{nullptr};
    MultiPaneController controller{nullptr, &i18n, host, false};
    controller.setLayoutCount(kQuad);
    QQmlApplicationEngine engine{};
    const auto shutdown{qScopeGuard([&controller] { controller.shutdown(); })};
    engine.setInitialProperties({{"visible", false}, {"controller", QVariant::fromValue(&controller)},
        {"i18n", QVariant::fromValue(&i18n)}});
    engine.loadFromModule("MyMedia.Player", "Main");
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    QQuickWindow* window{qobject_cast<QQuickWindow*>(engine.rootObjects().first())};
    ASSERT_NE(window, nullptr);
    const bool d3d{QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11};
    if (host && d3d)
        ASSERT_TRUE(host->configureWindow(window));
    controller.attachWindow(window);
    window->show();
    const auto& pane{(controller.*panesMember(PanesMember{}))[kSecond]};
    ASSERT_EQ(controller.fillCurrentGrid(path), kQuad);
    ASSERT_TRUE(waitUntil([&] {
        return allPlaying(controller) && pane.m_item && pane.m_item->renderedFrames() > 0U
            && !pane.m_item->hasPendingGpuFrame();
    }));
    controller.setPanePaused(kSecond, true);
    ASSERT_TRUE(controller.pane(kSecond)->paused());
    QPointer<VideoItem> original{pane.m_item};
    ASSERT_TRUE(original->hasFrame());
    const QSize size{original->frameWidth(), original->frameHeight()};
    ASSERT_FALSE(pane.m_pausedFrame.frame.gpuFrame.frameLease);
    // GPU snapshots are produced by the next render pass after pause.
    ASSERT_TRUE(waitUntil([&] { return pane.m_pausedFrame.slot || pane.m_pausedFrame.frame.owner; }));
    const std::weak_ptr<void> cache{pane.m_pausedFrame.slot ? std::shared_ptr<void>{pane.m_pausedFrame.slot}
                                                            : pane.m_pausedFrame.frame.owner};
    ASSERT_FALSE(cache.expired());
    controller.setLayoutCount(kSingle);
    ASSERT_TRUE(waitUntil([&] { return original.isNull(); }));
    EXPECT_FALSE(cache.expired());
    controller.setLayoutCount(kQuad);
    ASSERT_TRUE(waitUntil([&] { return !pane.m_item.isNull(); }));
    EXPECT_TRUE(pane.m_item->hasFrame());
    EXPECT_EQ(pane.m_item->frameWidth(), size.width());
    EXPECT_EQ(pane.m_item->frameHeight(), size.height());
    EXPECT_FALSE(pane.m_item->hasPendingGpuFrame());
    EXPECT_TRUE(pane.m_item->isVisible());
    EXPECT_TRUE(waitUntil([&] {
        return pane.m_item->renderedFrames() > 0U && (!d3d || pane.m_item->gpuZeroCopyActive() == (host != nullptr));
    }));
    EXPECT_TRUE(controller.pane(kSecond)->paused());
    EXPECT_FALSE(pane.m_pausedFrame.frame.gpuFrame.frameLease);
    if (d3d && host)
        EXPECT_TRUE(pane.m_pausedFrame.slot != nullptr);
    if (d3d)
    {
        EXPECT_EQ(pane.m_item->gpuZeroCopyActive(), host != nullptr);
        const QImage image{window->grabWindow()};
        ASSERT_FALSE(image.isNull());
        // Sample the test pattern away from the central playback badge.
        constexpr double kProbeY{0.35};
        constexpr double kProbeXs[]{0.3, 0.7};
        constexpr int kMinimumColorSpread{80};
        for (const double x : kProbeXs)
        {
            const QPointF point{pane.m_item->mapToScene({x * pane.m_item->width(), kProbeY * pane.m_item->height()})};
            const QColor pixel{image.pixelColor((point * image.devicePixelRatio()).toPoint())};
            EXPECT_GT(std::max({pixel.red(), pixel.green(), pixel.blue()})
                - std::min({pixel.red(), pixel.green(), pixel.blue()}), kMinimumColorSpread);
        }
    }
    controller.closePane(kSecond);
    EXPECT_FALSE(pane.m_item->hasFrame());
    EXPECT_TRUE(waitUntil([&] { return cache.expired(); }));
}

TEST_F(MultiPaneControllerTest, PausedVideoSurvivesQuadSingleQuadDelegateRecreation)
{
    ASSERT_NO_FATAL_FAILURE(generateShortMedia());
    checkPausedLayoutRestore(m_videoPath, nullptr);
}

#ifdef _WIN32
TEST_F(MultiPaneControllerTest, PausedGpuVideoSurvivesQuadSingleQuadDelegateRecreation)
{
    HostD3D11Device host{};
    if (!host.initialize())
        GTEST_SKIP() << "D3D11 device unavailable";
    checkPausedLayoutRestore(QString::fromStdString(stage_b::samplePath()), &host);
}
#endif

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
        EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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
    EXPECT_TRUE(waitUntil([&] { return controller.runtimeActiveSessions() == 0; }));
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
