// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photoserror.h>
#include <icloud/photostypes.h>
#include <icloud/photoswrite.h>

#include <QObject>
#include <QPointer>
#include <QUrl>

#include <functional>
#include <memory>
#include <optional>

namespace icloud
{

class Session;

/**
 * Read-only client for the iCloud Photos CloudKit container
 * (com.apple.photos.cloud) on top of an authenticated Session.
 *
 * Every call is asynchronous: the callback runs later on the client's thread,
 * exactly once, unless \a context was destroyed in the meantime (pass nullptr
 * for no context). Results are typed (photostypes.h); raw CloudKit JSON only
 * leaves through setExchangeHook().
 *
 * Requests go through a small queue: at most maxConcurrent() at once. 429/503
 * answers and THROTTLED / TRY_AGAIN_LATER / ZONE_BUSY errors pause the whole
 * queue (honouring Retry-After, else exponential backoff) and are retried;
 * network errors and other 5xx are retried a few times. A 401/421 (or the
 * Session's sessionExpired signal) fails everything with SessionExpired and
 * keeps failing new calls until reset().
 *
 * Threading: create and use the client on the Session's thread (normally the
 * GUI thread). All work there is non-blocking network I/O plus parsing one
 * page (at most 200 records) at a time.
 *
 * Writes (favorite, album edits) go through the same queue as records/modify
 * requests (see photoswrite.h for the bodies and the supported zones). A write
 * is never resent once it may have reached the server: a network error or a
 * 5xx answer fails it with OutcomeUnknown; only 429 and throttling codes are
 * retried. Per-record refusals inside a 200 answer become Conflict / NotFound /
 * PartialFailure / Rejected, with the parsed ModifyResult still delivered as
 * the value. Uploads use a different service: see PhotosUploader.
 */
class PhotosClient : public QObject
{
    Q_OBJECT
public:
    template<typename T>
    using Callback = std::function<void(const PhotosResult<T> &)>;

    /// Raw view of one exchange, for debugging and fixture capture.
    struct Exchange {
        QString operation; ///< e.g. "records/query", "changes/zone"
        QString recordType; ///< query recordType, if any
        PhotosDatabase database = PhotosDatabase::Private;
        QByteArray method;
        QUrl url; ///< includes the client query parameters; treat as secret
        QByteArray requestBody;
        int status = 0; ///< 0 when no response arrived
        QByteArray responseBody;
        qint64 elapsedMs = 0;
        int attempt = 1;
    };
    using ExchangeHook = std::function<void(const Exchange &)>;

    struct RetryPolicy {
        int maxRetries = 4; ///< for 429/503/throttling
        int maxNetworkRetries = 2; ///< for network errors and other 5xx
        int baseDelayMs = 1000; ///< first backoff; doubles each retry
        int maxDelayMs = 60000; ///< cap, also for Retry-After
    };

    explicit PhotosClient(Session *session, QObject *parent = nullptr);
    ~PhotosClient() override;

    Session *session() const;

    /// Records per asset query page, as pairs (default and maximum 100: resultsLimit = 2 x pageSize).
    void setPageSize(int pairs);
    int pageSize() const;
    void setMaxConcurrent(int requests);
    int maxConcurrent() const;
    void setRetryPolicy(const RetryPolicy &policy);
    RetryPolicy retryPolicy() const;
    void setExchangeHook(ExchangeHook hook);

    /// Fail every queued and in-flight request with Cancelled (callbacks run asynchronously).
    void cancelAll();
    /// Clear the "session expired" stop so requests are sent again (after a new sign-in).
    void reset();
    bool isStopped() const;

    /// Statistics accumulated over every response parsed so far.
    ParseStats stats() const;
    void resetStats();

    /// Base URL of a database: <ckdatabasews>/database/1/com.apple.photos.cloud/production/<private|shared>.
    QUrl databaseUrl(PhotosDatabase database) const;

    // --- Reads ------------------------------------------------------------

    /// zones/list of one database.
    void listZones(PhotosDatabase database, QObject *context, Callback<QList<PhotoZone>> callback);
    /// zones/list of the private and the shared database. A shared-database
    /// failure is tolerated (logged); the private one is required. Zones that
    /// are deleted or only carry an error are dropped. Remembers which database
    /// serves each zone (see zoneId()).
    void discoverZones(QObject *context, Callback<QList<PhotoZone>> callback);
    /// The ZoneId of a zone seen by discoverZones(), or a private-database id.
    ZoneId zoneId(const QString &zoneName) const;

    /// records/query CheckIndexingState (one attempt; the caller decides about retries).
    void checkIndexingState(const ZoneId &zone, QObject *context, Callback<IndexingState> callback);

    /// One page of an asset list: startRank paging, ASCENDING, resultsLimit 2 x pageSize.
    void queryAssets(const ZoneId &zone, const AssetList &list, int startRank, QObject *context, Callback<AssetPage> callback);
    /// The same with an explicit direction. Descending pages start at \a startRank
    /// and go down (rank 0 is the oldest); AssetPage::nextRank() follows the direction.
    void queryAssets(const ZoneId &zone, const AssetList &list, int startRank, QueryDirection direction, QObject *context, Callback<AssetPage> callback);

    /// HyperionIndexCountLookup for several index count ids in one batch request.
    void countAssets(const ZoneId &zone, const QStringList &countIds, QObject *context, Callback<CountResult> callback);

