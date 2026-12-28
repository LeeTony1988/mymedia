#include <mymedia/engine/audio_router.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace mymedia::engine
{
namespace
{
inline constexpr std::size_t kChunkRingCapacity{16};
inline constexpr std::size_t kTimingRingCapacity{256};
inline constexpr std::size_t kFadeFrames{480};
constexpr std::size_t kDevicePeriodFrames{1024U};
constexpr float kMaxSample{32767.0F};
constexpr float kLimiterKnee{0.90F * kMaxSample};
constexpr float kLimiterHeadroom{kMaxSample - kLimiterKnee};

constexpr float limitSample(float sample) noexcept
{
    const float magnitude{sample < 0.0F ? -sample : sample};
    // Soft knee starts at 90% of full scale: transparent below the knee and
    // strictly continuous and monotonic above it.
    if (magnitude <= kLimiterKnee)
        return sample;
    const float excess{magnitude - kLimiterKnee};
    const float limited{kLimiterKnee + kLimiterHeadroom * (excess / (kLimiterHeadroom + excess))};
    return sample < 0.0F ? -limited : limited;
}
inline constexpr uint32_t kTrackIndexBits{8U};
inline constexpr uint32_t kTrackIndexMask{(1U << kTrackIndexBits) - 1U};
enum class SlotState : uint8_t
{
    Free,
    Active,
    Retiring
};

bool decodeTrackId(AudioTrackId id, std::size_t& index, uint32_t& generation) noexcept
{
    const uint32_t encodedIndex{id & kTrackIndexMask};
    if (encodedIndex == 0U)
        return false;
    index = static_cast<std::size_t>(encodedIndex - 1U);
    generation = id >> kTrackIndexBits;
    return index < kMaxAudioRouterTracks && generation != 0U;
}

AudioTrackId encodeTrackId(std::size_t index, uint32_t generation) noexcept
{
    return static_cast<AudioTrackId>((generation << kTrackIndexBits) | static_cast<uint32_t>(index + 1U));
}
}

struct AudioRouter::Impl
{
    struct Track
    {
        std::array<AudioPcmChunk, kChunkRingCapacity> chunks{};
        std::atomic<std::size_t> head{};
        std::atomic<std::size_t> tail{};
        std::atomic<uint8_t> state{static_cast<uint8_t>(SlotState::Free)};
        std::atomic<uint32_t> generation{};
        std::atomic<uint32_t> producerInFlight{};
        std::atomic<bool> paused{false};
        std::atomic<bool> muted{false};
        std::atomic<bool> solo{false};
        std::atomic<float> gain{1.0F};
        std::atomic<StreamEpoch> minEpoch{kInvalidEpoch};
        std::atomic<StreamEpoch> eofEpoch{kInvalidEpoch};
        std::atomic<uint64_t> clockSequence{};
        std::atomic<double> clockPts{kInvalidPts};
        std::atomic<StreamEpoch> clockEpoch{kInvalidEpoch};
        std::atomic<bool> clockValid{false};
        IAudioOutput::ClockUpdateCallback onClockUpdate{};
        std::size_t currentIndex{};
        std::size_t currentOffset{};
        std::size_t currentSampleOffset{};
        bool currentValid{false};
        std::size_t fadeRemaining{};

        // Only the consumer advances tail, including during a paused seek.
        void discardStale() noexcept
        {
            const StreamEpoch minimum{minEpoch.load(std::memory_order_acquire)};
            std::size_t next{tail.load(std::memory_order_relaxed)};
            const std::size_t end{head.load(std::memory_order_acquire)};
            while (next != end && chunks[next].streamEpoch < minimum)
            {
                currentValid = false;
                fadeRemaining = 0;
                next = (next + 1U) % kChunkRingCapacity;
                tail.store(next, std::memory_order_release);
            }
        }
    };

    std::array<Track, kMaxAudioRouterTracks> tracks{};
    mutable std::mutex controlMutex{};
    IAudioDevice* device{};
    std::atomic<AudioMixMode> mixMode{AudioMixMode::FocusOnly};
    std::atomic<AudioTrackId> focusTrack{kInvalidAudioTrackId};
    std::atomic<uint32_t> callbackReaders{};
    std::atomic<uint64_t> callbackCount{};
    std::atomic<uint64_t> underrunCount{};
    std::array<std::atomic<uint64_t>, kTimingRingCapacity> callbackDurations{};
    std::atomic<std::size_t> timingIndex{};
    std::atomic<double> latencySec{};
    bool started{false};

    static void renderCallback(void* userData, int16_t* output, std::size_t frames, double latency) noexcept
    {
        static_cast<AudioRouter::Impl*>(userData)->render(output, frames, latency, false);
    }

    void render(int16_t* output, std::size_t frames, double latency, bool invokeCallbacks) noexcept
    {
        callbackReaders.fetch_add(1U, std::memory_order_acq_rel);
        const auto begin{std::chrono::steady_clock::now()};
        if (!output || frames == 0U)
        {
            callbackReaders.fetch_sub(1U, std::memory_order_release);
            return;
        }
        std::memset(output, 0, frames * kDefaultAudioChannels * sizeof(int16_t));
        latencySec.store(latency, std::memory_order_release);
        std::size_t audibleCount{};
        bool hasSolo{};
        for (const Track& track : tracks)
        {
            if (track.state.load(std::memory_order_acquire) != static_cast<uint8_t>(SlotState::Active) ||
                track.paused.load(std::memory_order_relaxed) || track.muted.load(std::memory_order_relaxed))
                continue;
            hasSolo = hasSolo || track.solo.load(std::memory_order_relaxed);
        }
        const AudioMixMode mode{mixMode.load(std::memory_order_acquire)};
        const AudioTrackId selectedFocus{focusTrack.load(std::memory_order_acquire)};
        std::array<Track*, kMaxAudioRouterTracks> audibleTracks{};
        std::array<float, kMaxAudioRouterTracks> audibleGains{};
        for (std::size_t index{}; index < tracks.size(); ++index)
        {
            Track& track{tracks[index]};
            if (track.state.load(std::memory_order_acquire) != static_cast<uint8_t>(SlotState::Active))
                continue;
            track.discardStale();
            const AudioTrackId id{encodeTrackId(index, track.generation.load(std::memory_order_relaxed))};
            const bool mixSelected{mode == AudioMixMode::MixAll || id == selectedFocus};
            const bool audible{mixSelected &&
                !track.paused.load(std::memory_order_relaxed) && !track.muted.load(std::memory_order_relaxed) &&
                (!hasSolo || track.solo.load(std::memory_order_relaxed))};
            if (audible)
            {
                audibleTracks[audibleCount] = &track;
                audibleGains[audibleCount] = track.gain.load(std::memory_order_relaxed);
                ++audibleCount;
            }
        }
        const float headroom{audibleCount > 0U ? 1.0F / std::sqrt(static_cast<float>(audibleCount)) : 1.0F};
        std::array<float, kMaxPcmChunkFrames * kDefaultAudioChannels> mixed{};
        for (std::size_t audible{}; audible < audibleCount; ++audible)
        {
            Track& track{*audibleTracks[audible]};
            for (std::size_t frame{}; frame < frames; ++frame)
            {
                if (!track.currentValid)
                {
                    const std::size_t tail{track.tail.load(std::memory_order_relaxed)};
                    const std::size_t head{track.head.load(std::memory_order_acquire)};
                    if (tail == head)
                    {
                        // Count each starved track once per device period.
                        const StreamEpoch minimum{track.minEpoch.load(std::memory_order_acquire)};
                        const StreamEpoch eof{track.eofEpoch.load(std::memory_order_acquire)};
                        if ((eof == kInvalidEpoch || eof < minimum) && !track.paused.load(std::memory_order_acquire)
                            && track.state.load(std::memory_order_acquire) == static_cast<uint8_t>(SlotState::Active))
                            underrunCount.fetch_add(1U, std::memory_order_relaxed);
                        break;
                    }
                    track.currentIndex = tail;
                    track.currentOffset = 0U;
                    track.currentSampleOffset = 0U;
                    track.currentValid = true;
                    const AudioPcmChunk& chunk{track.chunks[tail]};
                    if (chunk.streamEpoch < track.minEpoch.load(std::memory_order_acquire))
                    {
                        track.discardStale();
                        break;
                    }
                    if (chunk.fadeIn)
                        track.fadeRemaining = kFadeFrames;
                }
                const AudioPcmChunk& chunk{track.chunks[track.currentIndex]};
                if (track.currentOffset >= chunk.frameCount)
                {
                    track.currentValid = false;
                    track.tail.store((track.currentIndex + 1U) % kChunkRingCapacity, std::memory_order_release);
                    continue;
                }
                float scale{audibleGains[audible]};
                if (track.fadeRemaining > 0U)
                {
                    scale *= static_cast<float>(kFadeFrames - track.fadeRemaining) / static_cast<float>(kFadeFrames);
                    --track.fadeRemaining;
                }
                const std::size_t sampleOffset{track.currentSampleOffset};
                mixed[frame * kDefaultAudioChannels] += static_cast<float>(chunk.samples[sampleOffset]) * scale;
                mixed[frame * kDefaultAudioChannels + 1U] += static_cast<float>(chunk.samples[sampleOffset + 1U]) * scale;
                ++track.currentOffset;
                track.currentSampleOffset += kDefaultAudioChannels;
                if (track.currentOffset == chunk.frameCount)
                {
                    const double pts{chunk.startMediaPtsSec + static_cast<double>(track.currentOffset) /
                                     static_cast<double>(kDefaultAudioSampleRate)};
                    const StreamEpoch epoch{chunk.streamEpoch};
                    track.currentValid = false;
                    track.tail.store((track.currentIndex + 1U) % kChunkRingCapacity, std::memory_order_release);
                    const uint64_t sequence{track.clockSequence.load(std::memory_order_relaxed)};
                    track.clockSequence.store(sequence + 1U, std::memory_order_release);
                    track.clockPts.store(pts - latency, std::memory_order_relaxed);
                    track.clockEpoch.store(epoch, std::memory_order_relaxed);
                    track.clockValid.store(true, std::memory_order_relaxed);
                    track.clockSequence.store(sequence + 2U, std::memory_order_release);
                    if (invokeCallbacks && track.onClockUpdate)
                        track.onClockUpdate(pts - latency, epoch);
                }
            }
        }
        for (std::size_t sample{}; sample < frames * kDefaultAudioChannels; ++sample)
            output[sample] = static_cast<int16_t>(limitSample(mixed[sample] * headroom));
        const auto elapsed{std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count()};
        const std::size_t timing{timingIndex.fetch_add(1U, std::memory_order_relaxed) % kTimingRingCapacity};
        callbackDurations[timing].store(static_cast<uint64_t>(elapsed), std::memory_order_relaxed);
        callbackCount.fetch_add(1U, std::memory_order_relaxed);
        callbackReaders.fetch_sub(1U, std::memory_order_release);
    }
};

AudioRouter::AudioRouter()
    : m_impl{std::make_unique<Impl>()}
{
}

AudioRouter::~AudioRouter()
{
    stop();
    detachDevice();
}

base::Status AudioRouter::attachDevice(IAudioDevice* device)
{
    if (!device)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Missing audio device");
    std::lock_guard lock{m_impl->controlMutex};
    if (m_impl->started)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio router is running");
    m_impl->device = device;
    return base::Status::Ok();
}

void AudioRouter::detachDevice() noexcept
{
    std::lock_guard lock{m_impl->controlMutex};
    if (m_impl->started)
        return;
    m_impl->device = nullptr;
}

base::Status AudioRouter::start()
{
    std::lock_guard lock{m_impl->controlMutex};
    if (!m_impl->device)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio device is not attached");
    const base::Status status{m_impl->device->open(AudioSpec{}, kDevicePeriodFrames, &Impl::renderCallback, m_impl.get())};
    if (!status.ok())
        return status;
    m_impl->device->start();
    m_impl->started = true;
    return base::Status::Ok();
}

void AudioRouter::stop() noexcept
{
    std::lock_guard lock{m_impl->controlMutex};
    if (m_impl->device && m_impl->started)
    {
        m_impl->device->stop();
        m_impl->device->close();
    }
    m_impl->started = false;
}

AudioTrackId AudioRouter::registerTrack(IAudioOutput::ClockUpdateCallback callback)
{
    return registerTrack(std::move(callback), false);
}

AudioTrackId AudioRouter::registerTrack(IAudioOutput::ClockUpdateCallback callback, bool initiallyPaused)
{
    std::lock_guard lock{m_impl->controlMutex};
    for (std::size_t index{}; index < m_impl->tracks.size(); ++index)
    {
        Impl::Track& track{m_impl->tracks[index]};
        uint8_t expected{static_cast<uint8_t>(SlotState::Free)};
        if (!track.state.compare_exchange_strong(expected, static_cast<uint8_t>(SlotState::Retiring), std::memory_order_acq_rel))
            continue;
        uint32_t generation{track.generation.load(std::memory_order_relaxed) + 1U};
        if (generation == 0U)
            generation = 1U;
        track.generation.store(generation, std::memory_order_relaxed);
        track.head.store(0U, std::memory_order_relaxed);
        track.tail.store(0U, std::memory_order_relaxed);
        track.paused.store(initiallyPaused, std::memory_order_relaxed);
        track.muted.store(false, std::memory_order_relaxed);
        track.solo.store(false, std::memory_order_relaxed);
        track.gain.store(1.0F, std::memory_order_relaxed);
        track.minEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.eofEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.clockSequence.store(0U, std::memory_order_relaxed);
        track.clockPts.store(kInvalidPts, std::memory_order_relaxed);
        track.clockEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.clockValid.store(false, std::memory_order_relaxed);
        track.onClockUpdate = std::move(callback);
        track.currentValid = false;
        track.currentOffset = 0U;
        track.currentSampleOffset = 0U;
        track.fadeRemaining = 0U;
        track.state.store(static_cast<uint8_t>(SlotState::Active), std::memory_order_release);
        const AudioTrackId id{encodeTrackId(index, generation)};
        if (m_impl->focusTrack.load(std::memory_order_relaxed) == kInvalidAudioTrackId)
            m_impl->focusTrack.store(id, std::memory_order_release);
        return id;
    }
    return kInvalidAudioTrackId;
}

void AudioRouter::unregisterTrack(AudioTrackId id) noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return;
    Impl::Track& track{m_impl->tracks[index]};
    if (track.generation.load(std::memory_order_acquire) != generation)
        return;
    uint8_t expected{static_cast<uint8_t>(SlotState::Active)};
    if (!track.state.compare_exchange_strong(expected, static_cast<uint8_t>(SlotState::Retiring), std::memory_order_acq_rel))
        return;
    while (track.producerInFlight.load(std::memory_order_acquire) != 0U || m_impl->callbackReaders.load(std::memory_order_acquire) != 0U)
        std::this_thread::yield();
    track.onClockUpdate = {};
    track.head.store(0U, std::memory_order_relaxed);
    track.tail.store(0U, std::memory_order_relaxed);
    track.clockValid.store(false, std::memory_order_relaxed);
    track.state.store(static_cast<uint8_t>(SlotState::Free), std::memory_order_release);
    if (m_impl->focusTrack.load(std::memory_order_acquire) == id)
    {
        AudioTrackId replacement{kInvalidAudioTrackId};
        for (std::size_t candidate{}; candidate < m_impl->tracks.size(); ++candidate)
        {
            const Impl::Track& other{m_impl->tracks[candidate]};
            if (other.state.load(std::memory_order_acquire) == static_cast<uint8_t>(SlotState::Active))
            {
                replacement = encodeTrackId(candidate, other.generation.load(std::memory_order_relaxed));
                break;
            }
        }
        m_impl->focusTrack.store(replacement, std::memory_order_release);
    }
}

