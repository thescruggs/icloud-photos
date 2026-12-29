// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

/// Plain value types produced by icloud::PhotosClient. They describe what the
/// iCloud Photos CloudKit container (com.apple.photos.cloud) returns, with the
/// CloudKit JSON already decoded. Copyable and safe to pass between threads.
namespace icloud
{

/// The two CloudKit databases of the photos container.
enum class PhotosDatabase {
    Private, ///< .../production/private: your library, and a Shared Library you own
    Shared, ///< .../production/shared: Shared Libraries and shared albums you joined
};

/// What a zone holds, guessed from its name.
enum class PhotosZoneKind {
    Primary, ///< "PrimarySync" (or a moved "PrimarySync<N>"): the personal library
    SharedLibrary, ///< "SharedSync-<uuid>": an iCloud Shared Library
    SharedAlbum, ///< "SharedCollection-<uuid>": a CloudKit shared album
    Other, ///< anything else (listed, not synced)
};

/// A CloudKit zone id plus the database that serves it.
struct ZoneId {
    PhotosDatabase database = PhotosDatabase::Private;
    QString zoneName;
    QString ownerRecordName; ///< optional; queries work without it
    QString zoneType = QStringLiteral("REGULAR_CUSTOM_ZONE");

    static ZoneId primary()
    {
        ZoneId z;
        z.zoneName = QStringLiteral("PrimarySync");
        return z;
    }
    bool isValid() const
    {
        return !zoneName.isEmpty();
    }
    friend bool operator==(const ZoneId &a, const ZoneId &b)
    {
        return a.database == b.database && a.zoneName == b.zoneName;
    }
};

/// One entry of zones/list.
struct PhotoZone {
    ZoneId id;
    PhotosZoneKind kind = PhotosZoneKind::Other;
    QString syncToken; ///< per-zone token when zones/list gives one
    bool deleted = false;
    QString serverErrorCode; ///< set when the entry only carried an error

    static PhotosZoneKind kindForName(const QString &zoneName);
};

/// CheckIndexingState result.
struct IndexingState {
    QString state; ///< "FINISHED", "RUNNING", "FAILED", ... (empty if absent)
    int progress = -1; ///< 0-100 when given
    QString error; ///< the record's error field, if any
    QString syncToken; ///< syncToken of the query response

    bool isFinished() const
    {
        return state == QLatin1String("FINISHED");
    }
};

/// Which rendition a resource field set describes (the "res<Prefix>Res" fields).
enum class VersionKind {
    Thumb, ///< resJPEGThumb
    Medium, ///< resJPEGMed
    Large, ///< resJPEGLarge
    Full, ///< resJPEGFull (edited full-size JPEG; on the asset record when adjusted)
    Original, ///< resOriginal
    OriginalAlt, ///< resOriginalAlt (e.g. the JPEG of a RAW+JPEG pair)
    LiveVideo, ///< resOriginalVidCompl (paired video of a Live Photo)
    VideoSmall, ///< resVidSmall
    VideoMedium, ///< resVidMed
    VideoFull, ///< resVidFull
    Sidecar, ///< resSidecar
    Unknown, ///< a res*Res field this client does not know; see ResourceVersion::prefix
};

/// One rendition of a photo, from the asset or the master record.
struct ResourceVersion {
    VersionKind kind = VersionKind::Unknown;
    QString prefix; ///< field prefix, e.g. "resJPEGThumb"
    bool onAssetRecord = false; ///< true for renditions carried by CPLAsset (edits)
    QString fileType; ///< UTI from <prefix>FileType
    int width = 0;
    int height = 0;
    qint64 size = 0; ///< from <prefix>Res.size
    QString fileChecksum; ///< from <prefix>Res.fileChecksum
    QString fingerprint; ///< from <prefix>Fingerprint
    QUrl downloadUrl; ///< pre-signed CDN URL from <prefix>Res.downloadURL; expires

