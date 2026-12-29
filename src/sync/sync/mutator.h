// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photoserror.h>
#include <store/types.h>

#include <QList>
#include <QMetaType>
#include <QObject>
#include <QString>

#include <memory>

namespace icloud
{
class PhotosClient;
}
namespace store
{
class Library;
}

namespace sync
{

/**
 * Write operations on the iCloud library: favorite / unfavorite, album
 * create, rename and delete, adding and removing photos to and from albums.
 * (Uploads: see sync::Uploader.) Deleting, hiding or editing photos is not
 * offered.
 *
 * Every operation is sent first; the store changes only when the server has
 * confirmed it, with the change tags the server returned, and then the same
 * assetsChanged / albumsChanged signals as SyncEngine's follow. Nothing is
 * written optimistically: show isAssetBusy() / isAlbumBusy() (a spinner)
 * while an operation runs.
 *
 * - Stale change tag (CONFLICT): the record is looked up, the store is
 *   corrected, and the write is sent again once with the fresh tag (or not at
 *   all when the record already is as asked). A second conflict fails with
 *   Kind Conflict.
 * - No answer (OutcomeUnknown): the record is looked up to learn whether the
 *   write happened; a create album without answer cannot be checked and fails.
 * - Operations on the same asset or album run one after the other, in call
 *   order; others run in parallel (bounded by the PhotosClient queue).
 * - A SyncEngine run in flight never overwrites a confirmed write with what it
 *   fetched before it (store::Library::noteLocalEdit / localEditsSince).
 *
 * Shared Library items: favorites work for a Shared Library zone served by the
 * private database (one you own; browser capture); everything else is refused
 * with Kind Unsupported and nothing is sent. See unsupportedReason().
 *
 * Threading: create and use on the PhotosClient's thread (the GUI thread);
 * store reads and writes run on a worker thread the Mutator owns.
 */
class Mutator : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)

public:
    enum class Operation {
        Favorite,
        CreateAlbum,
        RenameAlbum,
        DeleteAlbum,
        AddToAlbum,
        RemoveFromAlbum,
    };
    Q_ENUM(Operation)

    struct Result {
        quint64 id = 0; ///< as returned by the call
        Operation operation = Operation::Favorite;
        bool ok = false;
        icloud::PhotosError error; ///< Kind None when ok
        QString message; ///< short English text for the user (empty when ok)
        QString zone;
        qint64 albumId = 0; ///< the album acted on, or the one created (local id)
        QString albumRecordName;
        QList<qint64> assetIds; ///< assets the operation succeeded for
        QList<qint64> failedAssetIds; ///< add/remove: assets it failed for
        int conflictRetries = 0; ///< writes resent after a stale change tag
    };

    Mutator(icloud::PhotosClient *client, std::shared_ptr<store::Library> library, QObject *parent = nullptr);
    ~Mutator() override;

    /// Why \a op is not offered for items of \a zone (empty = offered).
    static QString unsupportedReason(Operation op, const store::Zone &zone);
    static QString unsupportedReason(Operation op, const QString &zoneName, store::ZoneScope scope = store::ZoneScope::Private);

    bool isBusy() const;
    bool isAssetBusy(qint64 assetId) const;
    bool isAlbumBusy(qint64 albumId) const;

    // Each call returns an operation id; finished(result) with that id follows
    // exactly once (asynchronously), unless the Mutator is destroyed first.

    /// Set or clear the favorite flag of an asset.
    Q_INVOKABLE quint64 setFavorite(qint64 assetId, bool favorite);
    /// Create a top-level album in \a zone (the personal library).
    Q_INVOKABLE quint64 createAlbum(const QString &name, const QString &zone = QStringLiteral("PrimarySync"));
    Q_INVOKABLE quint64 renameAlbum(qint64 albumId, const QString &name);
    /// Delete an album (not a folder). Its photos stay in the library.
    Q_INVOKABLE quint64 deleteAlbum(qint64 albumId);
    /// Add assets (of the album's zone) to an album. Assets already in it count as added.
    Q_INVOKABLE quint64 addToAlbum(qint64 albumId, const QList<qint64> &assetIds);
    /// Remove assets from an album. Their photos stay in the library.
    Q_INVOKABLE quint64 removeFromAlbum(qint64 albumId, const QList<qint64> &assetIds);

Q_SIGNALS:
    void busyChanged(bool busy);
    void assetBusyChanged(qint64 assetId, bool busy);
    void albumBusyChanged(qint64 albumId, bool busy);
    /// As SyncEngine::assetsChanged: assets of a zone changed in the store.
    void assetsChanged(const QString &zone);
    /// As SyncEngine::albumsChanged: albums or memberships of a zone changed.
    void albumsChanged(const QString &zone);
    void finished(const sync::Mutator::Result &result);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace sync

Q_DECLARE_METATYPE(sync::Mutator::Result)
