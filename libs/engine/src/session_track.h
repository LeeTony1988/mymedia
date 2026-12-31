#ifndef MYMEDIA_ENGINE_SESSION_TRACK_H
#define MYMEDIA_ENGINE_SESSION_TRACK_H

#include <mymedia/base/bounded_packet_queue.h>
#include <mymedia/engine/media_packet.h>

namespace mymedia::engine
{
using PacketQueue = base::BoundedPacketQueue<MediaPacket>;
struct Track
{
    PacketQueue m_packets{};
    bool m_drainSent{false};
    bool m_drained{false};
    bool m_mayReceive{false};

    void reset()
    {
        m_drainSent = false;
        m_drained = false;
        m_mayReceive = false;
    }

    bool ready(bool eof) const
    {
        return !m_drained && (m_mayReceive || !m_packets.empty() || eof);
    }
};

} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_SESSION_TRACK_H
