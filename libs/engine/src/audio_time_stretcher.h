#ifndef MYMEDIA_ENGINE_AUDIO_TIME_STRETCHER_H
#define MYMEDIA_ENGINE_AUDIO_TIME_STRETCHER_H

#include "ffmpeg_utils.h"
#include <mymedia/engine/audio_frame.h>
#include <deque>

namespace mymedia::engine
{
class AudioTimeStretcher
{
public:
    AudioTimeStretcher() = default;
    ~AudioTimeStretcher();
    AudioTimeStretcher(const AudioTimeStretcher&) = delete;
    AudioTimeStretcher& operator=(const AudioTimeStretcher&) = delete;

    base::Status configure(const AudioSpec& spec, double rate);
    double rate() const noexcept;
    bool isBypassed() const noexcept;
    base::Status pushFrame(const AudioFrame* frame);
    base::Status receiveFrame(AudioFrame& out);
    void flush();
    void reset();

private:
    base::Status buildGraph();

    AudioSpec m_spec{};
    double m_rate{kDefaultPlaybackRate};
    bool m_configured{false};
    bool m_bypass{true};
    bool m_draining{false};
    bool m_eofReached{false};
    double m_anchorMediaPtsSec{kInvalidPts};
    int64_t m_inSamples{};
    int64_t m_outSamples{};
    StreamEpoch m_epoch{kInitialEpoch};
    std::deque<AudioFrame> m_pending{};
    AVFilterGraphPtr m_graph{};
    AVFilterContext* m_source{};
    AVFilterContext* m_sink{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_AUDIO_TIME_STRETCHER_H
