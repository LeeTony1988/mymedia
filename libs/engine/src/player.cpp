#include <mymedia/base/bounded_queue.h>
#include <mymedia/engine/player.h>
#include <algorithm>
#include <atomic>
#include <thread>
#include "audio_decoder.h"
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
constexpr double kPresentEarlyThresholdSec{0.001};
constexpr double kPresentMaxSleepSliceSec{0.010};
constexpr double kVideoDropMinLateSec{0.100};
constexpr double kVideoDropLateFrameFactor{2.0};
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
    std::thread m_demuxThread{}, m_videoDecodeThread{}, m_audioDecodeThread{}, m_presentThread{};
    std::atomic<bool> m_stopRequested{false}, m_videoDone{false}, m_audioDone{false};
    std::atomic<uint64_t> m_decodedVideo{0}, m_presented{0}, m_dropped{0}, m_decodedAudio{0};
    mutable std::mutex m_errorMutex{};
    Status m_error{};
    std::atomic<bool> m_running{false};
    std::atomic<PlayerState> m_state{PlayerState::Idle};

    void cancel()
    {
        m_stopRequested = true;
        m_videoPackets.abort();
        m_audioPackets.abort();
        m_videoFrames.abort();
        if (m_audioOutput)
            m_audioOutput->abort();
    }

    void fail(Status status)
    {
        {
            std::lock_guard lock{m_errorMutex};
            if (m_error.ok())
                m_error = std::move(status);
        }
        cancel();
    }

    void demux()
    {
        while (!m_stopRequested)
        {
            DemuxPacket packet{};
            Status status{m_demuxer.readPacket(packet)};
            if (status.code == ErrorCode::EndOfFile)
            {
                m_videoPackets.setEof();
                m_audioPackets.setEof();
                return;
            }
            if (!status.ok())
                return fail(status);
            base::BoundedQueue<DemuxPacket>& queue{packet.type == MediaType::Video ? m_videoPackets : m_audioPackets};
            if (!queue.push(std::move(packet)))
                return;
        }
    }

    template <typename Frame, typename Decoder, typename Consume>
    void decode(Decoder& decoder, base::BoundedQueue<DemuxPacket>& queue, Consume consume)
    {
        while (!m_stopRequested)
        {
            DemuxPacket packet{};
            const bool flush{!queue.pop(packet)};
            if (m_stopRequested)
                return;
            Status status{decoder.sendPacket(flush ? nullptr : packet.raw.get())};
            if (!status.ok())
                return fail(status);

            while (!m_stopRequested)
            {
                Frame frame{};
                status = decoder.receiveFrame(frame);
                if (status.code == ErrorCode::EndOfFile)
                    return;
                if (!status.ok())
                    return fail(status);
                if (!frame.valid())
                    break;
                if (!consume(std::move(frame)))
                {
                    if (!m_stopRequested)
                        fail(Status::Error(ErrorCode::Aborted, "Output rejected frame"));
                    return;
                }
            }
            if (flush)
                return;
        }
    }

    void decodeVideo()
    {
        decode<VideoFrame>(m_videoDecoder, m_videoPackets, [this](VideoFrame frame) {
            ++m_decodedVideo;
            return m_videoFrames.push(std::move(frame));
        });
        m_videoFrames.setEof();
    }

    void decodeAudio()
    {
        decode<AudioFrame>(m_audioDecoder, m_audioPackets, [this](AudioFrame frame) {
            ++m_decodedAudio;
            return m_audioOutput->pushFrame(std::move(frame));
        });
        if (!m_stopRequested)
            m_audioOutput->setEof(kInitialEpoch);
        m_audioDone = true;
    }

    void present()
    {
        VideoFrame frame{};
        double nextPts{m_demuxer.mediaInfo().startSec};
        while (m_videoFrames.pop(frame))
        {
            const double pts{isValidPts(frame.ptsSec) ? frame.ptsSec : nextPts};
            nextPts = pts + frame.durationSec;
            while (!m_stopRequested)
            {
                const double delay{pts - m_clocks.masterTimeSec()};
                if (delay > kPresentEarlyThresholdSec)
                {
                    std::this_thread::sleep_for(std::chrono::duration<double>(std::min(kPresentMaxSleepSliceSec, delay)));
                    continue;
                }
                if (delay < -std::max(kVideoDropMinLateSec, frame.durationSec * kVideoDropLateFrameFactor) && m_videoFrames.size() > 0)
                {
                    ++m_dropped;
                }
                else
                {
                    m_videoSink->onVideoFrame(std::move(frame));
                    ++m_presented;
                }
                break;
            }
        }
        m_videoDone = true;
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
    if (!status.ok())
    {
        p.m_state = PlayerState::Error;
        return status;
    }

    const MediaInfo& info{mediaInfo()};
    if ((info.hasVideo() && !videoSink) || (info.hasAudio() && !audioOutput))
    {
        stop();
        p.m_state = PlayerState::Error;
        return Status::Error(ErrorCode::InvalidArgument, "A selected stream has no output");
    }

    if (info.hasVideo())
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
        stop();
        p.m_state = PlayerState::Error;
    }
    else
    {
        p.m_state = PlayerState::Opened;
    }

    return status;
}