bool AudioRouter::tryPushChunk(AudioTrackId id, const AudioPcmChunk& chunk) noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation) || chunk.frameCount == 0U || chunk.frameCount > kMaxPcmChunkFrames)
        return false;
    Impl::Track& track{m_impl->tracks[index]};
    track.producerInFlight.fetch_add(1U, std::memory_order_acq_rel);
    if (track.generation.load(std::memory_order_acquire) != generation ||
        track.state.load(std::memory_order_acquire) != static_cast<uint8_t>(SlotState::Active))
    {
        track.producerInFlight.fetch_sub(1U, std::memory_order_release);
        return false;
    }
    const std::size_t head{track.head.load(std::memory_order_relaxed)};
    const std::size_t next{(head + 1U) % kChunkRingCapacity};
    if (next == track.tail.load(std::memory_order_acquire))
    {
        track.producerInFlight.fetch_sub(1U, std::memory_order_release);
        return false;
    }
    track.chunks[head] = chunk;
    track.head.store(next, std::memory_order_release);
    track.producerInFlight.fetch_sub(1U, std::memory_order_release);
    return true;
}

void AudioRouter::advanceMinStreamEpoch(AudioTrackId id, StreamEpoch epoch) noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (decodeTrackId(id, index, generation) && m_impl->tracks[index].generation.load(std::memory_order_acquire) == generation &&
        m_impl->tracks[index].state.load(std::memory_order_acquire) == static_cast<uint8_t>(SlotState::Active))
        m_impl->tracks[index].minEpoch.store(epoch, std::memory_order_release);
}

