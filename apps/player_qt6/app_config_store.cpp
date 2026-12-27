#include "app_config_store.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

namespace
{
AppConfig sanitized(AppConfig config)
{
    if (config.language != "zh_CN" && config.language != "zh" && config.language != "en" && config.language != "en_US")
        config.language.clear();
    config.volume = std::isfinite(config.volume) ? std::clamp(config.volume, AppConfig::kMinVolume, AppConfig::kMaxVolume) : AppConfig::kMaxVolume;
    config.loopMode = std::clamp(config.loopMode, AppConfig::kMinLoopMode, AppConfig::kMaxLoopMode);
    config.windowSize = config.windowSize.expandedTo(AppConfig::kMinimumWindowSize);
    config.playlist.removeIf([](const QString& path) { return path.trimmed().isEmpty(); });
    return config;
}
} // namespace

AppConfigStore::AppConfigStore(QString configDir)
    : m_directory{configDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) : QDir{configDir}.absolutePath()}
{
}

QString AppConfigStore::filePath() const
{
    return QDir{m_directory}.filePath(QStringLiteral("player.json"));
}

AppConfig AppConfigStore::load() const
{
    QFile file{filePath()};
    if (m_directory.isEmpty() || !file.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument document{QJsonDocument::fromJson(file.readAll())};
    if (!document.isObject())
        return {};
    const QJsonObject object{document.object()};
    AppConfig config{};
    config.language = object.value("language").toString();
    config.fontFamily = object.value("fontFamily").toString();
    config.volume = static_cast<float>(object.value("volume").toDouble(config.volume));
    config.muted = object.value("muted").toBool(config.muted);
    config.loopMode = object.value("loopMode").toInt(config.loopMode);
    config.windowSize = {object.value("width").toInt(config.windowSize.width()), object.value("height").toInt(config.windowSize.height())};
    // Braces would select QJsonArray's initializer-list constructor and nest the array.
    const QJsonArray entries = object.value("playlist").toArray();
    for (const QJsonValue& entry : entries)
        if (entry.isString())
            config.playlist.append(entry.toString());
    return sanitized(std::move(config));
}

bool AppConfigStore::save(const AppConfig& config) const
{
    if (m_directory.isEmpty() || !QDir{}.mkpath(m_directory))
        return false;
    const AppConfig safe{sanitized(config)};
    const QJsonObject object{
        {"language", safe.language}, {"fontFamily", safe.fontFamily},
        {"volume", safe.volume}, {"muted", safe.muted}, {"loopMode", safe.loopMode},
        {"width", safe.windowSize.width()}, {"height", safe.windowSize.height()},
        {"playlist", QJsonArray::fromStringList(safe.playlist)}};
    QSaveFile file{filePath()};
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data{QJsonDocument{object}.toJson()};
    return file.write(data) == data.size() && file.commit();
}
