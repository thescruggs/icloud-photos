// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photoserror.h>
#include <icloud/photostypes.h>

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

/// Write operations on the iCloud Photos CloudKit container: request bodies of
/// records/modify, the typed result of a modify answer, and which operations
/// are offered for which zone. Used by PhotosClient; public for tests and the
/// developer CLI (dry runs print these bodies without sending them).
///
/// Wire shapes follow the browser captures in pyicloud
/// tests/fixtures/photos_browser_mutations/*.json and
/// tests/fixtures/photos_shared_library_unfavorite_request.json; see each
/// builder for the exact source.
namespace icloud
{

/// The write operations this client offers. Deleting, hiding or editing
/// photos is deliberately not among them.
enum class WriteOp {
    Favorite, ///< set or clear isFavorite on a CPLAsset
    CreateAlbum, ///< create a CPLAlbum (albumType 0)
    RenameAlbum, ///< change albumNameEnc of a CPLAlbum
    DeleteAlbum, ///< set isDeleted on a CPLAlbum (the photos stay in the library)
    AddToAlbum, ///< create CPLContainerRelation records
    RemoveFromAlbum, ///< forceDelete CPLContainerRelation records (the photos stay in the library)
    Upload, ///< photosupload createUploadUrl / putAsset (see PhotosUploader)
};

/// What the server said about one record of a records/modify request.
struct RecordOutcome {
    QString recordName;
    QString recordType; ///< empty for tombstones and most errors
    bool ok = false; ///< the record was accepted (saved or deleted)
    bool deleted = false; ///< the answer is a tombstone ({"recordName", "deleted": true})
    QString changeTag; ///< recordChangeTag of the saved record
    qint64 modifiedMs = 0; ///< modified.timestamp of the saved record, 0 if absent
    QString serverErrorCode; ///< CONFLICT, ATOMIC_ERROR, NOT_FOUND, ... when !ok
    QString reason; ///< the server's reason text when !ok (may name records: do not log it)
};

/// A parsed records/modify answer.
struct ModifyResult {
    QList<RecordOutcome> outcomes; ///< one per record in the answer, in answer order
    QList<PhotoRecord> photos; ///< saved CPLAsset records (asset-only PhotoRecords)
    QList<AlbumRecord> albums; ///< saved CPLAlbum records
    QList<RelationRecord> relations; ///< saved CPLContainerRelation records
    QString syncToken; ///< the answer's syncToken, when given

    bool allOk() const;
    const RecordOutcome *outcome(const QString &recordName) const;
    QStringList failedRecords() const;
    QStringList okRecords() const;
};

namespace PhotosWrite
{

/// Why \a op is not offered for records of \a zone (empty = offered). Nothing
/// is ever sent for an unsupported operation.
/// - Favorite: PrimarySync and Shared Library zones served by the private
///   database (a Shared Library you own; browser capture
///   photos_shared_library_unfavorite_request.json). Refused for zones of the
///   shared database (a Shared Library you joined): not confirmed.
/// - Album operations: PrimarySync only (pyicloud lists no user albums for
///   Shared Library zones, services/photos/service.py:842).
/// - Upload: PrimarySync only (pyicloud uploads with the library's zoneName;
///   only the personal library is exercised, services/photos/service.py:1189).
QString unsupportedReason(WriteOp op, const ZoneId &zone);

/// records/modify body: update isFavorite (pyicloud
/// tests/fixtures/photos_shared_library_unfavorite_request.json; service.py:3195-3212).
QJsonObject favoriteRequest(const ZoneId &zone, const QString &assetRecordName, const QString &changeTag, bool favorite);
/// records/modify body: create a top-level album (pyicloud
/// tests/fixtures/photos_browser_mutations/album_create_request.json). The
/// server assigns the record name. \a positionMs: pyicloud uses the current
/// time in ms (service.py:106-109).
QJsonObject createAlbumRequest(const ZoneId &zone, const QString &name, qint64 positionMs);
/// records/modify body: rename (album_rename_request.json; userModificationDate in ms).
QJsonObject renameAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, const QString &name, qint64 userModificationMs);
/// records/modify body: isDeleted = 1 (album_delete_request.json).
QJsonObject deleteAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag);
/// records/modify body: one CPLContainerRelation create per asset, named
/// "<asset>-IN-<album>", position 1024 (album_add_photo_request.json; the
/// capture has one operation, several in one request is inferred).
QJsonObject addToAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QStringList &assetRecordNames);
/// records/modify body: forceDelete of relation records by name (album_remove_photo_request.json).
QJsonObject removeRelationsRequest(const ZoneId &zone, const QStringList &relationRecordNames);

/// Parse a records/modify answer (a 200 answer may still reject records).
ModifyResult parseModifyResponse(const QJsonObject &response, const QString &zoneName);

/// The error a modify result stands for (Kind None when every record was accepted):
/// - Conflict: a record came back CONFLICT (stale change tag, or a create of a
///   record that exists); others may carry ATOMIC_ERROR.
/// - NotFound: a record came back NOT_FOUND.
/// - PartialFailure: some records were accepted and others were not (non-atomic batches).
/// - Rejected: any other serverErrorCode.
/// Error codes per the CloudKit Web Services reference (CONFLICT, ATOMIC_ERROR,
/// NOT_FOUND, EXISTS); pyicloud only checks that serverErrorCode is present
/// (services/photos/service.py:252-264).
PhotosError errorFor(const ModifyResult &result);

/// The album name in albumNameEnc: base64 of the UTF-8 name (service.py:928).
QString encodeAlbumName(const QString &name);
/// The relation record name the web client uses: "<asset>-IN-<album>" (service.py:2357).
QString relationName(const QString &assetRecordName, const QString &albumRecordName);
/// An album name the server should accept: not blank, no control characters, at
/// most 4096 UTF-8 bytes (pyicloud's own check, service.py:951-957).
bool isValidAlbumName(const QString &name);

} // namespace PhotosWrite
} // namespace icloud
