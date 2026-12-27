#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>

namespace mymedia::audio_sdl
{
namespace
{
constexpr Uint16 kAudioCallbackSamples{1024};
constexpr int kSdlAudioUnpaused{0};
constexpr int kSdlAudioPaused{1};
constexpr int kPendingDrainPeriods{2};
constexpr float kMinVolume{0.0F};
constexpr float kMaxVolume{1.0F};
constexpr float kMinSample{-32768.0F};
constexpr float kMaxSample{32767.0F};
} // namespace

SdlAudioOutput::~SdlAudioOutput()
{
    close();
}

base::Status SdlAudioOutput::open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate)
{
    std::lock_guard deviceLock{m_deviceMutex};
    closeDeviceLocked();
    if (spec.format != engine::SampleFormat::S16 || spec.channels != engine::kDefaultAudioChannels || spec.sampleRate != engine::kDefaultAudioSampleRate)
        return base::Status::Error(base::ErrorCode::NotSupported, "Expected 48 kHz stereo S16");
    SDL_AudioSpec desired{};
    desired.freq = spec.sampleRate;
    desired.channels = spec.channels;
    desired.format = AUDIO_S16SYS;
    desired.samples = kAudioCallbackSamples;
    desired.callback = callback;
    desired.userdata = this;
    // SDL opens the device paused, so the callback cannot run before start().
    const SDL_AudioDeviceID device{SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0)};
    if (!device)
        return base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());

    std::lock_guard lock{m_mutex};
    m_device = device;
    m_onClockUpdate = std::move(onClockUpdate);
    m_onDrained = {};
    m_spec = spec;
    m_aborted = false;
    m_eof = false;
    m_epoch = engine::kInitialEpoch;
    m_paused = true;
    m_head = m_count = m_offset = 0;
    m_pendingPeriods = 0;
    m_playedBytes = 0;
    return base::Status::Ok();
}

void SdlAudioOutput::start()
{
    setPaused(false);
}

void SdlAudioOutput::setVolume(float volume)
{
    if (!std::isfinite(volume))
        return;
    m_volume.store(std::clamp(volume, kMinVolume, kMaxVolume), std::memory_order_relaxed);
}

void SdlAudioOutput::setMuted(bool muted)
{
    m_muted.store(muted, std::memory_order_relaxed);
}

void SdlAudioOutput::stop()
{
    setPaused(true);
}

void SdlAudioOutput::close()
{
    std::lock_guard deviceLock{m_deviceMutex};
    closeDeviceLocked();
}

void SdlAudioOutput::closeDeviceLocked()
{
    SDL_AudioDeviceID device{0};
    {
        std::lock_guard lock{m_mutex};
        m_aborted = true;
        device = std::exchange(m_device, 0);
        m_changed.notify_all();
    }
    if (device)
        SDL_CloseAudioDevice(device);

    std::lock_guard lock{m_mutex};
    m_onClockUpdate = {};
    m_onDrained = {};
    m_paused = false;
    m_epoch = engine::kInitialEpoch;
    m_head = m_count = m_offset = 0;
    m_pendingPeriods = 0;
    for (engine::AudioFrame& slot : m_slots)
        slot = {};
}

void SdlAudioOutput::setPaused(bool paused)
{
    std::lock_guard deviceLock{m_deviceMutex};
    SDL_AudioDeviceID device{0};
    {
        std::lock_guard lock{m_mutex};
        m_paused = paused;
        device = m_device;
    }
    if (device)
        SDL_PauseAudioDevice(device, paused ? kSdlAudioPaused : kSdlAudioUnpaused);
}

void SdlAudioOutput::flush(engine::StreamEpoch newEpoch)
{
    std::lock_guard lock{m_mutex};
    m_head = 0;
    m_count = 0;
    m_offset = 0;
    m_pendingPeriods = 0;
    m_eof = false;
    m_epoch = newEpoch;
    m_changed.notify_all();
}

void SdlAudioOutput::abort()
{
    std::lock_guard lock{m_mutex};
    m_aborted = true;
    m_changed.notify_all();
}

bool SdlAudioOutput::requiresLegacyAudioDispatch() const noexcept
{
    return false;
}

void SdlAudioOutput::setDrainCallback(DrainCallback callback)
{
    std::lock_guard lock{m_mutex};
    m_onDrained = std::move(callback);
}

void SdlAudioOutput::setEof(engine::StreamEpoch epoch)
{
    std::unique_lock lock{m_mutex};
    if (m_aborted || epoch != m_epoch)
        return;
    m_eof = true;
    m_changed.notify_all();
    m_changed.wait(lock, [this, epoch] { return m_aborted || epoch != m_epoch || (!m_count && !m_pendingPeriods); });
}

