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
constexpr qint64 kMaxConfigBytes{1024 * 1024};
constexpr qsizetype kMaxPlaylistEntries{1024};
constexpr qsizetype kMaxStringLength{4096};
constexpr int kMaxWindowDimension{16384};

AppConfig sanitized(AppConfig config)
{
    if (config.language != "zh_CN" && config.language != "zh" && config.language != "en" && config.language != "en_US")
        config.language.clear();
    config.volume = std::isfinite(config.volume)
        ? std::clamp<double>(config.volume, AppConfig::kMinVolume, AppConfig::kMaxVolume)
        : AppConfig::kDefaultVolume;
    config.loopMode = std::clamp(config.loopMode, AppConfig::kMinLoopMode, AppConfig::kMaxLoopMode);
    if (config.fontFamily.size() > kMaxStringLength)
        config.fontFamily.truncate(kMaxStringLength);
    config.windowSize = config.windowSize.expandedTo(AppConfig::kMinimumWindowSize);
    config.windowSize.setWidth(std::min(config.windowSize.width(), kMaxWindowDimension));
    config.windowSize.setHeight(std::min(config.windowSize.height(), kMaxWindowDimension));
    config.playlist.removeIf([](const QString& path) {
        return path.size() > kMaxStringLength || path.trimmed().isEmpty();
    });
    if (config.playlist.size() > kMaxPlaylistEntries)
        config.playlist.resize(kMaxPlaylistEntries);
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

AppConfig AppConfigStore::load(LoadStatus* status) const
{
    QFile file{filePath()};
    if (status)
        *status = LoadStatus::Invalid;
    if (!file.exists())
    {
        if (status)
            *status = LoadStatus::Missing;
        return {};
    }
    if (m_directory.isEmpty() || !file.open(QIODevice::ReadOnly) || file.size() > kMaxConfigBytes)
        return {};
    const QByteArray data{file.read(kMaxConfigBytes + 1)};
    if (file.error() != QFileDevice::NoError || data.size() > kMaxConfigBytes)
        return {};
    const QJsonDocument document{QJsonDocument::fromJson(data)};
    if (!document.isObject())
        return {};
    if (status)
        *status = LoadStatus::Loaded;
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
    {
        if (config.playlist.size() >= kMaxPlaylistEntries)
            break;
        if (entry.isString())
        {
            const QString path{entry.toString()};
            if (path.size() <= kMaxStringLength)
                config.playlist.append(path);
        }
    }
    return sanitized(std::move(config));
}

bool AppConfigStore::save(const AppConfig& config) const
{
    if (m_directory.isEmpty() || !QDir{}.mkpath(m_directory))
        return false;
    LoadStatus status{};
    load(&status);
    if (status == LoadStatus::Invalid)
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
    return data.size() <= kMaxConfigBytes && file.write(data) == data.size() && file.commit();
}
