#ifndef MYMEDIA_TESTS_STAGE_B_MEDIA_H
#define MYMEDIA_TESTS_STAGE_B_MEDIA_H

#include <mymedia/engine/engine_runtime.h>
#include <mymedia/engine/playback_session.h>
#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace stage_b
{
using Clock = std::chrono::steady_clock;
using Session = std::shared_ptr<mymedia::engine::PlaybackSession>;
inline constexpr int kWidth{1920};
inline constexpr int kHeight{1080};
inline constexpr int kFps{30};
inline constexpr int kGopFrames{15};
inline constexpr int kClipSeconds{8};
inline constexpr int kToneHz{440};
inline constexpr int kSuccess{0};
inline constexpr double kCallbackLimitUs{500.0};
inline constexpr std::chrono::milliseconds kPollInterval{8};

inline double nowSec()
{
    return std::chrono::duration<double>{Clock::now().time_since_epoch()}.count();
}

class Sample
{
public:
    Sample()
    {
        m_path = (std::filesystem::path{MYMEDIA_TEST_TEMP_DIR} /
                  ("stage-b-" + std::to_string(Clock::now().time_since_epoch().count()) + ".mp4")).string();
        std::string command{"\"" MYMEDIA_FFMPEG_EXECUTABLE "\" -nostdin -y -v error -f lavfi -i \"testsrc2=size="
            + std::to_string(kWidth) + "x" + std::to_string(kHeight) + ":rate=" + std::to_string(kFps)
            + "\" -f lavfi -i \"sine=frequency=" + std::to_string(kToneHz) + ":sample_rate="
            + std::to_string(mymedia::engine::kDefaultAudioSampleRate) + "\" -t " + std::to_string(kClipSeconds)
            + " -c:v libx264 -preset ultrafast -pix_fmt yuv420p -bf 0 -sc_threshold 0 -g "
            + std::to_string(kGopFrames) + " -c:a aac -ac " + std::to_string(mymedia::engine::kDefaultAudioChannels)
            + " \"" + m_path + "\""};
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        if (std::system(command.c_str()) != kSuccess)
            ADD_FAILURE() << command;
    }

    ~Sample()
    {
        std::error_code error{};
        std::filesystem::remove(m_path, error);
    }

    const std::string& path() const { return m_path; }

private:
    std::string m_path{};
};

inline const std::string& samplePath()
{
    static const Sample sample{};
    return sample.path();
}

template<std::size_t N>
void openRoutes(mymedia::engine::EngineRuntime& runtime, std::array<Session, N>& routes)
{
    // Create the entire group before opening so the governor sees the intended route count.
    for (Session& route : routes)
    {
        route = runtime.createSession();
        ASSERT_NE(route, nullptr);
    }
    for (const Session& route : routes)
    {
        const mymedia::base::Status status{route->open(samplePath())};
        ASSERT_TRUE(status.ok()) << status.message;
    }
}

template<std::size_t N>
void startRoutes(const std::array<Session, N>& routes)
{
    for (const Session& route : routes)
    {
        const mymedia::base::Status status{route->start()};
        ASSERT_TRUE(status.ok()) << status.message;
    }
}

template<class Tick>
void playFor(std::chrono::milliseconds duration, Tick tick)
{
    const Clock::time_point end{Clock::now() + duration};
    do
    {
        tick(nowSec());
        std::this_thread::sleep_for(kPollInterval);
    } while (Clock::now() < end);
}
} // namespace stage_b
#endif // MYMEDIA_TESTS_STAGE_B_MEDIA_H
