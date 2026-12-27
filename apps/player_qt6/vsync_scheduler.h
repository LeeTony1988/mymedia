#ifndef MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H
#define MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H

#include <QObject>
#include <QTimer>
#include <functional>
#include <unordered_map>

class QQuickWindow;

class VsyncScheduler final : public QObject
{
    Q_OBJECT
public:
    using TickCallback = std::function<void(double steadyNowSec)>;
    explicit VsyncScheduler(QQuickWindow* window = nullptr, QObject* parent = nullptr);
    ~VsyncScheduler() override;
    void setWindow(QQuickWindow* window);
    void registerPane(int paneId, TickCallback callback);
    void unregisterPane(int paneId);
    void setPaneVisible(int paneId, bool visible);
    Q_INVOKABLE void tick();

private:
    struct Pane
    {
        TickCallback callback{};
        bool visible{true};
    };
    QQuickWindow* m_window{};
    QTimer m_fallbackTimer{};
    std::unordered_map<int, Pane> m_panes{};
    bool m_tickPending{false};
};

#endif // MYMEDIA_PLAYER_QT6_VSYNC_SCHEDULER_H