    /// The checksum that identifies the content: fileChecksum, else fingerprint.
    QString checksum() const
    {
        return fileChecksum.isEmpty() ? fingerprint : fileChecksum;
    }
};

enum class PhotoMediaKind {
    Photo,
    Video,
    LivePhoto,
};

struct GeoLocation {
    double latitude = 0;
    double longitude = 0;
    std::optional<double> altitude;
};

/**
 * A library item: a CPLAsset record (the library entry) and the CPLMaster
 * record it points to (the file). Queries return both; a change feed may
 * deliver only one of them, see hasAsset/hasMaster.
 */
struct PhotoRecord {
    QString zoneName;
    bool hasAsset = false;
    bool hasMaster = false;

    // Identity
    QString assetRecordName;
    QString assetChangeTag;
    QString masterRecordName; ///< the master's own name, or the asset's masterRef
    QString masterChangeTag;
    /// Server modification time of each record (its "modified.timestamp", ms since
    /// the epoch; 0 when the answer did not carry it). Orders versions of a record.
    qint64 assetModifiedMs = 0;
    qint64 masterModifiedMs = 0;

    // From the master record
    QString filename; ///< decoded filenameEnc; empty when absent or undecodable
    QString itemType; ///< UTI of the original (itemType, else resOriginalFileType)
    int width = 0; ///< resOriginalWidth
    int height = 0; ///< resOriginalHeight
    int originalOrientation = 0;
    int dataClassType = -1;

    // From the asset record
    QDateTime assetDate; ///< UTC, invalid if absent
    QDateTime addedDate; ///< UTC
    QDateTime expungedDate; ///< dateExpunged, UTC
    int timeZoneOffset = 0; ///< seconds east of UTC of the capture time zone
    bool favorite = false;
    bool hidden = false;
    bool deleted = false; ///< isDeleted: in Recently Deleted
    bool expunged = false; ///< isExpunged
    qint64 durationMs = 0; ///< "duration" (milliseconds)
    qint64 livePhotoDurationMs = 0; ///< vidComplDurValue / vidComplDurScale
    bool adjusted = false; ///< edited: adjustmentType set or edited renditions present
    QString adjustmentType;
    QString caption; ///< decoded captionEnc
    std::optional<GeoLocation> location; ///< from locationEnc (binary plist) or locationLatitude/Longitude
    int assetSubtype = -1;
    int assetSubtypeV2 = -1; ///< 2 = Live Photo, 3 = screenshot (observed)
    QString burstId;
    int orientation = 0;

    // Derived
    PhotoMediaKind mediaKind = PhotoMediaKind::Photo;
    bool isScreenshot = false;
    bool isBurst = false;
    bool isPanorama = false; ///< never set yet: no confirmed field (see assetSubtype histograms)

    QList<ResourceVersion> resources;

    /// The rendition of a kind, preferring the asset record's copy when \a preferAsset.
    const ResourceVersion *resource(VersionKind kind, bool preferAsset = false) const;
    /// A rendition carried by one of the two records.
    const ResourceVersion *resourceOn(VersionKind kind, bool assetRecord) const;
};

/// albumType values (from the reference clients).
enum class AlbumType {
    Album = 0,
    Folder = 3,
    Smart = 6,
};

/// A CPLAlbum record (user album, folder, or server smart album).
struct AlbumRecord {
    QString zoneName;
    QString recordName;
    QString changeTag;
    QString name; ///< decoded albumNameEnc
    QString parentId; ///< parentId field; empty at the top level
    int albumType = 0; ///< see AlbumType
    qint64 position = 0;
    int sortAscending = 1;
    int sortType = 0;
    bool deleted = false; ///< isDeleted
    QDateTime modified; ///< recordModificationDate
    qint64 serverModifiedMs = 0; ///< the record's "modified.timestamp" (0 = not in the answer)