bool SdlAudioOutput::tryPushFrame(engine::AudioFrame frame)
{
    if (!frame.valid())
        return false;
    std::lock_guard lock{m_mutex};
    if (frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate || m_aborted || m_eof || frame.epoch != m_epoch || m_count >= m_slots.size())
        return false;
    m_slots[(m_head + m_count) % m_slots.size()] = std::move(frame);
    ++m_count;
    return true;
}

void SdlAudioOutput::markEof(engine::StreamEpoch epoch)
{
    std::lock_guard lock{m_mutex};
    if (!m_aborted && epoch == m_epoch)
        m_eof = true;
}

bool SdlAudioOutput::isEofDrained(engine::StreamEpoch epoch) const
{
    std::lock_guard lock{m_mutex};
    return m_aborted || epoch != m_epoch || (!m_count && !m_pendingPeriods);
}

bool SdlAudioOutput::pushFrame(engine::AudioFrame frame)
{
    if (!frame.valid())
        return false;
    std::unique_lock lock{m_mutex};
    if (frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate)
        return false;
    m_changed.wait(lock, [this, &frame] {
        return m_aborted || m_eof || frame.epoch != m_epoch || m_count < m_slots.size();
    });
    if (m_aborted || m_eof || frame.epoch != m_epoch)
        return false;
    // Reclaim used vectors on this producer thread, never in the SDL callback.
    m_slots[(m_head + m_count) % m_slots.size()] = std::move(frame);
    ++m_count;
    return true;
}

void SDLCALL SdlAudioOutput::callback(void* userdata, Uint8* stream, int len)
{
    static_cast<SdlAudioOutput*>(userdata)->fill(stream, len);
}

void SdlAudioOutput::fill(Uint8* stream, int len)
{
    // 静音
    std::memset(stream, 0, len);
    std::size_t written{0};
    bool shouldNotifyDrain{false};
    const std::size_t length{static_cast<std::size_t>(len)};
    double endPts{engine::kInvalidPts};
    engine::StreamEpoch callbackEpoch{engine::kInvalidEpoch};
    const double bytesPerSec{static_cast<double>(m_spec.bytesPerSec())};

    {
        std::unique_lock lock{m_mutex, std::try_to_lock};
        if (!lock || m_aborted || m_paused)
            return;

        callbackEpoch = m_epoch;

        while (written < length && m_count)
        {
            const engine::AudioFrame& frame{m_slots[m_head]};
            // 计算本次要送多少字节给播放设备
            // 设备要求的字节 = length - written
            // 当前音频帧剩余字节 = frame.pcmData.size() - m_offset
            const std::size_t bytes{std::min(length - written, frame.pcmData.size() - m_offset)};
            std::memcpy(stream + written, frame.pcmData.data() + m_offset, bytes);
            m_offset += bytes;
            written += bytes;
            endPts = frame.ptsSec + m_offset / bytesPerSec;
            if (m_offset == frame.pcmData.size())
            {
                m_offset = 0;
                m_head = (m_head + 1) % m_slots.size();
                --m_count;
            }
        }
        const float volume{m_volume.load(std::memory_order_relaxed)};
        const bool muted{m_muted.load(std::memory_order_relaxed)};
        if (muted || volume <= kMinVolume)
        {
            std::memset(stream, 0, written);
        }
        else if (volume < kMaxVolume)
        {
            const std::size_t sampleCount{written / sizeof(std::int16_t)};
            auto* samples{reinterpret_cast<std::int16_t*>(stream)};
            for (std::size_t index{0}; index < sampleCount; ++index)
            {
                const float scaled{static_cast<float>(samples[index]) * volume};
                const float clamped{std::clamp(scaled, kMinSample, kMaxSample)};
                samples[index] = static_cast<std::int16_t>(clamped);
            }
        }
        // The cursor already excludes unsubmitted slots. Estimate one device period
        // in flight plus the media just copied to this callback buffer.
        if (written > 0)
        {
            m_pendingPeriods = kPendingDrainPeriods;
            m_playedBytes += written;
        }
        else if (m_pendingPeriods)
        {
            --m_pendingPeriods;
            shouldNotifyDrain = m_eof && m_pendingPeriods == 0 && m_count == 0;
        }
    }
    if (written > 0 || shouldNotifyDrain)
        m_changed.notify_all();
    if (shouldNotifyDrain)
    {
        if (m_onDrained)
            m_onDrained(callbackEpoch);
    }

    // 用估算的结尾pts减去未播放的数据所对应的时间, 以此得到估算的当前音频播放时刻,
    // 这里考虑SDL内部还有缓冲(in-flight)并且估算 in flight 大小为 length
    if (engine::isValidPts(endPts) && m_onClockUpdate)
        m_onClockUpdate(endPts - (length + written) / bytesPerSec, callbackEpoch);
}
} // namespace mymedia::audio_sdl
