#ifndef MYMEDIA_PLAYER_QT6_VIDEO_ITEM_H
#define MYMEDIA_PLAYER_QT6_VIDEO_ITEM_H
#include <QtQml/qqmlregistration.h>
#include <mymedia/engine/interfaces.h>
#include <QQuickRhiItem>
#include <atomic>
#include <memory>
#include <mutex>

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
    Q_PROPERTY(bool hasGpuLease READ hasGpuLease NOTIFY gpuStateChanged)
public:
    explicit VideoItem(QQuickItem* parent = nullptr);
    ~VideoItem() override;
    void onVideoFrame(mymedia::engine::VideoFrame frame) override;
    void submitGpuFrame(const mymedia::engine::GpuVideoFrame& frame);
    Q_INVOKABLE void setPaneActive(bool active);
    Q_INVOKABLE void setPausedSnapshot(bool paused);
    Q_INVOKABLE void clear();
    QString rhiBackendName() const;
    bool hasFrame() const;
    int frameWidth() const;
    int frameHeight() const;
    quint64 renderedFrames() const;
    bool gpuZeroCopyActive() const;
    bool hasGpuLease() const;
signals:
    void rhiBackendNameChanged();
    void hasFrameChanged();
    void frameSizeChanged();
    void renderedFramesChanged();
    void gpuStateChanged();
    void aboutToDetach();

protected:
    QQuickRhiItemRenderer* createRenderer() override;

private:
    friend class VideoItemRenderer;
    struct Snapshot;
    void captureSnapshotLocked(bool reuse);
    void publishFrame();
    mutable std::mutex m_mutex{};
    mymedia::engine::VideoFrame m_pendingFrame{};
    std::shared_ptr<Snapshot> m_snapshot{};
    bool m_paneActive{true};
    bool m_paused{false};
    bool m_gpuZeroCopyActive{false};
    quint64 m_revision{};
    std::atomic<bool> m_updateScheduled{false};
    QSize m_frameSize{0, 0};
    QString m_backend{};
    quint64 m_renderedFrames{};
};
#endif
