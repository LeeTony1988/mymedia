#include <mymedia/base/log.h>
#include <mymedia/engine/player.h>
#include <charconv>
#include <string_view>
#include "sdl_audio_output.h"
#include "sdl_video_renderer.h"

namespace
{
using namespace mymedia;

constexpr int kEventWaitTimeoutMs{5};
constexpr int kExitSuccess{0};
constexpr int kExitPlaybackError{1};
constexpr int kExitUsageError{2};
constexpr std::string_view kOptionPrefix{"--"};

int play(const std::string& path, uint64_t limitMs)
{
    SdlVideoRenderer renderer{};
    SdlAudioOutput audio{};
    engine::Player player{};
    base::Status status{player.open(path, &renderer, &audio)};
    const engine::MediaInfo& info{player.mediaInfo()};
    if (status.ok() && info.hasVideo())
        status = renderer.open(info.video.width, info.video.height);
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
                if (event.type == SDL_WINDOWEVENT && (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || event.window.event == SDL_WINDOWEVENT_EXPOSED))
                    redraw = true;
            }
            while (SDL_PollEvent(&event));
        }
        // Observe EOF first so the final mailbox update cannot be skipped.
        const bool done{player.isFinished()};
        status = renderer.renderLatest(redraw);
        if (!status.ok() || done || (limitMs && SDL_GetTicks64() - start >= limitMs))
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
        MYMEDIA_LOG_ERROR("Usage: mymedia_player_sdl <media_file> [--max-duration-ms <ms>] [--log-file <path>]");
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
    const int result{play(path, limitMs)};
    SDL_Quit();
    mymedia::base::flushLog();
    return result;
}
