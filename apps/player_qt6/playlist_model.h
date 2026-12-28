#ifndef MYMEDIA_PLAYER_QT6_PLAYLIST_MODEL_H
#define MYMEDIA_PLAYER_QT6_PLAYLIST_MODEL_H
#include <QtQml/qqmlregistration.h>
#include <QAbstractListModel>
#include <QStringList>

class PlaylistModel final : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by MultiPaneController")
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int currentIndex READ currentIndex WRITE setCurrentIndex NOTIFY currentIndexChanged)
public:
    static constexpr int kNoSelection{-1};
    enum Roles
    {
        TitleRole = Qt::UserRole + 1,
        PathRole,
        ExistsRole
    };
    Q_ENUM(Roles)
    explicit PlaylistModel(QObject* parent = nullptr);
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const;
    int currentIndex() const;
    void setCurrentIndex(int index);
    Q_INVOKABLE void addFile(const QString& path);
    Q_INVOKABLE void addFiles(const QStringList& paths);
    Q_INVOKABLE void removeAt(int index);
    Q_INVOKABLE void clear();
    Q_INVOKABLE QString pathAt(int index) const;
    QStringList paths() const;
    void setPaths(const QStringList& paths);
    int indexOfPath(const QString& path) const;
    static QString normalizedPath(const QString& path);
signals:
    void currentIndexChanged();
    void countChanged();

private:
    QStringList m_paths{};
    int m_currentIndex{kNoSelection};
};
#endif
