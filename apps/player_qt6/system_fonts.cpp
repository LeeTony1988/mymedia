#include "system_fonts.h"
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QStandardPaths>

void SystemFonts::preparePlatform()
{
#ifdef Q_OS_WIN
    // The offscreen platform needs its font directory before QGuiApplication starts.
    if (qEnvironmentVariableIsSet("QT_QPA_FONTDIR") || qgetenv("QT_QPA_PLATFORM") != "offscreen")
        return;
    const QStringList locations{QStandardPaths::standardLocations(QStandardPaths::FontsLocation)};
    for (const QString& location : locations)
    {
        if (!QDir{location}.isEmpty(QDir::Files))
        {
            qputenv("QT_QPA_FONTDIR", QFile::encodeName(location));
            return;
        }
    }
#endif
}

QStringList SystemFonts::selectableFamilies()
{
    QStringList names{QFontDatabase::families()};
    names.removeIf([](const QString& name) {
        return name.trimmed().isEmpty() || name.startsWith(QLatin1Char('@')) || QFontDatabase::isPrivateFamily(name)
            || QFontDatabase::writingSystems(name) == QList{QFontDatabase::Symbol};
    });
    return names;
}

QString SystemFonts::uiFamily() const
{
    return QFontDatabase::systemFont(QFontDatabase::GeneralFont).family();
}

QString SystemFonts::fixedFamily() const
{
    return QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
}

QStringList SystemFonts::families() const
{
    return selectableFamilies();
}
