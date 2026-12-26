#include <mymedia/base/bounded_queue.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include "audio_decoder.h"
#include "control_barrier.h"
#include "demuxer.h"
#include "media_clock.h"
#include "video_decoder.h"

namespace mymedia::engine
{
using base::ErrorCode;
using base::Status;

namespace
{
constexpr std::size_t kVideoPacketQueueCapacity{32};
constexpr std::size_t kAudioPacketQueueCapacity{64};
constexpr std::size_t kVideoFrameQueueCapacity{6};
constexpr std::size_t kVideoParticipants{2};
constexpr std::size_t kAudioParticipants{1};
constexpr double kSeekPrerollToleranceSec{0.001};
constexpr double kPresentEarlyThresholdSec{0.001};
constexpr double kPresentMaxSleepSliceSec{0.010};
constexpr double kVideoDropMinLateSec{0.100};
constexpr double kVideoDropLateFrameFactor{2.0};

struct SeekRequest
{
    uint64_t m_seq{};
    double m_targetSec{};
    SeekMode m_mode{SeekMode::Accurate};
    bool m_autoPlay{};
};

struct EpochPlan
{
    StreamEpoch m_epoch{kInitialEpoch};
    bool m_isSeek{};
    double m_targetSec{};
    SeekMode m_mode{SeekMode::Accurate};
    bool m_previewPending{};
};
} // namespace

struct Player::Impl
{
    Demuxer m_demuxer{};
    VideoDecoder m_videoDecoder{};
    AudioDecoder m_audioDecoder{};
    IVideoSink* m_videoSink{nullptr};
    IAudioOutput* m_audioOutput{nullptr};
    IPlayerObserver* m_observer{nullptr};
    base::BoundedQueue<DemuxPacket> m_videoPackets{kVideoPacketQueueCapacity};
    base::BoundedQueue<DemuxPacket> m_audioPackets{kAudioPacketQueueCapacity};
    base::BoundedQueue<VideoFrame> m_videoFrames{kVideoFrameQueueCapacity};
    SyncClockSet m_clocks{};
    ControlBarrier m_barrier{};
    std::thread m_demuxThread{}, m_videoDecodeThread{}, m_audioDecodeThread{}, m_presentThread{};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<uint64_t> m_decodedVideo{0}, m_presented{0}, m_dropped{0}, m_decodedAudio{0};
    mutable std::mutex m_errorMutex{};
    Status m_error{};

    mutable std::mutex m_controlMutex{};
    std::condition_variable m_controlCv{};
    PlayerState m_state{PlayerState::Idle};
    StreamEpoch m_activeEpoch{kInvalidEpoch};
    EpochPlan m_epochPlan{};
    bool m_paused{false}, m_videoEof{false}, m_audioEof{false};
    bool m_startNotified{false}, m_postingSeek{false};
    uint64_t m_seekSeq{}; // 最新发出的 seek 请求序号
    uint64_t m_handledSeekSeq{}; // 已被 demux 线程接手处理的 seek 请求序号
    SeekRequest m_pendingSeek{};
    StreamEpoch m_requestedEpoch{kInitialEpoch};

    void notifyEvent(const PlayerEvent& event) const noexcept
    {
        if (!m_observer)
            return;
        try
        {
            m_observer->onEvent(event);
        }
        catch (...)
        {
        }
    }

    void cancel()
    {
        {
            std::lock_guard lock{m_controlMutex};
            m_stopRequested = true;
        }
        m_videoPackets.abort();
        m_audioPackets.abort();
        m_videoFrames.abort();
        if (m_audioOutput)
            m_audioOutput->abort();
        m_barrier.abort();
        m_controlCv.notify_all();
    }

    void close()
    {
        for (std::thread* thread : {&m_demuxThread, &m_videoDecodeThread, &m_audioDecodeThread, &m_presentThread})
        {
            if (thread->joinable())
                thread->join();
        }
        if (m_audioOutput)
        {
            m_audioOutput->stop();
            m_audioOutput->close();
            m_audioOutput = nullptr;
        }
        m_videoSink = nullptr;
        m_videoPackets.clear();
        m_audioPackets.clear();
        m_videoFrames.clear();
        m_videoDecoder.close();
        m_audioDecoder.close();
        m_demuxer.close();
    }

