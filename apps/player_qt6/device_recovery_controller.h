#ifndef MYMEDIA_PLAYER_QT6_DEVICE_RECOVERY_CONTROLLER_H
#define MYMEDIA_PLAYER_QT6_DEVICE_RECOVERY_CONTROLLER_H

#include <QElapsedTimer>

class MultiPaneController;

class DeviceRecoveryController final
{
public:
    explicit DeviceRecoveryController(MultiPaneController& owner) : m_owner{owner} {}
    void lost(quint64 generation, qint32 reason);
    bool pending() const noexcept { return m_deviceRecoveryPending; }
    bool softwareOnly() const noexcept { return m_forceSoftware; }
    void cancel() noexcept { m_deviceRecoveryPending = false; }

private:
    void recover();
    void pollDrain(int remainingChecks);

    MultiPaneController& m_owner;
    quint64 m_lostGeneration{};
    int m_deviceRecoveryAttempts{};
    QElapsedTimer m_lastRecoverySuccessTimer{};
    bool m_deviceRecoveryPending{};
    bool m_forceSoftware{};
};

#endif // MYMEDIA_PLAYER_QT6_DEVICE_RECOVERY_CONTROLLER_H
