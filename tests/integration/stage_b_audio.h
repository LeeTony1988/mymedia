#ifndef MYMEDIA_TESTS_STAGE_B_AUDIO_H
#define MYMEDIA_TESTS_STAGE_B_AUDIO_H

#include <mymedia/audio_sdl/sdl_audio_device.h>
#include <SDL.h>
#include <gtest/gtest.h>

namespace stage_b
{
class DummyAudio
{
public:
    void initialize()
    {
        constexpr int kOverwrite{1};
        SDL_SetMainReady();
        ASSERT_EQ(SDL_setenv("SDL_AUDIODRIVER", "dummy", kOverwrite), 0);
        ASSERT_EQ(SDL_InitSubSystem(SDL_INIT_AUDIO), 0) << SDL_GetError();
        m_initialized = true;
        ASSERT_STREQ(SDL_GetCurrentAudioDriver(), "dummy");
    }

    ~DummyAudio()
    {
        if (m_initialized)
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

private:
    bool m_initialized{};
};
} // namespace stage_b
#endif // MYMEDIA_TESTS_STAGE_B_AUDIO_H