    void fail(const Status& status, bool closeResources = false)
    {
        {
            std::lock_guard lock{m_errorMutex};
            if (!m_error.ok())
                return;
            m_error = status;
        }
        StreamEpoch epoch{};
        {
            std::lock_guard lock{m_controlMutex};
            m_state = PlayerState::Error;
            epoch = m_activeEpoch;
        }
        cancel();
        if (closeResources)
            close();
        notifyEvent({PlayerEventType::Error, PlayerState::Error, epoch, kInvalidPts, status});
        notifyEvent({PlayerEventType::StateChanged, PlayerState::Error, epoch});
    }

    void postSeekLocked(double targetSec, SeekMode mode, bool autoPlay)
    {
        m_pendingSeek = {++m_seekSeq, targetSec, mode, autoPlay};
        m_postingSeek = true;
        m_controlCv.notify_all();
    }

    void wakeDemux()
    {
        // Do not let demux finish this request before both caller-side flushes.
        m_videoPackets.beginFlush();
        m_audioPackets.beginFlush();
        {
            std::lock_guard lock{m_controlMutex};
            m_postingSeek = false;
        }
        m_controlCv.notify_all();
    }

    bool interruptedLocked(StreamEpoch epoch) const
    {
        return m_stopRequested || m_seekSeq != m_handledSeekSeq || m_requestedEpoch > epoch;
    }

    void seekCompleted(StreamEpoch epoch, double pts)
    {
        PlayerState state{};
        {
            std::lock_guard lock{m_controlMutex};
            if (interruptedLocked(epoch))
                return;
            state = m_state;
        }
        notifyEvent({PlayerEventType::SeekCompleted, state, epoch, pts});
    }

    void markTrackEof(bool video, StreamEpoch epoch)
    {
        {
            std::unique_lock lock{m_controlMutex};
            if (interruptedLocked(epoch))
                return;
            (video ? m_videoEof : m_audioEof) = true;
            if (!m_videoEof || !m_audioEof)
                return;
            // A paused output may accept the entire remaining audio tail.
            m_controlCv.wait(lock, [&] { return !m_paused || interruptedLocked(epoch); });
            if (interruptedLocked(epoch))
                return;
            m_state = PlayerState::EndOfFile;
        }
        m_clocks.setPaused(true);
        notifyEvent({PlayerEventType::StateChanged, PlayerState::EndOfFile, epoch});
    }

    void beginEpochLocked(const EpochPlan& plan, bool paused)
    {
        m_activeEpoch = plan.m_epoch;
        m_paused = paused;
        m_state = paused ? PlayerState::Paused : PlayerState::Playing;
        m_videoEof = !m_videoSink;
        m_audioEof = !m_audioOutput;
        m_epochPlan = plan;
    }

    bool performSeek(const SeekRequest& request, StreamEpoch epoch)
    {
        m_videoPackets.beginFlush();
        m_audioPackets.beginFlush();
        m_videoFrames.beginFlush();
        if (m_audioOutput)
            m_audioOutput->flush(epoch);
        m_controlCv.notify_all();
        if (!m_barrier.beginPhase1(epoch))
            return false;

        const Status status{m_demuxer.seek(request.m_targetSec)};
        if (!status.ok())
        {
            fail(status);
            return false;
        }

        bool targetPaused{!request.m_autoPlay};
        bool stateChanged{};
        PlayerState nextState{};
        for (;;)
        {
            m_clocks.resetForEpoch(epoch, request.m_targetSec, targetPaused);
            if (m_audioOutput)
                m_audioOutput->setPaused(targetPaused);

            std::lock_guard lock{m_controlMutex};
            if (m_stopRequested)
                return false;
            // The slot retains the latest play intent, including pause/resume
            // changes made while the leader was waiting for the participants.
            const bool desiredPaused{!m_pendingSeek.m_autoPlay};
            if (desiredPaused != targetPaused)
            {
                targetPaused = desiredPaused;
                continue;
            }
            nextState = targetPaused ? PlayerState::Paused : PlayerState::Playing;
            stateChanged = nextState != m_state;
            beginEpochLocked({epoch, true, request.m_targetSec, request.m_mode, targetPaused && m_videoSink}, targetPaused);
            break;
        }
        m_videoPackets.endFlush();
        m_audioPackets.endFlush();
        m_videoFrames.endFlush();
        m_barrier.releasePhase2(epoch);
        m_controlCv.notify_all();
        if (stateChanged)
            notifyEvent({PlayerEventType::StateChanged, nextState, epoch});
        return true;
    }

