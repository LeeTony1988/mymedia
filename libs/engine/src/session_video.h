#ifndef MYMEDIA_ENGINE_SESSION_VIDEO_H
#define MYMEDIA_ENGINE_SESSION_VIDEO_H

#include "engine_runtime_internal.h"
#include "video_decoder.h"
#include "resource_monitor.h"
#include <mymedia/engine/video_converter.h>
#include "session_track.h"
#include "decode_scheduler.h"
#include <mymedia/engine/playback_session.h>
#include <optional>

namespace mymedia::engine
{
// Declare before the session lock so even early returns enqueue only after unlock.
struct GpuRetirement
{
    // One ring, one preroll candidate and one pending conversion are
    // the only places that can own a queued picture in this session.
    static constexpr std::size_t kExtraPictures{2U};
    using Batch = std::array<std::shared_ptr<const void>, ResourceMonitor::kMaxFrameRingDepth + kExtraPictures>;
    std::shared_ptr<EngineRuntimeInternal> m_runtime{};
    Batch m_inline{};
    std::size_t m_inlineCount{};

    void take(VideoFrame& frame) noexcept
    {
        if (!frame.gpuFrame.frameLease)
            return;
        if (m_inlineCount < m_inline.size())
            m_inline[m_inlineCount++] = std::move(frame.gpuFrame.frameLease);
        else
        {
            try
            {
                if (!m_overflow)
                    m_overflow = std::make_shared<Batch>();
                for (std::shared_ptr<const void>& lease : *m_overflow)
                {
                    if (!lease)
                    {
                        lease = std::move(frame.gpuFrame.frameLease);
                        break;
                    }
                }
            }
            catch (...) {}
        }
    }

    void take(std::optional<VideoFrame>& frame) noexcept
    {
        if (frame)
            take(*frame);
    }

    ~GpuRetirement() noexcept
    {
        if ((!m_inlineCount && !m_overflow) || !m_runtime)
            return;
        try
        {
            if (m_overflow)
                m_runtime->retireVideoBuffer(std::static_pointer_cast<void>(m_overflow));
            if (m_inlineCount)
                m_runtime->retireVideoBuffer(std::make_shared<Batch>(std::move(m_inline)));
        }
        catch (...)
        {
            // Allocation failed. The array will release its leases outside the lock.
        }
    }
    std::shared_ptr<Batch> m_overflow{};
};

// Owned by the session. The strand serializes codec access, the session
// mutex protects publication and control changes.
class SessionVideo final
{
    using Impl = PlaybackSession::Impl;
    friend struct PlaybackSession::Impl;
    friend class PlaybackSession;
    friend class SessionAudio;

public:
    explicit SessionVideo(Impl& session) : m_session{session} {}
    enum class YieldRank { Idle, Low, Normal, Ineligible };

    struct RetiredVideo
    {
        std::deque<MediaPacket> m_packets{};
        std::deque<MediaPacket> m_history{};
        std::deque<VideoFrame> m_frames{};
    };

    void resetLocked(GpuRetirement& retire);
    void updateUrgencyLocked() noexcept;
    void wakeVideo(bool control = false);
    void resetTierLocked() noexcept;
    bool scanningForKeyLocked() const;
    void releaseQueuedGpuFramesLocked(bool keepLanding, GpuRetirement& retire);
    void releaseHwSlotLocked() noexcept;
    void updateHardwareLocked(const HwDecodeTelemetry& telemetry);
    bool wantsHardwareLocked() const noexcept;
    void notifyWaitingFocus(const Impl* notified = nullptr);
    YieldRank yieldRankLocked() const noexcept;
    void requestHardwareSlot();
    void yieldHardwareSlot(const std::shared_ptr<Impl>& focus);
    Status openVideo(CodecInput input, double fps, int threads, bool yieldHardware);
    bool videoReadyLocked() const;
    Status recoverSoftwareVideo(const HwDecodeTelemetry& telemetry);
    void decodeVideo(StreamEpoch epoch);
    void updateLagLocked(double clock);
    void clearVideoQueuesLocked(GpuRetirement& retire);
    void runQuantum();
    PolledVideoFrame pollDue(double steadyNowSec);

private:
    Impl& m_session;
    std::shared_ptr<DecodeStrand> m_strand{};
    std::atomic<DecodeDomain> m_domain{DecodeDomain::SoftwareCompute};
    HwDecodePreference m_hwPreference{HwDecodePreference::Auto};
    HwDecodeTelemetry m_hwTelemetry{};
    bool m_hwSlotHeld{false};
    std::optional<uint64_t> m_failedDeviceGeneration{};
    int m_softwareThreads{};
    int m_requestedSoftwareThreads{};
    bool m_reopenAfterYield{};
    std::atomic<bool> m_checkFocus{};
    std::weak_ptr<Impl> m_yieldTo{};
    // Decoder work owns the gate. Visibility controls only publish intentions.
    std::mutex m_videoGate{};
    std::atomic<DecodePriority> m_priority{DecodePriority::Normal};
    double m_nextVideoPts{};
    bool m_legacyVideoSink{false};
    bool m_landing{false};
    bool m_skipVideoUntilKey{};
    std::size_t m_resyncScanned{};
    bool m_reconfigureVideo{false};
    bool m_flushVideo{false};
    bool m_waitingForKeyFrame{false};
    DecodeTierPolicy m_tierPolicy{DecodeTierPolicy::Auto};
    LocalLagRescue m_lagRescue{};
    bool m_hwSlotReleased{};
    std::unique_ptr<RetiredVideo> m_retiredVideo{};
    std::chrono::steady_clock::time_point m_ringEmptySince{};
    std::chrono::steady_clock::time_point m_nextCorrection{};
    double m_cycleCorrectionSec{};
    double m_lastVideoEndPts{kInvalidPts};
    std::optional<VideoFrame> m_pendingConversion{};
    Track m_track{};
    std::size_t m_frameCapacity{};
    std::deque<VideoFrame> m_frames{};
    std::optional<VideoFrame> m_lastPreroll{};
    VideoDecoder m_videoDecoder{};
    VideoConverter m_converter{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_SESSION_VIDEO_H
