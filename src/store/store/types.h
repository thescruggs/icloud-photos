// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDateTime>
#include <QFlags>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

/// Plain value types of the local store. They mirror what the iCloud Photos
/// CloudKit records carry but do not depend on the icloud library; the sync
/// layer maps records onto them. All values are copyable and safe to pass
/// between threads.
namespace store
{

/// Kind of a library zone.
enum class ZoneKind : int {
    Private = 0, ///< the personal library, zone "PrimarySync"
    SharedLibrary = 1, ///< an iCloud Shared Library, zone "SharedSync-<uuid>"
    SharedStream = 2, ///< a shared album (shared streams service), one pseudo-zone per album
};

/// Which CloudKit database serves a zone. Values are stored in the database: never renumber.
enum class ZoneScope : int {
    Private = 0, ///< .../production/private: your library, and a Shared Library you own
    Shared = 1, ///< .../production/shared: Shared Libraries and shared albums you joined
};

/// One zone of the library. Every asset and album belongs to exactly one zone.
struct Zone {
    qint64 id = 0; ///< local id, assigned by the store
    QString name; ///< CloudKit zone name, unique
    ZoneKind kind = ZoneKind::Private;
    QString owner; ///< CloudKit zone owner record name, optional
    QString syncToken; ///< opaque change token, empty before the first full sync
    QDateTime lastSync; ///< when syncToken was last stored, UTC
    ZoneScope scope = ZoneScope::Private; ///< the database to ask about this zone's records

    /// Guess the kind from a CloudKit zone name ("SharedSync-..." is a Shared Library).
    static ZoneKind kindForName(const QString &zoneName);
};

enum class MediaKind : int {
    Photo = 0,
    Video = 1,
    LivePhoto = 2,
};

enum class AssetFlag : int {
    NoFlags = 0,
    Screenshot = 1 << 0,
    Panorama = 1 << 1,
    Burst = 1 << 2,
    SloMo = 1 << 3,
    TimeLapse = 1 << 4,
    Portrait = 1 << 5,
};
Q_DECLARE_FLAGS(AssetFlags, AssetFlag)

/// The renditions iCloud keeps for an asset. Values are stored in the database: never renumber.
enum class ResourceKind : int {
    Thumbnail = 0, ///< small JPEG (resJPEGThumbRes)
    Medium = 1, ///< medium JPEG (resJPEGMedRes)
    Original = 2, ///< the original file: photo, or the video itself (resOriginalRes)
    Edited = 3, ///< full-size edited rendition (resJPEGFullRes), only when adjusted
    VideoSmall = 4, ///< small video transcode (resVidSmallRes)
    VideoMedium = 5, ///< medium video transcode (resVidMedRes)
    LiveVideo = 6, ///< the paired video of a Live Photo (resOriginalVidComplRes)
    EditedVideo = 7, ///< edited full-size video rendition (resVidFullRes), only when adjusted
    EditedThumbnail = 8, ///< the asset record's small JPEG of the edit (resJPEGThumbRes on CPLAsset)
    EditedMedium = 9, ///< the asset record's medium JPEG of the edit (resJPEGMedRes on CPLAsset)
    Large = 10, ///< large JPEG (resJPEGLargeRes), when the master has one
    OriginalAlt = 11, ///< alternate original, e.g. the JPEG of a RAW+JPEG pair (resOriginalAltRes)
    Sidecar = 12, ///< sidecar file (resSidecarRes), e.g. an XMP
};

/// The highest ResourceKind value (for validating stored or parsed values).
constexpr ResourceKind LastResourceKind = ResourceKind::Sidecar;

/// Which CloudKit record a field or resource comes from (see Library::upsertAssets).
enum class RecordPart : int {
    AssetAndMaster = 0, ///< both records were fetched together (initial paging)
    AssetOnly = 1, ///< only the asset record (library entry) changed
    MasterOnly = 2, ///< only the master record (the file) changed
};

/// Edited renditions live on the asset record; every other resource on the master.
constexpr RecordPart resourceOwner(ResourceKind kind)
{
    switch (kind) {
    case ResourceKind::Edited:
    case ResourceKind::EditedVideo:
    case ResourceKind::EditedThumbnail:
    case ResourceKind::EditedMedium:
        return RecordPart::AssetOnly;
    default:
        return RecordPart::MasterOnly;
    }
}

/// The edited rendition that replaces \a kind on screen when the asset has
/// one (Thumbnail -> EditedThumbnail, Medium -> EditedMedium), else \a kind.
constexpr ResourceKind editedDisplayKind(ResourceKind kind)
{
    switch (kind) {
    case ResourceKind::Thumbnail:
        return ResourceKind::EditedThumbnail;
    case ResourceKind::Medium:
        return ResourceKind::EditedMedium;
    default:
        return kind;
    }
}

/// One rendition of an asset. The URL expires after a while: it is a hint
/// only, re-fetch it from the server when a download fails or it is old.
struct Resource {
    ResourceKind kind = ResourceKind::Thumbnail;
    QString fileType; ///< UTI, e.g. "public.jpeg", "public.heic", "com.apple.quicktime-movie"
    int width = 0;
    int height = 0;
    qint64 size = 0; ///< bytes
    QString checksum; ///< iCloud file checksum (opaque, changes when the content changes)
    QUrl url; ///< download URL hint, may have expired
    QDateTime urlFetchedAt; ///< when url was obtained, UTC