    void demux()
    {
        StreamEpoch localEpoch{kInitialEpoch};
        bool reachedEof{false};
        while (!m_stopRequested)
        {
            std::optional<SeekRequest> request{};
            {
                std::unique_lock lock{m_controlMutex};
                m_controlCv.wait(lock, [&] {
                    return m_stopRequested || (m_startNotified && !m_postingSeek && (!reachedEof || m_seekSeq != m_handledSeekSeq));
                });
                if (m_stopRequested)
                    return;
                if (m_seekSeq != m_handledSeekSeq)
                {
                    request = m_pendingSeek;
                    m_handledSeekSeq = request->m_seq;
                    m_requestedEpoch = localEpoch + 1;
                }
            }
            if (request)
            {
                // 生成新的版本号/纪元
                const StreamEpoch newEpoch{localEpoch + 1};
                if (!performSeek(*request, newEpoch))
                    return;
                localEpoch = newEpoch;
                reachedEof = false;
                continue;
            }

            DemuxPacket packet{};
            const Status status{m_demuxer.readPacket(packet)};
            if (status.code == ErrorCode::EndOfFile)
            {
                m_videoPackets.setEof();
                m_audioPackets.setEof();
                reachedEof = true;
                continue;
            }
            if (!status.ok())
                return fail(status);
            packet.epoch = localEpoch;
            base::BoundedQueue<DemuxPacket>& queue{packet.type == MediaType::Video ? m_videoPackets : m_audioPackets};
            if (!queue.push(std::move(packet)))
                continue;
        }
    }

    EpochPlan currentPlan() const
    {
        std::lock_guard lock{m_controlMutex};
        return m_epochPlan;
    }

    bool waitForSeek(StreamEpoch epoch)
    {
        std::unique_lock lock{m_controlMutex};
        m_controlCv.wait(lock, [&] { return interruptedLocked(epoch); });
        return !m_stopRequested;
    }

    bool enterNextEpoch(EpochPlan& plan)
    {
        // ackAndWait also accepts early arrivals. The control predicate stays
        // true from seek submission through Phase 1, so no wakeup can be lost
        // between the leader's notify_all() and beginPhase1().
        if (!m_barrier.ackAndWait(plan.m_epoch + 1))
            return false;
        plan = currentPlan();
        return !m_stopRequested;
    }

    template <typename Frame, typename Decoder, typename Consume>
    bool decodeEpoch(Decoder& decoder, base::BoundedQueue<DemuxPacket>& queue, StreamEpoch epoch, Consume consume)
    {
        while (!m_stopRequested)
        {
            DemuxPacket packet{};
            const bool hasPacket{queue.pop(packet)};
            if (m_stopRequested || queue.isFlushing() || m_barrier.requestedEpoch() > epoch)
                return false;
            if (!hasPacket && !queue.isEof())
                continue;
            if (hasPacket && packet.epoch != epoch)
                continue;

            Status status{decoder.sendPacket(hasPacket ? packet.raw.get() : nullptr)};
            if (!status.ok())
            {
                fail(status);
                return false;
            }
            while (!m_stopRequested && !queue.isFlushing())
            {
                Frame frame{};
                status = decoder.receiveFrame(frame);
                if (status.code == ErrorCode::EndOfFile)
                    return true;
                if (!status.ok())
                {
                    fail(status);
                    return false;
                }
                if (!frame.valid())
                    break;
                frame.epoch = epoch;
                if (!consume(std::move(frame)))
                {
                    if (!m_stopRequested && !queue.isFlushing() && m_barrier.requestedEpoch() == epoch)
                        fail(Status::Error(ErrorCode::Aborted, "Output rejected frame"));
                    return false;
                }
            }
        }
        return false;
    }

