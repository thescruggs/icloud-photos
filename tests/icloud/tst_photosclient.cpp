// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photosclient.h>
#include <icloud/photosparser.h>
#include <icloud/session.h>

#include "fakephotos.h"

#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTimeZone>
#include <QTest>

using namespace icloud;
using namespace fake;

namespace
{

template<typename T>
PhotosResult<T> await(const std::function<void(PhotosClient::Callback<T>)> &start, int timeoutMs = 5000)
{
    bool done = false;
    PhotosResult<T> result;
    start([&](const PhotosResult<T> &r) {
        result = r;
        done = true;
    });
    QElapsedTimer t;
    t.start();
    while (!done && t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QTest::qWait(1);
    }
    if (!done) {
        result.error = PhotosError::make(PhotosError::Kind::Protocol, u"test timeout"_s);
    }
    return result;
}

QJsonObject loadFixture(const QString &name)
{
    QFile f(QStringLiteral(NIMBUS_TEST_DATA "/") + name);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QJsonDocument::fromJson(f.readAll()).object();
}

PhotoSpec photo(int i, PhotoSpec::Kind kind = PhotoSpec::Photo)
{
    PhotoSpec s;
    s.asset = u"A-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.filename = u"IMG_%1.HEIC"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.assetDateMs = 1500000000000 + qint64(i) * 60000;
    s.addedDateMs = s.assetDateMs + 1000;
    s.kind = kind;
    return s;
}

} // namespace

class TestPhotosClient : public QObject
{
    Q_OBJECT

    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<PhotosClient> client;

private Q_SLOTS:
    void init()
    {
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<PhotosClient>(env->session.get());
        PhotosClient::RetryPolicy policy;
        policy.baseDelayMs = 10;
        policy.maxDelayMs = 2000;
        client->setRetryPolicy(policy);
    }

    void cleanup()
    {
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        QVERIFY2(env->apple.failures.isEmpty(), qPrintable(env->apple.failures.join(u'\n')));
        client.reset();
        env.reset();
    }

    void databaseUrls()
    {
        QCOMPARE(client->databaseUrl(PhotosDatabase::Private),
                 QUrl(u"https://p42-ckdatabasews.icloud.com:443/database/1/com.apple.photos.cloud/production/private"_s));
        QCOMPARE(client->databaseUrl(PhotosDatabase::Shared),
                 QUrl(u"https://p42-ckdatabasews.icloud.com:443/database/1/com.apple.photos.cloud/production/shared"_s));
    }

