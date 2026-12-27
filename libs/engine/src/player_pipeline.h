#ifndef MYMEDIA_ENGINE_PLAYER_PIPELINE_H
#define MYMEDIA_ENGINE_PLAYER_PIPELINE_H

#include <mymedia/base/bounded_queue.h>
#include <mymedia/engine/player.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include "audio_decoder.h"
#include "control_barrier.h"
#include "demuxer.h"
#include "media_clock.h"
#include "player_control.h"
#include "video_decoder.h"

namespace mymedia::engine
{
class PlayerPipeline
{
public:
    explicit PlayerPipeline(PlayerControl& control);
    ~PlayerPipeline();

    base::Status open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput, IPlayerObserver* observer);
    base::Status start();
    base::Status setPaused(bool paused);
    base::Status seek(double targetSec, SeekMode mode);
    void stop();
    PlayerStats stats() const;

private:
    void cancel();
    void close();
    void fail(const base::Status& status, bool closeResources = false);
    std::thread launch(void (PlayerPipeline::*work)());

    void wakeDemux();
    bool performSeek(const SeekRequest& request, StreamEpoch newEpoch);
    bool enterNextEpoch(EpochPlan& plan);
    void syncClockPause(bool paused);
    void markTrackEof(bool isVideo, StreamEpoch epoch);

    // 工作流定义
    void demux();
    template <typename Frame, typename Decoder, typename Consume>

    /**
     * @brief 	解码代次
     * @param 	decoder
     * @param 	queue
     * @param 	epoch
     * @param 	consume
     * @return 	true - 成功; false - 失败
     */
    bool decodeEpoch(Decoder& decoder, base::BoundedQueue<DemuxPacket>& queue, StreamEpoch epoch, Consume consume);
    void decodeVideo();
    void decodeAudio();
    void presentEpoch(const EpochPlan& plan);
    void present();

    static constexpr std::size_t kVideoPacketQueueCapacity{32};
    static constexpr std::size_t kAudioPacketQueueCapacity{64};
    static constexpr std::size_t kVideoFrameQueueCapacity{6};

    PlayerControl& m_control;
    Demuxer m_demuxer{};
    VideoDecoder m_videoDecoder{};
    AudioDecoder m_audioDecoder{};
    IVideoSink* m_videoSink{nullptr};
    IAudioOutput* m_audioOutput{nullptr};
    base::BoundedQueue<DemuxPacket> m_videoPackets{kVideoPacketQueueCapacity};
    base::BoundedQueue<DemuxPacket> m_audioPackets{kAudioPacketQueueCapacity};
    base::BoundedQueue<VideoFrame> m_videoFrames{kVideoFrameQueueCapacity};
    SyncClockSet m_clocks{};
    ControlBarrier m_barrier{};
    std::thread m_demuxThread{}, m_videoDecodeThread{}, m_audioDecodeThread{}, m_presentThread{};
    std::atomic<uint64_t> m_decodedVideo{0}, m_presented{0}, m_dropped{0}, m_decodedAudio{0};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_PLAYER_PIPELINE_H
