#include <mymedia/audio_sdl/sdl_audio_output.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <condition_variable>
#include <system_error>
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
constexpr std::chrono::milliseconds kNotificationInterval{4};
constexpr float kMinVolume{0.0F};
constexpr float kMaxVolume{1.0F};
constexpr float kMinSample{-32768.0F};
constexpr float kMaxSample{32767.0F};
} // namespace

// The worker owns only this state. A callback can close and release the
// output without leaving the worker a dangling SdlAudioOutput pointer.
struct SdlAudioOutput::Notifications
{
    void clearPending()
    {
        m_head = m_count = 0;
        m_progress = m_drained = false;
    }

    void publishClock(double pts)
    {
        // Keep recent timestamps if an application callback falls behind.
        if (m_count == m_clocks.size())
        {
            m_head = (m_head + 1) % m_clocks.size();
            --m_count;
        }
        m_clocks[(m_head + m_count) % m_clocks.size()] = pts;
        ++m_count;
    }

    void run(uint64_t generation) noexcept
    {
        for (;;)
        {
            try
            {
                dispatch(generation);
                return;
            }
            catch (...)
            {
                // Keep servicing producer and drain waits after revoking callbacks.
                std::fputs("Audio notification failed, disabling callbacks\n", stderr);
                ClockUpdateCallback clock{};
                DrainCallback drain{};
                std::lock_guard lock{m_mutex};
                if (generation == m_generation)
                {
                    clock.swap(m_onClockUpdate);
                    drain.swap(m_onDrained);
                    clearPending();
                }
                m_changed.notify_all();
            }
        }
    }

    void dispatch(uint64_t generation)
    {
        for (;;)
        {
            ClockUpdateCallback clock{};
            DrainCallback drain{};
            double pts{engine::kInvalidPts};
            engine::StreamEpoch epoch{};
            {
                std::unique_lock lock{m_mutex};
                // SDL only sets flags under try_lock. Poll while playing so the
                // real-time thread never has to wake a condition variable.
                if (!m_progress && !m_count && !m_drained && generation == m_generation)
                {
                    if (m_paused)
                        m_changed.wait(lock);
                    else
                        m_changed.wait_for(lock, kNotificationInterval);
                }
                if (generation != m_generation)
                {
                    m_threadId = {};
                    m_changed.notify_all();
                    return;
                }
                if (std::exchange(m_progress, false))
                    m_changed.notify_all();
                epoch = m_epoch;
                if (m_count)
                {
                    clock = m_onClockUpdate;
                    pts = m_clocks[m_head];
                    m_head = (m_head + 1) % m_clocks.size();
                    --m_count;
                }
                else if (std::exchange(m_drained, false))
                    drain = m_onDrained;
            }
            if (clock)
                clock(pts, epoch);
            if (drain)
                drain(epoch);
        }
    }

    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    uint64_t m_generation{};
    engine::StreamEpoch m_epoch{engine::kInitialEpoch};
    ClockUpdateCallback m_onClockUpdate{};
    DrainCallback m_onDrained{};
    std::array<double, kAudioSlotCount> m_clocks{};
    std::size_t m_head{}, m_count{};
    bool m_progress{}, m_drained{}, m_paused{true};
    std::thread::id m_threadId{};
};

SdlAudioOutput::SdlAudioOutput() : m_events{std::make_shared<Notifications>()} {}

SdlAudioOutput::~SdlAudioOutput()
{
    close();
}

