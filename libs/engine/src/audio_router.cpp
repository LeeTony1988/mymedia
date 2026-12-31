#include <mymedia/engine/audio_router.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace mymedia::engine
{
namespace
{
constexpr std::size_t kChunkRingCapacity{32};
constexpr std::chrono::microseconds kRetireRetryInterval{100};
constexpr std::size_t kTimingRingCapacity{256};
constexpr unsigned kClockReadAttempts{4U};
constexpr std::size_t kPercentScale{100U};
constexpr std::size_t kMedian{50U};
constexpr std::size_t kP95{95U};
constexpr std::size_t kP99{99U};
inline constexpr std::size_t kFadeFrames{480};
constexpr std::size_t kDevicePeriodFrames{1024U};
constexpr float kMaxSample{32767.0F};
constexpr float kUnityGain{1.0F};
constexpr float kMinGain{0.0F};
constexpr float kMaxGain{4.0F};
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
constexpr uint32_t kTrackIndexBits{8U};
constexpr uint32_t kTrackIndexMask{(1U << kTrackIndexBits) - 1U};
constexpr uint32_t kGenerationMask{UINT32_MAX >> kTrackIndexBits};
enum class SlotState : uint8_t
{
    Free,
    Active,
    Retiring,
    Draining
};

// The ID's index bits are available for the lifecycle state inside each slot.
// A delayed retire must compare the generation and state in the same CAS.
constexpr uint32_t slotToken(uint32_t generation, SlotState state) noexcept
{
    return (generation << kTrackIndexBits) | static_cast<uint32_t>(state);
}

constexpr SlotState slotState(uint32_t token) noexcept
{
    return static_cast<SlotState>(token & kTrackIndexMask);
}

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
        std::array<AudioPcmChunk, kChunkRingCapacity> m_chunks{};
        std::atomic<std::size_t> m_head{};
        std::atomic<std::size_t> m_tail{};
        std::atomic<uint32_t> m_token{slotToken(0U, SlotState::Free)};
        std::atomic<unsigned> m_updates{};
        std::atomic<bool> m_producing{};
        std::atomic<bool> m_consuming{};
        std::atomic<uint64_t> m_consumed{};
        std::atomic<bool> m_paused{false};
        std::atomic<bool> m_muted{false};
        std::atomic<bool> m_solo{false};
        std::atomic<float> m_gain{kUnityGain};
        std::atomic<StreamEpoch> m_minEpoch{kInvalidEpoch};
        std::atomic<uint64_t> m_minGeneration{};
        std::atomic<StreamEpoch> m_eofEpoch{kInvalidEpoch};
        std::atomic<uint64_t> m_clockSequence{};
        std::atomic<double> m_clockPts{kInvalidPts};
        std::atomic<StreamEpoch> m_clockEpoch{kInvalidEpoch};
        std::atomic<uint64_t> m_clockGeneration{};
        std::atomic<bool> m_clockValid{false};
        IAudioOutput::ClockUpdateCallback m_onClockUpdate{};
        std::size_t m_currentIndex{};
        std::size_t m_currentOffset{};
        std::size_t m_currentSampleOffset{};
        bool m_currentValid{false};
        std::size_t m_fadeRemaining{};

        void publishClock(const AudioPcmChunk& chunk, double latency, bool invokeCallbacks) noexcept
        {
            const double realDurationSec{static_cast<double>(chunk.frameCount) / kDefaultAudioSampleRate};
            const bool hasMediaRange{isValidPts(chunk.startMediaPtsSec) && isValidPts(chunk.endMediaPtsSec)
                && chunk.endMediaPtsSec > chunk.startMediaPtsSec && realDurationSec > 0.0};
            const double effectiveRate{hasMediaRange
                ? (chunk.endMediaPtsSec - chunk.startMediaPtsSec) / realDurationSec : kDefaultPlaybackRate};
            const double endPts{hasMediaRange ? chunk.endMediaPtsSec : chunk.startMediaPtsSec + realDurationSec};
            const double clockPts{endPts - latency * effectiveRate};
            const uint64_t audioGeneration{chunk.audioGeneration};
            const StreamEpoch epoch{chunk.streamEpoch};
            const uint64_t sequence{m_clockSequence.load(std::memory_order_relaxed)};
            m_clockSequence.store(sequence + 1U, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            m_clockPts.store(clockPts, std::memory_order_relaxed);
            m_clockEpoch.store(epoch, std::memory_order_relaxed);
            m_clockGeneration.store(audioGeneration, std::memory_order_relaxed);
            const bool valid{audioGeneration >= m_minGeneration.load(std::memory_order_acquire)};
            m_clockValid.store(valid, std::memory_order_relaxed);
            m_clockSequence.store(sequence + 2U, std::memory_order_release);
            if (valid && invokeCallbacks && active() && m_onClockUpdate
                && audioGeneration >= m_minGeneration.load(std::memory_order_acquire)
                && epoch >= m_minEpoch.load(std::memory_order_acquire))
            {
                m_onClockUpdate(clockPts, epoch);
            }
        }

        // Unselected tracks advance at device rate without contributing to the mix.
        void consumeSilence(std::size_t frames, double latency) noexcept
        {
            while (frames && active() && !m_paused.load(std::memory_order_relaxed))
            {
                const std::size_t index{m_tail.load(std::memory_order_relaxed)};
                if (index == m_head.load(std::memory_order_acquire))
                    break;
                if (!m_currentValid)
                {
                    m_currentIndex = index;
                    m_currentOffset = 0;
                    m_currentValid = true;
                    m_fadeRemaining = 0;
                }
                const std::size_t available{m_chunks[index].frameCount - m_currentOffset};
                const std::size_t step{std::min(available, frames)};
                m_currentOffset += step;
                m_currentSampleOffset = m_currentOffset * kDefaultAudioChannels;
                frames -= step;
                if (step == available)
                {
                    m_currentValid = false;
                    publishClock(m_chunks[index], latency, false);
                    advanceTail((index + 1U) % kChunkRingCapacity);
                }
            }
        }

        bool active() const noexcept
        {
            return slotState(m_token.load()) == SlotState::Active;
        }

        bool active(uint32_t generation) const noexcept
        {
            return m_token.load() == slotToken(generation, SlotState::Active);
        }

        bool idle() const noexcept { return !m_producing && !m_consuming && !m_updates; }

        void release(std::atomic<bool>& busy) noexcept
        {
            busy.store(false);
        }

        void advanceTail(std::size_t next) noexcept
        {
            m_tail.store(next, std::memory_order_release);
            m_consumed.fetch_add(1U, std::memory_order_release);
        }

        // Tail and partial-chunk state are owned by the consumer token.
        void tryDiscardStale() noexcept
        {
            if (!m_consuming.exchange(true))
            {
                if (active())
                    discardStale();
                release(m_consuming);
            }
        }

        bool stale(const AudioPcmChunk& chunk) const noexcept
        {
            return chunk.streamEpoch < m_minEpoch.load(std::memory_order_acquire)
                || chunk.audioGeneration < m_minGeneration.load(std::memory_order_acquire);
        }

        void discardStale() noexcept
        {
            std::size_t next{m_tail.load(std::memory_order_relaxed)};
            const std::size_t end{m_head.load(std::memory_order_acquire)};
            while (next != end && stale(m_chunks[next]))
            {
                m_currentValid = false;
                m_fadeRemaining = 0;
                next = (next + 1U) % kChunkRingCapacity;
                advanceTail(next);
            }
        }
    };

    std::array<Track, kMaxAudioRouterTracks> m_tracks{};
    mutable std::mutex m_controlMutex{};
    IAudioDevice* m_device{};
    std::atomic<AudioMixMode> m_mixMode{AudioMixMode::FocusOnly};
    std::atomic<AudioTrackId> m_focusTrack{kInvalidAudioTrackId};
    static inline thread_local Impl* m_rendering{};
    std::atomic<uint64_t> m_callbackCount{};
    std::atomic<uint64_t> m_underrunCount{};
    std::array<std::atomic<uint64_t>, kTimingRingCapacity> m_callbackDurations{};
    std::atomic<std::size_t> m_timingIndex{};
    std::atomic<double> m_latencySec{};
    bool m_started{false};
    bool m_stopping{false};
    std::thread::id m_stoppingThread{};
    bool m_detachPending{false};
    std::condition_variable m_stopComplete{};

    void stopLocked(std::unique_lock<std::mutex>& lock) noexcept
    {
        if (m_stopping)
        {
            if (m_stoppingThread == std::this_thread::get_id())
                return;
            m_stopComplete.wait(lock, [this] { return !m_stopping; });
            return;
        }
        if (!m_device || !std::exchange(m_started, false))
            return;
        m_stopping = true;
        m_stoppingThread = std::this_thread::get_id();
        m_detachPending = false;
        IAudioDevice* device{m_device};
        lock.unlock();
        try { device->stop(); } catch (...) {}
        try { device->close(); } catch (...) {}
        lock.lock();
        m_stopping = false;
        m_stoppingThread = {};
        if (m_detachPending)
        {
            m_device = nullptr;
            m_detachPending = false;
        }
        m_stopComplete.notify_all();
    }

    template<class Update>
    void updateTrack(AudioTrackId id, Update update) noexcept
    {
        std::size_t index{};
        uint32_t generation{};
        if (!decodeTrackId(id, index, generation))
            return;
        Track& track{m_tracks[index]};
        // A previous producer may still be publishing EOF or an epoch fence.
        ++track.m_updates;
        if (track.active(generation))
            update(track);
        --track.m_updates;
    }

    Track* retire(AudioTrackId id, SlotState next) noexcept
    {
        std::size_t index{};
        uint32_t generation{};
        if (!decodeTrackId(id, index, generation))
            return nullptr;
        Track& track{m_tracks[index]};
        uint32_t expected{slotToken(generation, SlotState::Active)};
        if (!track.m_token.compare_exchange_strong(expected, slotToken(generation, next)))
            return nullptr;
        if (m_focusTrack.load(std::memory_order_acquire) == id)
        {
            AudioTrackId replacement{kInvalidAudioTrackId};
            for (std::size_t candidate{}; candidate < m_tracks.size(); ++candidate)
            {
                const uint32_t token{m_tracks[candidate].m_token.load(std::memory_order_acquire)};
                if (slotState(token) == SlotState::Active)
                {
                    replacement = encodeTrackId(candidate, token >> kTrackIndexBits);
                    break;
                }
            }
            m_focusTrack.compare_exchange_strong(id, replacement);
        }
        return &track;
    }

    static void renderCallback(void* userData, int16_t* output, std::size_t frames, double latency) noexcept
    {
        static_cast<AudioRouter::Impl*>(userData)->render(output, frames, latency, false);
    }

    void render(int16_t* output, std::size_t frames, double latency, bool invokeCallbacks) noexcept
    {
        if (frames > kMaxPcmChunkFrames)
        {
            std::size_t offset{};
            while (offset < frames)
            {
                const std::size_t chunkFrames{std::min(kMaxPcmChunkFrames, frames - offset)};
                const double chunkLatency{latency + static_cast<double>(offset) /
                    static_cast<double>(kDefaultAudioSampleRate)};
                render(output + offset * kDefaultAudioChannels, chunkFrames, chunkLatency, invokeCallbacks);
                offset += chunkFrames;
            }
            return;
        }
        Impl* previous{m_rendering};
        m_rendering = this;
        const std::chrono::steady_clock::time_point begin{std::chrono::steady_clock::now()};
        if (!output || frames == 0U)
        {
            m_rendering = previous;
            return;
        }
        std::memset(output, 0, frames * kDefaultAudioChannels * sizeof(int16_t));
        m_latencySec.store(latency, std::memory_order_release);
        std::size_t audibleCount{};
        bool hasSolo{};
        for (const Track& track : m_tracks)
        {
            if (!track.active() ||
                track.m_paused.load(std::memory_order_relaxed) || track.m_muted.load(std::memory_order_relaxed))
                continue;
            hasSolo = hasSolo || track.m_solo.load(std::memory_order_relaxed);
        }
        const AudioMixMode mode{m_mixMode.load(std::memory_order_acquire)};
        const AudioTrackId selectedFocus{m_focusTrack.load(std::memory_order_acquire)};
        std::array<Track*, kMaxAudioRouterTracks> audibleTracks{};
        std::array<float, kMaxAudioRouterTracks> audibleGains{};
        for (std::size_t index{}; index < m_tracks.size(); ++index)
        {
            Track& track{m_tracks[index]};
            if (!track.active())
                continue;
            if (track.m_consuming.exchange(true))
                continue;
            if (!track.active())
            {
                track.release(track.m_consuming);
                continue;
            }
            track.discardStale();
            const AudioTrackId id{encodeTrackId(index, track.m_token.load(std::memory_order_relaxed) >> kTrackIndexBits)};
            const bool mixSelected{mode == AudioMixMode::MixAll || id == selectedFocus};
            const bool audible{mixSelected &&
                !track.m_paused.load(std::memory_order_relaxed) && !track.m_muted.load(std::memory_order_relaxed) &&
                (!hasSolo || track.m_solo.load(std::memory_order_relaxed))};
            if (audible)
            {
                audibleTracks[audibleCount] = &track;
                audibleGains[audibleCount] = track.m_gain.load(std::memory_order_relaxed);
                ++audibleCount;
            }
            else
            {
                track.consumeSilence(frames, latency);
                track.release(track.m_consuming);
            }
        }
        const float headroom{audibleCount > 0U ? kUnityGain / std::sqrt(static_cast<float>(audibleCount)) : kUnityGain};
        std::array<float, kMaxPcmChunkFrames * kDefaultAudioChannels> mixed{};
        for (std::size_t audible{}; audible < audibleCount; ++audible)
        {
            Track& track{*audibleTracks[audible]};
            for (std::size_t frame{}; frame < frames && track.active(); ++frame)
            {
                if (!track.m_currentValid)
                {
                    const std::size_t tail{track.m_tail.load(std::memory_order_relaxed)};
                    const std::size_t head{track.m_head.load(std::memory_order_acquire)};
                    if (tail == head)
                    {
                        // Count each starved track once per device period.
                        const StreamEpoch minimum{track.m_minEpoch.load(std::memory_order_acquire)};
                        const StreamEpoch eof{track.m_eofEpoch.load(std::memory_order_acquire)};
                        if ((eof == kInvalidEpoch || eof < minimum) && !track.m_paused.load(std::memory_order_acquire)
                            && track.active())
                            m_underrunCount.fetch_add(1U, std::memory_order_relaxed);
                        break;
                    }
                    track.m_currentIndex = tail;
                    track.m_currentOffset = 0U;
                    track.m_currentSampleOffset = 0U;
                    track.m_currentValid = true;
                    const AudioPcmChunk& chunk{track.m_chunks[tail]};
                    if (track.stale(chunk))
                    {
                        track.discardStale();
                        break;
                    }
                    if (chunk.fadeIn)
                        track.m_fadeRemaining = kFadeFrames;
                }
                const AudioPcmChunk& chunk{track.m_chunks[track.m_currentIndex]};
                if (track.m_currentOffset >= chunk.frameCount)
                {
                    track.m_currentValid = false;
                    track.advanceTail((track.m_currentIndex + 1U) % kChunkRingCapacity);
                    continue;
                }
                float scale{audibleGains[audible]};
                if (track.m_fadeRemaining > 0U)
                {
                    scale *= static_cast<float>(kFadeFrames - track.m_fadeRemaining) / static_cast<float>(kFadeFrames);
                    --track.m_fadeRemaining;
                }
                const std::size_t sampleOffset{track.m_currentSampleOffset};
                mixed[frame * kDefaultAudioChannels] += static_cast<float>(chunk.samples[sampleOffset]) * scale;
                mixed[frame * kDefaultAudioChannels + 1U] += static_cast<float>(chunk.samples[sampleOffset + 1U]) * scale;
                ++track.m_currentOffset;
                track.m_currentSampleOffset += kDefaultAudioChannels;
                if (track.m_currentOffset == chunk.frameCount)
                {
                    track.publishClock(chunk, latency, invokeCallbacks);
                    track.m_currentValid = false;
                    track.advanceTail((track.m_currentIndex + 1U) % kChunkRingCapacity);
                }
            }
            track.release(track.m_consuming);
        }
        for (std::size_t sample{}; sample < frames * kDefaultAudioChannels; ++sample)
            output[sample] = static_cast<int16_t>(limitSample(mixed[sample] * headroom));
        const std::chrono::microseconds::rep elapsed{std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count()};
        const std::size_t timing{m_timingIndex.load(std::memory_order_relaxed) % kTimingRingCapacity};
        m_callbackDurations[timing].store(static_cast<uint64_t>(elapsed), std::memory_order_relaxed);
        m_timingIndex.fetch_add(1U, std::memory_order_release);
        m_callbackCount.fetch_add(1U, std::memory_order_relaxed);
        m_rendering = previous;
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
    std::unique_lock lock{m_impl->m_controlMutex};
    if (m_impl->m_stopping)
    {
        if (m_impl->m_stoppingThread == std::this_thread::get_id())
            return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio router is stopping");
        m_impl->m_stopComplete.wait(lock, [this] { return !m_impl->m_stopping; });
    }
    if (m_impl->m_started)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio router is running");
    m_impl->m_device = device;
    return base::Status::Ok();
}

void AudioRouter::detachDevice() noexcept
{
    std::unique_lock lock{m_impl->m_controlMutex};
    if (m_impl->m_stopping && m_impl->m_stoppingThread == std::this_thread::get_id())
    {
        m_impl->m_detachPending = true;
        return;
    }
    IAudioDevice* const target{m_impl->m_device};
    while (m_impl->m_device == target && (m_impl->m_stopping || m_impl->m_started))
        m_impl->stopLocked(lock);
    if (m_impl->m_device == target && !m_impl->m_started)
        m_impl->m_device = nullptr;
}

base::Status AudioRouter::start()
{
    std::unique_lock lock{m_impl->m_controlMutex};
    if (m_impl->m_stopping)
    {
        if (m_impl->m_stoppingThread == std::this_thread::get_id())
            return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio router is stopping");
        m_impl->m_stopComplete.wait(lock, [this] { return !m_impl->m_stopping; });
    }
    if (!m_impl->m_device)
        return base::Status::Error(base::ErrorCode::InvalidArgument, "Audio device is not attached");
    if (m_impl->m_started)
        return base::Status::Ok();
    try
    {
        const base::Status status{m_impl->m_device->open(AudioSpec{}, kDevicePeriodFrames, &Impl::renderCallback, m_impl.get())};
        if (!status.ok())
        {
            m_impl->m_device->close();
            return status;
        }
        m_impl->m_device->start();
    }
    catch (...)
    {
        m_impl->m_device->close();
        return base::Status::Error(base::ErrorCode::OpenFailed, "Audio device start failed");
    }
    m_impl->m_started = true;
    return base::Status::Ok();
}

void AudioRouter::stop() noexcept
{
    std::unique_lock lock{m_impl->m_controlMutex};
    m_impl->stopLocked(lock);
}

AudioTrackId AudioRouter::registerTrack(IAudioOutput::ClockUpdateCallback callback)
{
    return registerTrack(std::move(callback), false);
}

AudioTrackId AudioRouter::registerTrack(IAudioOutput::ClockUpdateCallback callback, bool initiallyPaused)
{
    IAudioOutput::ClockUpdateCallback retiredCallback{};
    std::lock_guard lock{m_impl->m_controlMutex};
    for (std::size_t index{}; index < m_impl->m_tracks.size(); ++index)
    {
        Impl::Track& track{m_impl->m_tracks[index]};
        const uint32_t token{track.m_token.load()};
        const SlotState state{slotState(token)};
        // Only an asynchronous retire transfers ownership to the registrar.
        // A synchronous unregister owns its Draining slot until cleanup ends.
        if (state != SlotState::Free && !(state == SlotState::Retiring && track.idle()))
            continue;
        uint32_t generation{((token >> kTrackIndexBits) + 1U) & kGenerationMask};
        if (generation == 0U)
            generation = 1U;
        retiredCallback = std::move(track.m_onClockUpdate);
        track.m_head.store(0U, std::memory_order_relaxed);
        track.m_tail.store(0U, std::memory_order_relaxed);
        track.m_consumed.store(0U, std::memory_order_relaxed);
        track.m_paused.store(initiallyPaused, std::memory_order_relaxed);
        track.m_muted.store(false, std::memory_order_relaxed);
        track.m_solo.store(false, std::memory_order_relaxed);
        track.m_gain.store(kUnityGain, std::memory_order_relaxed);
        track.m_minEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.m_minGeneration.store(0U, std::memory_order_relaxed);
        track.m_clockGeneration.store(0U, std::memory_order_relaxed);
        track.m_eofEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.m_clockSequence.store(0U, std::memory_order_relaxed);
        track.m_clockPts.store(kInvalidPts, std::memory_order_relaxed);
        track.m_clockEpoch.store(kInvalidEpoch, std::memory_order_relaxed);
        track.m_clockValid.store(false, std::memory_order_relaxed);
        track.m_onClockUpdate = std::move(callback);
        track.m_currentValid = false;
        track.m_currentOffset = 0U;
        track.m_currentSampleOffset = 0U;
        track.m_fadeRemaining = 0U;
        track.m_token.store(slotToken(generation, SlotState::Active), std::memory_order_release);
        const AudioTrackId id{encodeTrackId(index, generation)};
        AudioTrackId empty{kInvalidAudioTrackId};
        m_impl->m_focusTrack.compare_exchange_strong(empty, id);
        return id;
    }
    return kInvalidAudioTrackId;
}

void AudioRouter::unregisterTrack(AudioTrackId id) noexcept
{
    if (Impl::m_rendering == m_impl.get())
        return retireTrackAsync(id);
    Impl::Track* const track{m_impl->retire(id, SlotState::Draining)};
    if (!track)
        return;
    while (!track->idle())
        std::this_thread::sleep_for(kRetireRetryInterval);
    track->m_onClockUpdate = {};
    track->m_clockValid.store(false);
    track->m_token.store(slotToken(id >> kTrackIndexBits, SlotState::Free));
}

void AudioRouter::retireTrackAsync(AudioTrackId id) noexcept
{
    m_impl->retire(id, SlotState::Retiring);
}

bool AudioRouter::tryPushChunk(AudioTrackId id, const AudioPcmChunk& chunk) noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation) || chunk.frameCount == 0U || chunk.frameCount > kMaxPcmChunkFrames)
        return false;
    Impl::Track& track{m_impl->m_tracks[index]};
    if (track.m_producing.exchange(true))
        return false;
    bool pushed{};
    if (track.active(generation) && !track.stale(chunk))
    {
        const std::size_t head{track.m_head.load(std::memory_order_relaxed)};
        const std::size_t next{(head + 1U) % kChunkRingCapacity};
        if (next == track.m_tail.load(std::memory_order_acquire)
            && track.stale(track.m_chunks[next]))
            track.tryDiscardStale();
        if (next != track.m_tail.load(std::memory_order_acquire))
        {
            track.m_chunks[head] = chunk;
            if (!track.stale(chunk) && track.active())
            {
                track.m_head.store(next, std::memory_order_release);
                pushed = true;
            }
        }
    }
    track.release(track.m_producing);
    return pushed;
}

