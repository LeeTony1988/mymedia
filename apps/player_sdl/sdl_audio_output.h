#ifndef MYMEDIA_PLAYER_SDL_SDL_AUDIO_OUTPUT_H
#define MYMEDIA_PLAYER_SDL_SDL_AUDIO_OUTPUT_H

#include <SDL2/SDL.h>
#include <mymedia/engine/interfaces.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>

namespace mymedia
{
class SdlAudioOutput final : public engine::IAudioOutput
{
public:
    ~SdlAudioOutput() override;
    base::Status open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate) override;
    void start() override;
    void stop() override;
    void close() override;
    bool pushFrame(engine::AudioFrame frame) override;
    void setEof() override;
    void abort() override;

    uint64_t playedBytes() const
    {
        return m_playedBytes.load();
    }

private:
    static void SDLCALL callback(void* userdata, Uint8* stream, int len);
    void fill(Uint8* stream, int len);

    SDL_AudioDeviceID m_device{0};
    ClockUpdateCallback m_onClockUpdate{};
    engine::AudioSpec m_spec{};
    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::array<engine::AudioFrame, 16> m_slots{};
    std::size_t m_head{0};
    std::size_t m_count{0};
    std::size_t m_offset{0};
    int m_pendingPeriods{0};
    bool m_aborted{true};
    bool m_eof{false};
    std::atomic<uint64_t> m_playedBytes{0};
};
} // namespace mymedia

#endif // MYMEDIA_PLAYER_SDL_SDL_AUDIO_OUTPUT_H
