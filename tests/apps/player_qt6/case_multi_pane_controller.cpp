#include "integration/stage_b_media.h"
#include "integration/stage_b_audio.h"
#include "app_config_store.h"
#include "host_d3d11.h"
#include "i18n_manager.h"
#include "multi_pane_controller.h"
#include "player_controller.h"
#include "qt_test_helper.h"
#include <QEventLoop>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>

namespace
{
using namespace mymedia::engine;
using namespace std::chrono_literals;
constexpr int kQuad{4};
constexpr int kFocus{1};
constexpr int kOther{0};
constexpr int kNoZoom{-1};
constexpr std::array<int, 6> kLayouts{1, 4, 9, 16, 32, 64};
constexpr auto kPresentationWindow{350ms};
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
bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout)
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

class MultiPaneControllerTest : public testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_NE(ensureGuiApplication(), nullptr);
    }
};

TEST_F(MultiPaneControllerTest, Layouts1To64AndDoubleClickZoomVisibility)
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
    controller.setLayoutCount(kQuad);
    for (int index{}; index < kQuad; ++index)
    {
        controller.attachPaneVideoItem(index, &items[index]);
        ASSERT_TRUE(controller.openPane(index, QString::fromStdString(stage_b::samplePath())));
    }
    pump(kPresentationWindow);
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
    controller.shutdown();
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}

TEST_F(MultiPaneControllerTest, VideoItemPausedSnapshotAndInactiveReleaseGpuLease)
{
    VideoItem item{};
    const auto lease = std::make_shared<int>();
    const auto submit = [&] {
        GpuVideoFrame frame{};
        frame.textureHandle = lease.get();
        frame.width = stage_b::kWidth;
        frame.height = stage_b::kHeight;
        frame.lease = lease;
        item.submitGpuFrame(frame);
    };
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

TEST_F(MultiPaneControllerTest, AudioMixControlsAndOsdRuntimeMetrics)
{
    constexpr int kOpenPanes{2};
    std::array<VideoItem, kOpenPanes> items;
    MultiPaneController controller{};
    controller.setLayoutCount(kQuad);
    controller.setFocusPane(kFocus);
    for (int index{}; index < kOpenPanes; ++index)
    {
        controller.attachPaneVideoItem(index, &items[index]);
        ASSERT_TRUE(controller.openPane(index, QString::fromStdString(stage_b::samplePath())));
    }
    EngineRuntime& runtime{*(controller.*runtimeMember(RuntimeMember{}))};
    AudioRouter& router{*runtime.audioRouter()};
    const auto check = [&](const char* action, int mode, std::size_t audible) {
        SCOPED_TRACE(action);
        pump(kSettle);
        const AudioRouterStats stats{router.stats()};
        std::cout << "[B3] " << action << " tracks=" << stats.activeTrackCount << " audible=" << stats.audibleTrackCount
                  << " " << controller.osdMetricsSummary().toStdString() << std::endl;
        EXPECT_EQ(controller.audioMixMode(), mode);
        EXPECT_EQ(stats.audibleTrackCount, audible);
        EXPECT_EQ(controller.runtimeActiveSessions(), kOpenPanes);
        EXPECT_EQ(controller.runtimeVisibleSessions(), kOpenPanes);
        EXPECT_EQ(controller.runtimeHwSessions(), static_cast<int>(runtime.stats().activeHwSessions));
        EXPECT_EQ(controller.runtimeDegradedSessions(), static_cast<int>(runtime.stats().degradedSessionCount));
        EXPECT_DOUBLE_EQ(controller.audioCallbackP99Us(), stats.callbackDurationP99Us);
        EXPECT_EQ(controller.audioUnderrunCount(), stats.underrunCount);
        EXPECT_GT(controller.workingSetMiB(), 0.0);
        const QString summary{controller.osdMetricsSummary()};
        EXPECT_TRUE(summary.contains(QStringLiteral("Sessions %1 / visible %2 / HW %3 / degraded %4 / audio p99 %5 us")
            .arg(kOpenPanes).arg(kOpenPanes).arg(controller.runtimeHwSessions())
            .arg(controller.runtimeDegradedSessions()).arg(stats.callbackDurationP99Us, 0, 'f', 1)));
        EXPECT_TRUE(summary.endsWith(QStringLiteral(" MiB")));
    };
    controller.setAudioMixMode(kFocusOnly);
    check("focus", kFocusOnly, 1U);
    controller.setAudioMixMode(kMixAll);
    check("mix", kMixAll, kOpenPanes);
    controller.setPaneMuted(kOther, true);
    check("mute", kMixAll, 1U);
    controller.setPaneMuted(kOther, false);
    check("unmute", kMixAll, kOpenPanes);
    controller.setPaneSolo(kFocus, true);
    check("solo", kMixAll, 1U);
    controller.setPaneSolo(kFocus, false);
    check("clear solo", kMixAll, kOpenPanes);
    controller.setAudioMixMode(kFocusOnly);
    check("restore focus", kFocusOnly, 1U);
    controller.shutdown();
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
}

TEST_F(MultiPaneControllerTest, MultiPaneGridAndMainQmlLoadWithoutWarnings)
{
    QTemporaryDir directory{};
    ASSERT_TRUE(directory.isValid());
    AppConfigStore store{directory.path()};
    QStringList warnings{};
    QQmlEngine engine{};
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError>& errors) {
        for (const QQmlError& error : errors)
            warnings.append(error.toString());
    });
    I18nManager i18n{&engine};
    PlayerController player{&store, &i18n};
    MultiPaneController multi{};
    multi.setLayoutCount(kQuad);
    const QString module{QStringLiteral("MyMedia.Player")};
    const QVariant controller{QVariant::fromValue(&multi)};
    QQmlComponent grid{&engine};
    grid.loadFromModule(module, QStringLiteral("MultiPaneGrid"));
    ASSERT_TRUE(grid.isReady()) << grid.errorString().toStdString();
    std::unique_ptr<QObject> panes{grid.createWithInitialProperties({{QStringLiteral("controller"), controller}})};
    ASSERT_NE(panes, nullptr) << grid.errorString().toStdString();
    QQmlComponent main{&engine};
    main.loadFromModule(module, QStringLiteral("Main"));
    ASSERT_TRUE(main.isReady()) << main.errorString().toStdString();
    std::unique_ptr<QObject> window{main.createWithInitialProperties({
        {QStringLiteral("controller"), QVariant::fromValue(&player)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)},
        {QStringLiteral("multiPane"), controller}})};
    ASSERT_NE(window, nullptr) << main.errorString().toStdString();
    window->setProperty("visible", false);
    pump(kSettle);
    EXPECT_EQ(window->property("multiPane").value<MultiPaneController*>(), &multi);
    EXPECT_TRUE(grid.errors().isEmpty()) << grid.errorString().toStdString();
    EXPECT_TRUE(main.errors().isEmpty()) << main.errorString().toStdString();
    multi.shutdown();
    player.shutdown();
    window.reset();
    panes.reset();
    pump(kSettle);
    EXPECT_EQ(multi.runtimeActiveSessions(), 0);
    EXPECT_TRUE(warnings.isEmpty()) << warnings.join(QStringLiteral("\n")).toStdString();
}