    /// Every album and folder (CPLAlbumByPositionLive, all pages, then each
    /// folder's children), root folders and deleted albums dropped.
    void listAlbums(const ZoneId &zone, QObject *context, Callback<QList<AlbumRecord>> callback);

    /// One page of changes/zone since \a syncToken (empty = from the start).
    /// SyncTokenExpired when the token is refused.
    void fetchChanges(const ZoneId &zone, const QString &syncToken, QObject *context, Callback<ZoneChanges> callback);

    /// records/lookup by record name (asset and/or master names), with the desired keys of asset queries.
    void lookup(const ZoneId &zone, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback);
    /// records/lookup without desiredKeys: every field. For albums and container
    /// relations (LookupResult::albums / relations), e.g. to refresh a change tag.
    void lookupRecords(const ZoneId &zone, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback);

    /// Whether the last discoverZones() got the shared database's zone list
    /// (when it did not, zones missing from its answer may still exist).
    bool sharedDatabaseListed() const;

    // --- Shared albums ----------------------------------------------------
    //
    // CloudKit shared albums are "SharedCollection-<uuid>" zones (discoverZones
    // lists them, PhotoZone::kind SharedAlbum); their photos are read with the
    // same queries as any zone, and their name comes from the zone's share record.

    /// records/lookup of the zone's "cloudkit.zoneshare" record (its title).
    void fetchZoneShare(const ZoneId &zone, QObject *context, Callback<ZoneShare> callback);

    // Legacy shared streams (the "sharedstreams" webservice), read-only, as in
    // pyicloud services/photos/shared_streams.py. Same queue, throttling and
    // session-expiry handling as the CloudKit calls. Exchanges reach the hook
    // with operation "sharedstreams/<endpoint>". The asset answer's shape is
    // unconfirmed (see querySharedStreamAssets).

    /// <sharedstreams>/<dsid>/sharedstreams/webgetalbumslist, invalid when the
    /// sign-in offered no "sharedstreams" webservice.
    QUrl sharedStreamsUrl() const;
    /// The shared stream albums. ServiceUnavailable (nothing sent) without the webservice.
    void listSharedStreams(QObject *context, Callback<SharedStreamList> callback);
    /// <albumlocation>webgetassetcount.
    void countSharedStreamAssets(const SharedStreamAlbum &album, QObject *context, Callback<qint64> callback);
    /// <albumlocation>webgetassets for items [offset, offset + count), parsed as
    /// CloudKit asset/master records (zone name "SharedStream-<guid>").
    void querySharedStreamAssets(const SharedStreamAlbum &album, int offset, int count, QObject *context, Callback<AssetPage> callback);
    /// "SharedStream-": the zone name prefix of a legacy shared stream ("SharedStream-<guid>").
    static QString sharedStreamZonePrefix();
    /// A stream from the last listSharedStreams() answer.
    std::optional<SharedStreamAlbum> sharedStream(const QString &guid) const;
    // lookup() on a "SharedStream-<guid>" zone reads the stream's webgetassets
    // pages until every record name was seen (listing the streams first if this
    // client has not): its answers carry fresh download URLs. Names not found
    // come back in LookupResult::notFound.

    // --- Writes (records/modify) ------------------------------------------
    //
    // Each callback gets the parsed answer as its value even when the error is
    // set (e.g. Conflict, PartialFailure), so callers can see which records
    // were saved. Unsupported and InvalidInput fail without sending anything.

    /// Set or clear isFavorite. \a changeTag: the asset record's current tag.
    void setFavorite(const ZoneId &zone, const QString &assetRecordName, const QString &changeTag, bool favorite, QObject *context, Callback<ModifyResult> callback);
    /// Create a top-level album; the server assigns its record name (ModifyResult::albums).
    void createAlbum(const ZoneId &zone, const QString &name, QObject *context, Callback<ModifyResult> callback);
    void renameAlbum(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, const QString &name, QObject *context, Callback<ModifyResult> callback);
    /// Mark the album deleted (isDeleted = 1). Its photos stay in the library.
    void deleteAlbum(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, QObject *context, Callback<ModifyResult> callback);
    /// Create "<asset>-IN-<album>" relations, at most maxBatch() per call. A
    /// relation that already exists comes back CONFLICT (inferred).
    void addToAlbum(const ZoneId &zone, const QString &albumRecordName, const QStringList &assetRecordNames, QObject *context, Callback<ModifyResult> callback);
    /// forceDelete relation records by name (store::AlbumMember::relationRecordName), at most maxBatch().
    void removeFromAlbum(const ZoneId &zone, const QStringList &relationRecordNames, QObject *context, Callback<ModifyResult> callback);
    /// Most records one write call accepts.
    static int maxBatch();

    /// The smart albums of a zone kind (Shared Libraries offer only Favorites).
    static QList<SmartAlbumKind> smartAlbums(PhotosZoneKind kind);

Q_SIGNALS:
    /// The session is no longer valid; every request failed with SessionExpired.
    void sessionExpired();
    /// The queue is paused for \a delayMs after a rate-limit answer.
    void throttled(int delayMs);

private:
    void lookupInSharedStream(const QString &guid, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback);
    void modify(const ZoneId &zone, const QJsonObject &body, const QString &label, QObject *context, Callback<ModifyResult> callback);
    bool refuse(WriteOp op, const ZoneId &zone, QObject *context, const Callback<ModifyResult> &callback);

    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace icloud
