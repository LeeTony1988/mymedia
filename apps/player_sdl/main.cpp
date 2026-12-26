#include <mymedia/base/log.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string_view>
#include "sdl_audio_output.h"
#include "sdl_video_renderer.h"

namespace
{
using namespace mymedia;

constexpr int kEventWaitTimeoutMs{5};
constexpr int kAudioOnlyWindowWidth{420};
constexpr int kAudioOnlyWindowHeight{120};
constexpr int kExitSuccess{0};
constexpr int kExitPlaybackError{1};
constexpr int kExitUsageError{2};
constexpr double kSeekStepSec{5.0};
constexpr int kSecondsPerMinute{60};
constexpr std::string_view kOptionPrefix{"--"};

std::string_view stateName(const engine::PlayerState state)
{
    switch (state)
    {
    case engine::PlayerState::Idle:
        return "Idle";
    case engine::PlayerState::Opened:
        return "Opened";
    case engine::PlayerState::Playing:
        return "Playing";
    case engine::PlayerState::Paused:
        return "Paused";
    case engine::PlayerState::EndOfFile:
        return "EndOfFile";
    case engine::PlayerState::Stopped:
        return "Stopped";
    case engine::PlayerState::Error:
        return "Error";
    }
    return "Unknown";
}

std::string formatClock(const double seconds)
{
    const double validSeconds{std::isfinite(seconds) ? std::max(0.0, seconds) : 0.0};
    const int64_t totalSeconds{static_cast<int64_t>(validSeconds)};
    const int64_t minutes{totalSeconds / kSecondsPerMinute};
    const int64_t remainder{totalSeconds % kSecondsPerMinute};
    std::ostringstream stream{};
    stream << std::setfill('0') << std::setw(2) << minutes << ':' << std::setw(2) << remainder;
    return stream.str();
}

std::string makeWindowTitle(const engine::PlayerState state, const double currentSec, const double durationSec)
{
    std::ostringstream stream{};
    stream << "MyMedia [" << stateName(state) << "] " << formatClock(currentSec) << " / " << formatClock(durationSec);
    return stream.str();
}

class LoggingPlayerObserver final : public engine::IPlayerObserver
{
public:
    void onEvent(const engine::PlayerEvent& event) noexcept override
    {
        try
        {
            switch (event.type)
            {
            case engine::PlayerEventType::StateChanged:
                MYMEDIA_LOG_INFO("Player state changed: {} epoch={}", stateName(event.state), event.epoch);
                break;
            case engine::PlayerEventType::SeekCompleted:
                MYMEDIA_LOG_INFO("Seek completed: epoch={} positionSec={:.3f}", event.epoch, event.positionSec);
                break;
            case engine::PlayerEventType::Error:
                MYMEDIA_LOG_ERROR("Player error: {}", event.error.message);
                break;
            }
        }
        catch (...)
        {
        }
    }
};

void logControlFailure(const std::string_view operation, const base::Status& status)
{
    if (!status.ok())
        MYMEDIA_LOG_WARN("Player control {} failed: {}", operation, status.message);
}

int play(const std::string& path, const uint64_t limitMs, const bool autoExit)
{
    SdlVideoRenderer renderer{};
    SdlAudioOutput audio{};
    LoggingPlayerObserver observer{};
    engine::Player player{};
    base::Status status{player.open(path, &renderer, &audio, &observer)};
    const engine::MediaInfo& info{player.mediaInfo()};
    if (status.ok() && info.hasVideo())
        status = renderer.open(info.video.width, info.video.height);
    else if (status.ok() && info.hasAudio())
        status = renderer.open(kAudioOnlyWindowWidth, kAudioOnlyWindowHeight);
    if (status.ok())
        status = player.start();
    if (!status.ok())
    {
        MYMEDIA_LOG_ERROR("Could not start playback: {}", status.message);
        return kExitPlaybackError;
    }
    MYMEDIA_LOG_INFO("Video {}x{} {} fps, audio {} Hz {} channels", info.video.width, info.video.height, info.video.fps, info.audio.sampleRate, info.audio.channels);
    const Uint64 start{SDL_GetTicks64()};
    bool quit{false};
    std::string lastTitle{};
    while (!quit)
    {
        SDL_Event event{};
        bool redraw{false};
        if (SDL_WaitEventTimeout(&event, kEventWaitTimeoutMs))
        {
            do
            {
                if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE))
                    quit = true;
                if (event.type == SDL_KEYDOWN)
                {
                    const engine::PlayerState state{player.state()};
                    if (event.key.keysym.sym == SDLK_SPACE)
                    {
                        if (state == engine::PlayerState::Playing)
                            logControlFailure("pause", player.pause());
                        else if (state == engine::PlayerState::Paused || state == engine::PlayerState::EndOfFile)
                            logControlFailure("resume", player.resume());
                    }
                    else if (event.key.keysym.sym == SDLK_LEFT || event.key.keysym.sym == SDLK_RIGHT)
                    {
                        const engine::PlayerStats stats{player.stats()};
                        const double currentSec{engine::isValidPts(stats.masterClockSec) ? stats.masterClockSec : info.startSec};
                        const double direction{event.key.keysym.sym == SDLK_LEFT ? -1.0 : 1.0};
                        logControlFailure("seek", player.seek(currentSec + direction * kSeekStepSec, engine::SeekMode::Accurate));
                    }
                    else if (event.key.keysym.sym == SDLK_r)
                    {
                        if (state == engine::PlayerState::EndOfFile)
                            logControlFailure("resume", player.resume());
                        else
                        {
                            logControlFailure("seek", player.seek(info.startSec, engine::SeekMode::Accurate));
                            if (state == engine::PlayerState::Paused)
                                logControlFailure("resume", player.resume());
                        }
                    }
                }
                if (event.type == SDL_WINDOWEVENT && (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || event.window.event == SDL_WINDOWEVENT_EXPOSED))
                    redraw = true;
            }
            while (SDL_PollEvent(&event));
        }
        const engine::PlayerState state{player.state()};
        const engine::PlayerStats stats{player.stats()};
        const std::string title{makeWindowTitle(state, stats.masterClockSec, info.durationSec)};
        if (title != lastTitle)
        {
            renderer.setWindowTitle(title);
            lastTitle = title;
        }
        status = renderer.renderLatest(redraw);
        if (!status.ok() || state == engine::PlayerState::Error || state == engine::PlayerState::Stopped || (state == engine::PlayerState::EndOfFile && autoExit) || (limitMs && SDL_GetTicks64() - start >= limitMs))
            break;
    }
    player.stop();
    const engine::PlayerStats stats{player.stats()};
    MYMEDIA_LOG_INFO("Video decoded={} presented={} dropped={} rendered={} audio_frames={} pcm_bytes={} clock={:.3f}s", stats.decodedVideoFrames, stats.presentedVideoFrames, stats.droppedVideoFrames, renderer.renderedFrames(), stats.decodedAudioFrames, audio.playedBytes(), stats.masterClockSec);
    if (status.ok())
        status = player.status();
    if (!status.ok())
    {
        MYMEDIA_LOG_ERROR("Playback failed: {}", status.message);
        return kExitPlaybackError;
    }
    return kExitSuccess;
}
} // namespace

