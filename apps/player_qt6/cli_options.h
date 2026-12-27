#ifndef MYMEDIA_PLAYER_QT6_CLI_OPTIONS_H
#define MYMEDIA_PLAYER_QT6_CLI_OPTIONS_H
#include <QStringList>

struct CliOptions
{
    QString mediaFile{};
    QString rhi{QStringLiteral("d3d11")};
    QString language{};
    QString configDir{};
    QString logFile{};
    bool autoExit{false};
    int maxDurationMs{0};
    bool osd{false};
    bool help{false};

    // arguments includes the executable name.
    bool parse(const QStringList& arguments, QString* error = nullptr);
    QString usage() const;
};
#endif