    friend bool operator==(const Resource &, const Resource &) = default;
};

struct Location {
    double latitude = 0;
    double longitude = 0;
    std::optional<double> altitude;

    friend bool operator==(const Location &, const Location &) = default;
};

/// Whether the original has been downloaded to disk.
enum class DownloadState : int {
    NotDownloaded = 0,
    Downloaded = 1,
    Missing = 2, ///< was downloaded, but the file is gone (see Library::verifyLocalFiles)
};

/// Local (client-only) state of an asset. Never overwritten by upsertAssets.
struct LocalFile {
    DownloadState state = DownloadState::NotDownloaded;
    QString path; ///< absolute path of the downloaded file
    QString checksum; ///< checksum of the resource that was downloaded
    QDateTime downloadedAt; ///< UTC

    friend bool operator==(const LocalFile &, const LocalFile &) = default;
};

/// Key of an asset row: (zone name, asset record name).
struct AssetKey {
    QString zone;
    QString recordName;

    friend bool operator==(const AssetKey &, const AssetKey &) = default;
};

/// One library item: the asset record (library entry) and its master record
/// (the file), denormalised. Both record names and change tags are kept,
/// because writes need the asset record's name and change tag.
struct Asset {
    qint64 id = 0; ///< local id, assigned by the store, stable for the life of the row

    // Identity
    QString zone; ///< zone name, e.g. "PrimarySync"
    QString recordName; ///< asset record name (CPLAsset)
    QString changeTag; ///< asset record change tag
    QString masterRecordName; ///< master record name (CPLMaster)
    QString masterChangeTag; ///< master record change tag

    // From the master record
    QString filename;
    QString itemType; ///< UTI of the original
    MediaKind mediaKind = MediaKind::Photo;
    int width = 0;
    int height = 0;
    qint64 fileSize = 0; ///< original file size in bytes
    QString fileChecksum; ///< original file checksum

    // From the asset record
    AssetFlags flags;
    QDateTime assetDate; ///< capture date, UTC; orders the timeline
    QDateTime addedDate; ///< when added to the library, UTC
    QDateTime trashedDate; ///< when moved to Recently Deleted, UTC
    qint64 durationMs = 0; ///< video duration
    bool favorite = false;
    bool hidden = false;
    bool deleted = false; ///< in Recently Deleted
    bool adjusted = false; ///< has an edited rendition
    QString caption;
    std::optional<Location> location;

    /// Resources of both records. Filled by reads (asset(), page()).
    QList<Resource> resources;

    /// Client-only state, filled by reads, ignored by upsertAssets.
    LocalFile local;

    AssetKey key() const
    {
        return {zone, recordName};
    }
    /// The resource of a kind, or nullptr.
    const Resource *resource(ResourceKind kind) const;
    /// What the grid or viewer shows for \a kind (Thumbnail, Medium): the
    /// edited rendition when the asset has one, else the master's; nullptr if neither.
    const Resource *displayResource(ResourceKind kind) const;
    /// True when the downloaded file no longer matches the server's original.
    bool isLocalStale() const;
};

enum class AlbumKind : int {
    Album = 0, ///< a user album
    Folder = 1, ///< a folder of albums
    Smart = 2, ///< a smart album (see SmartAlbum); membership is a View, not stored
    SharedAlbum = 3, ///< a shared album (shared streams)
};

enum class SmartAlbum : int {
    NotSmart = 0,
    Favorites = 1,
    Videos = 2,
    Screenshots = 3,
    LivePhotos = 4,
    RecentlyDeleted = 5,
    Hidden = 6,
    Panoramas = 7,
    Bursts = 8,
    SloMo = 9,
    TimeLapse = 10,
    Portrait = 11,
};

struct Album {
    qint64 id = 0; ///< local id, assigned by the store
    QString zone;
    QString recordName;
    QString changeTag;
    QString name;
    QString parentRecordName; ///< folder this album is in, empty at the top level
    AlbumKind kind = AlbumKind::Album;
    SmartAlbum smart = SmartAlbum::NotSmart;
    qint64 position = 0; ///< sort position among siblings
    int itemCount = 0; ///< visible members; filled by reads, ignored by writes
};

/// One member of an album, as given by a container relation record.
struct AlbumMember {
    QString assetRecordName;
    qint64 position = 0; ///< order inside the album
    QString relationRecordName; ///< CPLContainerRelation record name, needed to remove it on the server
    QString zone; ///< zone of the asset, empty = the album's zone
};

/// What a virtualised grid shows. Hidden and deleted assets are excluded
/// unless the kind (Hidden, RecentlyDeleted) or includeHidden asks for them.
struct View {
    enum class Kind : int {
        Timeline, ///< the whole library of the selected zones
        Album, ///< one album (albumId)
        Favorites,
        Media, ///< one media kind (mediaKind)
        Flagged, ///< assets carrying a flag (flag), e.g. screenshots
        RecentlyDeleted,
        Hidden,
    };
    enum class Order : int {
        ByDate, ///< asset date descending, then local id descending (stable)
        Manual, ///< album position ascending, then local id; Album views only, no sections
    };