Status Player::start()
{
    Impl& p{*m_impl};
    if (p.m_running || (!p.m_videoSink && !p.m_audioOutput))
        return Status::Error(ErrorCode::InvalidArgument, "Player must be opened once before start");

    p.m_running = true;
    p.m_state = PlayerState::Playing;
    p.m_videoDone = !p.m_videoSink;
    p.m_audioDone = !p.m_audioOutput;
    p.m_clocks.m_externalClock.setPts(mediaInfo().startSec);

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
        stop();
        return Status::Error(ErrorCode::InternalError, e.what());
    }
    return Status::Ok();
}

void Player::stop()
{
    Impl& p{*m_impl};
    p.cancel();
    for (std::thread* t : {&p.m_demuxThread, &p.m_videoDecodeThread, &p.m_audioDecodeThread, &p.m_presentThread})
    {
        if (t->joinable())
            t->join();
    }
    if (p.m_audioOutput)
    {
        p.m_audioOutput->stop();
        p.m_audioOutput->close();
        p.m_audioOutput = nullptr;
    }
    p.m_videoSink = nullptr;
    p.m_videoPackets.clear();
    p.m_audioPackets.clear();
    p.m_videoFrames.clear();
    p.m_videoDecoder.close();
    p.m_audioDecoder.close();
    p.m_demuxer.close();
    p.m_running = false;
    p.m_state = PlayerState::Stopped;
}

Status Player::pause()
{
    return Status::Error(ErrorCode::NotSupported, "Not implemented yet");
}

Status Player::resume()
{
    return Status::Error(ErrorCode::NotSupported, "Not implemented yet");
}

Status Player::seek(double targetSec, SeekMode mode)
{
    (void)targetSec;
    (void)mode;
    return Status::Error(ErrorCode::NotSupported, "Not implemented yet");
}

PlayerState Player::state() const
{
    const Impl& p{*m_impl};
    {
        std::lock_guard lock{p.m_errorMutex};
        if (!p.m_error.ok())
            return PlayerState::Error;
    }
    if (p.m_running)
        return p.m_videoDone && p.m_audioDone ? PlayerState::EndOfFile : PlayerState::Playing;
    return p.m_state.load();
}

bool Player::isFinished() const
{
    return m_impl->m_stopRequested || (m_impl->m_videoDone && m_impl->m_audioDone);
}

const MediaInfo& Player::mediaInfo() const
{
    return m_impl->m_demuxer.mediaInfo();
}

PlayerStats Player::stats() const
{
    const Impl& p{*m_impl};
    const bool hasEpoch{p.m_running || p.m_state.load() == PlayerState::Opened};
    return {p.m_decodedVideo.load(), p.m_presented.load(), p.m_dropped.load(), p.m_decodedAudio.load(), p.m_clocks.masterTimeSec(), hasEpoch ? kInitialEpoch : kInvalidEpoch};
}

Status Player::status() const
{
    std::lock_guard lock{m_impl->m_errorMutex};
    return m_impl->m_error;
}
} // namespace mymedia::engine
