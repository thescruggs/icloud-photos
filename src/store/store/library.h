// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/database.h>
#include <store/types.h>

#include <QHash>
#include <QMutex>

#include <functional>
#include <memory>
#include <optional>

namespace store
{

/**
 * The local index of the iCloud Photos library: zones, assets with their
 * resources, albums and membership, and the read queries a virtualised grid
 * needs.
 *
 * Threading: see Database. Every method may be called from any thread; each
 * thread uses its own connection. Reads return plain values. Writes take the
 * calling thread's Transaction (writeTransaction() groups several).
 *
 * Errors are logged (category nimbus.store) and reported through return
 * values: false, -1, nullopt or an empty list.
 */
class Library
{
    struct PrivateTag {
    };

public:
    /// Open or create the library file. Empty path = defaultPath().
    static std::shared_ptr<Library> open(const QString &path = {}, QString *error = nullptr);
    /// QStandardPaths::AppDataLocation + "/library.sqlite"
    static QString defaultPath();
    /// The schema (exposed for tests and tools).
    static Schema schema();

    Library(PrivateTag, std::shared_ptr<Database> db);
    Library(const Library &) = delete;
    Library &operator=(const Library &) = delete;

    std::shared_ptr<Database> database() const;

    /// Run fn inside one write transaction on the calling thread; commits when
    /// fn returns true, rolls back otherwise. Use it to apply a page of
    /// changes together with the zone's new sync token.
    bool writeTransaction(const std::function<bool()> &fn);

    // --- Zones ------------------------------------------------------------

    /// Insert or update name, kind, scope and owner. The sync token is not touched.
    bool upsertZone(const Zone &zone);
    std::optional<Zone> zone(const QString &name) const;
    QList<Zone> zones() const;
    bool setZoneSyncState(const QString &name, const QString &syncToken, const QDateTime &lastSync);
    /// Remove a zone with all its assets, resources, albums and membership.
    bool deleteZone(const QString &name);

    // --- Assets -----------------------------------------------------------

    struct UpsertResult {
        bool ok = false;
        int written = 0; ///< rows inserted or updated
        QStringList unmatched; ///< MasterOnly: master record names with no asset row yet
    };

    /**
     * Insert or update assets keyed by (zone, recordName) with their resources,
     * in one transaction. Zones are created on first use. Local state is kept.
     *
     * part says which record(s) the values came from:
     * - AssetAndMaster: all fields; the asset's resources are replaced.
     * - AssetOnly: asset-record fields only (dates, favorite, hidden, deleted,
     *   flags, caption, location, adjusted, duration, master record name);
     *   resources owned by the asset record (Edited, EditedVideo) are replaced.
     *   A new row is created if needed.
     * - MasterOnly: master fields only (filename, item type, media kind,
     *   dimensions, size, checksum, master change tag) and master-owned
     *   resources, applied to every row with that masterRecordName in the
     *   zone; recordName is ignored. Masters with no row are returned in
     *   unmatched (apply them after their assets arrive).
     */
    UpsertResult upsertAssets(const QList<Asset> &assets, RecordPart part = RecordPart::AssetAndMaster);
    /// Delete assets by asset record name; resources and membership cascade. Returns rows deleted or -1.
    int deleteAssets(const QString &zone, const QStringList &recordNames);
    /// Delete assets by master record name. Returns rows deleted or -1.
    int deleteAssetsByMaster(const QString &zone, const QStringList &masterRecordNames);

    std::optional<Asset> asset(qint64 id) const;
    std::optional<Asset> asset(const QString &zone, const QString &recordName) const;
    /// Local id of an asset, 0 if unknown.
    qint64 assetId(const QString &zone, const QString &recordName) const;
    /// Every asset record name of a zone (hidden and deleted included), unordered. One query.
    QStringList assetRecordNames(const QString &zone) const;
    /// Whether the zone has any asset row.
    bool hasAssets(const QString &zone) const;
    /// The rendition to show for \a kind (see Asset::displayResource) with the
    /// zone and record names needed to cache or fetch it, in one query.
    /// nullopt when the asset is unknown or has neither rendition.
    std::optional<ResourceRef> displayResource(qint64 assetId, ResourceKind kind = ResourceKind::Thumbnail) const;

    /// Set the favorite flag; a non-empty newChangeTag replaces the asset change tag
    /// (pass the one the server returned after the write).
    bool setFavorite(qint64 assetId, bool favorite, const QString &newChangeTag = {});
    bool setLocalFile(qint64 assetId, const LocalFile &local);
    /// Refresh one resource's download URL hint.
    bool setResourceUrl(qint64 assetId, ResourceKind kind, const QUrl &url, const QDateTime &fetchedAt);
    /// Stat every downloaded file and flip Downloaded <-> Missing. Returns rows changed or -1.
    /// Touches the disk once per downloaded asset: run it on a worker thread.
    int verifyLocalFiles();