    void zoneList()
    {
        env->server.zone(u"SharedSync-6E1C0494-1BF4-4928-BD07-3FD81633193E"_s);
        auto &sharedAlbum = env->server.zone(u"SharedCollection-1234"_s);
        sharedAlbum.shared = true;
        const auto r = await<QList<PhotoZone>>([&](auto cb) {
            client->discoverZones(nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(r.value.size(), 3);
        QHash<QString, PhotoZone> byName;
        for (const auto &z : r.value) {
            byName.insert(z.id.zoneName, z);
        }
        QCOMPARE(byName[u"PrimarySync"_s].kind, PhotosZoneKind::Primary);
        QCOMPARE(byName[u"PrimarySync"_s].id.database, PhotosDatabase::Private);
        QCOMPARE(byName[u"PrimarySync"_s].id.ownerRecordName, u"_owner123"_s);
        QVERIFY(byName[u"PrimarySync"_s].syncToken.startsWith(u"TOKEN-PrimarySync-"_s));
        QCOMPARE(byName[u"SharedSync-6E1C0494-1BF4-4928-BD07-3FD81633193E"_s].kind, PhotosZoneKind::SharedLibrary);
        QCOMPARE(byName[u"SharedCollection-1234"_s].kind, PhotosZoneKind::SharedAlbum);
        QCOMPARE(byName[u"SharedCollection-1234"_s].id.database, PhotosDatabase::Shared);
        QCOMPARE(client->zoneId(u"SharedCollection-1234"_s).database, PhotosDatabase::Shared);
        QCOMPARE(env->server.matching(u"/production/private/zones/list"_s).size(), 1);
        QCOMPARE(env->server.matching(u"/production/shared/zones/list"_s).size(), 1);
    }

    void zoneListParsesReferenceFixture()
    {
        // pyicloud tests/fixtures/photos_zones_list_response.json, plus an error entry and a deleted zone.
        const QJsonObject json = QJsonDocument::fromJson(R"({"zones":[
            {"zoneID":{"zoneName":"PrimarySync","ownerRecordName":"OWNER_RECORD_NAME_001","zoneType":"REGULAR_CUSTOM_ZONE"},"syncToken":"SYNC_TOKEN_101","deleted":false},
            {"zoneID":{"zoneName":"CustomZone","ownerRecordName":"OWNER_RECORD_NAME_001","zoneType":"REGULAR_CUSTOM_ZONE"},"deleted":false},
            {"zoneID":{"zoneName":"Gone"},"deleted":true},
            {"zoneID":{"zoneName":"Broken"},"serverErrorCode":"ZONE_NOT_FOUND"},
            {"deleted":false}]})")
                                     .object();
        ParseStats st;
        const auto zones = PhotosParser::parseZones(json, PhotosDatabase::Private, &st);
        QCOMPARE(zones.size(), 4);
        QCOMPARE(zones[0].syncToken, u"SYNC_TOKEN_101"_s);
        QCOMPARE(zones[1].kind, PhotosZoneKind::Other);
        QVERIFY(zones[2].deleted);
        QCOMPARE(zones[3].serverErrorCode, u"ZONE_NOT_FOUND"_s);
        QCOMPARE(st.skipped, 1);
    }

    void indexingCheck()
    {
        auto r = await<IndexingState>([&](auto cb) {
            client->checkIndexingState(ZoneId::primary(), nullptr, cb);
        });
        QVERIFY(r.ok());
        QVERIFY(r.value.isFinished());
        QCOMPARE(r.value.progress, 100);
        QVERIFY(r.value.syncToken.startsWith(u"TOKEN-PrimarySync-"_s));
        const QJsonObject body = QJsonDocument::fromJson(env->server.requests.last().body).object();
        QCOMPARE(body.value("query"_L1).toObject().value("recordType"_L1).toString(), u"CheckIndexingState"_s);
        QCOMPARE(body.value("zoneID"_L1).toObject().value("zoneName"_L1).toString(), u"PrimarySync"_s);

        env->server.indexingState = u"RUNNING"_s;
        r = await<IndexingState>([&](auto cb) {
            client->checkIndexingState(ZoneId::primary(), nullptr, cb);
        });
        QVERIFY(r.ok());
        QVERIFY(!r.value.isFinished());
        QCOMPARE(r.value.state, u"RUNNING"_s);

        // pyicloud tests/fixtures/photos_indexing_not_finished_response.json
        const auto st = PhotosParser::parseIndexingState(QJsonDocument::fromJson(R"({"records":[{"recordName":"INDEXING_STATE_RECORD_001",
            "recordType":"CheckIndexingState","fields":{"state":{"value":"NOT_FINISHED"}}}]})")
                                                             .object());
        QVERIFY(st);
        QCOMPARE(st->state, u"NOT_FINISHED"_s);
    }

    void multiPageQuery()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i), false);
        }
        int rank = 0;
        QStringList names;
        int pages = 0;
        for (;;) {
            const auto r = await<AssetPage>([&](auto cb) {
                client->queryAssets(ZoneId::primary(), AssetList::all(), rank, nullptr, cb);
            });
            QVERIFY2(r.ok(), qPrintable(r.error.toString()));
            ++pages;
            if (r.value.isLast()) {
                break;
            }
            for (const auto &p : r.value.photos) {
                names << p.assetRecordName;
            }
            rank = r.value.nextRank();
        }
        QCOMPARE(pages, 4); // 100 + 100 + 50 + empty
        QCOMPARE(names.size(), 250);
        // Rank 0 is the newest item, as on the real service.
        QCOMPARE(names.first(), u"A-0249"_s);
        QCOMPARE(names.last(), u"A-0000"_s);
        const QJsonObject body = QJsonDocument::fromJson(env->server.requests.first().body).object();
        QCOMPARE(body.value("resultsLimit"_L1).toInt(), 200);
        QCOMPARE(body.value("query"_L1).toObject().value("recordType"_L1).toString(), u"CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_s);
        QVERIFY(body.value("desiredKeys"_L1).toArray().contains(u"resOriginalVidComplRes"_s));
        QVERIFY(body.value("desiredKeys"_L1).toArray().contains(u"filenameEnc"_s));
    }

    void hiddenAndDeletedLists()
    {
        auto h = photo(1);
        h.hidden = true;
        auto d = photo(2);
        d.deleted = true;
        env->server.addPhoto(photo(0), false);
        env->server.addPhoto(h, false);
        env->server.addPhoto(d, false);
        auto r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::hidden(), 0, nullptr, cb);
        });
        QVERIFY(r.ok());
        QCOMPARE(r.value.photos.size(), 1);
        QVERIFY(r.value.photos.first().hidden);
        r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::recentlyDeleted(), 0, nullptr, cb);
        });
        QVERIFY(r.ok());
        QCOMPARE(r.value.photos.size(), 1);
        QVERIFY(r.value.photos.first().deleted);
        QVERIFY(r.value.photos.first().expungedDate.isValid());
    }

    void perAlbumQuery()
    {
        for (int i = 0; i < 5; ++i) {
            env->server.addPhoto(photo(i), false);
        }
        env->server.addAlbum(albumRecord(u"ALBUM-1"_s, u"Trip"_s));
        env->server.addRelation(u"A-0003"_s, u"ALBUM-1"_s, 2048);
        env->server.addRelation(u"A-0001"_s, u"ALBUM-1"_s, 1024);
        env->server.sendRelationsWithAlbumQuery = true;
        const auto r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::album(u"ALBUM-1"_s), 0, nullptr, cb);
        });
        QVERIFY(r.ok());
        QCOMPARE(r.value.photos.size(), 2);
        QCOMPARE(r.value.photos[0].assetRecordName, u"A-0003"_s); // newest first
        QCOMPARE(r.value.relations.size(), 2);
        QCOMPARE(r.value.relations[0].containerId, u"ALBUM-1"_s);
        QCOMPARE(r.value.relations[0].position, 2048);
        QCOMPARE(r.value.relations[0].recordName, u"A-0003-IN-ALBUM-1"_s);
        const QJsonObject q = QJsonDocument::fromJson(env->server.requests.last().body).object().value("query"_L1).toObject();
        QCOMPARE(q.value("recordType"_L1).toString(), u"CPLContainerRelationLiveByAssetDate"_s);
        bool hasParent = false;
        for (const QJsonValue &f : q.value("filterBy"_L1).toArray()) {
            if (f.toObject().value("fieldName"_L1).toString() == "parentId"_L1) {
                hasParent = f.toObject().value("fieldValue"_L1).toObject().value("value"_L1).toString() == "ALBUM-1"_L1;
            }
        }
        QVERIFY(hasParent);
    }

    void counts()
    {
        for (int i = 0; i < 7; ++i) {
            auto p = photo(i);
            p.hidden = i == 5;
            p.deleted = i == 6;
            env->server.addPhoto(p, false);
        }
        env->server.addRelation(u"A-0001"_s, u"ALBUM-1"_s, 1);
        const QStringList ids{AssetList::all().countId(),
                              AssetList::hidden().countId(),
                              AssetList::recentlyDeleted().countId(),
                              AssetList::album(u"ALBUM-1"_s).countId()};
        const auto r = await<CountResult>([&](auto cb) {
            client->countAssets(ZoneId::primary(), ids, nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(r.value.value(ids[0]), 5);
        QCOMPARE(r.value.value(ids[1]), 1);
        QCOMPARE(r.value.value(ids[2]), 1);
        QCOMPARE(r.value.value(ids[3]), 1);
        const QJsonObject body = QJsonDocument::fromJson(env->server.requests.last().body).object();
        QCOMPARE(env->server.requests.last().url.path(), u"/database/1/com.apple.photos.cloud/production/private/internal/records/query/batch"_s);
        const QJsonObject first = body.value("batch"_L1).toArray().first().toObject();
        QCOMPARE(first.value("zoneWide"_L1).toBool(), true);
        QCOMPARE(first.value("query"_L1).toObject().value("recordType"_L1).toString(), u"HyperionIndexCountLookup"_s);
        QCOMPARE(ids[3], u"CPLContainerRelationNotDeletedByAssetDate:ALBUM-1"_s);

        // The icloudpd cassette answer: entries keyed by recordName.
        const auto parsed = PhotosParser::parseCounts(QJsonDocument::fromJson(R"({"batch":[{"records":[{"recordName":"CPLAssetByAddedDate",
            "recordType":"IndexCountResult","fields":{"itemCount":{"value":33161,"type":"INT64"}}}]}]})")
                                                          .object(),
                                                      {u"CPLAssetByAddedDate"_s});
        QCOMPARE(parsed.value(u"CPLAssetByAddedDate"_s), 33161);
    }

    void albumsAndFolders()
    {
        env->server.albumPageSize = 1; // exercise continuationMarker paging
        env->server.addAlbum(albumRecord(u"FOLDER-1"_s, u"Travel"_s, 3, {}, 10));
        env->server.addAlbum(albumRecord(u"ALBUM-1"_s, u"Bilderrahmen"_s, 0, {}, 654));
        env->server.addAlbum(albumRecord(u"ALBUM-2"_s, u"Jöring"_s, 0, u"FOLDER-1"_s, 1032));
        auto deleted = albumRecord(u"ALBUM-3"_s, u"Old"_s);
        QJsonObject f = deleted.value("fields"_L1).toObject();
        f.insert(u"isDeleted"_s, intField(1));
        deleted.insert(u"fields"_s, f);
        env->server.addAlbum(deleted);
        const auto r = await<QList<AlbumRecord>>([&](auto cb) {
            client->listAlbums(ZoneId::primary(), nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(r.value.size(), 3);
        QHash<QString, AlbumRecord> by;
        for (const auto &a : r.value) {
            by.insert(a.recordName, a);
        }
        QVERIFY(by[u"FOLDER-1"_s].isFolder());
        QCOMPARE(by[u"FOLDER-1"_s].name, u"Travel"_s);
        QCOMPARE(by[u"ALBUM-1"_s].name, u"Bilderrahmen"_s);
        QCOMPARE(by[u"ALBUM-1"_s].position, 654);
        QCOMPARE(by[u"ALBUM-2"_s].name, u"Jöring"_s);
        QCOMPARE(by[u"ALBUM-2"_s].parentId, u"FOLDER-1"_s);
        QVERIFY(!by.contains(u"----Root-Folder----"_s));
        // top level: root + 3 albums (+deleted) one per page, then the folder's child
        QVERIFY(env->server.matching(u"/records/query"_s, u"CPLAlbumByPositionLive"_s).size() >= 5);
    }

    void changesWithDeletesAndPaging()
    {
        env->server.changesPageSize = 3;
        auto &z = env->server.zone();
        const QString start = env->server.token(z);
        env->server.addPhoto(photo(1)); // master + asset
        env->server.addPhoto(photo(2));
        auto changed = photo(1);
        changed.favorite = true;
        env->server.updatePhoto(changed);
        env->server.removePhoto(u"A-0002"_s);
        env->server.addAlbum(albumRecord(u"ALBUM-9"_s, u"New"_s), u"PrimarySync"_s, true);
        env->server.addRelation(u"A-0001"_s, u"ALBUM-9"_s, 5, u"PrimarySync"_s, true);

        QString token = start;
        QList<ZoneChanges> pages;
        for (int guard = 0; guard < 10; ++guard) {
            const auto r = await<ZoneChanges>([&](auto cb) {
                client->fetchChanges(ZoneId::primary(), token, nullptr, cb);
            });
            QVERIFY2(r.ok(), qPrintable(r.error.toString()));
            pages.append(r.value);
            token = r.value.syncToken;
            if (!r.value.moreComing) {
                break;
            }
        }
        QCOMPARE(pages.size(), 3); // 9 log entries, 3 per page
        QVERIFY(pages[0].moreComing);
        QVERIFY(!pages.last().moreComing);
        QCOMPARE(token, env->server.token(z));
        int pairs = 0;
        int assetOnly = 0;
        int masterOnly = 0;
        int tombstones = 0;
        bool sawFavorite = false;
        QList<RelationRecord> relations;
        QList<AlbumRecord> albums;
        for (const auto &p : std::as_const(pages)) {
            for (const auto &rec : p.photos) {
                if (rec.hasAsset && rec.hasMaster) {
                    ++pairs;
                } else if (rec.hasAsset) {
                    ++assetOnly;
                    sawFavorite |= rec.favorite;
                } else {
                    ++masterOnly;
                }
            }
            tombstones += p.tombstones.size();
            relations += p.relations;
            albums += p.albums;
        }
        // page 1: M1 A1 M2 -> pair(1) + master-only(2); page 2: A2, A1', T(A2) -> asset-only x2, tombstone
        QCOMPARE(pairs, 1);
        QCOMPARE(masterOnly, 1);
        QCOMPARE(assetOnly, 2);
        QVERIFY(sawFavorite);
        QCOMPARE(tombstones, 2);
        QCOMPARE(albums.size(), 1);
        QCOMPARE(relations.size(), 1);
        QCOMPARE(relations.first().itemId, u"A-0001"_s);
        const QJsonObject body = QJsonDocument::fromJson(env->server.matching(u"/changes/zone"_s).first().body).object();
        const QJsonObject zr = body.value("zones"_L1).toArray().first().toObject();
        QCOMPARE(zr.value("syncToken"_L1).toString(), start);
        QCOMPARE(zr.value("reverse"_L1).toBool(true), false);
    }

    void changesReferenceFixture()
    {
        // pyicloud tests/fixtures/photos_zone_changes_response.json (zones[0]).
        const QJsonObject json = QJsonDocument::fromJson(R"({"zoneID":{"zoneName":"PrimarySync","ownerRecordName":"OWNER_RECORD_NAME_001"},
            "syncToken":"SYNC_TOKEN_103","moreComing":false,"records":[
            {"recordName":"ASSET_RECORD_ID_101","recordType":"CPLAsset","fields":{"isDeleted":{"type":"INT64","value":0}},
             "modified":{"timestamp":1775666233042},"deleted":false},
            {"recordName":"ALBUM_RECORD_ID_999","deleted":true},
            {"recordName":"SharedLibraryQuota-X","recordType":"CPLSharedLibraryQuota","fields":{}}]})")
                                     .object();
        const ZoneChanges c = PhotosParser::parseZoneChanges(json, ZoneId::primary());
        QCOMPARE(c.syncToken, u"SYNC_TOKEN_103"_s);
        QCOMPARE(c.tombstones.size(), 1);
        QCOMPARE(c.tombstones.first().recordName, u"ALBUM_RECORD_ID_999"_s);
        // The asset has no masterRef: skipped and counted, not fatal.
        QCOMPARE(c.photos.size(), 0);
        QCOMPARE(c.stats.skipReasons.value(u"asset without masterRef"_s), 1);
        QCOMPARE(c.stats.otherRecordTypes.value(u"CPLSharedLibraryQuota"_s), 1);
    }

    void changesTokenExpired()
    {
        auto &z = env->server.zone();
        const QString old = env->server.token(z);
        env->server.addPhoto(photo(1));
        z.expiredBelow = z.seq;
        const auto r = await<ZoneChanges>([&](auto cb) {
            client->fetchChanges(ZoneId::primary(), old, nullptr, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::SyncTokenExpired);
        QCOMPARE(r.error.serverErrorCode, u"CHANGE_TOKEN_EXPIRED"_s);
    }

    void lookupRefreshesUrls()
    {
        env->server.addPhoto(photo(7), false);
        const auto r = await<LookupResult>([&](auto cb) {
            client->lookup(ZoneId::primary(), {u"M-A-0007"_s, u"A-0007"_s, u"NOPE"_s}, nullptr, cb);
        });
        QVERIFY(r.ok());
        QCOMPARE(r.value.photos.size(), 1);
        QVERIFY(r.value.photos.first().hasAsset && r.value.photos.first().hasMaster);
        QVERIFY(r.value.photos.first().resource(VersionKind::Original)->downloadUrl.isValid());
        QCOMPARE(r.value.notFound, QStringList{u"NOPE"_s});
        const QJsonObject body = QJsonDocument::fromJson(env->server.requests.last().body).object();
        QCOMPARE(body.value("records"_L1).toArray().size(), 3);
        QVERIFY(body.value("desiredKeys"_L1).isArray());
    }

    void parsesReferenceRecords()
    {
        // Four pairs from icloudpd tests/vcr_cassettes/listing_photos.yml (interaction 7).
        const QJsonObject page = loadFixture(u"icloudpd_listing_page.json"_s);
        QVERIFY(!page.isEmpty());
        const AssetPage p = PhotosParser::parseAssetPage(page, u"PrimarySync"_s, 0);
        QCOMPARE(p.assetRecords, 4);
        QCOMPARE(p.photos.size(), 4);
        QCOMPARE(p.stats.skipped, 0);
        QVERIFY(!p.continuationMarker.isEmpty());

        const PhotoRecord &live = p.photos[0];
        QCOMPARE(live.assetRecordName, u"F2A23C38-0020-42FE-A273-2923ADE3CAED"_s);
        QCOMPARE(live.masterRecordName, u"AY6c+BsE0jjaXx9tmVGJM1D2VcEO"_s);
        QCOMPARE(live.assetChangeTag, u"49lh"_s);
        QCOMPARE(live.masterChangeTag, u"49lb"_s);
        QCOMPARE(live.filename, u"IMG_7409.JPG"_s);
        QCOMPARE(live.itemType, u"public.jpeg"_s);
        QCOMPARE(live.mediaKind, PhotoMediaKind::LivePhoto);
        QCOMPARE(live.width, 4032);
        QCOMPARE(live.height, 3024);
        QCOMPARE(live.assetDate, QDateTime::fromMSecsSinceEpoch(1533021744816, QTimeZone::UTC));
        QCOMPARE(live.addedDate, QDateTime::fromMSecsSinceEpoch(1533021746602, QTimeZone::UTC));
        QCOMPARE(live.timeZoneOffset, 25200);
        QCOMPARE(live.livePhotoDurationMs, 2768);
        QVERIFY(!live.adjusted);
        QVERIFY(live.location);
        QCOMPARE(live.location->latitude, 18.82285);
        QCOMPARE(live.location->longitude, 98.96340333333333);
        QVERIFY(live.location->altitude);
        const ResourceVersion *orig = live.resource(VersionKind::Original);
        QVERIFY(orig);
        QCOMPARE(orig->size, 1884695);
        QCOMPARE(orig->fileChecksum, u"AY6c+BsE0jjaXx9tmVGJM1D2VcEO"_s);
        QCOMPARE(orig->fileType, u"public.jpeg"_s);
        QCOMPARE(orig->width, 4032);
        QVERIFY(orig->downloadUrl.toString().startsWith(u"https://cvws.icloud-content.com/B/"_s));
        QVERIFY(live.resource(VersionKind::LiveVideo));
        QCOMPARE(live.resource(VersionKind::LiveVideo)->size, 3294075);
        QVERIFY(live.resource(VersionKind::Thumb));
        QVERIFY(live.resource(VersionKind::Medium));
        QVERIFY(live.resource(VersionKind::VideoSmall));
        QVERIFY(live.resource(VersionKind::VideoMedium));

        const PhotoRecord &edited = p.photos[1];
        QCOMPARE(edited.filename, u"IMG_7388.PNG"_s);
        QVERIFY(edited.adjusted);
        QCOMPARE(edited.adjustmentType, u"ScreenshotServices"_s);
        QVERIFY(edited.isScreenshot);
        QVERIFY(edited.resourceOn(VersionKind::Full, true));
        QVERIFY(edited.resourceOn(VersionKind::Thumb, true));
        QVERIFY(edited.resourceOn(VersionKind::Thumb, false));
        QCOMPARE(edited.resource(VersionKind::Thumb, true)->onAssetRecord, true);

        const PhotoRecord &video = p.photos[2];
        QCOMPARE(video.mediaKind, PhotoMediaKind::Video);
        QCOMPARE(video.durationMs, 6472);
        QCOMPARE(video.resource(VersionKind::Original)->size, 36491351);
        QCOMPARE(video.location->latitude, 18.823);

        QCOMPARE(p.stats.locationsDecoded, 2);
        QVERIFY(p.stats.locationKeys.contains(u"lat"_s));
        QCOMPARE(p.stats.assetSubtypes.value(u"assetSubtype=0 assetSubtypeV2=3"_s), 2);
    }

    void parsesGeneratedRecords()
    {
        PhotoSpec s = photo(3, PhotoSpec::Live);
        s.caption = u"Grandma's 90th 🎂"_s;
        s.favorite = true;
        s.withLocation = true;
        s.edited = true;
        ParseStats st;
        const auto rec = PhotosParser::parsePhoto(assetRecord(s), masterRecord(s), u"PrimarySync"_s, &st);
        QVERIFY(rec);
        QCOMPARE(rec->caption, s.caption);
        QVERIFY(rec->favorite);
        QCOMPARE(rec->location->latitude, 37.7749);
        QCOMPARE(rec->location->longitude, -122.4194);
        QCOMPARE(*rec->location->altitude, 16.5);
        QCOMPARE(rec->mediaKind, PhotoMediaKind::LivePhoto);
        QVERIFY(rec->adjusted);
        QVERIFY(rec->resourceOn(VersionKind::Full, true));
        QCOMPARE(st.unknownFields.size(), 0);
    }

    static QByteArray xmlLocation(const QByteArray &dict)
    {
        return QByteArray("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                          "<plist version=\"1.0\">\n<dict>\n")
            + dict + "</dict>\n</plist>\n";
    }

    void decodesXmlPlistLocations()
    {
        // The shape of the "undecodable" locations of a real account: an XML plist
        // (keys as in a scrubbed live answer: horzAcc, vertAcc, alt, course, lat, lon, speed).
        const QByteArray xml = xmlLocation(
            "\t\t<key>horzAcc</key>\n\t\t<real>5.0</real>\n\n\t\t<key>vertAcc</key>\n\t\t<real>3.5</real>\n"
            "\t\t<key>alt</key>\n\t\t<real>12.25</real>\n\t\t<key>course</key>\n\t\t<real>-1.0</real>\n"
            "\t\t<key>lat</key>\n\t\t<real>-33.8688</real>\n\t\t<key>lon</key>\n\t\t<real>151.2093</real>\n"
            "\t\t<key>speed</key>\n\t\t<real>0.0</real>\n");
        const auto d = PhotosParser::decodeLocationDetailed(xml.toBase64());
        QVERIFY(d.location);
        QCOMPARE(d.location->latitude, -33.8688);
        QCOMPARE(d.location->longitude, 151.2093);
        QCOMPARE(*d.location->altitude, 12.25);
        QCOMPARE(d.outcome, u"decoded (XML plist)"_s);
        QCOMPARE(d.keys.size(), 7);

        // locationV2Enc alone is read too, and counted per outcome.
        PhotoSpec s = photo(1);
        QJsonObject asset = assetRecord(s);
        QJsonObject f = asset.value("fields"_L1).toObject();
        f.insert(u"locationV2Enc"_s, typed(QString::fromLatin1(xml.toBase64()), u"ENCRYPTED_BYTES"_s));
        asset.insert(u"fields"_s, f);
        ParseStats st;
        const auto rec = PhotosParser::parsePhoto(asset, masterRecord(s), u"PrimarySync"_s, &st);
        QVERIFY(rec && rec->location);
        QCOMPARE(st.locationsDecoded, 1);
        QCOMPARE(st.locationOutcomes.value(u"decoded (XML plist)"_s), 1);
    }

    void classifiesUndecodableLocations()
    {
        auto outcome = [](const QByteArray &b64) {
            return PhotosParser::decodeLocationDetailed(b64).outcome;
        };
        QCOMPARE(outcome(""), u"empty value"_s);
        QCOMPARE(outcome("not base64 at all!"), u"not base64"_s);
        QCOMPARE(outcome(QByteArray("bplist00garbage-garbage-garbage-garbage-garbage").toBase64()), u"binary plist: parse error"_s);
        QCOMPARE(outcome(xmlLocation("<key>lat</key><real>1</real").toBase64()), u"XML plist: parse error"_s);
        QCOMPARE(outcome(xmlLocation("<key>latitude</key><real>1</real>").toBase64()), u"XML plist: no lat/lon keys"_s);
        QCOMPARE(outcome(xmlLocation("<key>lat</key><real>100</real><key>lon</key><real>1</real>").toBase64()), u"XML plist: coordinates not numbers or out of range"_s);
        QCOMPARE(outcome(QByteArray("lat=1,lon=2 as plain text").toBase64()), u"not a plist (text, 25 bytes)"_s);
        QByteArray random;
        for (int i = 0; i < 64; ++i) {
            random.append(char((i * 151 + 7) & 0xff));
        }
        QCOMPARE(outcome(random.toBase64()), u"not a plist (binary, 64 bytes: encrypted-looking)"_s);
        QCOMPARE(outcome(locationEncValue().toLatin1()), u"decoded (binary plist)"_s);

        // An empty value is no location, not an undecodable one.
        {
            QJsonObject asset = assetRecord(photo(3));
            QJsonObject f = asset.value("fields"_L1).toObject();
            f.insert(u"locationEnc"_s, typed(QString(), u"ENCRYPTED_BYTES"_s));
            asset.insert(u"fields"_s, f);
            ParseStats es;
            const auto rec = PhotosParser::parsePhoto(asset, masterRecord(photo(3)), u"PrimarySync"_s, &es);
            QVERIFY(rec && !rec->location);
            QCOMPARE(es.locationsUndecodable, 0);
            QCOMPARE(es.locationOutcomes.value(u"empty value"_s), 1);
        }

        // Without any location field: counted as such, not as undecodable.
        ParseStats st;
        QVERIFY(PhotosParser::parsePhoto(assetRecord(photo(2)), masterRecord(photo(2)), u"PrimarySync"_s, &st));
        QCOMPARE(st.locationsUndecodable, 0);
        QCOMPARE(st.locationOutcomes.value(u"no location field"_s), 1);
    }

    void unsupportedVideoOriginalIsAVideo()
    {
        // 12 items of a real account: itemType "unsupported" (an original iCloud
        // cannot play, e.g. AVI), with resVidSmall/resVidMed transcodes. Apple's
        // Video album counts them.
        PhotoSpec s = photo(4, PhotoSpec::Video);
        s.durationMs = 4000;
        QJsonObject master = masterRecord(s);
        QJsonObject f = master.value("fields"_L1).toObject();
        f.insert(u"itemType"_s, str(u"unsupported"_s));
        f.insert(u"resOriginalFileType"_s, str(u"unsupported"_s));
        master.insert(u"fields"_s, f);
        ParseStats st;
        auto rec = PhotosParser::parsePhoto(assetRecord(s), master, u"PrimarySync"_s, &st);
        QVERIFY(rec);
        QCOMPARE(rec->mediaKind, PhotoMediaKind::Video);
        QCOMPARE(st.kindSubtypes.value(u"video unsupported assetSubtype=0 assetSubtypeV2=0"_s), 1);
        // A GIF with a medium JPEG stays a photo; a Live Photo stays a Live Photo.
        PhotoSpec live = photo(5, PhotoSpec::Live);
        rec = PhotosParser::parsePhoto(assetRecord(live), masterRecord(live), u"PrimarySync"_s, &st);
        QCOMPARE(rec->mediaKind, PhotoMediaKind::LivePhoto);
        PhotoSpec gif = photo(6);
        QJsonObject gm = masterRecord(gif);
        QJsonObject gf = gm.value("fields"_L1).toObject();
        gf.insert(u"itemType"_s, str(u"com.compuserve.gif"_s));
        addResource(gf, u"resVidMed"_s, u"public.mpeg-4"_s, 10, 10, 100, u"GIFVID"_s);
        gm.insert(u"fields"_s, gf);
        rec = PhotosParser::parsePhoto(assetRecord(gif), gm, u"PrimarySync"_s, &st);
        QCOMPARE(rec->mediaKind, PhotoMediaKind::Photo);
        // dateExpunged on a master (sent with Recently Deleted items) is known, not reported.
        QJsonObject dm = masterRecord(photo(7));
        QJsonObject df = dm.value("fields"_L1).toObject();
        df.insert(u"dateExpunged"_s, timestamp(1700000000000));
        dm.insert(u"fields"_s, df);
        ParseStats st2;
        QVERIFY(PhotosParser::parsePhoto(assetRecord(photo(7)), dm, u"PrimarySync"_s, &st2));
        QVERIFY(st2.unknownFields.isEmpty());
    }

    void sharedStreamRecordShape()
    {
        // webgetassets as a live account answered it: null serverErrorCode on good
        // records, sizes in <prefix>FileSize, no assetDate on the asset.
        PhotoSpec s = photo(8, PhotoSpec::Live);
        const QJsonObject resp{{u"records"_s, QJsonArray{PhotosServer::streamRecord(masterRecord(s), s), PhotosServer::streamRecord(assetRecord(s), s)}}};
        const AssetPage page = PhotosParser::parseAssetPage(resp, u"SharedStream-G"_s, 0);
        QCOMPARE(page.stats.skipped, 0);
        QCOMPARE(page.photos.size(), 1);
        const PhotoRecord &p = page.photos.first();
        QCOMPARE(p.assetDate, QDateTime::fromMSecsSinceEpoch(s.assetDateMs, QTimeZone::UTC));
        QCOMPARE(p.resource(VersionKind::Thumb)->size, 66936);
        QCOMPARE(p.mediaKind, PhotoMediaKind::LivePhoto);
        QVERIFY(page.stats.unknownFields.isEmpty());
        QVERIFY(p.resource(VersionKind::Original)->downloadUrl.isValid());
    }

    void malformedRecordsAreSkipped()
    {
        auto good = photo(1);
        auto orphan = photo(2);
        QJsonObject weirdMaster = masterRecord(good);
        QJsonObject wf = weirdMaster.value("fields"_L1).toObject();
        wf.insert(u"brandNewField"_s, str(u"x"_s));
        addResource(wf, u"resHoloRes3D"_s, u"public.jpeg"_s, 1, 1, 10, u"HOLO"_s);
        weirdMaster.insert(u"fields"_s, wf);
        QJsonObject badFilename = masterRecord(photo(3));
        QJsonObject bf = badFilename.value("fields"_L1).toObject();
        bf.insert(u"filenameEnc"_s, typed(u"//79/A=="_s, u"ENCRYPTED_BYTES"_s)); // not UTF-8
        badFilename.insert(u"fields"_s, bf);
        const QJsonArray records{
            weirdMaster,
            assetRecord(good),
            assetRecord(orphan), // its master is missing
            QJsonObject{{u"recordType"_s, u"CPLAsset"_s}, {u"fields"_s, assetRecord(good).value("fields"_L1)}}, // no recordName
            QJsonObject{{u"recordType"_s, u"CPLAsset"_s}, {u"recordName"_s, u"X"_s}, {u"fields"_s, 5}}, // fields not an object
            QJsonObject{{u"recordType"_s, u"CPLMemory"_s}, {u"recordName"_s, u"MEM"_s}},
            QJsonObject{{u"recordName"_s, u"ERR"_s}, {u"recordType"_s, u"CPLAsset"_s}, {u"serverErrorCode"_s, u"ACCESS_DENIED"_s}},
            badFilename,
            assetRecord(photo(3)),
            u"not a record"_s,
        };
        env->server.scripted.push_back({u"/records/query"_s, jsonResponse(200, QJsonObject{{u"records"_s, records}})});
        const auto r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::all(), 0, nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        const AssetPage &p = r.value;
        QCOMPARE(p.photos.size(), 2);
        QCOMPARE(p.photos[0].assetRecordName, u"A-0001"_s);
        QCOMPARE(p.photos[1].filename, QString()); // undecodable name: kept, name empty
        QCOMPARE(p.assetRecords, 6); // advances startRank past skipped assets too
        QCOMPARE(p.stats.skipReasons.value(u"master record missing"_s), 1);
        QCOMPARE(p.stats.skipReasons.value(u"asset record without recordName"_s), 1);
        QCOMPARE(p.stats.skipReasons.value(u"asset without masterRef"_s), 1); // fields not an object
        QCOMPARE(p.stats.skipReasons.value(u"record error ACCESS_DENIED"_s), 1);
        QCOMPARE(p.stats.skipReasons.value(u"record is not an object"_s), 1);
        QCOMPARE(p.stats.otherRecordTypes.value(u"CPLMemory"_s), 1);
        QCOMPARE(p.stats.unknownFields.value(u"CPLMaster.brandNewField"_s), 1);
        QCOMPARE(p.stats.unknownResourcePrefixes.value(u"resHoloRes3D"_s), 1);
        QCOMPARE(p.stats.filenamesUndecodable, 1);
        const ResourceVersion *holo = nullptr;
        for (const auto &res : p.photos[0].resources) {
            if (res.prefix == "resHoloRes3D"_L1) {
                holo = &res;
            }
        }
        QVERIFY(holo);
        QCOMPARE(holo->kind, VersionKind::Unknown);
        QCOMPARE(client->stats().skipped, p.stats.skipped);
    }

    void backoffHonoursRetryAfter()
    {
        env->server.addPhoto(photo(1), false);
        env->server.scripted.push_back({u"/records/query"_s, jsonResponse(429, QJsonObject{}, {{"Retry-After", "1"}})});
        QSignalSpy throttled(client.get(), &PhotosClient::throttled);
        QElapsedTimer t;
        t.start();
        const auto r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::all(), 0, nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QVERIFY(t.elapsed() >= 950);
        QCOMPARE(throttled.count(), 1);
        QCOMPARE(throttled.first().first().toInt(), 1000);
        QCOMPARE(env->server.matching(u"/records/query"_s).size(), 2);
        QCOMPARE(r.value.photos.size(), 1);
    }

    void backoffOn503AndThrottleCode()
    {
        env->server.addPhoto(photo(1), false);
        env->server.scripted.push_back({u"/records/query"_s, emptyResponse(503)});
        env->server.scripted.push_back(
            {u"/records/query"_s, jsonResponse(200, QJsonObject{{u"serverErrorCode"_s, u"THROTTLED"_s}, {u"retryAfter"_s, 0.05}})});
        const auto r = await<AssetPage>([&](auto cb) {
            client->queryAssets(ZoneId::primary(), AssetList::all(), 0, nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(env->server.matching(u"/records/query"_s).size(), 3);
    }

    void rateLimitGivesUp()
    {
        auto policy = client->retryPolicy();
        policy.maxRetries = 2;
        client->setRetryPolicy(policy);
        for (int i = 0; i < 3; ++i) {
            env->server.scripted.push_back({u"/zones/list"_s, emptyResponse(429)});
        }
        const auto r = await<QList<PhotoZone>>([&](auto cb) {
            client->listZones(PhotosDatabase::Private, nullptr, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::RateLimited);
        QCOMPARE(r.error.httpStatus, 429);
        QCOMPARE(env->server.matching(u"/zones/list"_s).size(), 3);
    }

    void networkErrorsAreRetried()
    {
        HttpResponse broken;
        broken.networkError = true;
        broken.errorString = u"Connection refused"_s;
        env->server.scripted.push_back({u"/zones/list"_s, broken});
        const auto r = await<QList<PhotoZone>>([&](auto cb) {
            client->listZones(PhotosDatabase::Private, nullptr, cb);
        });
        QVERIFY(r.ok());
        QCOMPARE(env->server.matching(u"/zones/list"_s).size(), 2);
    }

    void concurrencyIsLimited()
    {
        client->setMaxConcurrent(2);
        int answered = 0;
        int maxOutstanding = 0;
        env->server.interceptor = [&](const HttpRequest &) -> std::optional<HttpResponse> {
            maxOutstanding = qMax(maxOutstanding, int(env->server.requests.size()) - answered);
            return std::nullopt;
        };
        int done = 0;
        for (int i = 0; i < 6; ++i) {
            client->listZones(PhotosDatabase::Private, nullptr, [&](const PhotosResult<QList<PhotoZone>> &) {
                ++answered;
                ++done;
            });
        }
        QTRY_COMPARE(done, 6);
        QVERIFY(maxOutstanding <= 2);
        QCOMPARE(env->server.requests.size(), 6);
    }

    void sessionExpiryStopsEverything()
    {
        client->setMaxConcurrent(1);
        env->server.scripted.push_back({u"/records/query"_s, jsonResponse(421, QJsonObject{{u"error"_s, u"Authentication required"_s}})});
        QSignalSpy expired(client.get(), &PhotosClient::sessionExpired);
        QList<PhotosError::Kind> kinds;
        for (int i = 0; i < 3; ++i) {
            client->checkIndexingState(ZoneId::primary(), nullptr, [&](const PhotosResult<IndexingState> &r) {
                kinds << r.error.kind;
            });
        }
        QTRY_COMPARE(kinds.size(), 3);
        for (auto k : std::as_const(kinds)) {
            QCOMPARE(k, PhotosError::Kind::SessionExpired);
        }
        QCOMPARE(expired.count(), 1);
        QVERIFY(client->isStopped());
        QCOMPARE(env->server.requests.size(), 1); // the queued ones were never sent

        const int before = int(env->server.requests.size());
        const auto again = await<QList<PhotoZone>>([&](auto cb) {
            client->listZones(PhotosDatabase::Private, nullptr, cb);
        });
        QCOMPARE(again.error.kind, PhotosError::Kind::SessionExpired);
        QCOMPARE(int(env->server.requests.size()), before);

        client->reset();
        const auto after = await<QList<PhotoZone>>([&](auto cb) {
            client->listZones(PhotosDatabase::Private, nullptr, cb);
        });
        QVERIFY(after.ok());
    }

    // --- shared albums -------------------------------------------------------

    void sharedAlbumZonesAreListedAndTitled()
    {
        auto &z = env->server.zone(u"SharedCollection-AAAA-1111"_s);
        z.shared = true;
        z.shareTitle = u"Hiking Club"_s;
        PhotoSpec p = photo(1);
        p.zone = z.name;
        p.noOriginal = true;
        env->server.addPhoto(p, false);
        const auto zones = await<QList<PhotoZone>>([&](auto cb) {
            client->discoverZones(nullptr, cb);
        });
        QVERIFY2(zones.ok(), qPrintable(zones.error.toString()));
        QVERIFY(client->sharedDatabaseListed());
        const auto it = std::find_if(zones.value.begin(), zones.value.end(), [](const PhotoZone &pz) {
            return pz.id.zoneName == "SharedCollection-AAAA-1111"_L1;
        });
        QVERIFY(it != zones.value.end());
        QCOMPARE(it->kind, PhotosZoneKind::SharedAlbum);
        QCOMPARE(it->id.database, PhotosDatabase::Shared);

        const auto share = await<ZoneShare>([&](auto cb) {
            client->fetchZoneShare(it->id, nullptr, cb);
        });
        QVERIFY2(share.ok(), qPrintable(share.error.toString()));
        QVERIFY(share.value.found);
        QCOMPARE(share.value.title, u"Hiking Club"_s);
        QVERIFY(share.value.fieldNames.contains(u"cloudkit.title"_s));
        const auto lookups = env->server.matching(u"/records/lookup"_s);
        QCOMPARE(lookups.size(), 1);
        QVERIFY(lookups.first().url.path().contains("/production/shared/"_L1));
        QVERIFY(lookups.first().body.contains("cloudkit.zoneshare"));

        // The album's items: only All Photos works; the copies have no resOriginal.
        const auto page = await<AssetPage>([&](auto cb) {
            client->queryAssets(it->id, AssetList::all(), 0, nullptr, cb);
        });
        QVERIFY2(page.ok(), qPrintable(page.error.toString()));
        QCOMPARE(page.value.photos.size(), 1);
        bool hasOriginal = false;
        bool hasLarge = false;
        for (const auto &v : page.value.photos.first().resources) {
            hasOriginal |= v.kind == VersionKind::Original;
            hasLarge |= v.kind == VersionKind::Large;
        }
        QVERIFY(!hasOriginal);
        QVERIFY(hasLarge);
    }

    void zoneShareMissingIsNotAnError()
    {
        auto &z = env->server.zone(u"SharedCollection-BBBB"_s);
        z.shared = true;
        z.shareRecord = false;
        const auto zones = await<QList<PhotoZone>>([&](auto cb) {
            client->discoverZones(nullptr, cb);
        });
        QVERIFY(zones.ok());
        const auto share = await<ZoneShare>([&](auto cb) {
            client->fetchZoneShare(client->zoneId(u"SharedCollection-BBBB"_s), nullptr, cb);
        });
        QVERIFY2(share.ok(), qPrintable(share.error.toString()));
        QVERIFY(!share.value.found);
        QVERIFY(share.value.title.isEmpty());
    }

    void sharedDatabaseDownKeepsPrivateZones()
    {
        auto &z = env->server.zone(u"SharedCollection-CCCC"_s);
        z.shared = true;
        env->server.sharedDatabaseStatus = 503;
        auto policy = client->retryPolicy();
        policy.maxRetries = 1;
        client->setRetryPolicy(policy);
        const auto zones = await<QList<PhotoZone>>([&](auto cb) {
            client->discoverZones(nullptr, cb);
        });
        QVERIFY2(zones.ok(), qPrintable(zones.error.toString()));
        QVERIFY(!client->sharedDatabaseListed());
        for (const auto &pz : zones.value) {
            QVERIFY(pz.kind != PhotosZoneKind::SharedAlbum);
        }
    }

    void legacySharedStreamsListAndCount()
    {
        PhotosServer::StreamAlbum a;
        a.guid = u"B0A1C2D3-STREAM"_s;
        a.name = u"Old Stream"_s;
        for (int i = 0; i < 5; ++i) {
            a.photos.append(photo(i));
        }
        env->server.streams.append(a);
        env->server.sharedStreamExtraKeys = {u"futurekey"_s};
        QVERIFY(client->sharedStreamsUrl().isValid());
        QCOMPARE(client->sharedStreamsUrl().toString(),
                 u"https://p42-sharedstreams.icloud.com:443/"_s + env->apple.dsid + u"/sharedstreams/webgetalbumslist"_s);
        const auto list = await<SharedStreamList>([&](auto cb) {
            client->listSharedStreams(nullptr, cb);
        });
        QVERIFY2(list.ok(), qPrintable(list.error.toString()));
        QCOMPARE(list.value.albums.size(), 1);
        QCOMPARE(list.value.malformed, 1); // the entry without albumguid
        QCOMPARE(list.value.unknownFields.value(u"futurekey"_s), 1);
        const SharedStreamAlbum album = list.value.albums.first();
        QCOMPARE(album.guid, a.guid);
        QCOMPARE(album.name, a.name);
        QCOMPARE(album.ctag, a.ctag);
        QCOMPARE(album.ownerDsid, a.owner);
        QCOMPARE(album.sharingType, u"subscribed"_s);
        QVERIFY(album.created.isValid());
        QVERIFY(album.allowContributions);

        const auto count = await<qint64>([&](auto cb) {
            client->countSharedStreamAssets(album, nullptr, cb);
        });
        QVERIFY2(count.ok(), qPrintable(count.error.toString()));
        QCOMPARE(count.value, 5);

        // Paging: [0, 3) then [3, 6).
        const auto first = await<AssetPage>([&](auto cb) {
            client->querySharedStreamAssets(album, 0, 3, nullptr, cb);
        });
        QVERIFY2(first.ok(), qPrintable(first.error.toString()));
        QCOMPARE(first.value.photos.size(), 3);
        QCOMPARE(first.value.photos.first().zoneName, u"SharedStream-"_s + a.guid);
        const auto second = await<AssetPage>([&](auto cb) {
            client->querySharedStreamAssets(album, 3, 3, nullptr, cb);
        });
        QVERIFY(second.ok());
        QCOMPARE(second.value.photos.size(), 2);
        const auto reqs = env->server.matching(u"/webgetassets"_s);
        QCOMPARE(reqs.size(), 2);
        const QJsonObject body = QJsonDocument::fromJson(reqs.last().body).object();
        QCOMPARE(body.value("offset"_L1).toString(), u"3"_s); // strings, shared_streams.py:175-180
        QCOMPARE(body.value("limit"_L1).toString(), u"6"_s);
        QCOMPARE(body.value("albumctag"_L1).toString(), a.ctag);
    }

    void legacyLookupRefreshesUrls()
    {
        // Download URLs of a stream expire; a lookup on its "SharedStream-<guid>"
        // pseudo-zone reads webgetassets again and answers like records/lookup.
        PhotosServer::StreamAlbum a;
        a.guid = u"C0FFEE-STREAM"_s;
        a.name = u"Old Stream"_s;
        for (int i = 0; i < 150; ++i) {
            a.photos.append(photo(i));
        }
        env->server.streams.append(a);
        const auto page = await<AssetPage>([&](auto cb) {
            client->listSharedStreams(nullptr, [this, cb](const PhotosResult<SharedStreamList> &l) {
                client->querySharedStreamAssets(l.value.albums.first(), 120, 10, nullptr, cb);
            });
        });
        QVERIFY2(page.ok(), qPrintable(page.error.toString()));
        const PhotoRecord wanted = page.value.photos.first();
        ZoneId zone;
        zone.zoneName = PhotosClient::sharedStreamZonePrefix() + a.guid;
        QVERIFY(client->sharedStream(a.guid));
        const int before = env->server.matching(u"/webgetassets"_s).size();
        const auto r = await<LookupResult>([&](auto cb) {
            client->lookup(zone, {wanted.assetRecordName, wanted.masterRecordName, u"GONE-1"_s}, nullptr, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(r.value.photos.size(), 1);
        QCOMPARE(r.value.photos.first().assetRecordName, wanted.assetRecordName);
        QCOMPARE(r.value.photos.first().zoneName, zone.zoneName);
        QVERIFY(r.value.photos.first().resource(VersionKind::Original)->downloadUrl.isValid());
        QCOMPARE(r.value.notFound, QStringList{u"GONE-1"_s});
        // Paged through the whole stream (100 per page) to know GONE-1 is gone.
        QCOMPARE(env->server.matching(u"/webgetassets"_s).size() - before, 2);
        QVERIFY(env->server.matching(u"/records/lookup"_s).isEmpty());

        // A stream the account no longer offers: NotFound, nothing else asked.
        env->server.streams.clear();
        ZoneId gone;
        gone.zoneName = PhotosClient::sharedStreamZonePrefix() + u"NOT-OFFERED"_s;
        const auto g = await<LookupResult>([&](auto cb) {
            client->lookup(gone, {wanted.assetRecordName}, nullptr, cb);
        });
        QCOMPARE(g.error.kind, PhotosError::Kind::NotFound);
    }

    void legacyUntrustedAlbumLocationIsDropped()
    {
        const QJsonObject json{{u"albums"_s,
                                QJsonArray{QJsonObject{{u"albumguid"_s, u"G1"_s}, {u"albumlocation"_s, u"https://evil.example.com/x/"_s}},
                                           QJsonObject{{u"albumguid"_s, u"G2"_s}, {u"albumlocation"_s, u"http://p1-sharedstreams.icloud.com/x/"_s}},
                                           QJsonObject{{u"albumguid"_s, u"G3"_s}, {u"albumlocation"_s, u"https://p1-sharedstreams.icloud.com/1/sharedstreams/"_s}},
                                           u"not an object"_s}}};
        const SharedStreamList list = PhotosParser::parseSharedStreamAlbums(json);
        QCOMPARE(list.albums.size(), 1);
        QCOMPARE(list.albums.first().guid, u"G3"_s);
        QCOMPARE(list.malformed, 3);
    }

    void legacyMalformedListIsProtocolError()
    {
        env->server.scripted.push_back({u"/webgetalbumslist"_s, jsonResponse(200, QJsonObject{{u"something"_s, 1}})});
        const auto list = await<SharedStreamList>([&](auto cb) {
            client->listSharedStreams(nullptr, cb);
        });
        QCOMPARE(list.error.kind, PhotosError::Kind::Protocol);
    }

    void legacyBackoffAndSessionExpiry()
    {
        env->server.scripted.push_back({u"/webgetalbumslist"_s, jsonResponse(429, QJsonObject{}, {{"Retry-After", "0"}})});
        QSignalSpy throttled(client.get(), &PhotosClient::throttled);
        const auto list = await<SharedStreamList>([&](auto cb) {
            client->listSharedStreams(nullptr, cb);
        });
        QVERIFY2(list.ok(), qPrintable(list.error.toString()));
        QCOMPARE(throttled.count(), 1);
        QCOMPARE(env->server.matching(u"/webgetalbumslist"_s).size(), 2);

        env->server.scripted.push_back({u"/webgetalbumslist"_s, jsonResponse(401, QJsonObject{{u"error"_s, u"Authentication required"_s}})});
        QSignalSpy expired(client.get(), &PhotosClient::sessionExpired);
        const auto again = await<SharedStreamList>([&](auto cb) {
            client->listSharedStreams(nullptr, cb);
        });
        QCOMPARE(again.error.kind, PhotosError::Kind::SessionExpired);
        QCOMPARE(expired.count(), 1);
    }

    void legacyServiceMissing()
    {
        // A sign-in without the "sharedstreams" webservice: nothing is sent.
        SignedInSession other;
        other.apple.offerSharedStreams = false;
        QVERIFY(other.start());
        PhotosClient c(other.session.get());
        QVERIFY(!c.sharedStreamsUrl().isValid());
        const auto list = await<SharedStreamList>([&](auto cb) {
            c.listSharedStreams(nullptr, cb);
        });
        QCOMPARE(list.error.kind, PhotosError::Kind::ServiceUnavailable);
        QVERIFY(other.server.requests.isEmpty());
    }

    void contextDestructionDropsCallback()
    {
        bool called = false;
        {
            QObject ctx;
            client->listZones(PhotosDatabase::Private, &ctx, [&](const auto &) {
                called = true;
            });
        }
        QTest::qWait(50);
        QVERIFY(!called);
    }

    void cancelAllFailsPending()
    {
        PhotosError::Kind kind = PhotosError::Kind::None;
        client->listZones(PhotosDatabase::Private, nullptr, [&](const auto &r) {
            kind = r.error.kind;
        });
        client->cancelAll();
        QTRY_COMPARE(kind, PhotosError::Kind::Cancelled);
    }

    void exchangeHookSeesRawJson()
    {
        QList<PhotosClient::Exchange> seen;
        client->setExchangeHook([&](const PhotosClient::Exchange &e) {
            seen << e;
        });
        await<IndexingState>([&](auto cb) {
            client->checkIndexingState(ZoneId::primary(), nullptr, cb);
        });
        QCOMPARE(seen.size(), 1);
        QCOMPARE(seen.first().operation, u"records/query"_s);
        QCOMPARE(seen.first().recordType, u"CheckIndexingState"_s);
        QCOMPARE(seen.first().status, 200);
        QVERIFY(seen.first().responseBody.contains("FINISHED"));
    }
};

QTEST_GUILESS_MAIN(TestPhotosClient)
#include "tst_photosclient.moc"
