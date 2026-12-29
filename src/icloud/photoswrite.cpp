// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photosparser.h>
#include <icloud/photoswrite.h>

#include <QJsonArray>

using namespace Qt::StringLiterals;

namespace icloud
{
namespace
{

QJsonObject zoneJson(const ZoneId &z)
{
    // The browser sends zoneName, ownerRecordName and zoneType
    // (photos_browser_mutations/*_request.json "zoneID").
    QJsonObject o{{u"zoneName"_s, z.zoneName}};
    if (!z.ownerRecordName.isEmpty()) {
        o.insert(u"ownerRecordName"_s, z.ownerRecordName);
    }
    if (!z.zoneType.isEmpty()) {
        o.insert(u"zoneType"_s, z.zoneType);
    }
    return o;
}

/// Field values are sent untyped, as the browser does ({"value": ...}).
QJsonObject value(const QJsonValue &v)
{
    return QJsonObject{{u"value"_s, v}};
}

QJsonObject modifyBody(const ZoneId &zone, const QJsonArray &operations)
{
    // "atomic": true on every browser capture.
    return QJsonObject{{u"atomic"_s, true}, {u"operations"_s, operations}, {u"zoneID"_s, zoneJson(zone)}};
}

QJsonObject updateOp(const QString &recordName, const QString &changeTag, const QString &recordType, const QJsonObject &fields)
{
    QJsonObject record{{u"recordName"_s, recordName}, {u"recordType"_s, recordType}, {u"fields"_s, fields}};
    record.insert(u"recordChangeTag"_s, changeTag);
    return QJsonObject{{u"operationType"_s, u"update"_s}, {u"record"_s, record}};
}

} // namespace

bool ModifyResult::allOk() const
{
    for (const auto &o : outcomes) {
        if (!o.ok) {
            return false;
        }
    }
    return true;
}

const RecordOutcome *ModifyResult::outcome(const QString &recordName) const
{
    for (const auto &o : outcomes) {
        if (o.recordName == recordName) {
            return &o;
        }
    }
    return nullptr;
}

QStringList ModifyResult::failedRecords() const
{
    QStringList out;
    for (const auto &o : outcomes) {
        if (!o.ok) {
            out.append(o.recordName);
        }
    }
    return out;
}

QStringList ModifyResult::okRecords() const
{
    QStringList out;
    for (const auto &o : outcomes) {
        if (o.ok) {
            out.append(o.recordName);
        }
    }
    return out;
}

namespace PhotosWrite
{

QString unsupportedReason(WriteOp op, const ZoneId &zone)
{
    const PhotosZoneKind kind = PhotoZone::kindForName(zone.zoneName);
    if (!zone.isValid()) {
        return u"no zone"_s;
    }
    if (kind == PhotosZoneKind::SharedAlbum || zone.zoneName.startsWith("SharedStream-"_L1)) {
        // Read-only by design: no favorites, album edits, uploads, posts, comments or likes.
        switch (op) {
        case WriteOp::Favorite:
            return u"shared albums are read-only here: favorites belong to your own library"_s;
        case WriteOp::Upload:
            return u"shared albums are read-only here: uploads go to your personal library"_s;
        default:
            return u"shared albums are read-only here: their photos cannot be added to or removed from albums"_s;
        }
    }
    switch (op) {
    case WriteOp::Favorite:
        if (kind == PhotosZoneKind::Primary) {
            return {};
        }
        if (kind == PhotosZoneKind::SharedLibrary) {
            if (zone.database == PhotosDatabase::Private) {
                return {}; // browser capture: a Shared Library zone of the private database
            }
            return u"not supported for Shared Library items: favorites of a Shared Library you joined (shared database) are unconfirmed"_s;
        }
        return u"not supported for items of this zone"_s;
    case WriteOp::CreateAlbum:
    case WriteOp::RenameAlbum:
    case WriteOp::DeleteAlbum:
    case WriteOp::AddToAlbum:
    case WriteOp::RemoveFromAlbum:
        if (kind == PhotosZoneKind::Primary && zone.database == PhotosDatabase::Private) {
            return {};
        }
        if (kind == PhotosZoneKind::SharedLibrary) {
            return u"not supported for Shared Library items: albums live in your personal library"_s;
        }
        return u"album edits are only supported in your personal library"_s;
    case WriteOp::Upload:
        if (kind == PhotosZoneKind::Primary && zone.database == PhotosDatabase::Private) {
            return {};
        }
        if (kind == PhotosZoneKind::SharedLibrary) {
            return u"not supported for Shared Library items: uploads go to your personal library (uploading into a Shared Library is unconfirmed)"_s;
        }
        return u"uploads go to your personal library only"_s;
    }
    return u"unknown operation"_s;
}

QString encodeAlbumName(const QString &name)
{
    return QString::fromLatin1(name.toUtf8().toBase64());
}

QString relationName(const QString &assetRecordName, const QString &albumRecordName)
{
    return assetRecordName + u"-IN-"_s + albumRecordName;
}

bool isValidAlbumName(const QString &name)
{
    if (name.trimmed().isEmpty() || name.toUtf8().size() > 4096) {
        return false;
    }
    for (const QChar c : name) {
        if (c.unicode() < 32 || c.unicode() == 0x7f) {
            return false;
        }
    }
    return true;
}

QJsonObject favoriteRequest(const ZoneId &zone, const QString &assetRecordName, const QString &changeTag, bool favorite)
{
    const QJsonObject fields{{u"isFavorite"_s, value(favorite ? 1 : 0)}};
    return modifyBody(zone, QJsonArray{updateOp(assetRecordName, changeTag, u"CPLAsset"_s, fields)});
}

QJsonObject createAlbumRequest(const ZoneId &zone, const QString &name, qint64 positionMs)
{
    const QJsonObject fields{{u"albumNameEnc"_s, value(encodeAlbumName(name))},
                             {u"albumType"_s, value(0)},
                             {u"isDeleted"_s, value(0)},
                             {u"isExpunged"_s, value(0)},
                             {u"position"_s, value(double(positionMs))},
                             {u"sortAscending"_s, value(1)},
                             {u"sortType"_s, value(1)}};
    const QJsonObject record{{u"recordType"_s, u"CPLAlbum"_s}, {u"fields"_s, fields}};
    return modifyBody(zone, QJsonArray{QJsonObject{{u"operationType"_s, u"create"_s}, {u"record"_s, record}}});
}

QJsonObject renameAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, const QString &name, qint64 userModificationMs)
{
    const QJsonObject fields{{u"albumNameEnc"_s, value(encodeAlbumName(name))}, {u"userModificationDate"_s, value(double(userModificationMs))}};
    return modifyBody(zone, QJsonArray{updateOp(albumRecordName, changeTag, u"CPLAlbum"_s, fields)});
}

QJsonObject deleteAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag)
{
    const QJsonObject fields{{u"isDeleted"_s, value(1)}};
    return modifyBody(zone, QJsonArray{updateOp(albumRecordName, changeTag, u"CPLAlbum"_s, fields)});
}