void AudioRouter::setTrackPaused(AudioTrackId id, bool value) noexcept { std::size_t i{}; uint32_t g{}; if (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g) m_impl->tracks[i].paused.store(value); }
void AudioRouter::setTrackGain(AudioTrackId id, float value) noexcept { std::size_t i{}; uint32_t g{}; if (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g && std::isfinite(value)) m_impl->tracks[i].gain.store(std::clamp(value, 0.0F, 4.0F)); }
void AudioRouter::setTrackMuted(AudioTrackId id, bool value) noexcept { std::size_t i{}; uint32_t g{}; if (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g) m_impl->tracks[i].muted.store(value); }
void AudioRouter::setTrackSolo(AudioTrackId id, bool value) noexcept { std::size_t i{}; uint32_t g{}; if (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g) m_impl->tracks[i].solo.store(value); }
void AudioRouter::setFocusTrack(AudioTrackId id) noexcept { std::size_t i{}; uint32_t g{}; if (id == kInvalidAudioTrackId || (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g)) m_impl->focusTrack.store(id); }
void AudioRouter::setMixMode(AudioMixMode mode) noexcept { m_impl->mixMode.store(mode); }
void AudioRouter::markTrackEof(AudioTrackId id, StreamEpoch epoch) noexcept { std::size_t i{}; uint32_t g{}; if (decodeTrackId(id, i, g) && m_impl->tracks[i].generation.load() == g) m_impl->tracks[i].eofEpoch.store(epoch); }