TEST_F(MultiPaneControllerTest, FocusOnlyKeepsNonFocusPanesDormantAndSingleTrackSlot)
{
    constexpr int kNoFocus{-1};
    constexpr int kInitialFocus{0};
    constexpr int kNewFocus{2};
    constexpr std::size_t kOneTrack{1};
    constexpr std::size_t kFourTracks{4};
    constexpr auto kStateTimeout{5s};
    stage_b::DummyAudio audio{};
    ASSERT_NO_FATAL_FAILURE(audio.initialize());
    MultiPaneController controller{};
    EngineRuntime& runtime{*(controller.*runtimeMember(RuntimeMember{}))};
    AudioRouter& router{*runtime.audioRouter()};
    auto& panes{controller.*panesMember(PanesMember{})};
    const auto stateOf = [&](int index) {
        return panes[static_cast<std::size_t>(index)].session->stats().audioState;
    };
    const auto framesOf = [&](int index) {
        return panes[static_cast<std::size_t>(index)].session->stats().decodedAudioFrames;
    };
    const auto trackOf = [&](int index) {
        return panes[static_cast<std::size_t>(index)].session->audioTrackId();
    };
    const auto snapshotStates = [&] {
        QStringList states{};
        for (int index{}; index < kQuad; ++index)
            states << QString::number(static_cast<int>(stateOf(index)));
        return states.join(QStringLiteral(","));
    };

    EXPECT_EQ(controller.audioMixMode(), kFocusOnly);
    EXPECT_EQ(controller.focusPane(), kNoFocus);
    controller.setLayoutCount(kQuad);
    for (int index{}; index < kQuad; ++index)
        ASSERT_TRUE(controller.openPane(index, QString::fromStdString(stage_b::samplePath()))) << "pane " << index;
    EXPECT_EQ(controller.focusPane(), kInitialFocus);

    // Default FocusOnly: only the focus pane owns a router track; the other three stay Dormant.
    const bool initialReady{waitUntil([&] {
        const AudioRouterStats stats{router.stats()};
        return stateOf(kInitialFocus) == AudioActivationState::Active && stats.activeTrackCount == kOneTrack
            && stats.audibleTrackCount == kOneTrack;
    }, kStateTimeout)};
    ASSERT_TRUE(initialReady) << snapshotStates().toStdString();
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
            EXPECT_NE(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
            EXPECT_GT(framesOf(index), 0U);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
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
            EXPECT_NE(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
            EXPECT_GT(framesOf(index), 0U);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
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
        EXPECT_NE(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
        EXPECT_GT(framesOf(index), 0U);
    }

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
            EXPECT_NE(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
        }
        else
        {
            EXPECT_EQ(stateOf(index), AudioActivationState::Dormant);
            EXPECT_EQ(trackOf(index), kInvalidAudioTrackId);
            EXPECT_EQ(panes[static_cast<std::size_t>(index)].audioTrack, kInvalidAudioTrackId);
            EXPECT_EQ(framesOf(index), retiredFrames[static_cast<std::size_t>(index)]);
        }
    }
    EXPECT_EQ(controller.runtimeActiveSessions(), kQuad);
    EXPECT_EQ(controller.runtimeVisibleSessions(), kQuad);

    controller.shutdown();
    EXPECT_EQ(router.stats().activeTrackCount, 0U);
    EXPECT_EQ(controller.runtimeActiveSessions(), 0);
}
} // namespace
