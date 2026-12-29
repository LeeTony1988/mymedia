#ifndef MYMEDIA_AUDIO_SDL_SDL_AUDIO_DEVICE_H
#define MYMEDIA_AUDIO_SDL_SDL_AUDIO_DEVICE_H

#include <mymedia/audio_sdl/audio_sdl_exports.h>
#include <mymedia/engine/interfaces.h>
#include <memory>
#include <mutex>

namespace mymedia::audio_sdl
{
class MYMEDIA_AUDIO_SDL_API SdlAudioDevice final : public engine::IAudioDevice
{
public:
    SdlAudioDevice();
    ~SdlAudioDevice() override;
    SdlAudioDevice(const SdlAudioDevice&) = delete;
    SdlAudioDevice& operator=(const SdlAudioDevice&) = delete;

    base::Status open(const engine::AudioSpec& spec, std::size_t periodFrames,
                      AudioRenderCallback callback, void* userData) override;
    void start() override;
    void stop() override;
    void close() override;
    double outputLatencySec() const noexcept override;

public:
    struct Impl;
private:
    void closeLocked() noexcept;

    std::unique_ptr<Impl> m_impl;
    mutable std::mutex m_deviceMutex{};
};
} // namespace mymedia::audio_sdl

#endif // MYMEDIA_AUDIO_SDL_SDL_AUDIO_DEVICE_H