    void decodeVideo()
    {
        EpochPlan plan{currentPlan()};
        while (!m_stopRequested)
        {
            bool prerolling{plan.m_isSeek && plan.m_mode == SeekMode::Accurate};
            std::optional<VideoFrame> lastDropped{};
            const bool drained{decodeEpoch<VideoFrame>(m_videoDecoder, m_videoPackets, plan.m_epoch, [&](VideoFrame frame) {
                ++m_decodedVideo;
                if (prerolling)
                {
                    const double frameEnd{isValidPts(frame.ptsSec) ? frame.ptsSec + std::max(0.0, frame.durationSec) : plan.m_targetSec};
                    if (frameEnd < plan.m_targetSec - kSeekPrerollToleranceSec)
                    {
                        lastDropped = std::move(frame);
                        return true;
                    }
                    prerolling = false;
                    lastDropped.reset();
                }
                return m_videoFrames.push(std::move(frame));
            })};
            if (drained && !m_stopRequested && !m_videoPackets.isFlushing())
            {
                if (lastDropped)
                    m_videoFrames.push(std::move(*lastDropped));
                m_videoFrames.setEof();
            }
            lastDropped.reset();
            if (!waitForSeek(plan.m_epoch))
                return;
            m_videoDecoder.flush();
            if (!enterNextEpoch(plan))
                return;
        }
    }

    void decodeAudio()
    {
        EpochPlan plan{currentPlan()};
        while (!m_stopRequested)
        {
            bool prerolling{plan.m_isSeek && plan.m_mode == SeekMode::Accurate};
            bool seekEventSent{!plan.m_isSeek || m_videoSink};
            const bool drained{decodeEpoch<AudioFrame>(m_audioDecoder, m_audioPackets, plan.m_epoch, [&](AudioFrame frame) {
                ++m_decodedAudio;
                const double pts{frame.ptsSec};
                if (prerolling)
                {
                    const double frameEnd{isValidPts(pts) ? pts + static_cast<double>(frame.sampleCount) / frame.spec.sampleRate : plan.m_targetSec};
                    if (frameEnd < plan.m_targetSec - kSeekPrerollToleranceSec)
                        return true;
                    prerolling = false;
                }
                // The paused device buffers PCM and applies its own backpressure.
                if (!m_audioOutput->pushFrame(std::move(frame)))
                    return false;
                if (!seekEventSent)
                {
                    seekEventSent = true;
                    seekCompleted(plan.m_epoch, pts);
                }
                return true;
            })};
            if (drained && !m_stopRequested && !m_audioPackets.isFlushing())
            {
                m_audioOutput->setEof(plan.m_epoch);
                if (!seekEventSent)
                    seekCompleted(plan.m_epoch, plan.m_targetSec);
                markTrackEof(false, plan.m_epoch);
            }
            if (!waitForSeek(plan.m_epoch))
                return;
            m_audioDecoder.flush();
            if (!enterNextEpoch(plan))
                return;
        }
    }

    void syncClockPause(bool paused)
    {
        // A preview may re-anchor the clock concurrently with resume().
        for (;;)
        {
            m_clocks.setPaused(paused);
            std::lock_guard lock{m_controlMutex};
            const bool desiredPaused{m_paused || m_state == PlayerState::EndOfFile};
            if (paused == desiredPaused)
                return;
            paused = desiredPaused;
        }
    }

    bool waitForPresentation(StreamEpoch epoch)
    {
        std::unique_lock lock{m_controlMutex};
        m_controlCv.wait(lock, [&] {
            return interruptedLocked(epoch) || !m_paused || m_epochPlan.m_previewPending;
        });
        return !interruptedLocked(epoch);
    }

