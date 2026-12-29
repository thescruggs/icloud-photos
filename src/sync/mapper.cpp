// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mapper.h>

#include <store/downloadpaths.h>
#include <store/library.h>

#include <QSet>

using namespace Qt::StringLiterals;
using icloud::PhotoRecord;
using icloud::ResourceVersion;
using icloud::VersionKind;

namespace sync
{
namespace
{

store::Resource toResource(const ResourceVersion &v, store::ResourceKind kind, const QDateTime &fetchedAt)
{
    store::Resource r;
    r.kind = kind;
    r.fileType = v.fileType;
    r.width = v.width;
    r.height = v.height;
    r.size = v.size;
    r.checksum = v.checksum();
    r.url = v.downloadUrl;
    r.urlFetchedAt = v.downloadUrl.isValid() ? fetchedAt : QDateTime();
    return r;
}

/// A name for a master without a decodable filenameEnc: like icloudpd, derived from the id.
QString fallbackFilename(const PhotoRecord &p)
{
    QString stem;
    for (const QChar c : p.masterRecordName) {
        if (c.isLetterOrNumber()) {
            stem += c;
        }
        if (stem.size() >= 12) {
            break;
        }
    }
    if (stem.isEmpty()) {
        stem = u"photo"_s;
    }
    const QString ext = store::DownloadPaths::extensionForType(p.itemType);
    return ext.isEmpty() ? stem : stem + u'.' + ext;
}

} // namespace

store::RecordPart Mapper::partOf(const PhotoRecord &record)
{
    if (record.hasAsset && record.hasMaster) {
        return store::RecordPart::AssetAndMaster;
    }
    return record.hasAsset ? store::RecordPart::AssetOnly : store::RecordPart::MasterOnly;
}

std::optional<store::ResourceKind> Mapper::resourceKind(const ResourceVersion &v)
{
    using K = store::ResourceKind;
    if (v.onAssetRecord) {
        switch (v.kind) {
        case VersionKind::Full:
            return K::Edited;
        case VersionKind::VideoFull:
            return K::EditedVideo;
        case VersionKind::Thumb:
            return K::EditedThumbnail;
        case VersionKind::Medium:
            return K::EditedMedium;
        default:
            return std::nullopt;
        }
    }
    switch (v.kind) {
    case VersionKind::Thumb:
        return K::Thumbnail;
    case VersionKind::Medium:
        return K::Medium;
    case VersionKind::Original:
        return K::Original;
    case VersionKind::VideoSmall:
        return K::VideoSmall;
    case VersionKind::VideoMedium:
        return K::VideoMedium;
    case VersionKind::LiveVideo:
        return K::LiveVideo;
    case VersionKind::Large:
        return K::Large;
    case VersionKind::OriginalAlt:
        return K::OriginalAlt;
    case VersionKind::Sidecar:
        return K::Sidecar;
    default:
        return std::nullopt;
    }
}

const ResourceVersion *Mapper::versionFor(const PhotoRecord &record, store::ResourceKind kind)
{
    for (const auto &v : record.resources) {
        if (resourceKind(v) == kind) {
            return &v;
        }
    }
    if (kind == store::ResourceKind::EditedVideo) {
        // An edited video / Live Photo without resVidFull: its resVidMed on the asset record (icloudpd).
        return record.resourceOn(VersionKind::VideoMedium, true);
    }
    return nullptr;
}

store::Asset Mapper::toAsset(const PhotoRecord &p, const QDateTime &fetchedAt)
{
    store::Asset a;
    a.zone = p.zoneName;
    a.recordName = p.hasAsset ? p.assetRecordName : QString();
    a.changeTag = p.assetChangeTag;
    a.masterRecordName = p.masterRecordName;
    a.masterChangeTag = p.masterChangeTag;

    if (p.hasMaster) {
        a.filename = p.filename.isEmpty() ? fallbackFilename(p) : p.filename;
        a.itemType = p.itemType;
        a.width = p.width;
        a.height = p.height;
        if (const ResourceVersion *orig = p.resourceOn(VersionKind::Original, false)) {
            a.fileSize = orig->size;
            a.fileChecksum = orig->checksum();
        }
    }
    switch (p.mediaKind) {
    case icloud::PhotoMediaKind::Photo:
        a.mediaKind = store::MediaKind::Photo;
        break;
    case icloud::PhotoMediaKind::Video:
        a.mediaKind = store::MediaKind::Video;
        break;
    case icloud::PhotoMediaKind::LivePhoto:
        a.mediaKind = store::MediaKind::LivePhoto;
        break;
    }

    if (p.hasAsset) {
        if (p.isScreenshot) {
            a.flags |= store::AssetFlag::Screenshot;
        }
        if (p.isBurst) {
            a.flags |= store::AssetFlag::Burst;
        }
        if (p.isPanorama) {
            a.flags |= store::AssetFlag::Panorama;
        }
        a.assetDate = p.assetDate;
        a.addedDate = p.addedDate;
        if (p.deleted) {
            a.trashedDate = p.expungedDate;
        }
        // Without the master the media kind is unknown; keep the asset's duration as sent.
        a.durationMs = (p.mediaKind == icloud::PhotoMediaKind::Video || !p.hasMaster) ? p.durationMs : 0;
        a.favorite = p.favorite;
        a.hidden = p.hidden;
        a.deleted = p.deleted;
        a.adjusted = p.adjusted;
        a.caption = p.caption;
        if (p.location) {
            store::Location loc;
            loc.latitude = p.location->latitude;
            loc.longitude = p.location->longitude;
            loc.altitude = p.location->altitude;
            a.location = loc;
        }
    }

    const store::RecordPart part = partOf(p);
    QSet<int> seen;
    auto add = [&](const ResourceVersion &v, store::ResourceKind kind) {
        if (seen.contains(int(kind))) {
            return;
        }
        const store::RecordPart owner = store::resourceOwner(kind);
        if (part != store::RecordPart::AssetAndMaster && owner != part) {
            return;
        }
        seen.insert(int(kind));
        a.resources.append(toResource(v, kind, fetchedAt));
    };
    for (const auto &v : p.resources) {
        if (const auto kind = resourceKind(v)) {
            add(v, *kind);
        }
    }
    if (!seen.contains(int(store::ResourceKind::EditedVideo))) {
        if (const ResourceVersion *v = p.resourceOn(VersionKind::VideoMedium, true)) {
            add(*v, store::ResourceKind::EditedVideo);
        }
    }
    return a;
}

std::optional<store::Album> Mapper::toAlbum(const icloud::AlbumRecord &r)
{
    if (r.isRootFolder() || r.albumType == int(icloud::AlbumType::Smart)) {
        return std::nullopt;
    }
    store::Album a;
    a.zone = r.zoneName;
    a.recordName = r.recordName;
    a.changeTag = r.changeTag;
    a.name = r.name;
    const bool rootParent = r.parentId == "----Root-Folder----"_L1 || r.parentId == "----Project-Root-Folder----"_L1;
    a.parentRecordName = rootParent ? QString() : r.parentId;
    a.kind = r.isFolder() ? store::AlbumKind::Folder : store::AlbumKind::Album;
    a.position = r.position;
    return a;
}

QString Mapper::relationName(const QString &asset, const QString &album)
{
    return asset + u"-IN-"_s + album;
}

bool Mapper::splitRelationName(const QString &name, QString *asset, QString *album)
{
    const qsizetype i = name.indexOf("-IN-"_L1);
    if (i <= 0 || i + 4 >= name.size()) {
        return false;
    }
    if (asset) {
        *asset = name.left(i);
    }
    if (album) {
        *album = name.mid(i + 4);
    }
    return true;
}

store::AlbumMember Mapper::toMember(const icloud::RelationRecord &r)
{
    store::AlbumMember m;
    m.assetRecordName = r.itemId;
    m.position = r.position;
    m.relationRecordName = r.recordName;
    return m;
}

store::ZoneKind Mapper::zoneKind(icloud::PhotosZoneKind kind)
{
    switch (kind) {
    case icloud::PhotosZoneKind::SharedLibrary:
        return store::ZoneKind::SharedLibrary;
    case icloud::PhotosZoneKind::SharedAlbum:
        return store::ZoneKind::SharedStream;
    case icloud::PhotosZoneKind::Primary:
    case icloud::PhotosZoneKind::Other:
        break;
    }
    return store::ZoneKind::Private;
}

store::Zone Mapper::toZone(const icloud::PhotoZone &z)
{
    store::Zone out;
    out.name = z.id.zoneName;
    out.kind = zoneKind(z.kind);
    out.owner = z.id.ownerRecordName;
    out.scope = z.id.database == icloud::PhotosDatabase::Shared ? store::ZoneScope::Shared : store::ZoneScope::Private;
    return out;
}

QString Mapper::sharedAlbumRecordName()
{
    return u"nimbus-shared-album"_s;
}

store::Album Mapper::sharedAlbum(const QString &zoneName, const QString &title)
{
    store::Album a;
    a.zone = zoneName;
    a.recordName = sharedAlbumRecordName();
    a.name = title;
    a.kind = store::AlbumKind::SharedAlbum;
    return a;
}

QList<store::AlbumMember> Mapper::sharedAlbumMembers(const QStringList &assetRecordNames)
{
    QList<store::AlbumMember> out;
    out.reserve(assetRecordNames.size());
    qint64 pos = 0;
    for (const QString &name : assetRecordNames) {
        store::AlbumMember m;
        m.assetRecordName = name;
        m.position = pos++;
        out.append(m);
    }
    return out;
}

QList<store::Album> Mapper::smartAlbums(const QString &zoneName, icloud::PhotosZoneKind kind)
{
    struct Def {
        store::SmartAlbum smart;
        const char16_t *name;
    };
    // Only views the mapped data can fill: panorama/slo-mo/time-lapse/portrait/burst
    // flags are not set from any confirmed record field yet.
    static const Def defs[] = {
        {store::SmartAlbum::Favorites, u"Favorites"},
        {store::SmartAlbum::Videos, u"Videos"},
        {store::SmartAlbum::LivePhotos, u"Live Photos"},
        {store::SmartAlbum::Screenshots, u"Screenshots"},
        {store::SmartAlbum::Hidden, u"Hidden"},
        {store::SmartAlbum::RecentlyDeleted, u"Recently Deleted"},
    };
    QList<store::Album> out;
    if (kind != icloud::PhotosZoneKind::Primary) {
        return out;
    }
    qint64 pos = 0;
    for (const Def &d : defs) {
        store::Album a;
        a.zone = zoneName;
        const QString name = QString::fromUtf16(d.name);
        a.recordName = u"nimbus-smart-"_s + QString(name).remove(u' ').remove(u'-');
        a.name = name;
        a.kind = store::AlbumKind::Smart;
        a.smart = d.smart;
        a.position = pos++;
        out.append(a);
    }
    return out;
}

Mapper::PhotoBatch Mapper::split(const QList<PhotoRecord> &records, const QDateTime &fetchedAt)
{
    PhotoBatch b;
    for (const auto &r : records) {
        switch (partOf(r)) {
        case store::RecordPart::AssetAndMaster:
            b.pairs.append(toAsset(r, fetchedAt));
            break;
        case store::RecordPart::AssetOnly:
            b.assetOnly.append(toAsset(r, fetchedAt));
            break;
        case store::RecordPart::MasterOnly:
            b.masterOnly.append(toAsset(r, fetchedAt));
            break;
        }
    }
    return b;
}

Mapper::ApplyResult Mapper::applyPhotos(store::Library &library, const PhotoBatch &batch, const QList<store::Asset> &pendingMasters)
{
    ApplyResult result;
    if (!batch.pairs.isEmpty()) {
        const auto r = library.upsertAssets(batch.pairs, store::RecordPart::AssetAndMaster);
        result.ok &= r.ok;
        result.written += r.written;
    }
    if (!batch.assetOnly.isEmpty()) {
        const auto r = library.upsertAssets(batch.assetOnly, store::RecordPart::AssetOnly);
        result.ok &= r.ok;
        result.written += r.written;
    }
    const QList<store::Asset> masters = pendingMasters + batch.masterOnly;
    if (!masters.isEmpty()) {
        const auto r = library.upsertAssets(masters, store::RecordPart::MasterOnly);
        result.ok &= r.ok;
        result.written += r.written;
        const QSet<QString> unmatched(r.unmatched.cbegin(), r.unmatched.cend());
        for (const auto &m : masters) {
            if (unmatched.contains(m.masterRecordName)) {
                result.unmatchedMasters.append(m);
            }
        }
    }
    return result;
}

} // namespace sync
