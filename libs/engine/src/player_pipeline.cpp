#include "player_pipeline.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>
#include <utility>

namespace mymedia::engine
{
using base::ErrorCode;
using base::Status;

namespace
{
constexpr std::size_t kVideoParticipants{2};
constexpr std::size_t kAudioParticipants{1};
constexpr double kSeekPrerollToleranceSec{0.001};
constexpr double kPresentEarlyThresholdSec{0.001};
constexpr double kPresentMaxSleepSliceSec{0.010};
constexpr double kVideoDropMinLateSec{0.100};
constexpr double kVideoDropLateFrameFactor{2.0};
} // namespace

PlayerPipeline::PlayerPipeline(PlayerControl& control)
    : m_control{control}
{
}

PlayerPipeline::~PlayerPipeline()
{
    stop();
}

Status PlayerPipeline::open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    stop();
    m_control.resetForOpen(observer);
    m_videoPackets.reset();
    m_audioPackets.reset();
    m_videoFrames.reset();
    m_clocks.m_audioClock.reset();
    m_clocks.m_externalClock.reset();
    m_decodedVideo = 0;
    m_presented = 0;
    m_dropped = 0;
    m_decodedAudio = 0;

    Status status{m_demuxer.open(url)};
    const MediaInfo& info{m_demuxer.mediaInfo()};
    if (status.ok() && ((info.hasVideo() && !videoSink) || (info.hasAudio() && !audioOutput)))
        status = Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");

    if (status.ok() && info.hasVideo())
    {
        m_videoSink = videoSink;
        status = m_videoDecoder.open(m_demuxer.videoStream(), info.video.fps);
    }
    if (status.ok() && info.hasAudio())
    {
        const AudioSpec spec{};
        status = m_audioDecoder.open(m_demuxer.audioStream(), spec);
        if (status.ok())
        {
            m_audioOutput = audioOutput;
            status = m_audioOutput->open(spec, [this](double pts, StreamEpoch epoch) {
                m_clocks.m_audioClock.setPts(pts, epoch);
            });
        }
    }
    if (!status.ok())
    {
        fail(status, true);
        return status;
    }

    const std::size_t participantCount{(info.hasVideo() ? kVideoParticipants : 0) + (info.hasAudio() ? kAudioParticipants : 0)};
    m_barrier.reset(participantCount, kInitialEpoch);
    m_control.markOpened(info, info.hasVideo(), info.hasAudio());
    return Status::Ok();
}

Status PlayerPipeline::start()
{
    Status status{m_control.beginStart()};
    if (!status.ok())
        return status;

    m_clocks.resetForEpoch(kInitialEpoch, m_control.mediaInfo().startSec, false);
    try
    {
        if (m_audioOutput)
        {
            m_audioOutput->start();
            m_audioDecodeThread = launch(&PlayerPipeline::decodeAudio);
        }
        if (m_videoSink)
        {
            m_presentThread = launch(&PlayerPipeline::present);
            m_videoDecodeThread = launch(&PlayerPipeline::decodeVideo);
        }
        m_demuxThread = launch(&PlayerPipeline::demux);
    }
    catch (const std::exception& e)
    {
        status = Status::Error(ErrorCode::InternalError, e.what());
    }
    catch (...)
    {
        status = Status::Error(ErrorCode::InternalError, "Failed to start playback");
    }
    if (!status.ok())
    {
        fail(status, true);
        return status;
    }
    m_control.finishStartNotify();
    return Status::Ok();
}

Status PlayerPipeline::setPaused(bool paused)
{
    const PauseTransition transition{m_control.requestSetPaused(paused)};
    if (!transition.m_status.ok())
        return transition.m_status;
    if (transition.m_triggeredReplay)
    {
        // 如果是已经播放到结尾停止的情况, 按下暂停/播放按键会 replay,
        // 所以需要 wakeDemux flush 可能存在的缓存然后重新播放
        wakeDemux();
        return Status::Ok();
    }
    if (transition.m_changed)
    {
        syncClockPause(transition.m_paused);
        if (m_audioOutput)
            m_audioOutput->setPaused(transition.m_paused);
    }
    return Status::Ok();
}

Status PlayerPipeline::seek(double targetSec, SeekMode mode)
{
    const Status status{m_control.requestSeek(targetSec, mode)};
    if (status.ok())
        wakeDemux();
    return status;
}

void PlayerPipeline::stop()
{
    cancel();
    close();
    m_control.finishStop();
}

PlayerStats PlayerPipeline::stats() const
{
    return {m_decodedVideo.load(), m_presented.load(), m_dropped.load(), m_decodedAudio.load(), m_clocks.masterTimeSec(), m_control.activeEpoch()};
}

