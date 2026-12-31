#ifndef MYMEDIA_PLAYER_QT6_VIDEO_FRAME_LEASES_H
#define MYMEDIA_PLAYER_QT6_VIDEO_FRAME_LEASES_H

#include "video_item.h"

using LeaseHolder = VideoItem::SharedLeaseHolder;
using Lease = std::shared_ptr<const void>;

// A render call pins its own copy. Clearing or replacing the stored leases
// never calls back into a renderer, even when the scene graph is suspended.
struct RetiredLeases
{
    Lease m_active{};
    Lease m_pending{};
    std::shared_ptr<const VideoItem::FrameRecycler> m_recycler{};

    void detachLocked(LeaseHolder& holder) noexcept
    {
        m_active = std::move(holder.m_activeLease);
        m_pending = std::move(holder.m_pendingLease);
        m_recycler = holder.m_recycler;
    }

    ~RetiredLeases() noexcept
    {
        if (!m_recycler || !*m_recycler)
            return;
        for (Lease* lease : {&m_active, &m_pending})
        {
            if (*lease)
            {
                try { (*m_recycler)(std::const_pointer_cast<void>(std::move(*lease))); }
                catch (...) {} // Release locally if the recycler rejects the lease.
            }
        }
    }
};

#endif // MYMEDIA_PLAYER_QT6_VIDEO_FRAME_LEASES_H
