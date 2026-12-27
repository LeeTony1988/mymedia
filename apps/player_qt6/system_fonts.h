#ifndef MYMEDIA_PLAYER_QT6_SYSTEM_FONTS_H
#define MYMEDIA_PLAYER_QT6_SYSTEM_FONTS_H

#include <QObject>
#include <QStringList>
#include <QtQml/qqmlregistration.h>

class SystemFonts final : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString uiFamily READ uiFamily CONSTANT)
    Q_PROPERTY(QString fixedFamily READ fixedFamily CONSTANT)
    Q_PROPERTY(QStringList families READ families CONSTANT)

public:
    static void preparePlatform();
    static QStringList selectableFamilies();
    QString uiFamily() const;
    QString fixedFamily() const;
    QStringList families() const;
};

#endif
