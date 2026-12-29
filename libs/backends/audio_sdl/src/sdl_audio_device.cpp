#include <mymedia/audio_sdl/sdl_audio_device.h>
#include <SDL.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace mymedia::audio_sdl
{
namespace
{
inline constexpr Uint16 kAudioPeriodFrames{1024U};
inline constexpr int kSdlPaused{1};
inline constexpr int kSdlRunning{0};
}

struct SdlAudioDevice::Impl
{
    std::atomic<engine::IAudioDevice::AudioRenderCallback> m_callback{};
    std::atomic<void*> m_userData{};
    std::atomic<double> m_latencySec{};
    SDL_AudioDeviceID m_device{};
};

namespace
{
void SDLCALL renderCallback(void* userData, Uint8* stream, int length)
{
    SdlAudioDevice::Impl* impl{static_cast<SdlAudioDevice::Impl*>(userData)};
    const std::size_t bytesPerFrame{sizeof(int16_t) * static_cast<std::size_t>(engine::kDefaultAudioChannels)};
    const std::size_t frames{length > 0 ? static_cast<std::size_t>(length) / bytesPerFrame : 0U};
    const engine::IAudioDevice::AudioRenderCallback callback{impl->m_callback.load(std::memory_order_acquire)};
    if (!callback)
    {
        std::memset(stream, 0, length > 0 ? static_cast<std::size_t>(length) : 0U);
        return;
    }
    callback(impl->m_userData.load(std::memory_order_acquire), reinterpret_cast<int16_t*>(stream), frames,
             impl->m_latencySec.load(std::memory_order_relaxed));
}
} // namespace

SdlAudioDevice::SdlAudioDevice()
    : m_impl{std::make_unique<Impl>()}
{
}

SdlAudioDevice::~SdlAudioDevice()
{
    std::lock_guard lock{m_deviceMutex};
    closeLocked();
}

base::Status SdlAudioDevice::open(const engine::AudioSpec& spec, std::size_t periodFrames,
                                  AudioRenderCallback callback, void* userData)
{
    std::lock_guard lock{m_deviceMutex};
    closeLocked();
    if (spec.sampleRate != engine::kDefaultAudioSampleRate || spec.channels != engine::kDefaultAudioChannels ||
        spec.format != engine::SampleFormat::S16 || periodFrames != kAudioPeriodFrames || !callback)
        return base::Status::Error(base::ErrorCode::NotSupported, "Expected 48 kHz stereo S16 with 1024 frames");
    SDL_AudioSpec desired{};
    desired.freq = engine::kDefaultAudioSampleRate;
    desired.channels = static_cast<Uint8>(engine::kDefaultAudioChannels);
    desired.format = AUDIO_S16SYS;
    desired.samples = kAudioPeriodFrames;
    desired.callback = &renderCallback;
    desired.userdata = m_impl.get();
    // Hold one subsystem reference for this device, including embedded Qt hosts.
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
        return base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());
    const SDL_AudioDeviceID device{SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0)};
    if (!device)
    {
        const base::Status error{base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError())};
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return error;
    }
    m_impl->m_device = device;
    m_impl->m_callback.store(callback, std::memory_order_release);
    m_impl->m_userData.store(userData, std::memory_order_release);
    m_impl->m_latencySec.store(static_cast<double>(kAudioPeriodFrames) / engine::kDefaultAudioSampleRate,
                             std::memory_order_release);
    return base::Status::Ok();
}

void SdlAudioDevice::start()
{
    std::lock_guard lock{m_deviceMutex};
    if (m_impl->m_device)
        SDL_PauseAudioDevice(m_impl->m_device, kSdlRunning);
}

void SdlAudioDevice::stop()
{
    std::lock_guard lock{m_deviceMutex};
    if (m_impl->m_device)
        SDL_PauseAudioDevice(m_impl->m_device, kSdlPaused);
}

void SdlAudioDevice::close()
{
    std::lock_guard lock{m_deviceMutex};
    closeLocked();
}

void SdlAudioDevice::closeLocked() noexcept
{
    if (m_impl->m_device)
    {
        SDL_PauseAudioDevice(m_impl->m_device, kSdlPaused);
        SDL_CloseAudioDevice(m_impl->m_device);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        m_impl->m_device = 0;
    }
    m_impl->m_callback.store(nullptr, std::memory_order_release);
    m_impl->m_userData.store(nullptr, std::memory_order_release);
    m_impl->m_latencySec.store(0.0, std::memory_order_release);
}

double SdlAudioDevice::outputLatencySec() const noexcept
{
    return m_impl->m_latencySec.load(std::memory_order_acquire);
}
} // namespace mymedia::audio_sdl