bool AudioRouter::isTrackEofDrained(AudioTrackId id, StreamEpoch epoch) const noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return true;
    const Impl::Track& track{m_impl->tracks[index]};
    if (track.generation.load(std::memory_order_acquire) != generation)
        return true;
    // The consumer advances tail only after the last sample of a chunk.
    return track.eofEpoch.load(std::memory_order_acquire) == epoch &&
           track.head.load(std::memory_order_acquire) == track.tail.load(std::memory_order_acquire);
}

AudioRouterStats AudioRouter::stats() const
{
    AudioRouterStats result{};
    std::array<uint64_t, kTimingRingCapacity> samples{};
    std::size_t count{};
    const AudioMixMode mode{m_impl->mixMode.load(std::memory_order_acquire)};
    const AudioTrackId selectedFocus{m_impl->focusTrack.load(std::memory_order_acquire)};
    bool hasSolo{};
    for (const Impl::Track& track : m_impl->tracks)
    {
        if (track.state.load(std::memory_order_acquire) == static_cast<uint8_t>(SlotState::Active) &&
            !track.paused.load(std::memory_order_relaxed) && !track.muted.load(std::memory_order_relaxed) &&
            track.solo.load(std::memory_order_relaxed))
            hasSolo = true;
    }
    for (std::size_t index{}; index < m_impl->tracks.size(); ++index)
    {
        const Impl::Track& track{m_impl->tracks[index]};
        if (track.state.load(std::memory_order_acquire) == static_cast<uint8_t>(SlotState::Active))
        {
            ++result.activeTrackCount;
            const AudioTrackId id{encodeTrackId(index, track.generation.load(std::memory_order_relaxed))};
            const bool selected{mode == AudioMixMode::MixAll || id == selectedFocus};
            if (selected && !track.paused.load() && !track.muted.load() && (!hasSolo || track.solo.load()))
                ++result.audibleTrackCount;
        }
    }
    result.callbackCount = m_impl->callbackCount.load(std::memory_order_acquire);
    result.underrunCount = m_impl->underrunCount.load(std::memory_order_acquire);
    result.outputLatencySec = m_impl->latencySec.load(std::memory_order_acquire);
    for (std::size_t index{}; index < samples.size(); ++index)
        samples[count++] = m_impl->callbackDurations[index].load(std::memory_order_relaxed);
    std::sort(samples.begin(), samples.end());
    if (count > 0U)
    {
        result.callbackDurationP50Us = static_cast<double>(samples[count * 50U / 100U]);
        result.callbackDurationP95Us = static_cast<double>(samples[count * 95U / 100U]);
        result.callbackDurationP99Us = static_cast<double>(samples[count * 99U / 100U]);
        result.callbackDurationMaxUs = static_cast<double>(samples.back());
    }
    return result;
}

void AudioRouter::renderBlockForTest(int16_t* output, std::size_t frames, double latency) noexcept
{
    m_impl->render(output, frames, latency, true);
}

AudioClockSnapshot AudioRouter::readTrackClockSnapshot(AudioTrackId id) const noexcept
{
    AudioClockSnapshot result{};
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return result;
    const Impl::Track& track{m_impl->tracks[index]};
    if (track.generation.load(std::memory_order_acquire) != generation)
        return result;
    for (unsigned attempt{}; attempt < 4U; ++attempt)
    {
        const uint64_t first{track.clockSequence.load(std::memory_order_acquire)};
        if ((first & 1U) != 0U)
            continue;
        const double pts{track.clockPts.load(std::memory_order_relaxed)};
        const StreamEpoch epoch{track.clockEpoch.load(std::memory_order_relaxed)};
        const bool valid{track.clockValid.load(std::memory_order_relaxed)};
        const uint64_t second{track.clockSequence.load(std::memory_order_acquire)};
        if (first == second)
        {
            result.ptsSec = pts;
            result.streamEpoch = epoch;
            result.valid = valid;
            result.sequence = second;
            return result;
        }
    }
    return result;
}
} // namespace mymedia::engine
