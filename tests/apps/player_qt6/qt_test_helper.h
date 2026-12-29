#ifndef MYMEDIA_TESTS_APPS_PLAYER_QT6_QT_TEST_HELPER_H
#define MYMEDIA_TESTS_APPS_PLAYER_QT6_QT_TEST_HELPER_H
#include <QCoreApplication>
#include <QGuiApplication>
#include <QDir>
#include <memory>
#include "system_fonts.h"

namespace
{
inline constexpr int kGuiApplicationArgumentCount{1};
}

inline QGuiApplication* ensureGuiApplication()
{
    static std::unique_ptr<QGuiApplication> application{};
    if (!QCoreApplication::instance())
    {
        qputenv("QT_QPA_PLATFORM", qgetenv("QT_QPA_PLATFORM").isEmpty() ? QByteArray{"offscreen"} : qgetenv("QT_QPA_PLATFORM"));
        if (qgetenv("QT_QPA_PLATFORM") == "offscreen")
        {
            qputenv("QT_QUICK_BACKEND", QByteArray{"rhi"});
            qputenv("QSG_RHI_BACKEND", QByteArray{"null"});
        }
        QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        QByteArray imports{MYMEDIA_TEST_QML_IMPORT_PATH};
        const QByteArray existing{qgetenv("QML2_IMPORT_PATH")};
        if (!existing.isEmpty())
            imports += QDir::listSeparator().toLatin1() + existing;
        qputenv("QML2_IMPORT_PATH", imports);
        SystemFonts::preparePlatform();
        static int argc{kGuiApplicationArgumentCount};
        static char appName[]{"mymedia_tests"};
        static char* argv[]{appName, nullptr};
        application = std::make_unique<QGuiApplication>(argc, argv);
    }
    return qobject_cast<QGuiApplication*>(QCoreApplication::instance());
}
#endif
