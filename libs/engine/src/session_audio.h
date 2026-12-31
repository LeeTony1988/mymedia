#ifndef MYMEDIA_ENGINE_SESSION_AUDIO_H
#define MYMEDIA_ENGINE_SESSION_AUDIO_H

#include "audio_decoder.h"
#include "audio_time_stretcher.h"
#include <condition_variable>
#include "session_track.h"
#include "decode_scheduler.h"
#include <mymedia/engine/playback_session.h>
#include <optional>

namespace mymedia::engine
{
// Owned by the session. The strand serializes codec access, the session
// mutex protects publication and control changes.
class SessionAudio final
{
    using Impl = PlaybackSession::Impl;
    friend struct PlaybackSession::Impl;
    friend class PlaybackSession;
    friend class SessionVideo;

public:
    explicit SessionAudio(Impl& session) : m_session{session} {}
    struct Submission
    {
        StreamEpoch epoch{};
        uint64_t generation{};
        double pts{kInvalidPts};
        bool eof{};
        bool accepted{};
    };

    void resetLocked();
    void advanceLocked(StreamEpoch epoch);
    void wakeAudio();
    void updateAudioWatchLocked() noexcept;
    void checkAudioConsumption();
    void flushOutputCurrentEpoch(std::optional<bool> paused = {});
    bool outputAttached(IAudioOutput* output);
    void retireOutput();
    bool audioNeedsPacketsLocked() const;
    void rememberAudioLocked(const MediaPacket& packet);
    bool joinAudioLocked(double clock);
    void clearPendingAudioLocked();
    bool audioReadyLocked() const;
    void commitAudioLocked(const Submission& result);
    void deferAudio(Submission result, std::function<bool()> job);
    bool decodeAudio(StreamEpoch epoch);
    Status syncAudioDecoder();
    void runQuantum();
    double presentationClockLocked() const;
    void setDemand(bool audible) noexcept;
    void syncClock(double steadyNowSec);
    bool drained(StreamEpoch epoch, uint64_t generation);

private:
    Impl& m_session;
    std::shared_ptr<DecodeStrand> m_audioStrand{};
    std::atomic<bool> m_clockEnabled{false};
    std::atomic<uint64_t> m_outputTicks{};
    double m_lastAudioSyncSec{kInvalidPts};
    uint64_t m_lastAudioClockSequence{};
    uint64_t m_lastDrainCheck{};
    // Serialize borrowed output controls only. Never hold m_mutex across
    // backend calls. Blocking pushFrame must remain interruptible by abort.
    std::recursive_mutex m_outputMutex{};
    IAudioOutput* m_audioOutput{};
    AudioRouter* m_audioRouter{};
    AudioTrackId m_audioTrackId{kInvalidAudioTrackId};
    bool m_audible{false};
    bool m_audioWatchActive{};
    bool m_audioRequested{};
    bool m_reconfigureAudio{false};
    bool m_reconfigureAudioTempo{true};
    std::deque<MediaPacket> m_audioHistory{};
    std::size_t m_audioHistoryBytes{};
    bool m_flushAudio{false};
    Track m_track{};
    std::optional<AudioFrame> m_pendingAudioFrame{};
    std::size_t m_pendingAudioOffset{};
    std::optional<uint64_t> m_audioBlockedAt{};
    uint64_t m_audioGeneration{};
    std::optional<Submission> m_legacyResult{};
    std::condition_variable m_legacyIdle{};
    bool m_legacyBusy{false};
    ThreadId m_legacyThread{};
    AudioDecoder m_audioDecoder{};
    AudioTimeStretcher m_audioStretcher{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_SESSION_AUDIO_H