void AudioRouter::advanceMinStreamEpoch(AudioTrackId id, StreamEpoch epoch) noexcept
{
    m_impl->updateTrack(id, [epoch](Impl::Track& track) {
        StreamEpoch minimum{track.m_minEpoch.load()};
        while (epoch > minimum && !track.m_minEpoch.compare_exchange_weak(minimum, epoch))
        {
        }
        track.tryDiscardStale();
    });
}

void AudioRouter::advanceMinAudioGeneration(AudioTrackId id, uint64_t minGeneration) noexcept
{
    m_impl->updateTrack(id, [minGeneration](Impl::Track& track) {
        uint64_t minimum{track.m_minGeneration.load(std::memory_order_acquire)};
        while (minGeneration > minimum)
        {
            if (track.m_minGeneration.compare_exchange_weak(minimum, minGeneration))
            {
                track.m_eofEpoch.store(kInvalidEpoch, std::memory_order_release);
                track.m_clockValid.store(false, std::memory_order_release);
                track.tryDiscardStale();
                break;
            }
        }
    });
}

void AudioRouter::setTrackPaused(AudioTrackId id, bool value) noexcept
{
    m_impl->updateTrack(id, [value](Impl::Track& track) { track.m_paused.store(value); });
}

void AudioRouter::setTrackGain(AudioTrackId id, float value) noexcept
{
    if (std::isfinite(value))
        m_impl->updateTrack(id, [value](Impl::Track& track) { track.m_gain.store(std::clamp(value, kMinGain, kMaxGain)); });
}

