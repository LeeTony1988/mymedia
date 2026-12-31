#include "video_item.h"
#include "d3d11_frame_importer.h"
#include "video_frame_leases.h"
#include <QThread>
#include <utility>

using mymedia::engine::GpuVideoFrame;
using mymedia::engine::VideoFrame;

namespace
{
void recycleFrameResources(VideoItem::FrameRecycler& recycler, VideoFrame& frame)
{
    if (!recycler)
        return;
    if (frame.owner)
        recycler(std::move(frame.owner));
    if (frame.gpuFrame.frameLease)
    {
        std::shared_ptr<const void> lease{std::move(frame.gpuFrame.frameLease)};
        recycler(std::const_pointer_cast<void>(lease));
    }
}

} // namespace

VideoItem::VideoItem(QQuickItem* parent) : QQuickRhiItem{parent}
{
}

VideoItem::~VideoItem()
{
    // Stop the borrowed sink before the mailbox or QObject base is destroyed.
    try
    {
        emit aboutToDetach();
    }
    catch (...) {}
    try
    {
        RetiredLeases retired{};
        {
            std::lock_guard lock{m_leaseHolder->m_mutex};
            ++m_leaseHolder->m_leaseGeneration;
            retired.detachLocked(*m_leaseHolder);
        }
        recycleFrameResources(m_recycleFrame, m_pendingFrame);
    }
    catch (...) {}
}

void VideoItem::onVideoFrame(VideoFrame frame)
{
    if (!frame.valid())
        return;
    bool notifyGpuState{};
    bool accepted{true};
    VideoFrame retired{};
    FrameRecycler recycler{};
    {
        std::lock_guard lock{m_mutex};
        recycler = m_recycleFrame;
        if (!m_paneActive || (m_paused && !m_acceptPausedSeekFrame && (m_slot || m_pendingFrame.valid())))
        {
            accepted = false;
            retired = std::move(frame);
        }
        else
        {
            const bool replaceSnapshot{std::exchange(m_acceptPausedSeekFrame, false)};
            if (frame.gpuFrame.valid())
            {
                // A previous snapshot may still be in flight on the render thread.
                // Resuming playback replaces the slot and releases its texture;
                // paused seek frames share the same sized texture by reference.
                if (!m_slot || replaceSnapshot || (m_snapshotPendingReset && !m_paused))
                {
                    m_slot = D3D11FrameImporter::makeSlot(replaceSnapshot ? m_slot : nullptr);
                }
                m_snapshotPendingReset = false;
                notifyGpuState = !m_pendingFrame.gpuFrame.frameLease;
            }
            else
            {
                m_slot.reset();
                notifyGpuState = std::exchange(m_gpuZeroCopyActive, false)
                    || m_pendingFrame.gpuFrame.frameLease != nullptr;
            }
            std::swap(frame, m_pendingFrame);
            retired = std::move(frame);
            ++m_revision;
        }
    }
    recycleFrameResources(recycler, retired);
    if (!accepted)
        return;
    if (notifyGpuState)
    {
        if (QThread::currentThread() == thread())
            emit gpuStateChanged();
        else
            QMetaObject::invokeMethod(this, &VideoItem::gpuStateChanged, Qt::QueuedConnection);
    }
    if (QThread::currentThread() == thread())
    {
        m_updateScheduled.store(false, std::memory_order_release);
        publishFrame();
    }
    else if (!m_updateScheduled.exchange(true))
        QMetaObject::invokeMethod(this, &VideoItem::publishFrame, Qt::QueuedConnection);
}

void VideoItem::submitGpuFrame(const GpuVideoFrame& frame)
{
    if (!frame.valid())
        return;
    VideoFrame next{};
    next.width = frame.width;
    next.height = frame.height;
    next.format = frame.format;
    next.ptsSec = frame.ptsSec;
    next.durationSec = frame.durationSec;
    next.epoch = frame.epoch;
    next.gpuFrame = frame;
    onVideoFrame(std::move(next));
}

void VideoItem::setFrameRecycler(FrameRecycler recycler)
{
    {
        std::lock_guard lock{m_mutex};
        m_recycleFrame = recycler;
        ++m_revision;
    }
    {
        std::lock_guard lock{m_leaseHolder->m_mutex};
        m_leaseHolder->m_recycler = std::make_shared<const FrameRecycler>(std::move(recycler));
    }
}

void VideoItem::setPaneActive(bool active)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_paneActive == active)
            return;
        m_paneActive = active;
        if (active)
            return;
    }
    clear();
}