    bool isFolder() const
    {
        return albumType == int(AlbumType::Folder);
    }
    /// "----Root-Folder----" and "----Project-Root-Folder----".
    bool isRootFolder() const;
};

/// A CPLContainerRelation record: one asset's membership in one album.
struct RelationRecord {
    QString zoneName;
    QString recordName; ///< "<asset>-IN-<album>" for relations the web client creates
    QString changeTag;
    QString itemId; ///< asset record name
    QString containerId; ///< album record name
    qint64 position = 0;
    bool deleted = false; ///< isDeleted field
    bool isKeyAsset = false;
    qint64 serverModifiedMs = 0; ///< the record's "modified.timestamp" (0 = not in the answer)
};

/// A deleted record as reported by changes/zone. The type is usually unknown.
struct Tombstone {
    QString recordName;
    QString recordType; ///< empty when the server omits it
};

/// The smart (virtual) albums the web client offers; see PhotosClient::smartAlbums().
enum class SmartAlbumKind {
    Favorites,
    Videos,
    Screenshots,
    LivePhotos,
    Panoramas,
    SloMo,
    TimeLapse,
    Bursts,
    Hidden,
    RecentlyDeleted,
};

/// Which index a paged asset query walks.
struct AssetList {
    enum class Kind {
        All, ///< CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted
        AddedDate, ///< CPLAssetAndMasterByAddedDate
        Hidden, ///< CPLAssetAndMasterHiddenByAssetDate
        RecentlyDeleted, ///< CPLAssetAndMasterDeletedByExpungedDate
        SmartAlbum, ///< CPLAssetAndMasterInSmartAlbumByAssetDate + smartAlbum filter (or the burst stack index)
        Album, ///< CPLContainerRelationLiveByAssetDate + parentId filter
    };
    Kind kind = Kind::All;
    SmartAlbumKind smart = SmartAlbumKind::Favorites; ///< for SmartAlbum
    QString albumRecordName; ///< for Album

    static AssetList all()
    {
        return {};
    }
    static AssetList hidden()
    {
        AssetList l;
        l.kind = Kind::Hidden;
        return l;
    }
    static AssetList recentlyDeleted()
    {
        AssetList l;
        l.kind = Kind::RecentlyDeleted;
        return l;
    }
    static AssetList smartAlbum(SmartAlbumKind s);
    static AssetList album(const QString &albumRecordName)
    {
        AssetList l;
        l.kind = Kind::Album;
        l.albumRecordName = albumRecordName;
        return l;
    }

    /// The CloudKit recordType of the list query.
    QString recordType() const;
    /// The HyperionIndexCountLookup indexCountID that counts this list.
    QString countId() const;
    /// Short name for logs ("all", "album:<name>", ...); never contains record names.
    QString describe() const;
};

/// Why a record was skipped, and what the parser did not recognise.
struct ParseStats {
    int recordsSeen = 0;
    int photosParsed = 0; ///< asset/master records turned into PhotoRecords
    int albumsParsed = 0;
    int relationsParsed = 0;
    int tombstones = 0;
    int skipped = 0;
    QMap<QString, int> skipReasons; ///< reason -> count
    QMap<QString, int> otherRecordTypes; ///< record types that were ignored -> count
    QMap<QString, int> unknownFields; ///< "CPLAsset.fieldName" -> count
    QMap<QString, int> unknownResourcePrefixes; ///< "resFooRes" prefixes -> count
    QMap<QString, int> assetSubtypes; ///< "assetSubtype=X assetSubtypeV2=Y" -> count
    int locationsDecoded = 0;
    int locationsUndecodable = 0;
    QMap<QString, int> locationKeys; ///< keys seen inside decoded locationEnc plists
    /// Per asset record: how its location decoded (PhotosParser::LocationDecode::outcome,
    /// or "no location field"). Counts and shapes only, never coordinates.
    QMap<QString, int> locationOutcomes;
    /// Per paired asset+master: "<media kind> <itemType> assetSubtype=X assetSubtypeV2=Y".
    QMap<QString, int> kindSubtypes;
    int filenamesUndecodable = 0;

