#include "sdl_audio_output.h"
#include <algorithm>
#include <cstring>

namespace mymedia
{
SdlAudioOutput::~SdlAudioOutput()
{
    close();
}

base::Status SdlAudioOutput::open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate)
{
    close();
    if (spec.format != engine::SampleFormat::S16 || spec.channels != 2 || spec.sampleRate != 48000)
        return base::Status::Error(base::ErrorCode::NotSupported, "Expected 48 kHz stereo S16");
    SDL_AudioSpec desired{};
    desired.freq = spec.sampleRate;
    desired.channels = spec.channels;
    desired.format = AUDIO_S16SYS;
    desired.samples = 1024;
    desired.callback = callback;
    desired.userdata = this;
    m_device = SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0);
    if (!m_device)
        return base::Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());
    m_onClockUpdate = std::move(onClockUpdate);
    m_spec = spec;
    m_aborted = false;
    m_eof = false;
    m_head = m_count = m_offset = 0;
    m_pendingPeriods = 0;
    m_playedBytes = 0;
    return base::Status::Ok();
}

void SdlAudioOutput::start()
{
    if (m_device)
        SDL_PauseAudioDevice(m_device, 0);
}

void SdlAudioOutput::stop()
{
    if (m_device)
        SDL_PauseAudioDevice(m_device, 1);
}

void SdlAudioOutput::close()
{
    abort();
    if (m_device)
        SDL_CloseAudioDevice(m_device);
    m_device = 0;
    m_onClockUpdate = {};
    for (engine::AudioFrame& slot : m_slots)
        slot = {};
}

void SdlAudioOutput::abort()
{
    std::lock_guard lock{m_mutex};
    m_aborted = true;
    m_changed.notify_all();
}

void SdlAudioOutput::setEof()
{
    std::unique_lock lock{m_mutex};
    m_eof = true;
    m_changed.notify_all();
    m_changed.wait(lock, [this] { return m_aborted || (!m_count && !m_pendingPeriods); });
}

bool SdlAudioOutput::pushFrame(engine::AudioFrame frame)
{
    if (!frame.valid() || frame.spec.channels != m_spec.channels || frame.spec.sampleRate != m_spec.sampleRate)
        return false;
    std::unique_lock lock{m_mutex};
    m_changed.wait(lock, [this] { return m_aborted || m_eof || m_count < m_slots.size(); });
    if (m_aborted || m_eof)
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
    std::memset(stream, 0, len);
    std::unique_lock lock{m_mutex, std::try_to_lock};
    if (!lock || m_aborted)
        return;
    std::size_t written{0};
    const std::size_t length{static_cast<std::size_t>(len)};
    const double bytesPerSec{static_cast<double>(m_spec.bytesPerSec())};
    double endPts{engine::kInvalidPts};
    while (written < length && m_count)
    {
        const engine::AudioFrame& frame{m_slots[m_head]};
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
        m_pendingPeriods = 2;
    else if (m_pendingPeriods)
        --m_pendingPeriods;
    m_playedBytes += written;
    m_changed.notify_all();
    lock.unlock();
    if (engine::isValidPts(endPts) && m_onClockUpdate)
        m_onClockUpdate(endPts - (length + written) / bytesPerSec);
}
} // namespace mymedia