void VideoItem::setPausedSnapshot(bool paused)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_paused == paused)
            return;
        m_paused = paused;
        m_acceptPausedSeekFrame = false;
        if (!paused)
            m_snapshotPendingReset = true;
        ++m_revision;
    }
    publishFrame();
}

void VideoItem::preparePausedSeekFrame()
{
    std::lock_guard lock{m_mutex};
    // Leave the previous image on screen until the controller delivers the
    // matching epoch. It can no longer be saved as the current paused frame.
    m_acceptPausedSeekFrame = m_paused;
}

VideoItem::PausedFrame VideoItem::pausedFrame() const
{
    std::lock_guard lock{m_mutex};
    if (!m_paused || m_acceptPausedSeekFrame)
        return {};
    if (m_slot)
        return completedSnapshot(m_slot);
    if (!m_pendingFrame.valid() || m_pendingFrame.gpuFrame.frameLease)
        return {};
    return {m_pendingFrame, {}};
}

void VideoItem::restorePausedFrame(const PausedFrame& saved)
{
    const PausedFrame ready{saved.slot ? completedSnapshot(saved.slot) : saved};
    if (!ready.slot && (!ready.frame.valid() || ready.frame.gpuFrame.frameLease))
        return;
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || m_acceptPausedSeekFrame || !m_paneActive || m_pendingFrame.gpuFrame.frameLease)
            return;
        m_pendingFrame = ready.frame;
        m_slot = ready.slot;
        ++m_revision;
    }
    publishFrame();
}

VideoItem::PendingCapture VideoItem::takePendingCapture()
{
    PendingCapture capture{};
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || m_acceptPausedSeekFrame || !m_slot)
            return {};
        // If synchronize already ran, only the slot follows the in-flight render.
        capture = {std::exchange(m_pendingFrame, {}), std::exchange(m_slot, {})};
        ++m_revision;
    }
    if (capture.publication.gpuFrame.frameLease)
        emit gpuStateChanged();
    publishFrame();
    return capture;
}

void VideoItem::resumeCapture(PendingCapture& capture)
{
    if (!capture.publication.gpuFrame.valid())
        return;
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || m_acceptPausedSeekFrame || !m_paneActive)
            return;
        m_pendingFrame = std::move(capture.publication);
        m_slot = std::move(capture.slot);
        capture = {};
        ++m_revision;
    }
    emit gpuStateChanged();
    publishFrame();
}

void VideoItem::publishFrame()
{
    m_updateScheduled.store(false);
    QSize size{};
    {
        std::lock_guard lock{m_mutex};
        size = {m_pendingFrame.width, m_pendingFrame.height};
    }
    if (size != m_frameSize)
    {
        const bool hadFrame{hasFrame()};
        m_frameSize = size;
        emit frameSizeChanged();
        if (hadFrame != hasFrame())
            emit hasFrameChanged();
    }
    update();
}

void VideoItem::clear()
{
    VideoFrame previous{};
    FrameRecycler recycler{};
    bool gpuStateWasActive{};
    RetiredLeases retired{};
    {
        std::scoped_lock lock{m_mutex, m_leaseHolder->m_mutex};
        ++m_leaseHolder->m_leaseGeneration;
        retired.detachLocked(*m_leaseHolder);
        std::swap(previous, m_pendingFrame);
        recycler = m_recycleFrame;
        m_slot.reset();
        gpuStateWasActive = std::exchange(m_gpuZeroCopyActive, false) || previous.gpuFrame.frameLease != nullptr;
        ++m_revision;
    }
    // Clearing a layout can release many large FFmpeg buffers at once.
    // Both CPU owners and unconsumed GPU leases retire on Control.
    recycleFrameResources(recycler, previous);
    if (gpuStateWasActive)
        emit gpuStateChanged();
    publishFrame();
}

QString VideoItem::rhiBackendName() const
{
    return m_backend;
}
bool VideoItem::hasFrame() const
{
    return !m_frameSize.isEmpty();
}
int VideoItem::frameWidth() const
{
    return m_frameSize.width();
}
int VideoItem::frameHeight() const
{
    return m_frameSize.height();
}
quint64 VideoItem::renderedFrames() const
{
    return m_renderedFrames->load(std::memory_order_relaxed);
}

bool VideoItem::gpuZeroCopyActive() const
{
    std::lock_guard lock{m_mutex};
    return m_gpuZeroCopyActive;
}

bool VideoItem::hasPendingGpuFrame() const
{
    std::lock_guard lock{m_mutex};
    return m_pendingFrame.gpuFrame.frameLease != nullptr;
}