QJsonObject addToAlbumRequest(const ZoneId &zone, const QString &albumRecordName, const QStringList &assetRecordNames)
{
    QJsonArray ops;
    for (const QString &asset : assetRecordNames) {
        const QJsonObject fields{{u"itemId"_s, value(asset)}, {u"position"_s, value(1024)}, {u"containerId"_s, value(albumRecordName)}};
        const QJsonObject record{{u"recordName"_s, relationName(asset, albumRecordName)}, {u"recordType"_s, u"CPLContainerRelation"_s}, {u"fields"_s, fields}};
        ops.append(QJsonObject{{u"operationType"_s, u"create"_s}, {u"record"_s, record}});
    }
    return modifyBody(zone, ops);
}

QJsonObject removeRelationsRequest(const ZoneId &zone, const QStringList &relationRecordNames)
{
    QJsonArray ops;
    for (const QString &name : relationRecordNames) {
        ops.append(QJsonObject{{u"operationType"_s, u"forceDelete"_s}, {u"record"_s, QJsonObject{{u"recordName"_s, name}}}});
    }
    return modifyBody(zone, ops);
}

ModifyResult parseModifyResponse(const QJsonObject &response, const QString &zoneName)
{
    ModifyResult result;
    result.syncToken = response.value("syncToken"_L1).toString();
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        const QJsonObject r = v.toObject();
        RecordOutcome o;
        o.recordName = r.value("recordName"_L1).toString();
        o.recordType = r.value("recordType"_L1).toString();
        if (r.contains("serverErrorCode"_L1)) {
            o.serverErrorCode = r.value("serverErrorCode"_L1).toString();
            o.reason = r.value("reason"_L1).toString().left(200);
            result.outcomes.append(o);
            continue;
        }
        o.ok = true;
        o.changeTag = r.value("recordChangeTag"_L1).toString();
        o.modifiedMs = PhotosParser::recordModifiedMs(r);
        if (r.value("deleted"_L1).toBool() && !r.contains("fields"_L1)) {
            o.deleted = true; // tombstone of a forceDelete
            result.outcomes.append(o);
            continue;
        }
        if (o.recordType == "CPLAsset"_L1) {
            if (auto p = PhotosParser::parsePhoto(r, {}, zoneName, nullptr)) {
                result.photos.append(*p);
            }
        } else if (o.recordType == "CPLAlbum"_L1) {
            if (auto a = PhotosParser::parseAlbum(r, zoneName, nullptr)) {
                result.albums.append(*a);
            }
        } else if (o.recordType == "CPLContainerRelation"_L1) {
            if (auto rel = PhotosParser::parseRelation(r, zoneName, nullptr)) {
                result.relations.append(*rel);
            }
        }
        result.outcomes.append(o);
    }
    return result;
}

PhotosError errorFor(const ModifyResult &result)
{
    int failed = 0;
    int accepted = 0;
    QString conflict;
    QString notFound;
    QString other;
    for (const auto &o : result.outcomes) {
        if (o.ok) {
            ++accepted;
            continue;
        }
        ++failed;
        if (o.serverErrorCode == "CONFLICT"_L1) {
            conflict = o.serverErrorCode;
        } else if (o.serverErrorCode == "NOT_FOUND"_L1) {
            notFound = o.serverErrorCode;
        } else if (o.serverErrorCode != "ATOMIC_ERROR"_L1) {
            other = o.serverErrorCode;
        }
    }
    if (failed == 0) {
        return {};
    }
    if (accepted > 0) {
        return PhotosError::make(PhotosError::Kind::PartialFailure, u"%1 of %2 records were not saved"_s.arg(failed).arg(failed + accepted), 200,
                                 !conflict.isEmpty() ? conflict : (!notFound.isEmpty() ? notFound : other));
    }
    if (!conflict.isEmpty()) {
        return PhotosError::make(PhotosError::Kind::Conflict, u"the record changed on the server since it was last read"_s, 200, conflict);
    }
    if (!notFound.isEmpty()) {
        return PhotosError::make(PhotosError::Kind::NotFound, u"the record no longer exists on the server"_s, 200, notFound);
    }
    if (other.isEmpty()) {
        other = u"ATOMIC_ERROR"_s;
    }
    return PhotosError::make(PhotosError::Kind::Rejected, u"iCloud refused the change"_s, 200, other);
}

} // namespace PhotosWrite
} // namespace icloud