int main(int argc, char* argv[])
{
    mymedia::base::initLog();
    uint64_t limitMs{0};
    bool autoExit{false};
    std::string path{};
    std::string logFile{"logs/mymedia.log"};
    for (int i{1}; i < argc; ++i)
    {
        const std::string_view arg{argv[i]};
        if (arg == "--max-duration-ms" && i + 1 < argc)
        {
            const std::string_view value{argv[++i]};
            const std::from_chars_result result{std::from_chars(value.data(), value.data() + value.size(), limitMs)};
            if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || !limitMs)
            {
                MYMEDIA_LOG_ERROR("Expected a positive duration in milliseconds");
                return kExitUsageError;
            }
        }
        else if (arg == "--log-file" && i + 1 < argc)
        {
            logFile = argv[++i];
        }
        else if (arg == "--auto-exit")
        {
            autoExit = true;
        }
        else if (path.empty() && arg.substr(0, kOptionPrefix.size()) != kOptionPrefix)
            path = arg;
        else
        {
            path.clear();
            break;
        }
    }
    if (path.empty())
    {
        MYMEDIA_LOG_ERROR("Usage: mymedia_player_sdl <media_file> [--max-duration-ms <ms>] [--log-file <path>] [--auto-exit]");
        return kExitUsageError;
    }

    mymedia::base::LogConfig logConfig{};
    logConfig.level = mymedia::base::LogLevel::Info;
    logConfig.enableConsole = true;
    logConfig.filePath = logFile;
    const mymedia::base::Status logStatus{mymedia::base::initLog(logConfig)};
    if (!logStatus.ok())
    {
        MYMEDIA_LOG_WARN("File logging disabled ({}), continuing with console output", logStatus.message);
    }

    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) < 0)
    {
        MYMEDIA_LOG_ERROR("SDL initialization failed: {}", SDL_GetError());
        mymedia::base::flushLog();
        return kExitPlaybackError;
    }
    const int result{play(path, limitMs, autoExit)};
    SDL_Quit();
    mymedia::base::flushLog();
    return result;
}
