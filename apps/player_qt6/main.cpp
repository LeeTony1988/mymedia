#include <SDL2/SDL.h>
#include <mymedia/base/log.h>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlExtensionPlugin>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTextStream>
#include <QTimer>
#include <cstdlib>
#include <memory>
#include "app_config_store.h"
#include "cli_options.h"
#include "i18n_manager.h"
#include "player_controller.h"
#include "system_fonts.h"
#include "host_d3d11.h"
#include "multi_pane_controller.h"

Q_IMPORT_QML_PLUGIN(MyMediaPlayerPlugin)

int main(int argc, char* argv[])
{
    SystemFonts::preparePlatform();
    QGuiApplication app{argc, argv};
    QCoreApplication::setOrganizationName(QStringLiteral("MyMedia"));
    QCoreApplication::setApplicationName(QStringLiteral("MyMedia Player"));
    CliOptions options{};
    QString error{};
    if (!options.parse(app.arguments(), &error))
    {
        QTextStream{stderr} << error << Qt::endl
                            << options.usage() << Qt::endl;
        return EXIT_FAILURE;
    }
    if (options.help)
    {
        QTextStream{stdout} << options.usage() << Qt::endl;
        return EXIT_SUCCESS;
    }

    mymedia::base::LogConfig logConfig{};
    logConfig.filePath = options.logFile.toStdString();
    const mymedia::base::Status logStatus{mymedia::base::initLog(logConfig)};
    if (!logStatus.ok())
    {
        QTextStream{stderr} << QString::fromStdString(logStatus.message) << Qt::endl;
        return EXIT_FAILURE;
    }
    const auto logGuard{qScopeGuard([] { mymedia::base::flushLog(); })};
    SDL_SetMainReady();
    const auto sdlGuard{qScopeGuard([] { SDL_Quit(); })};
    if (SDL_Init(SDL_INIT_AUDIO) != 0)
    {
        MYMEDIA_LOG_ERROR("SDL audio initialization failed: {}", SDL_GetError());
        return EXIT_FAILURE;
    }
    QQuickWindow::setGraphicsApi(options.rhi == "opengl" ? QSGRendererInterface::OpenGL : QSGRendererInterface::Direct3D11);
    AppConfigStore store{options.configDir};
    auto engine{std::make_unique<QQmlApplicationEngine>()};
    I18nManager i18n{engine.get()};
    PlayerController controller{&store, &i18n, options.autoExit};
    HostD3D11Device hostDevice{};
    if (options.rhi != "opengl" && QGuiApplication::platformName() != QStringLiteral("offscreen"))
        hostDevice.initialize();
    MultiPaneController multiPane{&hostDevice};
    if (!options.language.isEmpty() && !i18n.setLanguage(options.language))
    {
        MYMEDIA_LOG_ERROR("Could not load language {}", options.language.toStdString());
        return EXIT_FAILURE;
    }
    controller.setOsdVisible(options.osd);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &controller, &PlayerController::shutdown);
    QObject::connect(&controller, &PlayerController::autoExitRequested, &app, &QCoreApplication::quit, Qt::QueuedConnection);
    // Showing the window creates the scene graph. Bind the decoder device first.
    engine->setInitialProperties({{QStringLiteral("visible"), false},
        {QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)},
        {QStringLiteral("multiPane"), QVariant::fromValue(&multiPane)}});
    engine->loadFromModule("MyMedia.Player", "Main");
    if (engine->rootObjects().isEmpty())
    {
        MYMEDIA_LOG_ERROR("Could not load MyMedia.Player.Main");
        return EXIT_FAILURE;
    }
    if (QQuickWindow* window{qobject_cast<QQuickWindow*>(engine->rootObjects().front())})
    {
        hostDevice.configureWindow(window);
        multiPane.attachWindow(window);
        window->show();
    }
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &multiPane, &MultiPaneController::shutdown);
    if (options.maxDurationMs > 0)
        QTimer::singleShot(options.maxDurationMs, &app, &QCoreApplication::quit);
    if (!options.mediaFile.isEmpty())
    {
        QTimer::singleShot(0, &controller, [&controller, &options] {
            if (!controller.openFile(options.mediaFile) && !controller.hasError())
            {
                MYMEDIA_LOG_ERROR("Expected a local media path or file URL");
                if (options.autoExit)
                    QCoreApplication::exit(EXIT_FAILURE);
            }
        });
    }
    const int result{app.exec()};
    multiPane.shutdown();
    controller.shutdown();
    // QML bindings keep using the injected objects until the root is destroyed.
    engine.reset();
    return result;
}
