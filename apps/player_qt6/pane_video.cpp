#include "multi_pane_controller.h"
#include "vsync_scheduler.h"

void MultiPaneController::attachPaneVideoItem(int index, VideoItem* item)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    const bool replacedItem{pane.m_item && pane.m_item != item};
    if (pane.m_item && pane.m_item != item)
    {
        pane.savePausedFrame();
        pane.m_item->setPaneActive(false);
        pane.m_item->clear();
    }
    disconnect(pane.m_detachConnection);
    disconnect(pane.m_framePresentedConnection);
    disconnect(pane.m_deviceLostConnection);
    disconnect(pane.m_importFailureConnection);
    pane.m_item = item;
    if (item)
    {
        pane.m_detachConnection = connect(item, &VideoItem::aboutToDetach, this, [this, index, item] {
            detachPaneVideoItem(index, item, true);
        });
        pane.m_framePresentedConnection = connect(item, &VideoItem::framePresented, this,
            [this, index](quint64 epoch) { m_panes[index].confirmLanding(epoch); });
        bindGraphicsSignals(index);
        pane.m_rendered = item->renderedFrames();
        item->setFrameRecycler([runtime = std::weak_ptr<mymedia::engine::EngineRuntime>{m_runtime}](std::shared_ptr<void> buffer) {
            if (const std::shared_ptr<mymedia::engine::EngineRuntime> engine{runtime.lock()})
                engine->retireVideoBuffer(std::move(buffer));
        });
        item->setPaneActive(pane.m_visible && !m_windowSuspended && !m_recovery.pending());
        item->setPausedSnapshot(pane.m_paused);
        if (pane.m_paused && pane.m_waitForLanding)
        {
            item->preparePausedSeekFrame();
            if (replacedItem && pane.m_object->seekable())
                pane.seek(pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        }
        else if (pane.m_paused && pane.m_visible && !m_windowSuspended)
        {
            pane.restorePausedFrame();
            if (!item->hasFrame() && pane.m_info.hasVideo() && pane.m_object->seekable())
                pane.seek(pane.m_object->positionSec(), mymedia::engine::SeekMode::Accurate);
        }
    }
    updateScheduling(index);
}

void MultiPaneController::detachPaneVideoItem(int index, VideoItem* item, bool destroying)
{
    if (index < 0 || index >= kMaxMultiPanes)
        return;
    Pane& pane{m_panes[static_cast<std::size_t>(index)]};
    if (!item || pane.m_item == item)
    {
        if (!destroying)
        {
            pane.savePausedFrame();
            if (pane.m_item)
            {
                pane.m_item->setPaneActive(false);
                pane.m_item->clear();
            }
        }
        disconnect(pane.m_detachConnection);
        disconnect(pane.m_framePresentedConnection);
        disconnect(pane.m_deviceLostConnection);
        disconnect(pane.m_importFailureConnection);
        pane.m_framePresentedConnection = {};
        pane.m_item = nullptr;
        m_scheduler->setPaneVisible(index, false);
    }
}
