#ifndef MYMEDIA_PLAYER_QT6_VIDEO_ITEM_H
#define MYMEDIA_PLAYER_QT6_VIDEO_ITEM_H
#include <QtQml/qqmlregistration.h>
#include <mymedia/engine/interfaces.h>
#include <QQuickRhiItem>
#include <QElapsedTimer>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

class VideoItem : public QQuickRhiItem, public mymedia::engine::IVideoSink
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString rhiBackendName READ rhiBackendName NOTIFY rhiBackendNameChanged)
    Q_PROPERTY(bool hasFrame READ hasFrame NOTIFY hasFrameChanged)
    Q_PROPERTY(int frameWidth READ frameWidth NOTIFY frameSizeChanged)
    Q_PROPERTY(int frameHeight READ frameHeight NOTIFY frameSizeChanged)
    Q_PROPERTY(quint64 renderedFrames READ renderedFrames NOTIFY renderedFramesChanged)
    Q_PROPERTY(bool gpuZeroCopyActive READ gpuZeroCopyActive NOTIFY gpuStateChanged)
    Q_PROPERTY(bool hasPendingGpuFrame READ hasPendingGpuFrame NOTIFY gpuStateChanged)
public:
    struct RenderTelemetry
    {
        std::vector<std::int64_t> synchronizeUs{};
        std::vector<std::int64_t> snapshotCaptureUs{};
        std::vector<std::int64_t> renderUs{};
        uint64_t adapterDescribeCalls{};
        uint64_t readTimeouts{};
        uint64_t syncFailures{};
    };
    struct SnapshotSlot;
    struct PausedFrame
    {
        mymedia::engine::VideoFrame frame{};
        std::shared_ptr<SnapshotSlot> slot{};
    };

    // A mailbox handoff is separate from a completed, lease-free snapshot.
    struct PendingCapture
    {
        mymedia::engine::VideoFrame publication{};
        std::shared_ptr<SnapshotSlot> slot{};
    };

    explicit VideoItem(QQuickItem* parent = nullptr);
    ~VideoItem() override;
    void onVideoFrame(mymedia::engine::VideoFrame frame) override;
    void submitGpuFrame(const mymedia::engine::GpuVideoFrame& frame);
    using FrameRecycler = std::function<void(std::shared_ptr<void>)>;
    struct SharedLeaseHolder
    {
        std::mutex m_mutex{};
        std::shared_ptr<const void> m_activeLease{};
        std::shared_ptr<const void> m_pendingLease{};
        std::shared_ptr<const FrameRecycler> m_recycler{};
        uint64_t m_leaseGeneration{};
        uint64_t m_rendererGeneration{};
    };
    void setFrameRecycler(FrameRecycler recycler);
    Q_INVOKABLE void setPaneActive(bool active);
    Q_INVOKABLE void setPausedSnapshot(bool paused);
    void preparePausedSeekFrame();
    PausedFrame pausedFrame() const;
    void restorePausedFrame(const PausedFrame& saved);
    PendingCapture takePendingCapture();
    void resumeCapture(PendingCapture& capture);
    static PausedFrame completedSnapshot(const std::shared_ptr<SnapshotSlot>& slot);
    Q_INVOKABLE void clear();
    QString rhiBackendName() const;
    bool hasFrame() const;
    int frameWidth() const;
    int frameHeight() const;
    quint64 renderedFrames() const;
    bool gpuZeroCopyActive() const;
    bool hasPendingGpuFrame() const;
    static void resetRenderTelemetry(bool enable = true);
    static RenderTelemetry renderTelemetry();
signals:
    void rhiBackendNameChanged();
    void hasFrameChanged();
    void frameSizeChanged();
    void renderedFramesChanged();
    void gpuStateChanged();
    void framePresented(quint64 epoch);
    void graphicsDeviceLost(qint32 reason);
    void sharedImportFailed(quint64 epoch);
    void aboutToDetach();

protected:
    QQuickRhiItemRenderer* createRenderer() override;

private:
    friend class VideoItemRenderer;
    friend class D3D11FrameImporter;
    static void recordImport(uint64_t RenderTelemetry::*counter);
    void publishFrame();
    enum class TimingKind
    {
        Synchronize,
        SnapshotCapture,
        Render
    };
    static void recordTiming(TimingKind kind, const QElapsedTimer& timer);
    mutable std::mutex m_mutex{};
    mymedia::engine::VideoFrame m_pendingFrame{};
    FrameRecycler m_recycleFrame{};
    std::shared_ptr<SnapshotSlot> m_slot{};
    bool m_paneActive{true};
    bool m_paused{false};
    bool m_acceptPausedSeekFrame{false};
    bool m_snapshotPendingReset{false};
    bool m_gpuZeroCopyActive{false};
    quint64 m_revision{};
    std::atomic<bool> m_updateScheduled{false};
    QSize m_frameSize{0, 0};
    QString m_backend{};
    // A scene graph renderer may outlive its GUI item.
    const std::shared_ptr<std::atomic<quint64>> m_renderedFrames{std::make_shared<std::atomic<quint64>>(0U)};
    const std::shared_ptr<SharedLeaseHolder> m_leaseHolder{std::make_shared<SharedLeaseHolder>()};
};
#endif