void AudioRouter::setTrackMuted(AudioTrackId id, bool value) noexcept
{
    m_impl->updateTrack(id, [value](Impl::Track& track) { track.m_muted.store(value); });
}

void AudioRouter::setTrackSolo(AudioTrackId id, bool value) noexcept
{
    m_impl->updateTrack(id, [value](Impl::Track& track) { track.m_solo.store(value); });
}

void AudioRouter::setFocusTrack(AudioTrackId id) noexcept
{
    if (id == kInvalidAudioTrackId)
        m_impl->m_focusTrack.store(id);
    else
        m_impl->updateTrack(id, [this, id](Impl::Track&) { m_impl->m_focusTrack.store(id); });
}

void AudioRouter::setMixMode(AudioMixMode mode) noexcept
{
    m_impl->m_mixMode.store(mode);
}

void AudioRouter::markTrackEof(AudioTrackId id, StreamEpoch epoch) noexcept
{
    m_impl->updateTrack(id, [epoch](Impl::Track& track) { track.m_eofEpoch.store(epoch); });
}

bool AudioRouter::isTrackEofDrained(AudioTrackId id, StreamEpoch epoch) const noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return true;
    const Impl::Track& track{m_impl->m_tracks[index]};
    if (!track.active(generation))
        return true;
    // The consumer advances tail only after the last sample of a chunk.
    return track.m_eofEpoch.load(std::memory_order_acquire) == epoch &&
           track.m_head.load(std::memory_order_acquire) == track.m_tail.load(std::memory_order_acquire);
}