void PlayerPipeline::cancel()
{
    m_control.requestStop();
    m_videoPackets.abort();
    m_audioPackets.abort();
    m_videoFrames.abort();
    if (m_audioOutput)
        m_audioOutput->abort();
    m_barrier.abort();
}

void PlayerPipeline::close()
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

void PlayerPipeline::fail(const Status& status, bool closeResources)
{
    m_control.fail(status);
    cancel();
    // Only the owning thread can join workers during open() or start() failure.
    if (closeResources)
        close();
}

std::thread PlayerPipeline::launch(void (PlayerPipeline::*work)())
{
    return std::thread{[this, work] {
        try
        {
            (this->*work)();
        }
        catch (const std::exception& e)
        {
            fail(Status::Error(ErrorCode::InternalError, e.what()));
        }
        catch (...)
        {
            fail(Status::Error(ErrorCode::InternalError, "Playback worker failed"));
        }
    }};
}

void PlayerPipeline::wakeDemux()
{
    // Demux must wait for both packet queues to be interrupted before taking the request.
    m_videoPackets.beginFlush();
    m_audioPackets.beginFlush();
    m_control.finishSeekPosting();
}

bool PlayerPipeline::performSeek(const SeekRequest& request, StreamEpoch newEpoch)
{
    m_videoPackets.beginFlush();
    m_audioPackets.beginFlush();
    m_videoFrames.beginFlush();
    if (m_audioOutput)
        m_audioOutput->flush(newEpoch);
    if (!m_barrier.beginPhase1(newEpoch))
        return false;

    const Status status{m_demuxer.seek(request.m_targetSec)};
    if (!status.ok())
    {
        fail(status);
        return false;
    }

    bool targetPaused{m_control.desiredPaused()};
    for (;;)
    {
        m_clocks.resetForEpoch(newEpoch, request.m_targetSec, targetPaused);
        if (m_audioOutput)
            m_audioOutput->setPaused(targetPaused);

        // Pause or resume may have changed the intent while configuring the device.
        const SeekCommitResult commit{m_control.tryCommitSeekEpoch(request, newEpoch, targetPaused)};
        if (commit.m_committed)
            break;
        if (m_control.isStopRequested())
            return false;
        targetPaused = commit.m_targetPaused;
    }

    m_videoPackets.endFlush();
    m_audioPackets.endFlush();
    m_videoFrames.endFlush();
    m_barrier.releasePhase2(newEpoch);
    m_control.drainEvents();
    return true;
}

bool PlayerPipeline::enterNextEpoch(EpochPlan& plan)
{
    // A participant may arrive before demux has entered Phase 1.
    if (!m_barrier.ackAndWait(plan.m_epoch + 1))
        return false;
    plan = m_control.currentPlan();
    return !m_control.isStopRequested();
}

void PlayerPipeline::syncClockPause(bool paused)
{
    // A preview may re-anchor the clock concurrently with resume().
    // 状态机改完 m_paused 后就已经释放了 m_controlMutex，写时钟的操作与其他线程可能交错,
    // 例如渲染线程 present 调用 syncClockPause 之前, 用户就有可能点击 resume 更改了
    // control 里的状态, 这时需要循环重新更新 paused, 避免卡死在这
    for (;;)
    {
        m_clocks.setPaused(paused);

        // 所有状态都以 control 为唯一事实
        const bool desiredPaused{m_control.isPausedOrEof()};
        if (paused == desiredPaused)
            return;
        paused = desiredPaused;
    }
}

void PlayerPipeline::markTrackEof(bool isVideo, StreamEpoch epoch)
{
    if (m_control.markTrackEof(isVideo, epoch))
    {
        m_clocks.setPaused(true);
        m_control.drainEvents();
    }
}

