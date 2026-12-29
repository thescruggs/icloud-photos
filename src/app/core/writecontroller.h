// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QVariantList>

#include <memory>
#include <optional>

namespace store
{
class Library;
}
namespace sync
{
class Mutator;
class Uploader;
}
class AlbumsModel;
class AppSettings;
class PhotoModel;
class UploadQueue;

/**
 * The write actions of the UI, exposed to QML as App.writes: favorite /
 * unfavorite, album create / rename / delete, add to and remove from albums,
 * and uploads (UploadQueue). Calls go to the sync::Mutator and
 * sync::Uploader of the running pipeline (AppController hands them in and
 * takes them away with the rest of it).
 *
 * Every write is refused here, before anything is sent, unless the user
 * turned on AppSettings::allowLibraryChanges and the pipeline runs; and for
 * items the Mutator does not support (Shared Library, shared albums,
 * folders). The reason*() calls say why an action is not offered, so the UI
 * can disable it with that text instead of failing after the click; a
 * refused call emits message() with the same text and returns false.
 *
 * Nothing is shown optimistically: isAssetBusy() / isAlbumBusy() are true
 * while the server call runs (busyRevision changes with them and with confirmed favorites), and the
 * favorite flag changes in the PhotoModel only once the server confirmed it
 * (favoriteChanged()). Outcomes worth telling (failures, partial failures,
 * a created album) come as message().
 */
class WriteController : public QObject
{
    Q_OBJECT
    Q_MOC_INCLUDE("uploadqueue.h")
    /// The setting "Allow changes to my iCloud library".
    Q_PROPERTY(bool allowed READ isAllowed NOTIFY stateChanged)
    /// The pipeline runs (signed in, iCloud reachable).
    Q_PROPERTY(bool online READ isOnline NOTIFY stateChanged)
    /// allowed && online.
    Q_PROPERTY(bool enabled READ isEnabled NOTIFY stateChanged)
    /// Why writes are off (empty when enabled).
    Q_PROPERTY(QString disabledReason READ disabledReason NOTIFY stateChanged)
    /// Why uploading is not offered (empty when it is).
    Q_PROPERTY(QString uploadReason READ uploadReason NOTIFY stateChanged)
    /// Changes whenever an asset's or album's busy state does (for bindings).
    Q_PROPERTY(int busyRevision READ busyRevision NOTIFY busyChanged)
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)
    Q_PROPERTY(UploadQueue *uploads READ uploads CONSTANT)
public:
    enum Op {
        Favorite,
        CreateAlbum,
        RenameAlbum,
        DeleteAlbum,
        AddToAlbum,
        RemoveFromAlbum,
        Upload,
    };
    Q_ENUM(Op)

    /// Most items one favorite action changes at once (each is a server call).
    static constexpr int MaxFavoriteBatch = 500;

    WriteController(AppSettings *settings, PhotoModel *photos, AlbumsModel *albums, QObject *parent = nullptr);
    ~WriteController() override;

    void setLibrary(const std::shared_ptr<store::Library> &library);
    /// The running pipeline's writers (both null while it does not run). Not owned.
    void setPipeline(sync::Mutator *mutator, sync::Uploader *uploader);

    bool isAllowed() const;
    bool isOnline() const;
    bool isEnabled() const;
    QString disabledReason() const;
    QString uploadReason() const;
    int busyRevision() const;
    bool isBusy() const;
    UploadQueue *uploads() const;

    /// Why \a op is not offered for items of \a zone (empty = it is).
    Q_INVOKABLE QString reasonForZone(int op, const QString &zone) const;
    /// Why \a op is not offered for the selection (loaded rows are checked).
    Q_INVOKABLE QString reasonForSelection(int op) const;
    /// Why \a op is not offered for an album (rename, delete, add, remove).
    Q_INVOKABLE QString reasonForAlbum(int op, qint64 albumId) const;
    /// Why the selection (or \a assetZone when given) cannot go into this album.
    Q_INVOKABLE QString reasonForAddingTo(qint64 albumId, const QString &assetZone = {}) const;
    /// A zone of a (read-only) shared album: no setting makes its items writable.
    Q_INVOKABLE bool isSharedAlbumZone(const QString &zone) const;
    Q_INVOKABLE bool isAssetBusy(qint64 assetId) const;
    Q_INVOKABLE bool isAlbumBusy(qint64 albumId) const;
    /// Every loaded selected item is a favorite.
    Q_INVOKABLE bool selectionAllFavorite() const;

    Q_INVOKABLE bool setFavorite(qint64 assetId, bool favorite);
    Q_INVOKABLE bool setFavoriteForSelection(bool favorite);
    /// Create an album in the personal library, then add \a assetIds to it (if any).
    Q_INVOKABLE bool createAlbum(const QString &name, const QVariantList &assetIds = {});
    Q_INVOKABLE bool renameAlbum(qint64 albumId, const QString &name);
    Q_INVOKABLE bool deleteAlbum(qint64 albumId);
    Q_INVOKABLE bool addToAlbum(qint64 albumId, const QVariantList &assetIds);
    Q_INVOKABLE bool removeFromAlbum(qint64 albumId, const QVariantList &assetIds);
    /// Upload local files (paths or file:// URLs), into \a albumId when > 0.
    Q_INVOKABLE bool upload(const QVariantList &files, qint64 albumId = 0);

Q_SIGNALS:
    void stateChanged();
    void busyChanged();
    /// The server confirmed a favorite change.
    void favoriteChanged(qint64 assetId, bool favorite);
    void albumCreated(qint64 albumId, const QString &name);
    void albumRenamed(qint64 albumId, const QString &name);
    void albumDeleted(qint64 albumId);
    /// Something to tell the user (inline, passive). error: a failure.
    void message(const QString &text, bool error);

private:
    struct Pending {
        int op = 0;
        int total = 0; ///< operations of the group
        int done = 0;
        int failed = 0; ///< items that failed
        int succeeded = 0; ///< items that succeeded
        QString firstError;
        QString albumName;
        QList<qint64> addAfterCreate; ///< createAlbum: assets to add once it exists
        bool favorite = false;
    };

    QString refusal(int op) const;
    bool refuse(int op);
    QString zoneReason(int op, const QString &zone) const;
    std::optional<store::Zone> zoneInfo(const QString &zone) const;
    void track(quint64 opId, const std::shared_ptr<Pending> &group);
    void onFinished(quint64 id, int operation, bool ok, const QString &message, qint64 albumId, const QList<qint64> &assetIds, const QList<qint64> &failedIds);
    void finishGroup(const std::shared_ptr<Pending> &group);
    static QList<qint64> toIds(const QVariantList &list);
    QString albumNameOf(qint64 albumId) const;

    AppSettings *m_settings;
    PhotoModel *m_photos;
    AlbumsModel *m_albums;
    UploadQueue *m_uploads;
    std::shared_ptr<store::Library> m_library;
    QPointer<sync::Mutator> m_mutator;
    QPointer<sync::Uploader> m_uploader;
    QHash<quint64, std::shared_ptr<Pending>> m_pending;
    int m_busyRevision = 0;
    mutable QHash<QString, std::optional<store::Zone>> m_zones; ///< zone info by name, read once
};
