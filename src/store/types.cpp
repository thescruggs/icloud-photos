// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/types.h>

using namespace Qt::StringLiterals;

namespace store
{

ZoneKind Zone::kindForName(const QString &zoneName)
{
    if (zoneName.startsWith(u"SharedStream-"_s)) {
        return ZoneKind::SharedStream; // a legacy shared stream album (sync::SyncEngine)
    }
    return zoneName.startsWith(u"SharedSync-"_s) ? ZoneKind::SharedLibrary : ZoneKind::Private;
}

const Resource *Asset::resource(ResourceKind kind) const
{
    for (const Resource &r : resources) {
        if (r.kind == kind) {
            return &r;
        }
    }
    return nullptr;
}

const Resource *Asset::displayResource(ResourceKind kind) const
{
    const ResourceKind edited = editedDisplayKind(kind);
    if (edited != kind) {
        if (const Resource *r = resource(edited)) {
            return r;
        }
    }
    return resource(kind);
}

bool Asset::isLocalStale() const
{
    return local.state == DownloadState::Downloaded && !local.checksum.isEmpty() && !fileChecksum.isEmpty() && local.checksum != fileChecksum;
}

View View::timeline(const QStringList &zones)
{
    View v;
    v.kind = Kind::Timeline;
    v.zones = zones;
    return v;
}

View View::album(qint64 albumId, Order order)
{
    View v;
    v.kind = Kind::Album;
    v.albumId = albumId;
    v.order = order;
    return v;
}

View View::favorites(const QStringList &zones)
{
    View v;
    v.kind = Kind::Favorites;
    v.zones = zones;
    return v;
}

View View::media(MediaKind kind, const QStringList &zones)
{
    View v;
    v.kind = Kind::Media;
    v.mediaKind = kind;
    v.zones = zones;
    return v;
}

View View::flagged(AssetFlag flag, const QStringList &zones)
{
    View v;
    v.kind = Kind::Flagged;
    v.flag = flag;
    v.zones = zones;
    return v;
}

View View::recentlyDeleted(const QStringList &zones)
{
    View v;
    v.kind = Kind::RecentlyDeleted;
    v.zones = zones;
    return v;
}

View View::hiddenAssets(const QStringList &zones)
{
    View v;
    v.kind = Kind::Hidden;
    v.zones = zones;
    return v;
}

std::optional<View> View::forSmartAlbum(SmartAlbum smart, const QStringList &zones)
{
    switch (smart) {
    case SmartAlbum::NotSmart:
        return std::nullopt;
    case SmartAlbum::Favorites:
        return favorites(zones);
    case SmartAlbum::Videos:
        return media(MediaKind::Video, zones);
    case SmartAlbum::LivePhotos:
        return media(MediaKind::LivePhoto, zones);
    case SmartAlbum::Screenshots:
        return flagged(AssetFlag::Screenshot, zones);
    case SmartAlbum::Panoramas:
        return flagged(AssetFlag::Panorama, zones);
    case SmartAlbum::Bursts:
        return flagged(AssetFlag::Burst, zones);
    case SmartAlbum::SloMo:
        return flagged(AssetFlag::SloMo, zones);
    case SmartAlbum::TimeLapse:
        return flagged(AssetFlag::TimeLapse, zones);
    case SmartAlbum::Portrait:
        return flagged(AssetFlag::Portrait, zones);
    case SmartAlbum::RecentlyDeleted:
        return recentlyDeleted(zones);
    case SmartAlbum::Hidden:
        return hiddenAssets(zones);
    }
    return std::nullopt;
}

int localMonthKey(const QDateTime &instant)
{
    if (!instant.isValid()) {
        return 0;
    }
    const QDate d = instant.toLocalTime().date();
    return d.year() * 100 + d.month();
}

} // namespace store