    void skip(const QString &reason)
    {
        ++skipped;
        ++skipReasons[reason];
    }
    void merge(const ParseStats &other);
};

/// Paging direction of an asset list query (the "direction" filter).
enum class QueryDirection {
    Ascending, ///< startRank counts up from the oldest (rank 0)
    /// startRank counts down: a page at rank r holds ranks r, r-1, ... newest
    /// first (pyicloud services/photos/service.py PhotoAlbum.photos for All Photos).
    Descending,
};

/// One page of an asset list query.
struct AssetPage {
    QList<PhotoRecord> photos; ///< one per CPLAsset that had its master, in response order
    QList<RelationRecord> relations; ///< container relations, if the server sent any
    int assetRecords = 0; ///< CPLAsset records in the page (skipped ones included): advances startRank
    int startRank = 0;
    QString syncToken;
    QString continuationMarker;
    ParseStats stats;
    QueryDirection direction = QueryDirection::Ascending;

    /// startRank of the following page (may be negative when descending past rank 0).
    int nextRank() const
    {
        return direction == QueryDirection::Descending ? startRank - assetRecords : startRank + assetRecords;
    }
    /// A page without asset records ends the listing (as does reaching rank 0 when descending).
    bool isLast() const
    {
        return assetRecords == 0 || (direction == QueryDirection::Descending && nextRank() < 0);
    }
};

/// One page of changes/zone.
struct ZoneChanges {
    ZoneId zone;
    QString syncToken; ///< token to store after applying this page
    bool moreComing = false;
    /// Asset+master pairs found in the page, then asset-only and master-only records.
    QList<PhotoRecord> photos;
    QList<AlbumRecord> albums;
    QList<RelationRecord> relations;
    QList<Tombstone> tombstones;
    ParseStats stats;
};

/// records/lookup result.
struct LookupResult {
    QList<PhotoRecord> photos; ///< paired when both records were asked for, else single-record
    QList<AlbumRecord> albums;
    QList<RelationRecord> relations; ///< CPLContainerRelation records that were asked for
    QStringList notFound; ///< record names the server answered NOT_FOUND for
    ParseStats stats;
};

/// Counts by indexCountID.
using CountResult = QHash<QString, qint64>;

/// The share record of a CloudKit shared album zone (records/lookup of
/// "cloudkit.zoneshare"; pyicloud services/photos/service.py:101, 1233-1251).
struct ZoneShare {
    bool found = false; ///< the server returned the record (not NOT_FOUND)
    QString title; ///< "cloudkit.title" STRING field; empty when absent
    QString recordType; ///< "cloudkit.share" in the reference tests
    QStringList fieldNames; ///< every field the record carried (for wire-format reports)
};

/**
 * One album of the legacy shared streams service ("sharedstreams" webservice,
 * POST <url>/<dsid>/sharedstreams/webgetalbumslist). Field names from pyicloud
 * services/photos/shared_streams.py:72-86; the response shape there comes from
 * hand-written tests, not captures.
 */
struct SharedStreamAlbum {
    QString guid; ///< "albumguid"
    QString ctag; ///< "albumctag": changes when the album changes (inferred from the name)
    QString name; ///< attributes.name
    QString ownerDsid; ///< "ownerdsid"
    QString sharingType; ///< "sharingtype", e.g. "owned"
    QUrl location; ///< "albumlocation": base URL of the album's webgetassets / webgetassetcount
    QString publicUrl; ///< "publicurl" (optional)
    QDateTime created; ///< attributes.creationDate (ms since the epoch, as a string)
    bool allowContributions = false; ///< attributes.allowcontributions
    bool isPublic = false; ///< attributes.ispublic
    bool webUploadSupported = false; ///< "iswebuploadsupported"
};

/// webgetalbumslist answer: the albums that parsed, plus what did not.
struct SharedStreamList {
    QList<SharedStreamAlbum> albums;
    int malformed = 0; ///< entries without a guid or a usable album location
    QMap<QString, int> unknownFields; ///< album keys this client does not read -> count
};

} // namespace icloud

Q_DECLARE_METATYPE(icloud::PhotoRecord)
