#include "i18n_manager.h"
#include <QCoreApplication>
#include <QLocale>
#include <QQmlEngine>

I18nManager::I18nManager(QQmlEngine* engine, QObject* parent) : QObject{parent}, m_engine{engine}
{
}

I18nManager::~I18nManager()
{
    if (isChinese() && QCoreApplication::instance())
        QCoreApplication::removeTranslator(&m_translator);
}

QString I18nManager::language() const
{
    return m_language;
}

bool I18nManager::isChinese() const
{
    return m_language == "zh_CN";
}

QString I18nManager::detectSystemLanguage()
{
    return QLocale::system().language() == QLocale::Chinese ? QStringLiteral("zh_CN") : QStringLiteral("en");
}

bool I18nManager::setLanguage(const QString& lang)
{
    const bool chinese{lang == "zh" || lang == "zh_CN"};
    if (!chinese && lang != "en" && lang != "en_US")
        return false;
    if (chinese == isChinese())
        return true;
    if (!QCoreApplication::instance())
        return false;
    if (chinese)
    {
        const QString suffix{QStringLiteral("/translations/player_qt6_zh_CN.qm")};
        if (!m_translator.load(QCoreApplication::applicationDirPath() + suffix) && !m_translator.load(QStringLiteral(":") + suffix))
            return false;
        if (!QCoreApplication::installTranslator(&m_translator))
            return false;
    }
    else
        QCoreApplication::removeTranslator(&m_translator);
    m_language = chinese ? QStringLiteral("zh_CN") : QStringLiteral("en");
    if (m_engine)
        m_engine->retranslate();
    emit languageChanged();
    return true;
}

void I18nManager::toggleLanguage()
{
    setLanguage(isChinese() ? QStringLiteral("en") : QStringLiteral("zh_CN"));
}
