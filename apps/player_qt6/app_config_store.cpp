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
constexpr QLatin1StringView kLanguageKey{"language"};
constexpr QLatin1StringView kFontFamilyKey{"fontFamily"};
constexpr QLatin1StringView kVolumeKey{"volume"};
constexpr QLatin1StringView kMutedKey{"muted"};
constexpr QLatin1StringView kLoopModeKey{"loopMode"};
constexpr QLatin1StringView kWidthKey{"width"};
constexpr QLatin1StringView kHeightKey{"height"};
constexpr QLatin1StringView kPlaylistKey{"playlist"};

AppConfig sanitized(AppConfig config)
{
    if (config.language != "zh_CN" && config.language != "zh" && config.language != "en" && config.language != "en_US")
        config.language.clear();
    config.volume = std::isfinite(config.volume)
        ? std::clamp<double>(config.volume, AppConfig::kMinVolume, AppConfig::kMaxVolume)
        : AppConfig::kDefaultVolume;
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
    config.language = object.value(kLanguageKey).toString();
    config.fontFamily = object.value(kFontFamilyKey).toString();
    config.volume = object.value(kVolumeKey).toDouble(config.volume);
    config.muted = object.value(kMutedKey).toBool(config.muted);
    config.loopMode = object.value(kLoopModeKey).toInt(config.loopMode);
    config.windowSize = {object.value(kWidthKey).toInt(config.windowSize.width()), object.value(kHeightKey).toInt(config.windowSize.height())};
    // Braces would select QJsonArray's initializer-list constructor and nest the array.
    const QJsonArray entries = object.value(kPlaylistKey).toArray();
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
        {kLanguageKey, safe.language}, {kFontFamilyKey, safe.fontFamily},
        {kVolumeKey, safe.volume}, {kMutedKey, safe.muted}, {kLoopModeKey, safe.loopMode},
        {kWidthKey, safe.windowSize.width()}, {kHeightKey, safe.windowSize.height()},
        {kPlaylistKey, QJsonArray::fromStringList(safe.playlist)}};
    QSaveFile file{filePath()};
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data{QJsonDocument{object}.toJson()};
    return file.write(data) == data.size() && file.commit();
}
