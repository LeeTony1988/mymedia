#include "sdl_audio_output.h"
#include <algorithm>
#include <cstring>

namespace mymedia
{
namespace
{
constexpr Uint16 kAudioCallbackSamples{1024};
constexpr int kSdlAudioUnpaused{0};
constexpr int kSdlAudioPaused{1};
constexpr int kPendingDrainPeriods{2};
} // namespace

SdlAudioOutput::~SdlAudioOutput()
{
    close();
}

base::Status SdlAudioOutput::open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate)
{
    close();
    if (spec.format != engine::SampleFormat::S16 || spec.channels != engine::kDefaultAudioChannels || spec.sampleRate != engine::kDefaultAudioSampleRate)
        return base::Status::Error(base::ErrorCode::NotSupported, "Expected 48 kHz stereo S16");
    SDL_AudioSpec desired{};
    desired.freq = spec.sampleRate;
    desired.channels = spec.channels;
    desired.format = AUDIO_S16SYS;
    desired.samples = kAudioCallbackSamples;
    desired.callback = callback;
    desired.userdata = this;
    m_device = SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0);
    if (!m_device)
        return base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());

    m_onClockUpdate = std::move(onClockUpdate);
    m_spec = spec;
    m_aborted = false;
    m_eof = false;
    m_epoch = engine::kInitialEpoch;
    m_paused = false;
    m_head = m_count = m_offset = 0;
    m_pendingPeriods = 0;
    m_playedBytes = 0;
    return base::Status::Ok();
}

void SdlAudioOutput::start()
{
    setPaused(false);
}

void SdlAudioOutput::stop()
{
    setPaused(true);
}

void SdlAudioOutput::close()
{
    abort();
    if (m_device)
        SDL_CloseAudioDevice(m_device);
    m_device = 0;
    m_onClockUpdate = {};
    m_paused = false;
    m_epoch = engine::kInitialEpoch;
    for (engine::AudioFrame& slot : m_slots)
        slot = {};
}

void SdlAudioOutput::setPaused(bool paused)
{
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

void SdlAudioOutput::setEof(engine::StreamEpoch epoch)
{
    std::unique_lock lock{m_mutex};
    if (m_aborted || epoch != m_epoch)
        return;
    m_eof = true;
    m_changed.notify_all();
    m_changed.wait(lock, [this, epoch] { return m_aborted || epoch != m_epoch || (!m_count && !m_pendingPeriods); });
}

bool SdlAudioOutput::pushFrame(engine::AudioFrame frame)
{
    if (!frame.valid() || frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate)
        return false;
    std::unique_lock lock{m_mutex};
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
        // The cursor already excludes unsubmitted slots. Estimate one device period
        // in flight plus the media just copied to this callback buffer.
        if (written)
            m_pendingPeriods = kPendingDrainPeriods;
        else if (m_pendingPeriods)
            --m_pendingPeriods;

        m_playedBytes += written;
        m_changed.notify_all();
    }

    // 用估算的结尾pts减去未播放的数据所对应的时间, 以此得到估算的当前音频播放时刻,
    // 这里考虑SDL内部还有缓冲(in-flight)并且估算 in flight 大小为 length
    if (engine::isValidPts(endPts) && m_onClockUpdate)
        m_onClockUpdate(endPts - (length + written) / bytesPerSec, callbackEpoch);
}
} // namespace mymedia
