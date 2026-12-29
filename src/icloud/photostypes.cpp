// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photoserror.h>
#include <icloud/photostypes.h>

using namespace Qt::StringLiterals;

namespace icloud
{

PhotosZoneKind PhotoZone::kindForName(const QString &zoneName)
{
    if (zoneName.startsWith("PrimarySync"_L1)) {
        return PhotosZoneKind::Primary;
    }
    if (zoneName.startsWith("SharedSync-"_L1)) {
        return PhotosZoneKind::SharedLibrary;
    }
    if (zoneName.startsWith("SharedCollection-"_L1)) {
        return PhotosZoneKind::SharedAlbum;
    }
    return PhotosZoneKind::Other;
}

const ResourceVersion *PhotoRecord::resourceOn(VersionKind kind, bool assetRecord) const
{
    for (const auto &r : resources) {
        if (r.kind == kind && r.onAssetRecord == assetRecord) {
            return &r;
        }
    }
    return nullptr;
}

const ResourceVersion *PhotoRecord::resource(VersionKind kind, bool preferAsset) const
{
    const ResourceVersion *first = resourceOn(kind, preferAsset);
    return first ? first : resourceOn(kind, !preferAsset);
}

bool AlbumRecord::isRootFolder() const
{
    return recordName == "----Root-Folder----"_L1 || recordName == "----Project-Root-Folder----"_L1;
}

AssetList AssetList::smartAlbum(SmartAlbumKind s)
{
    AssetList l;
    switch (s) {
    case SmartAlbumKind::Hidden:
        return hidden();
    case SmartAlbumKind::RecentlyDeleted:
        return recentlyDeleted();
    default:
        break;
    }
    l.kind = Kind::SmartAlbum;
    l.smart = s;
    return l;
}

QString AssetList::recordType() const
{
    // pyicloud services/photos/constants.py ListTypeEnum.
    switch (kind) {
    case Kind::All:
        return u"CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_s;
    case Kind::AddedDate:
        return u"CPLAssetAndMasterByAddedDate"_s;
    case Kind::Hidden:
        return u"CPLAssetAndMasterHiddenByAssetDate"_s;
    case Kind::RecentlyDeleted:
        return u"CPLAssetAndMasterDeletedByExpungedDate"_s;
    case Kind::SmartAlbum:
        return smart == SmartAlbumKind::Bursts ? u"CPLBurstStackAssetAndMasterByAssetDate"_s : u"CPLAssetAndMasterInSmartAlbumByAssetDate"_s;
    case Kind::Album:
        return u"CPLContainerRelationLiveByAssetDate"_s;
    }
    return {};
}

QString AssetList::countId() const
{
    // pyicloud services/photos/constants.py ObjectTypeEnum; album ids are
    // "CPLContainerRelationNotDeletedByAssetDate:<album record name>".
    switch (kind) {
    case Kind::All:
        return u"CPLAssetByAssetDateWithoutHiddenOrDeleted"_s;
    case Kind::AddedDate:
        return u"CPLAssetByAddedDate"_s;
    case Kind::Hidden:
        return u"CPLAssetHiddenByAssetDate"_s;
    case Kind::RecentlyDeleted:
        return u"CPLAssetDeletedByExpungedDate"_s;
    case Kind::Album:
        return u"CPLContainerRelationNotDeletedByAssetDate:"_s + albumRecordName;
    case Kind::SmartAlbum:
        switch (smart) {
        case SmartAlbumKind::Favorites:
            return u"CPLAssetInSmartAlbumByAssetDate:Favorite"_s;
        case SmartAlbumKind::Videos:
            return u"CPLAssetInSmartAlbumByAssetDate:Video"_s;
        case SmartAlbumKind::Screenshots:
            return u"CPLAssetInSmartAlbumByAssetDate:Screenshot"_s;
        case SmartAlbumKind::LivePhotos:
            return u"CPLAssetInSmartAlbumByAssetDate:Live"_s;
        case SmartAlbumKind::Panoramas:
            return u"CPLAssetInSmartAlbumByAssetDate:Panorama"_s;
        case SmartAlbumKind::SloMo:
            return u"CPLAssetInSmartAlbumByAssetDate:Slomo"_s;
        case SmartAlbumKind::TimeLapse:
            return u"CPLAssetInSmartAlbumByAssetDate:Timelapse"_s;
        case SmartAlbumKind::Bursts:
            return u"CPLAssetBurstStackAssetByAssetDate"_s;
        case SmartAlbumKind::Hidden:
            return u"CPLAssetHiddenByAssetDate"_s;
        case SmartAlbumKind::RecentlyDeleted:
            return u"CPLAssetDeletedByExpungedDate"_s;
        }
    }
    return {};
}

QString AssetList::describe() const
{
    switch (kind) {
    case Kind::All:
        return u"all"_s;
    case Kind::AddedDate:
        return u"added"_s;
    case Kind::Hidden:
        return u"hidden"_s;
    case Kind::RecentlyDeleted:
        return u"recently-deleted"_s;
    case Kind::Album:
        return u"album"_s;
    case Kind::SmartAlbum:
        return u"smart:"_s + countId().section(u':', 1);
    }
    return {};
}

void ParseStats::merge(const ParseStats &o)
{
    recordsSeen += o.recordsSeen;
    photosParsed += o.photosParsed;
    albumsParsed += o.albumsParsed;
    relationsParsed += o.relationsParsed;
    tombstones += o.tombstones;
    skipped += o.skipped;
    locationsDecoded += o.locationsDecoded;
    locationsUndecodable += o.locationsUndecodable;
    filenamesUndecodable += o.filenamesUndecodable;
    auto add = [](QMap<QString, int> &into, const QMap<QString, int> &from) {
        for (auto it = from.cbegin(); it != from.cend(); ++it) {
            into[it.key()] += it.value();
        }
    };
    add(skipReasons, o.skipReasons);
    add(otherRecordTypes, o.otherRecordTypes);
    add(unknownFields, o.unknownFields);
    add(unknownResourcePrefixes, o.unknownResourcePrefixes);
    add(assetSubtypes, o.assetSubtypes);
    add(locationKeys, o.locationKeys);
    add(locationOutcomes, o.locationOutcomes);
    add(kindSubtypes, o.kindSubtypes);
}

QString PhotosError::kindName(Kind kind)
{
    switch (kind) {
    case Kind::None:
        return u"None"_s;
    case Kind::Network:
        return u"Network"_s;
    case Kind::SessionExpired:
        return u"SessionExpired"_s;
    case Kind::RateLimited:
        return u"RateLimited"_s;
    case Kind::ServerError:
        return u"ServerError"_s;
    case Kind::ZoneNotFound:
        return u"ZoneNotFound"_s;
    case Kind::SyncTokenExpired:
        return u"SyncTokenExpired"_s;
    case Kind::IndexingNotFinished:
        return u"IndexingNotFinished"_s;
    case Kind::Protocol:
        return u"Protocol"_s;
    case Kind::Cancelled:
        return u"Cancelled"_s;
    case Kind::Conflict:
        return u"Conflict"_s;
    case Kind::PartialFailure:
        return u"PartialFailure"_s;
    case Kind::NotFound:
        return u"NotFound"_s;
    case Kind::Rejected:
        return u"Rejected"_s;
    case Kind::OutcomeUnknown:
        return u"OutcomeUnknown"_s;
    case Kind::Unsupported:
        return u"Unsupported"_s;
    case Kind::InvalidInput:
        return u"InvalidInput"_s;
    case Kind::ServiceUnavailable:
        return u"ServiceUnavailable"_s;
    }
    return {};
}

QString PhotosError::toString() const
{
    QStringList details;
    if (httpStatus) {
        details << u"HTTP %1"_s.arg(httpStatus);
    }
    if (!serverErrorCode.isEmpty()) {
        details << serverErrorCode;
    }
    QString s = kindName(kind);
    if (!details.isEmpty()) {
        s += u" ("_s + details.join(u", "_s) + u')';
    }
    if (!message.isEmpty()) {
        s += u": "_s + message;
    }
    return s;
}

} // namespace icloud