std::size_t AudioRouter::queuedChunks(AudioTrackId id) const noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return 0;
    const Impl::Track& track{m_impl->m_tracks[index]};
    if (!track.active(generation))
        return 0;
    const std::size_t head{track.m_head.load(std::memory_order_acquire)};
    const std::size_t tail{track.m_tail.load(std::memory_order_acquire)};
    return (head + kChunkRingCapacity - tail) % kChunkRingCapacity;
}

uint64_t AudioRouter::consumptionSequence(AudioTrackId id) const noexcept
{
    std::size_t index{};
    uint32_t generation{};
    if (!decodeTrackId(id, index, generation))
        return 0;
    const Impl::Track& track{m_impl->m_tracks[index]};
    return track.active(generation)
        ? track.m_consumed.load(std::memory_order_acquire) : 0;
}

AudioRouterStats AudioRouter::stats() const
{
    AudioRouterStats result{};
    std::array<uint64_t, kTimingRingCapacity> samples{};
    std::size_t count{};
    const AudioMixMode mode{m_impl->m_mixMode.load(std::memory_order_acquire)};
    const AudioTrackId selectedFocus{m_impl->m_focusTrack.load(std::memory_order_acquire)};
    bool hasSolo{};
    for (const Impl::Track& track : m_impl->m_tracks)
    {
        if (track.active() &&
            !track.m_paused.load(std::memory_order_relaxed) && !track.m_muted.load(std::memory_order_relaxed) &&
            track.m_solo.load(std::memory_order_relaxed))
            hasSolo = true;
    }
    for (std::size_t index{}; index < m_impl->m_tracks.size(); ++index)
    {
        const Impl::Track& track{m_impl->m_tracks[index]};
        const uint32_t token{track.m_token.load(std::memory_order_acquire)};
        if (slotState(token) == SlotState::Active)
        {
            ++result.activeTrackCount;
            const AudioTrackId id{encodeTrackId(index, token >> kTrackIndexBits)};
            const bool selected{mode == AudioMixMode::MixAll || id == selectedFocus};
            if (selected && !track.m_paused.load() && !track.m_muted.load() && (!hasSolo || track.m_solo.load()))
                ++result.audibleTrackCount;
        }
    }
    result.callbackCount = m_impl->m_callbackCount.load(std::memory_order_acquire);
    result.underrunCount = m_impl->m_underrunCount.load(std::memory_order_acquire);
    result.outputLatencySec = m_impl->m_latencySec.load(std::memory_order_acquire);
    const std::size_t validSamples{std::min(m_impl->m_timingIndex.load(std::memory_order_acquire), kTimingRingCapacity)};
    for (std::size_t index{}; index < validSamples; ++index)
        samples[count++] = m_impl->m_callbackDurations[index].load(std::memory_order_relaxed);
    std::sort(samples.begin(), samples.begin() + count);
    if (count > 0U)
    {
        result.callbackDurationP50Us = static_cast<double>(samples[count * kMedian / kPercentScale]);
        result.callbackDurationP95Us = static_cast<double>(samples[count * kP95 / kPercentScale]);
        result.callbackDurationP99Us = static_cast<double>(samples[count * kP99 / kPercentScale]);
        result.callbackDurationMaxUs = static_cast<double>(samples[count - 1U]);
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
    const Impl::Track& track{m_impl->m_tracks[index]};
    if (!track.active(generation))
        return result;
    for (unsigned attempt{}; attempt < kClockReadAttempts; ++attempt)
    {
        const uint64_t first{track.m_clockSequence.load(std::memory_order_acquire)};
        if ((first & 1U) != 0U)
            continue;
        const double pts{track.m_clockPts.load(std::memory_order_relaxed)};
        const StreamEpoch epoch{track.m_clockEpoch.load(std::memory_order_relaxed)};
        const uint64_t audioGeneration{track.m_clockGeneration.load(std::memory_order_relaxed)};
        const bool valid{track.m_clockValid.load(std::memory_order_relaxed)};
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t second{track.m_clockSequence.load(std::memory_order_acquire)};
        if (first == second && track.active(generation))
        {
            result.ptsSec = pts;
            result.streamEpoch = epoch;
            result.valid = valid && epoch >= track.m_minEpoch.load(std::memory_order_acquire)
                && audioGeneration >= track.m_minGeneration.load(std::memory_order_acquire);
            result.sequence = second;
            return result;
        }
    }
    return result;
}
} // namespace mymedia::engine