void PlayerPipeline::demux()
{
    StreamEpoch localEpoch{kInitialEpoch};
    bool reachedEof{false};
    for (;;)
    {
        // 获取 pending seek 操作
        const std::optional<SeekRequest> request{m_control.waitOrTakeDemuxSeek(localEpoch, reachedEof)};
        if (m_control.isStopRequested())
            return;
        if (request)
        {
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
        queue.push(std::move(packet));
    }
}

template <typename Frame, typename Decoder, typename Consume>
bool PlayerPipeline::decodeEpoch(Decoder& decoder, base::BoundedQueue<DemuxPacket>& queue, StreamEpoch epoch, Consume consume)
{
    // 记录在 eof 时是否已发送过 null 包给 ffmpeg
    bool drainSent{false};
    while (!m_control.isInterrupted(epoch))
    {
        DemuxPacket packet{};

        // 从阻塞队列获取编码帧, 准备进行解码
        const bool hasPacket{queue.pop(packet)};
        // 获取编码帧有可能阻塞, 阻塞期间解码代次可能变化, 成功获取后需要再次检查
        if (m_control.isInterrupted(epoch))
            return false;

        Status status{};
        if (!hasPacket)
        {
            if (!queue.isEof())
                continue;
            // 处理 queue.isEof() 的情况
            // 若已发送过 null package, 则直接返回
            if (drainSent)
                return true;
            drainSent = true;
            status = decoder.sendPacket(nullptr);
            if (status.code == ErrorCode::EndOfFile)
                return true;
        }
        else
        {
            if (packet.epoch != epoch)
                continue;
            status = decoder.sendPacket(packet.raw.get());
        }
        if (!status.ok())
        {
            fail(status);
            return false;
        }

        while (!m_control.isInterrupted(epoch))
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
                if (!m_control.isInterrupted(epoch))
                    fail(Status::Error(ErrorCode::Aborted, "Output rejected frame"));
                return false;
            }
        }
    }
    return false;
}

void PlayerPipeline::decodeVideo()
{
    EpochPlan plan{m_control.currentPlan()};
    while (!m_control.isStopRequested())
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
        if (drained && !m_control.isInterrupted(plan.m_epoch))
        {
            if (lastDropped)
                m_videoFrames.push(std::move(*lastDropped));
            m_videoFrames.setEof();
        }
        lastDropped.reset();
        if (!m_control.waitForSeek(plan.m_epoch))
            return;
        m_videoDecoder.flush();
        if (!enterNextEpoch(plan))
            return;
    }
}

void PlayerPipeline::decodeAudio()
{
    EpochPlan plan{m_control.currentPlan()};
    while (!m_control.isStopRequested())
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
                m_control.notifySeekCompleted(plan.m_epoch, pts);
            }
            return true;
        })};
        if (drained && !m_control.isInterrupted(plan.m_epoch))
        {
            m_audioOutput->setEof(plan.m_epoch);
            if (!seekEventSent)
                m_control.notifySeekCompleted(plan.m_epoch, plan.m_targetSec);
            markTrackEof(false, plan.m_epoch);
        }
        if (!m_control.waitForSeek(plan.m_epoch))
            return;
        m_audioDecoder.flush();
        if (!enterNextEpoch(plan))
            return;
    }
}

void PlayerPipeline::presentEpoch(const EpochPlan& plan)
{
    double nextPts{plan.m_targetSec};
    bool seekEventSent{!plan.m_isSeek};

    // 如果有暂停, 线程会在 waitForPresentation 内部挂起等待
    while (m_control.waitForPresentation(plan.m_epoch))
    {
        VideoFrame frame{};
        if (!m_videoFrames.pop(frame))
        {
            if (m_control.isInterrupted(plan.m_epoch))
                return;
            if (!m_videoFrames.isEof())
                continue;
            if (!seekEventSent)
                m_control.notifySeekCompleted(plan.m_epoch, plan.m_targetSec);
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
            if (m_control.isInterrupted(plan.m_epoch))
                return;
            if (m_control.consumePreviewPending(plan.m_epoch))
            {
                m_clocks.resetForEpoch(plan.m_epoch, pts, true);
                syncClockPause(true);
                break;
            }
            if (m_control.isPausedOrEof())
            {
                if (!m_control.waitWhilePaused(plan.m_epoch))
                    return;
                continue;
            }
            if (delay > kPresentEarlyThresholdSec)
            {
                const std::chrono::duration<double> slice{std::min(kPresentMaxSleepSliceSec, delay)};
                if (!m_control.waitForSlice(plan.m_epoch, slice))
                    return;
                continue;
            }
            drop = seekEventSent && delay < -std::max(kVideoDropMinLateSec, frame.durationSec * kVideoDropLateFrameFactor) && m_videoFrames.size() > 0;
            break;
        }
        if (drop)
        {
            ++m_dropped;
            continue;
        }
        if (m_control.isInterrupted(plan.m_epoch))
            return;
        m_videoSink->onVideoFrame(std::move(frame));
        ++m_presented;
        if (!seekEventSent)
        {
            seekEventSent = true;
            m_control.notifySeekCompleted(plan.m_epoch, pts);
        }
    }
}

void PlayerPipeline::present()
{
    EpochPlan plan{m_control.currentPlan()};
    while (!m_control.isStopRequested())
    {
        presentEpoch(plan);
        if (!m_control.waitForSeek(plan.m_epoch) || !enterNextEpoch(plan))
            return;
    }
}
} // namespace mymedia::engine
