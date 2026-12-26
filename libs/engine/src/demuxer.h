#ifndef MYMEDIA_ENGINE_DEMUXER_H
#define MYMEDIA_ENGINE_DEMUXER_H

#include "ffmpeg_utils.h"

namespace mymedia::engine
{
class Demuxer
{
public:
    base::Status open(const std::string& url);
    void close();
    const MediaInfo& mediaInfo() const;
    const AVStream* videoStream() const;
    const AVStream* audioStream() const;
    const AVStream* stream(int index) const;
    base::Status seek(double targetSec);
    base::Status readPacket(DemuxPacket& packet);

private:
    AVFormatContextPtr m_context{};
    MediaInfo m_info{};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_DEMUXER_H