    Kind kind = Kind::Timeline;
    QStringList zones; ///< zone names to include; empty = all zones. Ignored for Album.
    qint64 albumId = 0;
    MediaKind mediaKind = MediaKind::Photo;
    AssetFlag flag = AssetFlag::Screenshot;
    bool includeHidden = false; ///< Timeline/Album/Favorites/Media/Flagged: also show hidden assets
    Order order = Order::ByDate;

    static View timeline(const QStringList &zones = {});
    static View album(qint64 albumId, Order order = Order::ByDate);
    static View favorites(const QStringList &zones = {});
    static View media(MediaKind kind, const QStringList &zones = {});
    static View flagged(AssetFlag flag, const QStringList &zones = {});
    static View recentlyDeleted(const QStringList &zones = {});
    static View hiddenAssets(const QStringList &zones = {});
    /// The view a smart album stands for; nullopt for NotSmart.
    static std::optional<View> forSmartAlbum(SmartAlbum smart, const QStringList &zones = {});
};

/// Just enough of one asset rendition to find it in the ThumbnailCache or to
/// fetch it (see Library::displayResource): no full Asset load.
struct ResourceRef {
    qint64 assetId = 0;
    QString zone;
    ZoneScope scope = ZoneScope::Private;
    QString zoneOwner;
    QString recordName; ///< asset record name
    QString masterRecordName;
    Resource resource; ///< resource.kind is the kind actually chosen (e.g. EditedThumbnail)
};

/// Resume point of an interrupted full index of one zone (see Library::indexProgress).
struct IndexProgress {
    int phase = 0; ///< index into the sync engine's phase list (all, hidden, recently deleted)
    int nextRank = 0; ///< startRank of the next page
    QString baseline; ///< change token taken before paging started
    int indexed = 0; ///< assets written so far
    bool reindex = false; ///< remove assets not marked seen during this index at the end
    /// Paging direction of the current phase: 0 ascending (nextRank counts up),
    /// 1 descending (nextRank counts down; the first phase pages newest first).
    int direction = 0;
    /// First phase only: the rank an ascending top-up starts at once the
    /// descending pass reached rank 0 (the count taken when it began); -1 = not
    /// decided yet.
    int topRank = -1;

    friend bool operator==(const IndexProgress &, const IndexProgress &) = default;
};

/// One server-confirmed edit (see Library::noteLocalEdit).
struct LocalEdit {
    enum class Kind : int {
        AssetFavorite, ///< recordName = asset; favorite, changeTag
        AlbumUpsert, ///< album (created or renamed), its new changeTag inside
        AlbumDelete, ///< recordName = album
        MemberAdd, ///< albumRecordName + member
        MemberRemove, ///< albumRecordName + recordName = asset
    };
    quint64 seq = 0; ///< assigned by noteLocalEdit
    Kind kind = Kind::AssetFavorite;
    QString zone;
    QString recordName;
    QString albumRecordName;
    bool favorite = false;
    QString changeTag;
    /// The server's modification time of the written record (ms), 0 when its
    /// answer did not carry one. A fetched record with a later time wins.
    qint64 serverModifiedMs = 0;
    Album album;
    AlbumMember member;
    QDateTime at; ///< when noted, UTC
};

/// A month of a ByDate view, for section headers and a scrubber.
struct MonthSection {
    int year = 0; ///< 0 for assets without a date
    int month = 0; ///< 1-12, 0 for assets without a date
    int count = 0;
    int firstIndex = 0; ///< index of the section's first asset in the view

    friend bool operator==(const MonthSection &, const MonthSection &) = default;
};

/// year * 100 + month of a UTC instant in the system's local time; 0 if invalid.
/// Used for both month sections and download folders.
int localMonthKey(const QDateTime &instant);

} // namespace store

Q_DECLARE_OPERATORS_FOR_FLAGS(store::AssetFlags)
