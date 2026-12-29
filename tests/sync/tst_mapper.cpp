// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mapper.h>

#include <icloud/photosparser.h>
#include <store/library.h>

#include "fakephotos.h"

#include <QTemporaryDir>
#include <QTest>

using namespace fake;
using namespace icloud;

namespace
{

PhotoRecord parse(const PhotoSpec &s, bool withAsset = true, bool withMaster = true)
{
    ParseStats st;
    const QJsonObject asset = withAsset ? assetRecord(s) : QJsonObject();
    const QJsonObject master = withMaster ? masterRecord(s) : QJsonObject();
    const auto r = PhotosParser::parsePhoto(asset, master, s.zone, &st);
    return r.value_or(PhotoRecord());
}

PhotoSpec spec(const QString &asset, PhotoSpec::Kind kind = PhotoSpec::Photo)
{
    PhotoSpec s;
    s.asset = asset;
    s.kind = kind;
    return s;
}

QList<store::ResourceKind> kinds(const store::Asset &a)
{
    QList<store::ResourceKind> out;
    for (const auto &r : a.resources) {
        out << r.kind;
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

class TestMapper : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void fullPair()
    {
        PhotoSpec s = spec(u"A1"_s);
        s.favorite = true;
        s.caption = u"Beach"_s;
        s.withLocation = true;
        s.filename = u"IMG_0042.HEIC"_s;
        const PhotoRecord rec = parse(s);
        QCOMPARE(sync::Mapper::partOf(rec), store::RecordPart::AssetAndMaster);
        const QDateTime fetched = QDateTime::fromSecsSinceEpoch(1700000000, QTimeZone::UTC);
        const store::Asset a = sync::Mapper::toAsset(rec, fetched);
        QCOMPARE(a.zone, u"PrimarySync"_s);
        QCOMPARE(a.recordName, u"A1"_s);
        QCOMPARE(a.changeTag, u"at1"_s);
        QCOMPARE(a.masterRecordName, u"M-A1"_s);
        QCOMPARE(a.masterChangeTag, u"mt1"_s);
        QCOMPARE(a.filename, u"IMG_0042.HEIC"_s);
        QCOMPARE(a.itemType, u"public.heic"_s);
        QCOMPARE(a.mediaKind, store::MediaKind::Photo);
        QCOMPARE(a.width, 4032);
        QCOMPARE(a.height, 3024);
        QCOMPARE(a.fileSize, s.originalSize);
        QCOMPARE(a.fileChecksum, s.checksum(u"orig"_s));
        QCOMPARE(a.assetDate, QDateTime::fromMSecsSinceEpoch(s.assetDateMs, QTimeZone::UTC));
        QCOMPARE(a.addedDate, QDateTime::fromMSecsSinceEpoch(s.addedDateMs, QTimeZone::UTC));
        QVERIFY(a.favorite);
        QVERIFY(!a.hidden && !a.deleted && !a.adjusted);
        QCOMPARE(a.caption, u"Beach"_s);
        QVERIFY(a.location);
        QCOMPARE(a.location->latitude, 37.7749);
        QCOMPARE(*a.location->altitude, 16.5);
        QCOMPARE(kinds(a), (QList<store::ResourceKind>{store::ResourceKind::Thumbnail, store::ResourceKind::Medium, store::ResourceKind::Original}));
        const store::Resource *thumb = a.resource(store::ResourceKind::Thumbnail);
        QCOMPARE(thumb->size, 66936);
        QCOMPARE(thumb->width, 360);
        QCOMPARE(thumb->fileType, u"public.jpeg"_s);
        QCOMPARE(thumb->checksum, s.checksum(u"thumb"_s));
        QVERIFY(thumb->url.isValid());
        QCOMPARE(thumb->urlFetchedAt, fetched);
    }

    void assetOnly()
    {
        PhotoSpec s = spec(u"A2"_s);
        s.edited = true;
        s.hidden = true;
        const PhotoRecord rec = parse(s, true, false);
        QVERIFY(rec.hasAsset && !rec.hasMaster);
        QCOMPARE(sync::Mapper::partOf(rec), store::RecordPart::AssetOnly);
        const store::Asset a = sync::Mapper::toAsset(rec);
        QCOMPARE(a.recordName, u"A2"_s);
        QCOMPARE(a.masterRecordName, u"M-A2"_s);
        QVERIFY(a.hidden);
        QVERIFY(a.adjusted);
        QVERIFY(a.filename.isEmpty());
        // Only resources the asset record owns.
        QCOMPARE(kinds(a), (QList<store::ResourceKind>{store::ResourceKind::Edited, store::ResourceKind::EditedThumbnail}));
    }

    void masterOnly()
    {
        const PhotoSpec s = spec(u"A3"_s, PhotoSpec::Live);
        const PhotoRecord rec = parse(s, false, true);
        QCOMPARE(sync::Mapper::partOf(rec), store::RecordPart::MasterOnly);
        const store::Asset a = sync::Mapper::toAsset(rec);
        QVERIFY(a.recordName.isEmpty());
        QCOMPARE(a.masterRecordName, u"M-A3"_s);
        QCOMPARE(a.filename, s.filename);
        QCOMPARE(a.mediaKind, store::MediaKind::LivePhoto);
        QVERIFY(!a.assetDate.isValid());
        QCOMPARE(kinds(a),
                 (QList<store::ResourceKind>{store::ResourceKind::Thumbnail,
                                             store::ResourceKind::Medium,
                                             store::ResourceKind::Original,
                                             store::ResourceKind::LiveVideo}));
    }

    void livePhoto()
    {
        const PhotoSpec s = spec(u"A4"_s, PhotoSpec::Live);
        const store::Asset a = sync::Mapper::toAsset(parse(s));
        QCOMPARE(a.mediaKind, store::MediaKind::LivePhoto);
        QCOMPARE(a.durationMs, 0); // the still has no duration
        const store::Resource *live = a.resource(store::ResourceKind::LiveVideo);
        QVERIFY(live);
        QCOMPARE(live->size, s.liveSize);
        QCOMPARE(live->fileType, u"com.apple.quicktime-movie"_s);
    }

    void editedPhoto()
    {
        PhotoSpec s = spec(u"A5"_s);
        s.edited = true;
        const store::Asset a = sync::Mapper::toAsset(parse(s));
        QVERIFY(a.adjusted);
        const store::Resource *edited = a.resource(store::ResourceKind::Edited);
        QVERIFY(edited);
        QCOMPARE(edited->size, 2222222);
        // The master's thumbnail stays the Thumbnail; the asset's own becomes EditedThumbnail,
        // and that is what the grid shows.
        QCOMPARE(a.resource(store::ResourceKind::Thumbnail)->checksum, s.checksum(u"thumb"_s));
        QCOMPARE(a.resource(store::ResourceKind::EditedThumbnail)->checksum, s.checksum(u"editthumb"_s));
        QCOMPARE(a.displayResource(store::ResourceKind::Thumbnail)->kind, store::ResourceKind::EditedThumbnail);
        QCOMPARE(a.displayResource(store::ResourceKind::Medium)->kind, store::ResourceKind::Medium); // no edited medium
        QCOMPARE(sync::Mapper::versionFor(parse(s), store::ResourceKind::Edited)->size, 2222222);
        QCOMPARE(sync::Mapper::versionFor(parse(s), store::ResourceKind::EditedThumbnail)->size, 55555);

        // Unedited: the master's thumbnail is shown.
        const store::Asset plain = sync::Mapper::toAsset(parse(spec(u"A5b"_s)));
        QCOMPARE(plain.displayResource(store::ResourceKind::Thumbnail)->kind, store::ResourceKind::Thumbnail);
    }

    void video()
    {
        PhotoSpec s = spec(u"A6"_s, PhotoSpec::Video);
        s.durationMs = 6472;
        s.edited = true;
        s.filename = u"IMG_7405.MOV"_s;
        const store::Asset a = sync::Mapper::toAsset(parse(s));
        QCOMPARE(a.mediaKind, store::MediaKind::Video);
        QCOMPARE(a.durationMs, 6472);
        QCOMPARE(a.itemType, u"com.apple.quicktime-movie"_s);
        QVERIFY(a.resource(store::ResourceKind::VideoSmall));
        QVERIFY(a.resource(store::ResourceKind::VideoMedium));
        QCOMPARE(a.resource(store::ResourceKind::EditedVideo)->size, 777777);
    }

    void referenceRecords()
    {
        QFile f(QStringLiteral(NIMBUS_TEST_DATA "/icloudpd_listing_page.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const AssetPage page = PhotosParser::parseAssetPage(QJsonDocument::fromJson(f.readAll()).object(), u"PrimarySync"_s, 0);
        QCOMPARE(page.photos.size(), 4);
        const sync::Mapper::PhotoBatch batch = sync::Mapper::split(page.photos);
        QCOMPARE(batch.pairs.size(), 4);
        const store::Asset &live = batch.pairs[0];
        QCOMPARE(live.filename, u"IMG_7409.JPG"_s);
        QCOMPARE(live.mediaKind, store::MediaKind::LivePhoto);
        QVERIFY(live.resource(store::ResourceKind::LiveVideo));
        const store::Asset &screenshot = batch.pairs[1];
        QVERIFY(screenshot.flags.testFlag(store::AssetFlag::Screenshot));
        QVERIFY(screenshot.adjusted);
        QVERIFY(screenshot.resource(store::ResourceKind::Edited));
        const store::Asset &movie = batch.pairs[2];
        QCOMPARE(movie.mediaKind, store::MediaKind::Video);
        QCOMPARE(movie.durationMs, 6472);
        QCOMPARE(movie.fileSize, 36491351);
    }

    void albums()
    {
        AlbumRecord root;
        root.recordName = u"----Root-Folder----"_s;
        QVERIFY(!sync::Mapper::toAlbum(root));
        AlbumRecord smart;
        smart.recordName = u"S"_s;
        smart.albumType = int(AlbumType::Smart);
        QVERIFY(!sync::Mapper::toAlbum(smart));
        AlbumRecord folder;
        folder.zoneName = u"PrimarySync"_s;
        folder.recordName = u"F"_s;
        folder.name = u"Trips"_s;
        folder.albumType = int(AlbumType::Folder);
        folder.parentId = u"----Root-Folder----"_s;
        const auto f = sync::Mapper::toAlbum(folder);
        QVERIFY(f);
        QCOMPARE(f->kind, store::AlbumKind::Folder);
        QVERIFY(f->parentRecordName.isEmpty());
        AlbumRecord album;
        album.recordName = u"AL"_s;
        album.name = u"Rome"_s;
        album.parentId = u"F"_s;
        album.position = 2048;
        const auto a = sync::Mapper::toAlbum(album);
        QCOMPARE(a->kind, store::AlbumKind::Album);
        QCOMPARE(a->parentRecordName, u"F"_s);
        QCOMPARE(a->position, 2048);

        QString asset;
        QString container;
        QVERIFY(sync::Mapper::splitRelationName(u"F2A23C38-0020-IN-ALBUM-9"_s, &asset, &container));
        QCOMPARE(asset, u"F2A23C38-0020"_s);
        QCOMPARE(container, u"ALBUM-9"_s);
        QVERIFY(!sync::Mapper::splitRelationName(u"F2A23C38-0020"_s, &asset, &container));
        QCOMPARE(sync::Mapper::relationName(u"X"_s, u"Y"_s), u"X-IN-Y"_s);

        const auto smartAlbums = sync::Mapper::smartAlbums(u"PrimarySync"_s, PhotosZoneKind::Primary);
        QVERIFY(smartAlbums.size() >= 4);
        for (const auto &s : smartAlbums) {
            QCOMPARE(s.kind, store::AlbumKind::Smart);
            QVERIFY(store::View::forSmartAlbum(s.smart));
            QVERIFY(s.recordName.startsWith(u"nimbus-smart-"_s));
        }
        QVERIFY(sync::Mapper::smartAlbums(u"SharedSync-1"_s, PhotosZoneKind::SharedLibrary).isEmpty());
    }

    void zones()
    {
        PhotoZone z;
        z.id.zoneName = u"SharedSync-ABC"_s;
        z.id.ownerRecordName = u"_o"_s;
        z.kind = PhotosZoneKind::SharedLibrary;
        const store::Zone sz = sync::Mapper::toZone(z);
        QCOMPARE(sz.name, u"SharedSync-ABC"_s);
        QCOMPARE(sz.kind, store::ZoneKind::SharedLibrary);
        QCOMPARE(sz.owner, u"_o"_s);
        QCOMPARE(sz.scope, store::ZoneScope::Private);
        z.id.database = icloud::PhotosDatabase::Shared;
        QCOMPARE(sync::Mapper::toZone(z).scope, store::ZoneScope::Shared);
        QCOMPARE(sync::Mapper::zoneKind(PhotosZoneKind::Primary), store::ZoneKind::Private);
        QCOMPARE(sync::Mapper::zoneKind(PhotosZoneKind::SharedAlbum), store::ZoneKind::SharedStream);
    }

    void sharedAlbum()
    {
        const store::Album a = sync::Mapper::sharedAlbum(u"SharedCollection-1"_s, u"Hiking Club"_s);
        QCOMPARE(a.zone, u"SharedCollection-1"_s);
        QCOMPARE(a.recordName, sync::Mapper::sharedAlbumRecordName());
        QCOMPARE(a.kind, store::AlbumKind::SharedAlbum);
        QCOMPARE(a.name, u"Hiking Club"_s);
        QVERIFY(a.parentRecordName.isEmpty());
        const auto members = sync::Mapper::sharedAlbumMembers({u"A-1"_s, u"A-2"_s});
        QCOMPARE(members.size(), 2);
        QCOMPARE(members.at(0).assetRecordName, u"A-1"_s);
        QVERIFY(members.at(0).position < members.at(1).position);
        QVERIFY(members.at(1).relationRecordName.isEmpty()); // nothing to remove on the server: read-only
        PhotoZone z;
        z.id.zoneName = u"SharedCollection-1"_s;
        z.id.database = icloud::PhotosDatabase::Shared;
        z.kind = PhotosZoneKind::SharedAlbum;
        QCOMPARE(sync::Mapper::toZone(z).kind, store::ZoneKind::SharedStream);
        QCOMPARE(sync::Mapper::toZone(z).scope, store::ZoneScope::Shared);
    }

    void applySplitsAndRetriesMasters()
    {
        QTemporaryDir dir;
        auto lib = store::Library::open(dir.filePath(u"lib.sqlite"_s));
        QVERIFY(lib);
        // A master change that arrives before its asset is returned as unmatched…
        sync::Mapper::PhotoBatch first;
        first.masterOnly << sync::Mapper::toAsset(parse(spec(u"B1"_s), false, true));
        auto r = sync::Mapper::applyPhotos(*lib, first);
        QVERIFY(r.ok);
        QCOMPARE(r.unmatchedMasters.size(), 1);
        // …and applied once the asset exists.
        sync::Mapper::PhotoBatch second;
        second.assetOnly << sync::Mapper::toAsset(parse(spec(u"B1"_s), true, false));
        r = sync::Mapper::applyPhotos(*lib, second, r.unmatchedMasters);
        QVERIFY(r.ok);
        QVERIFY(r.unmatchedMasters.isEmpty());
        const auto stored = lib->asset(u"PrimarySync"_s, u"B1"_s);
        QVERIFY(stored);
        QCOMPARE(stored->filename, u"IMG_0001.HEIC"_s);
        QVERIFY(stored->resource(store::ResourceKind::Original));
        QVERIFY(stored->assetDate.isValid());
    }
};

QTEST_GUILESS_MAIN(TestMapper)
#include "tst_mapper.moc"
