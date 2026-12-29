// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photostypes.h>
#include <store/types.h>

#include <QDateTime>
#include <QList>
#include <QStringList>

#include <optional>

namespace store
{
class Library;
}

namespace sync
{

/**
 * Maps the typed CloudKit records of icloud::PhotosClient onto the store's
 * value types, and applies batches of them to a store::Library.
 *
 * Resources: master renditions become Thumbnail, Medium, Large, Original,
 * OriginalAlt, Sidecar, VideoSmall, VideoMedium and LiveVideo; the asset
 * record's resJPEGFull becomes Edited, its resJPEGThumb EditedThumbnail, its
 * resJPEGMed EditedMedium and its resVidFull (else its resVidMed)
 * EditedVideo. Other asset-record renditions (e.g. an edited resJPEGLarge)
 * are dropped. store::Asset::displayResource() picks the edited rendition
 * for the grid and the viewer.
 */
class Mapper
{
public:
    /// Which store part a record carries: both records, only the asset, only the master.
    static store::RecordPart partOf(const icloud::PhotoRecord &record);

    /// The asset value for upsertAssets(…, partOf(record)). Resource URLs are stamped with \a fetchedAt.
    static store::Asset toAsset(const icloud::PhotoRecord &record, const QDateTime &fetchedAt = QDateTime::currentDateTimeUtc());

    /// The store kind of a rendition, or nullopt when the store has none for it.
    static std::optional<store::ResourceKind> resourceKind(const icloud::ResourceVersion &version);
    /// The icloud rendition that feeds a store kind (for URL refresh), or nullptr.
    static const icloud::ResourceVersion *versionFor(const icloud::PhotoRecord &record, store::ResourceKind kind);

    /// nullopt for root folders and server smart albums (albumType 6).
    static std::optional<store::Album> toAlbum(const icloud::AlbumRecord &record);
    static store::AlbumMember toMember(const icloud::RelationRecord &relation);
    /// The relation record name the web client uses: "<asset>-IN-<album>".
    static QString relationName(const QString &assetRecordName, const QString &albumRecordName);
    /// Splits "<asset>-IN-<album>"; false when the name does not have that shape.
    static bool splitRelationName(const QString &relationRecordName, QString *asset, QString *album);

    static store::ZoneKind zoneKind(icloud::PhotosZoneKind kind);
    /// The store zone; its scope follows the database that served it (ZoneId::database).
    static store::Zone toZone(const icloud::PhotoZone &zone);

    /// Record name of the one local album that stands for a shared album zone.
    static QString sharedAlbumRecordName();
    /// That album (kind SharedAlbum) for a shared album zone, named \a title.
    static store::Album sharedAlbum(const QString &zoneName, const QString &title);
    /// Its members: every asset of the zone, in the given order.
    static QList<store::AlbumMember> sharedAlbumMembers(const QStringList &assetRecordNames);
    /// Local smart albums for a zone ("nimbus-smart-<Name>" records, kind Smart).
    static QList<store::Album> smartAlbums(const QString &zoneName, icloud::PhotosZoneKind kind);

    struct PhotoBatch {
        QList<store::Asset> pairs;
        QList<store::Asset> assetOnly;
        QList<store::Asset> masterOnly;
    };
    static PhotoBatch split(const QList<icloud::PhotoRecord> &records, const QDateTime &fetchedAt = QDateTime::currentDateTimeUtc());

    struct ApplyResult {
        bool ok = true;
        int written = 0;
        /// MasterOnly values whose asset row does not exist yet (retry them later).
        QList<store::Asset> unmatchedMasters;
    };
    /// Upsert pairs, then asset-only, then master-only records (plus \a pendingMasters
    /// from earlier pages). Call inside Library::writeTransaction for atomicity.
    static ApplyResult applyPhotos(store::Library &library, const PhotoBatch &batch, const QList<store::Asset> &pendingMasters = {});
};

} // namespace sync