    // --- Client state (meta) ---------------------------------------------

    /// Free-form key/value state of clients of the store (e.g. the sync
    /// engine). The store itself uses the key "local_tz"; prefix client keys
    /// with the client's name (e.g. "sync.").
    std::optional<QString> meta(const QString &key) const;
    bool setMeta(const QString &key, const QString &value);
    bool removeMeta(const QString &key);

    // --- Full-index bookkeeping (for sync::SyncEngine) ------------------

    /// The resume point of an interrupted full index of a zone, or nullopt.
    std::optional<IndexProgress> indexProgress(const QString &zone) const;
    /// Store the resume point (creates the zone if needed).
    bool setIndexProgress(const QString &zone, const IndexProgress &progress);
    bool clearIndexProgress(const QString &zone);
    /// Remember asset record names the server returned during a re-index.
    bool markSeen(const QString &zone, const QStringList &recordNames);
    bool clearSeen(const QString &zone);
    /// Asset record names stored for the zone that were not marked seen. One query.
    QStringList unseenAssetRecordNames(const QString &zone) const;

    // --- Albums -----------------------------------------------------------

    /// Insert or update albums keyed by (zone, recordName). Zones are created on first use.
    bool upsertAlbums(const QList<Album> &albums);
    /// Delete albums (membership cascades). Returns rows deleted or -1.
    int deleteAlbums(const QString &zone, const QStringList &recordNames);
    /// Albums of a zone (all zones if empty), ordered by parent, position, name, with itemCount.
    QList<Album> albums(const QString &zone = {}) const;
    /// Albums (any kind, every zone) that contain the asset, by name. One query.
    QList<Album> albumsContaining(qint64 assetId) const;
    std::optional<Album> album(qint64 id) const;
    std::optional<Album> album(const QString &zone, const QString &recordName) const;

    struct MembershipResult {
        bool ok = false;
        int written = 0;
        QList<AlbumMember> unresolved; ///< members whose asset is not in the store (yet)
    };
    /// Replace the album's membership with members.
    MembershipResult setAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members);
    /// Add or reposition members.
    MembershipResult addAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members);
    /// The stored members of an album (asset zone, record name, position and
    /// relation record name), in album order. Empty if the album is unknown.
    QList<AlbumMember> albumMembers(const QString &zone, const QString &albumRecordName) const;
    /// Remove members by asset key. Returns rows deleted or -1.
    int removeAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AssetKey> &assets);

    // --- Local edit journal (for sync::Mutator and sync::SyncEngine) ------

    /**
     * Server-confirmed edits made by this process (favorite, album edits,
     * membership), kept in memory for an hour. A writer that fetched records
     * before an edit was confirmed replays the edits noted since its request
     * (localEditsSince(sequence taken before the request)) after storing what
     * it fetched, so an older server answer never overwrites a newer write.
     * Thread-safe; never touches SQLite.
     */
    quint64 localEditSequence() const;
    /// Note an edit the server confirmed; returns its sequence number.
    quint64 noteLocalEdit(LocalEdit edit);
    /// Edits noted after \a seq (of \a zone, or of every zone when empty), oldest first.
    QList<LocalEdit> localEditsSince(quint64 seq, const QString &zone = {}) const;

    // --- Views (virtualised grid) -----------------------------------------

    /// Number of assets in the view, or -1.
    int count(const View &view) const;
    /// Assets [offset, offset + limit) of the view, in view order, with resources.
    QList<Asset> page(const View &view, int offset, int limit) const;
    /// Local ids [offset, offset + limit) of the view, in view order (cheap).
    QList<qint64> pageIds(const View &view, int offset, int limit) const;
    /// Month sections of a ByDate view, newest first; empty for Manual order.
    QList<MonthSection> sections(const View &view) const;
    /// Index of an asset in the view, -1 if it is not in it.
    int indexOf(const View &view, qint64 assetId) const;

    enum class ViewQuery {
        Count,
        Page,
        Sections,
        IndexOf,
    };
    /// EXPLAIN QUERY PLAN detail lines of the SQL a view query runs (for tests).
    QStringList queryPlan(const View &view, ViewQuery query) const;

private:
    qint64 zoneIdFor(const QString &name, bool create) const;
    void forgetZones() const;
    QString viewFrom(const View &view, bool *ok) const;
    QString viewOrder(const View &view) const;
    bool recomputeMonthKeysIfTimeZoneChanged();
    QList<Asset> loadAssets(const QString &where, const QList<qint64> &ids) const;
    MembershipResult writeMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members, bool replace);

    std::shared_ptr<Database> m_db;
    mutable QMutex m_zoneMutex;
    mutable QHash<QString, qint64> m_zoneIds;
    mutable QMutex m_editMutex;
    quint64 m_editSeq = 0;
    QList<LocalEdit> m_edits;
};

} // namespace store