base::Status SdlAudioOutput::open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate)
{
    Slots retired{};
    std::unique_lock deviceLock{m_deviceMutex, std::try_to_lock};
    if (!deviceLock || m_lifecycle == Lifecycle::Opening || m_lifecycle == Lifecycle::Closing)
        return base::Status::Error(base::ErrorCode::Aborted, "Concurrent audio open");
    if (spec.format != engine::SampleFormat::S16 || spec.channels != engine::kDefaultAudioChannels || spec.sampleRate != engine::kDefaultAudioSampleRate)
        return base::Status::Error(base::ErrorCode::NotSupported, "Expected 48 kHz stereo S16");
    {
        std::lock_guard lock{m_events->m_mutex};
        if (m_events->m_threadId == std::this_thread::get_id())
            return base::Status::Error(base::ErrorCode::Aborted, "Cannot reopen from notification");
    }
    const bool reopen{m_lifecycle == Lifecycle::Open};
    m_lifecycle = Lifecycle::Opening;
    if (reopen)
        closeDeviceLocked(deviceLock, retired);
    else
    {
        // A notifier that closed itself may still be leaving its callback.
        std::unique_lock lock{m_events->m_mutex};
        if (m_events->m_threadId != std::thread::id{})
        {
            m_lifecycle = Lifecycle::Closed;
            return base::Status::Error(base::ErrorCode::Aborted, "Notification still active");
        }
    }
    SDL_AudioSpec desired{};
    desired.freq = spec.sampleRate;
    desired.channels = spec.channels;
    desired.format = AUDIO_S16SYS;
    desired.samples = kAudioCallbackSamples;
    desired.callback = callback;
    desired.userdata = this;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
    {
        m_lifecycle = Lifecycle::Closed;
        m_transition.notify_all();
        return base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());
    }
    m_audioInitialized = true;
    // SDL opens the device paused, so the callback cannot run before start().
    const SDL_AudioDeviceID device{SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0)};
    if (!device)
    {
        const base::Status error{base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError())};
        closeDeviceLocked(deviceLock, retired);
        m_lifecycle = Lifecycle::Closed;
        m_transition.notify_all();
        return error;
    }

    m_device = device;
    std::unique_lock lock{m_events->m_mutex};
    try
    {
        m_notifier = std::thread{&Notifications::run, m_events, ++m_events->m_generation};
        m_events->m_threadId = m_notifier.get_id();
    }
    catch (const std::system_error& error)
    {
        lock.unlock();
        closeDeviceLocked(deviceLock, retired);
        m_lifecycle = Lifecycle::Closed;
        m_transition.notify_all();
        return base::Status::Error(base::ErrorCode::OpenFailed, error.what());
    }
    m_events->m_onClockUpdate = std::move(onClockUpdate);
    m_events->m_onDrained = {};
    m_spec = spec;
    m_aborted = false;
    m_eof = false;
    m_events->m_epoch = engine::kInitialEpoch;
    m_events->m_paused = true;
    m_head = m_count = m_offset = 0;
    m_pendingPeriods = 0;
    m_playedBytes = 0;
    m_lifecycle = Lifecycle::Open;
    m_transition.notify_all();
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
    Slots retired{};
    std::unique_lock deviceLock{m_deviceMutex};
    while (m_lifecycle == Lifecycle::Opening || m_lifecycle == Lifecycle::Closing)
    {
        {
            std::lock_guard lock{m_events->m_mutex};
            if (m_events->m_threadId == std::this_thread::get_id())
                return;
        }
        m_transition.wait(deviceLock);
    }
    if (m_lifecycle == Lifecycle::Closed)
    {
        const std::shared_ptr<Notifications> events{m_events};
        std::unique_lock lock{events->m_mutex};
        deviceLock.unlock();
        if (events->m_threadId != std::this_thread::get_id())
        {
            const uint64_t generation{events->m_generation};
            events->m_changed.wait(lock, [&] {
                return events->m_threadId == std::thread::id{} || generation != events->m_generation;
            });
        }
        return;
    }
    m_lifecycle = Lifecycle::Closing;
    closeDeviceLocked(deviceLock, retired);
    m_lifecycle = Lifecycle::Closed;
    m_transition.notify_all();
}

void SdlAudioOutput::closeDeviceLocked(std::unique_lock<std::mutex>& deviceLock, Slots& retired)
{
    {
        std::lock_guard lock{m_events->m_mutex};
        m_aborted = true;
        ++m_events->m_generation;
        m_events->clearPending();
        m_events->m_changed.notify_all();
        m_events->m_onClockUpdate = {};
        m_events->m_onDrained = {};
        m_events->m_paused = true;
        m_head = m_count = m_offset = 0;
        m_pendingPeriods = 0;
        m_slots.swap(retired);
    }
    if (m_device)
        SDL_CloseAudioDevice(std::exchange(m_device, 0));
    if (std::exchange(m_audioInitialized, false))
        SDL_QuitSubSystem(SDL_INIT_AUDIO);

    if (!m_notifier.joinable())
        return;
    if (m_notifier.get_id() == std::this_thread::get_id())
    {
        m_notifier.detach();
        return;
    }
    deviceLock.unlock();
    m_notifier.join();
    deviceLock.lock();
}

void SdlAudioOutput::setPaused(bool paused)
{
    std::lock_guard deviceLock{m_deviceMutex};
    SDL_AudioDeviceID device{0};
    {
        std::lock_guard lock{m_events->m_mutex};
        m_events->m_paused = paused;
        m_events->m_changed.notify_all();
        device = m_device;
    }
    if (device)
        SDL_PauseAudioDevice(device, paused ? kSdlAudioPaused : kSdlAudioUnpaused);
}

