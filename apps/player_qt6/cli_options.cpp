#include "cli_options.h"
#include <utility>
bool CliOptions::parse(const QStringList& arguments, QString* error)
{
    if (error)
        error->clear();
    const auto fail{[error](const QString& reason) { if (error) *error = reason; return false; }};
    CliOptions parsed{};
    for (qsizetype i{1}; i < arguments.size(); ++i)
    {
        const QString& option{arguments.at(i)};
        if (option == "--help")
            parsed.help = true;
        else if (option == "--auto-exit")
            parsed.autoExit = true;
        else if (option == "--osd")
            parsed.osd = true;
        else if (option == "--mix-all")
            parsed.mixAll = true;
        else if (option == "--fill-all")
            parsed.fillAll = true;
        else if (!option.startsWith('-'))
        {
            if (option.trimmed().isEmpty())
                return fail(QStringLiteral("Media path cannot be empty"));
            parsed.mediaFiles.append(option);
            if (parsed.mediaFile.isEmpty())
                parsed.mediaFile = option;
        }
        else
        {
            if (option != "--rhi" && option != "--lang" && option != "--config-dir" && option != "--log-file" && option != "--max-duration-ms" && option != "--layout" && option != "--stream-backend")
                return fail(QStringLiteral("Unknown option %1").arg(option));
            if (++i >= arguments.size() || arguments.at(i).startsWith('-') || arguments.at(i).trimmed().isEmpty())
                return fail(QStringLiteral("Missing value for %1").arg(option));
            const QString& value{arguments.at(i)};
            if (option == "--rhi")
            {
                if (value != "d3d11" && value != "opengl")
                    return fail(QStringLiteral("--rhi must be d3d11 or opengl"));
                parsed.rhi = value;
            }
            else if (option == "--lang")
            {
                if (value != "zh" && value != "en")
                    return fail(QStringLiteral("--lang must be zh or en"));
                parsed.language = value;
            }
            else if (option == "--config-dir")
                parsed.configDir = value;
            else if (option == "--log-file")
                parsed.logFile = value;
            else if (option == "--stream-backend")
            {
                if (value != PlayerKeys::kProtocol && value != PlayerKeys::kFfmpeg)
                    return fail(QStringLiteral("--stream-backend must be protocol or ffmpeg"));
                parsed.streamBackend = value;
            }
            else
            {
                bool ok{};
                const int number{value.toInt(&ok)};
                if (option == "--layout")
                {
                    if (!ok || !PlayerKeys::supportsLayout(number))
                        return fail(QStringLiteral("--layout must be one of %1").arg(PlayerKeys::layoutLabels().join(", ")));
                    parsed.layout = number;
                }
                else
                {
                    parsed.maxDurationMs = number;
                    if (!ok || number <= 0)
                        return fail(QStringLiteral("--max-duration-ms requires a positive integer"));
                }
            }
        }
    }
    *this = std::move(parsed);
    return true;
}
QString CliOptions::usage() const
{
    return QStringLiteral("Usage: mymedia_player_qt6 [media_path_or_url ...] [--layout %1] [--mix-all] [--fill-all] [--stream-backend protocol|ffmpeg] [--rhi d3d11|opengl] [--lang zh|en] [--config-dir <dir>] [--log-file <path>] [--auto-exit] [--max-duration-ms <ms>] [--osd] [--help]").arg(PlayerKeys::layoutLabels().join("|"));
}
