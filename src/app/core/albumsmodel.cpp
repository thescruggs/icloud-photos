// SPDX-License-Identifier: GPL-3.0-or-later
#include "albumsmodel.h"

#include <store/library.h>

#include <QHash>
#include <QVariantMap>

#include <functional>

using namespace Qt::StringLiterals;

namespace
{
QString nodeKey(const store::Album &a)
{
    return a.zone + u'/' + a.recordName;
}
} // namespace

AlbumsModel::AlbumsModel(Filter filter, QObject *parent)
    : QAbstractListModel(parent)
    , m_filter(filter)
{
}

void AlbumsModel::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
    reload();
}

void AlbumsModel::reload()
{
    beginResetModel();
    m_all.clear();
    m_visible.clear();
    if (m_library) {
        const QList<store::Album> albums = m_library->albums();
        QHash<QString, QList<store::Album>> children; // parent key -> children, in store order
        QSet<QString> known;
        QList<store::Album> wanted;
        for (const auto &a : albums) {
            const bool shared = a.kind == store::AlbumKind::SharedAlbum;
            if (a.kind == store::AlbumKind::Smart || shared != (m_filter == Filter::SharedAlbums)) {
                continue;
            }
            wanted.append(a);
            known.insert(nodeKey(a));
        }
        for (const auto &a : std::as_const(wanted)) {
            const QString parentKey = a.parentRecordName.isEmpty() ? QString() : a.zone + u'/' + a.parentRecordName;
            // Orphans (parent unknown) go to the top level.
            children[known.contains(parentKey) ? parentKey : QString()].append(a);
        }
        std::function<void(const QString &, int)> walk = [&](const QString &parent, int depth) {
            const auto list = children.value(parent);
            for (const auto &a : list) {
                Node n;
                n.album = a;
                n.depth = depth;
                n.hasChildren = children.contains(nodeKey(a));
                m_all.append(n);
                if (depth < 16) {
                    walk(nodeKey(a), depth + 1);
                }
            }
        };
        walk(QString(), 0);
    }
    computeVisible();
    endResetModel();
    Q_EMIT countChanged();
}

void AlbumsModel::computeVisible()
{
    m_visible.clear();
    int hiddenBelowDepth = -1;
    for (int i = 0; i < m_all.size(); ++i) {
        const Node &n = m_all[i];
        if (hiddenBelowDepth >= 0 && n.depth > hiddenBelowDepth) {
            continue;
        }
        hiddenBelowDepth = -1;
        m_visible.append(i);
        if (n.album.kind == store::AlbumKind::Folder && !m_expanded.contains(nodeKey(n.album))) {
            hiddenBelowDepth = n.depth;
        }
    }
}

void AlbumsModel::rebuildVisible()
{
    // Small lists: a reset is simplest and keeps the sidebar consistent.
    beginResetModel();
    computeVisible();
    endResetModel();
    Q_EMIT countChanged();
}

int AlbumsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_visible.size());
}

QVariant AlbumsModel::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const Node &n = m_all.at(m_visible.at(index.row()));
    switch (role) {
    case Qt::DisplayRole:
    case NameRole:
        return n.album.name;
    case AlbumIdRole:
        return n.album.id;
    case IsFolderRole:
        return n.album.kind == store::AlbumKind::Folder;
    case DepthRole:
        return n.depth;
    case ItemCountRole:
        return n.album.itemCount;
    case ExpandedRole:
        return m_expanded.contains(nodeKey(n.album));
    case HasChildrenRole:
        return n.hasChildren;
    case ZoneRole:
        return n.album.zone;
    case KindRole:
        return int(n.album.kind);
    default:
        return {};
    }
}

QHash<int, QByteArray> AlbumsModel::roleNames() const
{
    return {
        {AlbumIdRole, "albumId"},
        {NameRole, "name"},
        {IsFolderRole, "isFolder"},
        {DepthRole, "depth"},
        {ItemCountRole, "itemCount"},
        {ExpandedRole, "expanded"},
        {HasChildrenRole, "hasChildren"},
        {ZoneRole, "zone"},
        {KindRole, "kind"},
    };
}

void AlbumsModel::toggleExpanded(int row)
{
    if (row < 0 || row >= m_visible.size()) {
        return;
    }
    const Node &n = m_all.at(m_visible.at(row));
    if (n.album.kind != store::AlbumKind::Folder) {
        return;
    }
    const QString key = nodeKey(n.album);
    if (!m_expanded.remove(key)) {
        m_expanded.insert(key);
    }
    rebuildVisible();
}

QString AlbumsModel::albumName(qint64 id) const
{
    for (const Node &n : m_all) {
        if (n.album.id == id) {
            return n.album.name;
        }
    }
    return {};
}

std::optional<store::Album> AlbumsModel::album(qint64 id) const
{
    for (const Node &n : m_all) {
        if (n.album.id == id) {
            return n.album;
        }
    }
    return std::nullopt;
}

QVariantList AlbumsModel::photoAlbums() const
{
    QVariantList out;
    QStringList folders; // names of the folders above the current node, by depth
    for (const Node &n : m_all) {
        folders.resize(n.depth);
        if (n.album.kind == store::AlbumKind::Folder) {
            folders.append(n.album.name);
            continue;
        }
        if (n.album.kind != store::AlbumKind::Album) {
            continue;
        }
        out.append(QVariantMap{
            {u"albumId"_s, n.album.id},
            {u"name"_s, n.album.name},
            {u"folder"_s, folders.join(u" / "_s)},
            {u"zone"_s, n.album.zone},
        });
    }
    return out;
}