    void presentEpoch(const EpochPlan& plan)
    {
        double nextPts{plan.m_targetSec};
        bool seekEventSent{!plan.m_isSeek};
        while (waitForPresentation(plan.m_epoch))
        {
            VideoFrame frame{};
            if (!m_videoFrames.pop(frame))
            {
                if (m_stopRequested || m_videoFrames.isFlushing() || m_barrier.requestedEpoch() > plan.m_epoch)
                    return;
                if (!m_videoFrames.isEof())
                    continue;
                if (!seekEventSent)
                    seekCompleted(plan.m_epoch, plan.m_targetSec);
                markTrackEof(true, plan.m_epoch);
                return;
            }
            if (frame.epoch != plan.m_epoch)
                continue;

            const double pts{isValidPts(frame.ptsSec) ? frame.ptsSec : nextPts};
            nextPts = pts + frame.durationSec;
            bool drop{false};
            for (;;)
            {
                const double delay{pts - m_clocks.masterTimeSec()};
                std::unique_lock lock{m_controlMutex};
                if (interruptedLocked(plan.m_epoch))
                    return;
                if (m_paused && m_epochPlan.m_previewPending)
                {
                    m_epochPlan.m_previewPending = false;
                    lock.unlock();
                    m_clocks.resetForEpoch(plan.m_epoch, pts, true);
                    syncClockPause(true);
                    break;
                }
                if (m_paused)
                {
                    m_controlCv.wait(lock, [&] { return !m_paused || interruptedLocked(plan.m_epoch); });
                    continue;
                }
                if (delay > kPresentEarlyThresholdSec)
                {
                    const std::chrono::duration<double> slice{std::min(kPresentMaxSleepSliceSec, delay)};
                    m_controlCv.wait_for(lock, slice, [&] { return m_paused || interruptedLocked(plan.m_epoch); });
                    continue;
                }
                lock.unlock();
                drop = seekEventSent && delay < -std::max(kVideoDropMinLateSec, frame.durationSec * kVideoDropLateFrameFactor) && m_videoFrames.size() > 0;
                break;
            }
            if (drop)
            {
                ++m_dropped;
                continue;
            }
            m_videoSink->onVideoFrame(std::move(frame));
            ++m_presented;
            if (!seekEventSent)
            {
                seekEventSent = true;
                seekCompleted(plan.m_epoch, pts);
            }
        }
    }

    void present()
    {
        EpochPlan plan{currentPlan()};
        while (!m_stopRequested)
        {
            presentEpoch(plan);
            if (!waitForSeek(plan.m_epoch) || !enterNextEpoch(plan))
                return;
        }
    }

    std::thread launch(void (Impl::*work)())
    {
        return std::thread([this, work] {
            try
            {
                (this->*work)();
            }
            catch (const std::exception& e)
            {
                fail(Status::Error(ErrorCode::InternalError, e.what()));
            }
        });
    }

    Status setPaused(bool paused)
    {
        const double startSec{m_demuxer.mediaInfo().startSec};
        const PlayerState nextState{paused ? PlayerState::Paused : PlayerState::Playing};
        StreamEpoch epoch{};
        {
            std::unique_lock lock{m_controlMutex};
            if (m_state == nextState)
                return Status::Ok();
            if (!paused && m_state == PlayerState::EndOfFile)
            {
                postSeekLocked(startSec, SeekMode::Accurate, true);
                lock.unlock();
                wakeDemux();
                return Status::Ok();
            }
            if (m_state != PlayerState::Playing && m_state != PlayerState::Paused)
                return Status::Error(ErrorCode::InvalidArgument, "Player is not playing or paused");

            m_paused = paused;
            m_pendingSeek.m_autoPlay = !paused;
            m_state = nextState;
            m_epochPlan.m_previewPending = false;
            epoch = m_activeEpoch;
        }
        m_controlCv.notify_all();
        syncClockPause(paused);
        if (m_audioOutput)
            m_audioOutput->setPaused(paused);
        notifyEvent({PlayerEventType::StateChanged, nextState, epoch});
        return Status::Ok();
    }
};

Player::Player()
    : m_impl{std::make_unique<Impl>()}
{
}

Player::~Player()
{
    stop();
}

Status Player::open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    stop();
    m_impl = std::make_unique<Impl>();
    Impl& p{*m_impl};
    p.m_observer = observer;
    Status status{p.m_demuxer.open(url)};
    const MediaInfo& info{mediaInfo()};
    if (status.ok() && ((info.hasVideo() && !videoSink) || (info.hasAudio() && !audioOutput)))
        status = Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");

    if (status.ok() && info.hasVideo())
    {
        p.m_videoSink = videoSink;
        status = p.m_videoDecoder.open(p.m_demuxer.videoStream(), info.video.fps);
    }
    if (status.ok() && info.hasAudio())
    {
        const AudioSpec spec{};
        status = p.m_audioDecoder.open(p.m_demuxer.audioStream(), spec);
        if (status.ok())
        {
            p.m_audioOutput = audioOutput;
            status = p.m_audioOutput->open(spec, [&p](double pts, StreamEpoch epoch) {
                p.m_clocks.m_audioClock.setPts(pts, epoch);
            });
        }
    }
    if (!status.ok())
    {
        p.fail(status, true);
        return status;
    }

