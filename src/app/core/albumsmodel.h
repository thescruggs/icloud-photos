// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QAbstractListModel>
#include <QSet>

#include <memory>
#include <optional>

namespace store
{
class Library;
}

/**
 * Albums and folders of the library as a flattened tree (depth + expanded
 * state) for the sidebar. Smart albums are not listed (they are views).
 * Reads the store on the GUI thread: albums are few.
 */
class AlbumsModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
public:
    enum Role {
        AlbumIdRole = Qt::UserRole + 1,
        NameRole,
        IsFolderRole,
        DepthRole,
        ItemCountRole,
        ExpandedRole,
        HasChildrenRole,
        ZoneRole, ///< zone name of the album
        KindRole, ///< store::AlbumKind as int
    };

    enum class Filter {
        UserAlbums, ///< albums and folders of the personal library and Shared Library
        SharedAlbums, ///< shared albums (shared streams)
    };

    explicit AlbumsModel(Filter filter = Filter::UserAlbums, QObject *parent = nullptr);

    void setLibrary(const std::shared_ptr<store::Library> &library);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE void toggleExpanded(int row);
    /// Name of an album by id (empty if unknown).
    QString albumName(qint64 id) const;
    /// The album with this id as last read, nullopt if it is not listed.
    std::optional<store::Album> album(qint64 id) const;
    /// Every listed album that holds photos (no folders), in tree order,
    /// as {albumId, name, folder (parent folders, "A / B"), zone}.
    Q_INVOKABLE QVariantList photoAlbums() const;

public Q_SLOTS:
    void reload();

Q_SIGNALS:
    void countChanged();

private:
    struct Node {
        store::Album album;
        int depth = 0;
        bool hasChildren = false;
    };
    void rebuildVisible();
    void computeVisible();

    Filter m_filter;
    std::shared_ptr<store::Library> m_library;
    QList<Node> m_all; ///< depth-first order
    QList<int> m_visible; ///< indexes into m_all
    QSet<QString> m_expanded; ///< folder record names (zone + name)
};