void SdlAudioOutput::flush(engine::StreamEpoch newEpoch)
{
    Slots retired{};
    std::lock_guard lock{m_events->m_mutex};
    if (newEpoch < m_events->m_epoch)
        return;
    m_head = 0;
    m_count = 0;
    m_offset = 0;
    m_pendingPeriods = 0;
    m_eof = false;
    m_events->clearPending();
    m_slots.swap(retired);
    m_events->m_epoch = newEpoch;
    m_events->m_changed.notify_all();
}

void SdlAudioOutput::abort()
{
    std::lock_guard lock{m_events->m_mutex};
    m_aborted = true;
    m_events->clearPending();
    m_events->m_changed.notify_all();
}

bool SdlAudioOutput::requiresLegacyAudioDispatch() const noexcept
{
    return false;
}

void SdlAudioOutput::setDrainCallback(DrainCallback callback)
{
    std::lock_guard lock{m_events->m_mutex};
    m_events->m_onDrained = std::move(callback);
}

void SdlAudioOutput::setEof(engine::StreamEpoch epoch)
{
    std::unique_lock lock{m_events->m_mutex};
    if (m_aborted || epoch != m_events->m_epoch)
        return;
    m_eof = true;
    if (m_events->m_threadId == std::this_thread::get_id())
    {
        m_events->m_changed.notify_all();
        return;
    }
    m_events->m_changed.notify_all();
    const uint64_t generation{m_events->m_generation};
    m_events->m_changed.wait(lock, [this, epoch, generation] {
        return m_aborted || m_events->m_paused || generation != m_events->m_generation
            || epoch != m_events->m_epoch || (!m_count && !m_pendingPeriods);
    });
}

bool SdlAudioOutput::tryPushFrame(engine::AudioFrame frame)
{
    if (!frame.valid())
        return false;
    std::lock_guard lock{m_events->m_mutex};
    if (frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate || m_aborted || m_eof || frame.epoch != m_events->m_epoch || m_count >= m_slots.size())
        return false;
    std::swap(m_slots[(m_head + m_count) % m_slots.size()], frame);
    ++m_count;
    return true;
}

void SdlAudioOutput::markEof(engine::StreamEpoch epoch)
{
    std::lock_guard lock{m_events->m_mutex};
    if (!m_aborted && epoch == m_events->m_epoch)
    {
        m_eof = true;
        m_events->m_changed.notify_all();
    }
}

bool SdlAudioOutput::isEofDrained(engine::StreamEpoch epoch) const
{
    std::lock_guard lock{m_events->m_mutex};
    return m_aborted || epoch != m_events->m_epoch || (!m_count && !m_pendingPeriods);
}

bool SdlAudioOutput::pushFrame(engine::AudioFrame frame)
{
    if (!frame.valid())
        return false;
    std::unique_lock lock{m_events->m_mutex};
    if (frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate)
        return false;
    const uint64_t generation{m_events->m_generation};
    m_events->m_changed.wait(lock, [this, &frame, generation] {
        return generation != m_events->m_generation || m_aborted || m_eof || frame.epoch != m_events->m_epoch || m_count < m_slots.size();
    });
    if (generation != m_events->m_generation || m_aborted || m_eof || frame.epoch != m_events->m_epoch)
        return false;
    // Reclaim used vectors on this producer thread, never in the SDL callback.
    std::swap(m_slots[(m_head + m_count) % m_slots.size()], frame);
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
    const std::size_t length{static_cast<std::size_t>(len)};
    double endPts{engine::kInvalidPts};
    double mediaCopiedSec{0.0};
    double lastRate{engine::kDefaultPlaybackRate};
    const double bytesPerSec{static_cast<double>(m_spec.bytesPerSec())};

    {
        std::unique_lock lock{m_events->m_mutex, std::try_to_lock};
        if (!lock || m_aborted || m_events->m_paused)
            return;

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
            const double frameRate{engine::isValidPlaybackRate(frame.playbackRate)
                ? frame.playbackRate : engine::kDefaultPlaybackRate};
            mediaCopiedSec += (static_cast<double>(bytes) / bytesPerSec) * frameRate;
            endPts = frame.ptsSec + (static_cast<double>(m_offset) / bytesPerSec) * frameRate;
            lastRate = frameRate;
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
            std::int16_t* samples{reinterpret_cast<std::int16_t*>(stream)};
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
            m_events->m_progress = true;
            if (engine::isValidPts(endPts))
                m_events->publishClock(endPts - mediaCopiedSec - (static_cast<double>(length) / bytesPerSec) * lastRate);
        }
        else if (m_pendingPeriods)
        {
            --m_pendingPeriods;
            if (m_eof && !m_pendingPeriods && !m_count)
            {
                m_events->m_drained = true;
                m_events->m_progress = true;
            }
        }
    }
}
} // namespace mymedia::audio_sdl
