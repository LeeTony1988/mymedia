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
#include "host_d3d11.h"
#include "i18n_manager.h"
#include "multi_pane_controller.h"
#include "system_fonts.h"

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
    HostD3D11Device hostDevice{};
    if (options.rhi != "opengl" && QGuiApplication::platformName() != QStringLiteral("offscreen"))
        hostDevice.initialize();
    MultiPaneController controller{&store, &i18n, &hostDevice, options.autoExit};
    // Destroy QML bindings and the scene graph before their borrowed objects and device.
    const auto engineGuard{qScopeGuard([&engine] { engine.reset(); })};
    controller.setLayoutCount(options.layout);
    using mymedia::engine::AudioMixMode;
    controller.setAudioMixMode(static_cast<int>(options.mixAll ? AudioMixMode::MixAll : AudioMixMode::FocusOnly));
    if (!controller.protocolBackendAvailable() && options.streamBackend == PlayerKeys::kProtocol
        && app.arguments().contains(QStringLiteral("--stream-backend")))
        QTextStream{stderr} << "Protocol backend unavailable. Using FFmpeg." << Qt::endl;
    controller.setStreamBackend(options.streamBackend);
    controller.setOsdVisible(options.osd);
    if (!options.language.isEmpty() && !i18n.setLanguage(options.language))
    {
        MYMEDIA_LOG_ERROR("Could not load language {}", options.language.toStdString());
        return EXIT_FAILURE;
    }
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &controller, &MultiPaneController::shutdown);
    QObject::connect(&controller, &MultiPaneController::autoExitRequested, &app, &QCoreApplication::quit, Qt::QueuedConnection);
    // Showing the window creates the scene graph. Bind the Qt graphics device first.
    engine->setInitialProperties({{QStringLiteral("visible"), false},
        {QStringLiteral("controller"), QVariant::fromValue(&controller)},
        {QStringLiteral("i18n"), QVariant::fromValue(&i18n)}});
    engine->loadFromModule("MyMedia.Player", "Main");
    if (engine->rootObjects().isEmpty())
    {
        MYMEDIA_LOG_ERROR("Could not load MyMedia.Player.Main");
        return EXIT_FAILURE;
    }
    if (QQuickWindow * window{qobject_cast<QQuickWindow*>(engine->rootObjects().front())})
    {
        if (hostDevice.isValid() && !hostDevice.configureWindow(window))
            MYMEDIA_LOG_WARN("Could not bind the host D3D11 device to the window");
        controller.attachWindow(window);
        window->show();
    }
    if (options.maxDurationMs > 0)
        QTimer::singleShot(options.maxDurationMs, &app, &QCoreApplication::quit);
    if (!options.mediaFile.isEmpty())
    {
        QTimer::singleShot(0, &controller, [&controller, &options] {
            bool opened{};
            QList<QUrl> urls{};
            for (const QString& path : options.mediaFiles)
                urls.append(path.contains("://") ? QUrl{path} : QUrl::fromLocalFile(path));
            if (options.fillAll)
                opened = options.mediaFiles.size() > 1 ? controller.fillCurrentGridWithUrls(urls) > 0 : controller.fillCurrentGrid(options.mediaFile) > 0;
            else
                opened = controller.openFilesFromPane(0, urls);
            if (!opened)
            {
                MYMEDIA_LOG_ERROR("Expected a local media path or file URL");
                if (options.autoExit)
                    QCoreApplication::exit(EXIT_FAILURE);
            }
        });
    }
    const int result{app.exec()};
    controller.shutdown();
    return result;
}
