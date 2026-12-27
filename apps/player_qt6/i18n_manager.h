#ifndef MYMEDIA_PLAYER_QT6_I18N_MANAGER_H
#define MYMEDIA_PLAYER_QT6_I18N_MANAGER_H
#include <QtQml/qqmlregistration.h>
#include <QObject>
#include <QPointer>
#include <QTranslator>
class QQmlEngine;

class I18nManager final : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by application")
    Q_PROPERTY(QString language READ language NOTIFY languageChanged)
    Q_PROPERTY(bool isChinese READ isChinese NOTIFY languageChanged)
public:
    explicit I18nManager(QQmlEngine* engine, QObject* parent = nullptr);
    ~I18nManager() override;
    QString language() const;
    bool isChinese() const;
    static QString detectSystemLanguage();
    Q_INVOKABLE bool setLanguage(const QString& lang);
    Q_INVOKABLE void toggleLanguage();
signals:
    void languageChanged();

private:
    QPointer<QQmlEngine> m_engine{};
    QTranslator m_translator{};
    QString m_language{QStringLiteral("en")};
};
#endif
