#ifndef MYMEDIA_PLAYER_QT6_APP_CONFIG_STORE_H
#define MYMEDIA_PLAYER_QT6_APP_CONFIG_STORE_H
#include <QSize>
#include <QStringList>

struct AppConfig
{
    static constexpr float kMinVolume{0.0F};
    static constexpr float kDefaultVolume{1.0F};
    static constexpr float kMaxVolume{1.0F};
    static constexpr int kMinLoopMode{0};
    static constexpr int kMaxLoopMode{2};
    static constexpr QSize kDefaultWindowSize{1280, 720};
    static constexpr QSize kMinimumWindowSize{640, 400};

    QString language{};
    QString fontFamily{};
    double volume{kDefaultVolume};
    bool muted{false};
    int loopMode{kMinLoopMode};
    QSize windowSize{kDefaultWindowSize};
    QStringList playlist{};
};

class AppConfigStore
{
public:
    explicit AppConfigStore(QString configDir = {});
    enum class LoadStatus { Missing, Loaded, Invalid };
    AppConfig load(LoadStatus* status = nullptr) const;
    bool save(const AppConfig& config) const;
    QString filePath() const;

private:
    QString m_directory{};
};
#endif
