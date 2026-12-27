#include "playlist_model.h"
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QUrl>
#include <algorithm>

namespace
{
QString pathKey(const QString& path)
{
#ifdef Q_OS_WIN
    return path.toCaseFolded();
#else
    return path;
#endif
}

QStringList uniquePaths(const QStringList& paths, const QStringList& existing = {})
{
    QSet<QString> seen{};
    for (const QString& path : existing)
        seen.insert(pathKey(path));
    QStringList added{};
    for (const QString& path : paths)
    {
        const QString local{PlaylistModel::normalizedPath(path)};
        const QString key{pathKey(local)};
        if (local.isEmpty() || seen.contains(key))
            continue;
        added.append(local);
        seen.insert(key);
    }
    return added;
}
} // namespace

PlaylistModel::PlaylistModel(QObject* parent) : QAbstractListModel{parent}
{
}

QString PlaylistModel::normalizedPath(const QString& path)
{
    QString local{path.trimmed()};
    if (local.isEmpty())
        return {};
    if (!QDir::isAbsolutePath(local))
    {
        const QUrl url{local};
        if (url.isLocalFile())
            local = url.toLocalFile();
        else if (!url.scheme().isEmpty())
            return {};
    }
    return local.isEmpty() ? QString{} : QDir::cleanPath(QFileInfo{local}.absoluteFilePath());
}

int PlaylistModel::count() const
{
    return static_cast<int>(m_paths.size());
}

int PlaylistModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariant PlaylistModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= count())
        return {};
    const QString& path{m_paths.at(index.row())};
    switch (role)
    {
    case Qt::DisplayRole:
    case TitleRole:
        return QFileInfo{path}.fileName();
    case PathRole:
        return path;
    case ExistsRole:
        return QFileInfo{path}.isFile();
    default:
        return {};
    }
}

QHash<int, QByteArray> PlaylistModel::roleNames() const
{
    return {{TitleRole, "title"}, {PathRole, "path"}, {ExistsRole, "exists"}};
}

int PlaylistModel::currentIndex() const
{
    return m_currentIndex;
}

void PlaylistModel::setCurrentIndex(int index)
{
    if (index < kNoSelection || index >= count() || index == m_currentIndex)
        return;
    m_currentIndex = index;
    emit currentIndexChanged();
}

void PlaylistModel::addFile(const QString& path)
{
    addFiles({path});
}

void PlaylistModel::addFiles(const QStringList& paths)
{
    const QStringList added{uniquePaths(paths, m_paths)};
    if (added.isEmpty())
        return;
    beginInsertRows({}, count(), count() + static_cast<int>(added.size()) - 1);
    m_paths.append(added);
    endInsertRows();
    emit countChanged();
}

void PlaylistModel::removeAt(int index)
{
    if (index < 0 || index >= count())
        return;
    const int previous{m_currentIndex};
    beginRemoveRows({}, index, index);
    m_paths.removeAt(index);
    if (index < previous)
        --m_currentIndex;
    else if (index == previous)
        m_currentIndex = std::min(index, count() - 1);
    endRemoveRows();
    emit countChanged();
    if (index <= previous)
        emit currentIndexChanged();
}

void PlaylistModel::clear()
{
    setPaths({});
}

QString PlaylistModel::pathAt(int index) const
{
    return m_paths.value(index);
}

QStringList PlaylistModel::paths() const
{
    return m_paths;
}

void PlaylistModel::setPaths(const QStringList& paths)
{
    const QStringList replacement{uniquePaths(paths)};
    if (replacement == m_paths)
        return;
    const int oldCount{count()};
    const int previous{m_currentIndex};
    const QString selected{pathAt(previous)};
    beginResetModel();
    m_paths = replacement;
    m_currentIndex = indexOfPath(selected);
    endResetModel();
    if (oldCount != count())
        emit countChanged();
    if (previous != m_currentIndex)
        emit currentIndexChanged();
}

int PlaylistModel::indexOfPath(const QString& path) const
{
    const QString key{pathKey(normalizedPath(path))};
    for (int index{0}; index < count(); ++index)
        if (pathKey(m_paths.at(index)) == key)
            return index;
    return kNoSelection;
}