    const std::size_t participantCount{(info.hasVideo() ? kVideoParticipants : 0) + (info.hasAudio() ? kAudioParticipants : 0)};
    p.m_barrier.reset(participantCount, kInitialEpoch);
    {
        std::lock_guard lock{p.m_controlMutex};
        p.m_activeEpoch = kInitialEpoch;
        p.m_state = PlayerState::Opened;
    }
    p.notifyEvent({PlayerEventType::StateChanged, PlayerState::Opened, kInitialEpoch});
    return Status::Ok();
}

Status Player::start()
{
    Impl& p{*m_impl};
    const double startSec{mediaInfo().startSec};
    {
        std::lock_guard lock{p.m_controlMutex};
        if (p.m_state != PlayerState::Opened)
            return Status::Error(ErrorCode::InvalidArgument, "Player must be opened once before start");
        p.beginEpochLocked({kInitialEpoch, false, startSec, SeekMode::Accurate, false}, false);
    }
    p.m_clocks.resetForEpoch(kInitialEpoch, startSec, false);
    try
    {
        if (p.m_audioOutput)
        {
            p.m_audioOutput->start();
            p.m_audioDecodeThread = p.launch(&Impl::decodeAudio);
        }
        if (p.m_videoSink)
        {
            p.m_presentThread = p.launch(&Impl::present);
            p.m_videoDecodeThread = p.launch(&Impl::decodeVideo);
        }
        p.m_demuxThread = p.launch(&Impl::demux);
    }
    catch (const std::exception& e)
    {
        const Status status{Status::Error(ErrorCode::InternalError, e.what())};
        p.fail(status, true);
        return status;
    }
    p.notifyEvent({PlayerEventType::StateChanged, PlayerState::Playing, kInitialEpoch});
    {
        std::lock_guard lock{p.m_controlMutex};
        p.m_startNotified = true;
    }
    p.m_controlCv.notify_all();
    return Status::Ok();
}

void Player::stop()
{
    Impl& p{*m_impl};
    p.cancel();
    p.close();
    StreamEpoch epoch{};
    bool changed{};
    {
        std::lock_guard lock{p.m_controlMutex};
        changed = p.m_state != PlayerState::Idle && p.m_state != PlayerState::Stopped;
        if (changed)
            p.m_state = PlayerState::Stopped;
        epoch = p.m_activeEpoch;
    }
    if (changed)
        p.notifyEvent({PlayerEventType::StateChanged, PlayerState::Stopped, epoch});
    p.m_observer = nullptr;
}

Status Player::pause()
{
    return m_impl->setPaused(true);
}

Status Player::resume()
{
    return m_impl->setPaused(false);
}

Status Player::seek(double targetSec, SeekMode mode)
{
    if (!std::isfinite(targetSec))
        return Status::Error(ErrorCode::InvalidArgument, "Invalid seek target");

    Impl& p{*m_impl};
    const MediaInfo& info{mediaInfo()};
    const double target{std::clamp(targetSec, info.startSec, info.startSec + std::max(0.0, info.durationSec))};
    {
        std::lock_guard lock{p.m_controlMutex};
        if (p.m_state != PlayerState::Playing && p.m_state != PlayerState::Paused && p.m_state != PlayerState::EndOfFile)
            return Status::Error(ErrorCode::InvalidArgument, "Player must be started before seeking");
        p.postSeekLocked(target, mode, p.m_state == PlayerState::Playing);
    }
    p.wakeDemux();
    return Status::Ok();
}

PlayerState Player::state() const
{
    std::lock_guard lock{m_impl->m_controlMutex};
    return m_impl->m_state;
}

bool Player::isFinished() const
{
    const PlayerState current{state()};
    return current == PlayerState::EndOfFile || current == PlayerState::Stopped || current == PlayerState::Error;
}

const MediaInfo& Player::mediaInfo() const
{
    return m_impl->m_demuxer.mediaInfo();
}

PlayerStats Player::stats() const
{
    const Impl& p{*m_impl};
    StreamEpoch epoch{};
    {
        std::lock_guard lock{p.m_controlMutex};
        epoch = p.m_activeEpoch;
    }
    return {p.m_decodedVideo.load(), p.m_presented.load(), p.m_dropped.load(), p.m_decodedAudio.load(), p.m_clocks.masterTimeSec(), epoch};
}

Status Player::status() const
{
    std::lock_guard lock{m_impl->m_errorMutex};
    return m_impl->m_error;
}
} // namespace mymedia::engine
