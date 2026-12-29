// SPDX-License-Identifier: GPL-3.0-or-later
#include "testdata.h"

#include <store/library.h>

#include <QFile>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <functional>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
const QString A = u"PrimarySync"_s;
const QString B = u"SharedSync-1234"_s;

qint64 dateKey(const Asset &a)
{
    return a.assetDate.isValid() ? a.assetDate.toMSecsSinceEpoch() : std::numeric_limits<qint64>::min();
}

struct Model {
    QList<Asset> assets; // with ids
    QHash<qint64, qint64> albumPosition; // asset id -> position in the test album
};

QList<MonthSection> expectedSections(const QList<Asset> &ordered)
{
    QList<MonthSection> out;
    for (int i = 0; i < ordered.size(); ++i) {
        const int key = localMonthKey(ordered.at(i).assetDate);
        if (out.isEmpty() || out.constLast().year * 100 + out.constLast().month != key) {
            out.append({key / 100, key % 100, 0, i});
        }
        ++out.last().count;
    }
    return out;
}
} // namespace

class LibraryTest : public QObject
{
    Q_OBJECT

    std::shared_ptr<Library> m_viewLib;
    Model m_model;
    qint64 m_albumId = 0;

private Q_SLOTS:
    void cleanupTestCase()
    {
        m_viewLib.reset();
    }

    void syncBookkeeping()
    {
        auto lib = Library::open(u":memory:"_s);
        QVERIFY(lib);
        QCOMPARE(lib->database()->schemaVersion(), 3);

        // meta
        QVERIFY(!lib->meta(u"sync.x"_s));
        QVERIFY(lib->setMeta(u"sync.x"_s, u"1"_s));
        QVERIFY(lib->setMeta(u"sync.x"_s, u"2"_s));
        QCOMPARE(lib->meta(u"sync.x"_s).value_or(QString()), u"2"_s);
        QVERIFY(lib->removeMeta(u"sync.x"_s));
        QVERIFY(!lib->meta(u"sync.x"_s));

        // index progress
        QVERIFY(!lib->indexProgress(A));
        IndexProgress p{1, 400, u"tok"_s, 400, true};
        QVERIFY(lib->setIndexProgress(A, p)); // creates the zone
        QCOMPARE(lib->indexProgress(A).value_or(IndexProgress()), p);
        p.nextRank = 600;
        QVERIFY(lib->setIndexProgress(A, p));
        QCOMPARE(lib->indexProgress(A)->nextRank, 600);
        QVERIFY(lib->clearIndexProgress(A));
        QVERIFY(!lib->indexProgress(A));
        QVERIFY(lib->clearIndexProgress(u"nope"_s));

        // record names, seen / unseen
        testdata::Options o;
        o.count = 50;
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        QVERIFY(lib->hasAssets(A));
        QVERIFY(!lib->hasAssets(B));
        QStringList names = lib->assetRecordNames(A);
        QCOMPARE(names.size(), 50); // hidden and deleted included
        QVERIFY(lib->assetRecordNames(B).isEmpty());
        QVERIFY(lib->markSeen(A, names.mid(0, 45)));
        QVERIFY(lib->markSeen(A, names.mid(40, 3))); // repeats are fine
        QStringList unseen = lib->unseenAssetRecordNames(A);
        std::sort(unseen.begin(), unseen.end());
        QStringList expected = names.mid(45);
        std::sort(expected.begin(), expected.end());
        QCOMPARE(unseen, expected);
        QVERIFY(lib->clearSeen(A));
        QCOMPARE(lib->unseenAssetRecordNames(A).size(), 50);

        // Deleting a zone takes its bookkeeping along.
        QVERIFY(lib->setIndexProgress(A, p));
        QVERIFY(lib->markSeen(A, names));
        QVERIFY(lib->deleteZone(A));
        QVERIFY(!lib->indexProgress(A));
        QVERIFY(lib->unseenAssetRecordNames(A).isEmpty());
    }

    void zoneScope()
    {
        auto lib = Library::open(u":memory:"_s);
        Zone z;
        z.name = B;
        z.kind = ZoneKind::SharedLibrary;
        z.scope = ZoneScope::Shared;
        z.owner = u"_other"_s;
        QVERIFY(lib->upsertZone(z));
        QCOMPARE(lib->zone(B)->scope, ZoneScope::Shared);
        QCOMPARE(lib->zones().constFirst().scope, ZoneScope::Shared);
        z.scope = ZoneScope::Private;
        QVERIFY(lib->upsertZone(z));
        QCOMPARE(lib->zone(B)->scope, ZoneScope::Private);
    }

    void displayResource()
    {
        auto lib = Library::open(u":memory:"_s);
        Zone z;
        z.name = B;
        z.kind = ZoneKind::SharedLibrary;
        z.scope = ZoneScope::Shared;
        z.owner = u"_other"_s;
        QVERIFY(lib->upsertZone(z));
        testdata::Options o;
        o.zone = B;
        o.count = 2;
        QList<Asset> assets = testdata::makeAssets(o);
        Resource editedThumb;
        editedThumb.kind = ResourceKind::EditedThumbnail;
        editedThumb.checksum = u"edited-thumb"_s;
        editedThumb.url = QUrl(u"https://cvws.icloud-content.com/B/e/1"_s);
        assets[1].adjusted = true;
        assets[1].resources.append(editedThumb);
        QVERIFY(lib->upsertAssets(assets).ok);
        const qint64 plain = lib->assetId(B, assets[0].recordName);
        const qint64 edited = lib->assetId(B, assets[1].recordName);

        const auto p = lib->displayResource(plain);
        QVERIFY(p);
        QCOMPARE(p->resource.kind, ResourceKind::Thumbnail);
        QCOMPARE(p->resource.checksum, assets[0].resource(ResourceKind::Thumbnail)->checksum);
        QCOMPARE(p->zone, B);
        QCOMPARE(p->scope, ZoneScope::Shared);
        QCOMPARE(p->zoneOwner, u"_other"_s);
        QCOMPARE(p->recordName, assets[0].recordName);
        QCOMPARE(p->masterRecordName, assets[0].masterRecordName);
        QVERIFY(p->resource.url.isValid());

        const auto e = lib->displayResource(edited);
        QVERIFY(e);
        QCOMPARE(e->resource.kind, ResourceKind::EditedThumbnail);
        QCOMPARE(e->resource.checksum, u"edited-thumb"_s);
        QCOMPARE(lib->asset(edited)->displayResource(ResourceKind::Thumbnail)->kind, ResourceKind::EditedThumbnail);
        // No edited medium: the master's.
        QCOMPARE(lib->displayResource(edited, ResourceKind::Medium)->resource.kind, ResourceKind::Medium);
        QVERIFY(!lib->displayResource(edited, ResourceKind::Sidecar));
        QVERIFY(!lib->displayResource(999999));

        // An asset-record update without the edit (reverted) drops the edited thumbnail.
        Asset reverted = assets[1];
        reverted.adjusted = false;
        reverted.resources.clear();
        QVERIFY(lib->upsertAssets({reverted}, RecordPart::AssetOnly).ok);
        QCOMPARE(lib->displayResource(edited)->resource.kind, ResourceKind::Thumbnail);
    }

    void migratesFromV1()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"library.sqlite"_s);
        {
            // A v1 file with the tables the sync engine used to create itself.
            Schema v1 = Library::schema();
            v1.migrations.resize(1);
            auto db = Database::open(path, v1);
            QVERIFY(db);
            QSqlQuery q(db->connection());
            QVERIFY(q.exec(u"INSERT INTO zone(name, kind) VALUES ('PrimarySync', 0)"_s));
            QVERIFY(q.exec(u"CREATE TABLE nimbus_sync_progress (zone TEXT PRIMARY KEY, phase INTEGER NOT NULL, next_rank INTEGER NOT NULL, "
                           u"baseline TEXT, indexed INTEGER NOT NULL, reindex INTEGER NOT NULL) WITHOUT ROWID"_s));
            QVERIFY(q.exec(u"CREATE TABLE nimbus_sync_seen (zone TEXT NOT NULL, record_name TEXT NOT NULL, PRIMARY KEY (zone, record_name)) WITHOUT ROWID"_s));
            QVERIFY(q.exec(u"INSERT INTO nimbus_sync_progress VALUES ('PrimarySync', 2, 800, 'base', 812, 1)"_s));
            QVERIFY(q.exec(u"INSERT INTO nimbus_sync_seen VALUES ('PrimarySync', 'X1')"_s));
        }
        auto lib = Library::open(path);
        QVERIFY(lib);
        QCOMPARE(lib->database()->schemaVersion(), 3);
        const auto p = lib->indexProgress(A);
        QVERIFY(p);
        QCOMPARE(*p, (IndexProgress{2, 800, u"base"_s, 812, true}));
        QCOMPARE(lib->zone(A)->scope, ZoneScope::Private);
        QSqlQuery q(lib->database()->connection());
        QVERIFY(q.exec(u"SELECT count(*) FROM sqlite_master WHERE name LIKE 'nimbus_sync_%'"_s) && q.next());
        QCOMPARE(q.value(0).toInt(), 0);
        QVERIFY(q.exec(u"SELECT count(*) FROM sync_seen"_s) && q.next());
        QCOMPARE(q.value(0).toInt(), 1);
    }

    void upsertIsIdempotentAndUpdates()
    {
        auto lib = Library::open(u":memory:"_s);
        QVERIFY(lib);
        testdata::Options o;
        o.count = 50;
        const QList<Asset> assets = testdata::makeAssets(o);
        auto r = lib->upsertAssets(assets);
        QVERIFY(r.ok);
        QCOMPARE(r.written, 50);
        const qint64 id7 = lib->assetId(A, u"A-asset-7"_s);
        QVERIFY(id7 > 0);
        QVERIFY(lib->setLocalFile(id7, {DownloadState::Downloaded, u"/tmp/x.heic"_s, u"sum7"_s, QDateTime::currentDateTimeUtc()}));

        r = lib->upsertAssets(assets);
        QVERIFY(r.ok);
        QCOMPARE(lib->count(View::timeline({A})) + lib->count(View::recentlyDeleted()) + lib->count(View::hiddenAssets()), 50);
        QCOMPARE(lib->assetId(A, u"A-asset-7"_s), id7); // same row

        auto stored = lib->asset(id7);
        QVERIFY(stored);
        Asset expected = assets.at(7);
        QCOMPARE(stored->recordName, expected.recordName);
        QCOMPARE(stored->filename, expected.filename);
        QCOMPARE(stored->assetDate, expected.assetDate);
        QCOMPARE(stored->location, expected.location);
        QCOMPARE(stored->resources.size(), expected.resources.size());
        QCOMPARE(stored->resources, expected.resources);
        QCOMPARE(stored->local.state, DownloadState::Downloaded); // local state survives upserts

        // Change some fields and drop a resource.
        Asset changed = expected;
        changed.changeTag = u"ct7b"_s;
        changed.favorite = !expected.favorite;
        changed.caption = u"Beach"_s;
        changed.fileChecksum = u"sum7b"_s;
        changed.resources.removeLast();
        changed.resources.first().url = QUrl(u"https://example.invalid/new"_s);
        QVERIFY(lib->upsertAssets({changed}).ok);
        stored = lib->asset(id7);
        QCOMPARE(stored->changeTag, u"ct7b"_s);
        QCOMPARE(stored->favorite, changed.favorite);
        QCOMPARE(stored->caption, u"Beach"_s);
        QCOMPARE(stored->resources, changed.resources);
        QVERIFY(stored->isLocalStale());
    }

    void recordParts()
    {
        auto lib = Library::open(u":memory:"_s);
        testdata::Options o;
        o.count = 3;
        o.favoritePercent = 0;
        QList<Asset> assets = testdata::makeAssets(o);
        QVERIFY(lib->upsertAssets(assets).ok);
        const qint64 id = lib->assetId(A, u"A-asset-1"_s);

        // Asset-only change: favorite + an edited rendition; master fields untouched.
        Asset assetPart;
        assetPart.zone = A;
        assetPart.recordName = u"A-asset-1"_s;
        assetPart.changeTag = u"new-ct"_s;
        assetPart.assetDate = assets.at(1).assetDate;
        assetPart.favorite = true;
        assetPart.adjusted = true;
        assetPart.resources.append(Resource{ResourceKind::Edited, u"public.jpeg"_s, 10, 10, 99, u"ed"_s, {}, {}});
        assetPart.resources.append(Resource{ResourceKind::Thumbnail, u"public.jpeg"_s, 1, 1, 1, u"ignored"_s, {}, {}});
        QVERIFY(lib->upsertAssets({assetPart}, RecordPart::AssetOnly).ok);
        auto stored = lib->asset(id);
        QCOMPARE(stored->favorite, true);
        QCOMPARE(stored->filename, assets.at(1).filename);
        QCOMPARE(stored->masterRecordName, assets.at(1).masterRecordName);
        QVERIFY(stored->resource(ResourceKind::Edited));
        QCOMPARE(stored->resource(ResourceKind::Thumbnail)->checksum, assets.at(1).resource(ResourceKind::Thumbnail)->checksum);
        QCOMPARE(stored->resources.size(), assets.at(1).resources.size() + 1);

        // Master-only change, keyed by master record name.
        Asset masterPart;
        masterPart.zone = A;
        masterPart.masterRecordName = assets.at(1).masterRecordName;
        masterPart.filename = u"IMG_RENAMED.HEIC"_s;
        masterPart.resources.append(Resource{ResourceKind::Original, u"public.heic"_s, 1, 1, 5, u"o2"_s, {}, {}});
        Asset orphan = masterPart;
        orphan.masterRecordName = u"nobody"_s;
        auto r = lib->upsertAssets({masterPart, orphan}, RecordPart::MasterOnly);
        QVERIFY(r.ok);
        QCOMPARE(r.written, 1);
        QCOMPARE(r.unmatched, QStringList{u"nobody"_s});
        stored = lib->asset(id);
        QCOMPARE(stored->filename, u"IMG_RENAMED.HEIC"_s);
        QCOMPARE(stored->favorite, true); // asset fields untouched
        QCOMPARE(stored->changeTag, u"new-ct"_s);
        QCOMPARE(stored->resources.size(), 2); // new original + the edited one kept
        QVERIFY(stored->resource(ResourceKind::Edited));
        QCOMPARE(stored->resource(ResourceKind::Original)->checksum, u"o2"_s);

        // Favorite toggle with a new change tag from the server.
        QVERIFY(lib->setFavorite(id, false, u"ct-after-write"_s));
        stored = lib->asset(id);
        QCOMPARE(stored->favorite, false);
        QCOMPARE(stored->changeTag, u"ct-after-write"_s);
        QVERIFY(lib->setFavorite(id, true));
        QCOMPARE(lib->asset(id)->changeTag, u"ct-after-write"_s);

        QVERIFY(lib->setResourceUrl(id, ResourceKind::Original, QUrl(u"https://x.invalid/o"_s), QDateTime::currentDateTimeUtc()));
        QCOMPARE(lib->asset(id)->resource(ResourceKind::Original)->url, QUrl(u"https://x.invalid/o"_s));
    }

    void deleteCascades()
    {
        auto lib = Library::open(u":memory:"_s);
        testdata::Options o;
        o.count = 10;
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        Album al;
        al.zone = A;
        al.recordName = u"album-1"_s;
        al.name = u"Trip"_s;
        QVERIFY(lib->upsertAlbums({al}));
        QVERIFY(lib->setAlbumMembers(A, u"album-1"_s, {{u"A-asset-1"_s, 1, u"rel-1"_s, {}}, {u"A-asset-2"_s, 2, u"rel-2"_s, {}}}).ok);

        auto rows = [&](const QString &table) {
            QSqlQuery q(lib->database()->connection());
            q.exec(u"SELECT count(*) FROM "_s + table);
            q.next();
            return q.value(0).toInt();
        };
        QCOMPARE(rows(u"resource"_s), 60);
        QCOMPARE(rows(u"album_asset"_s), 2);
        QCOMPARE(lib->deleteAssets(A, {u"A-asset-1"_s, u"does-not-exist"_s}), 1);
        QCOMPARE(rows(u"resource"_s), 54);
        QCOMPARE(rows(u"album_asset"_s), 1);
        QCOMPARE(lib->deleteAssetsByMaster(A, {u"A-master-2"_s}), 1);
        QCOMPARE(rows(u"album_asset"_s), 0);
        QCOMPARE(rows(u"asset"_s), 8);

        QCOMPARE(lib->deleteAlbums(A, {u"album-1"_s}), 1);
        QVERIFY(lib->deleteZone(A));
        QCOMPARE(rows(u"asset"_s), 0);
        QCOMPARE(rows(u"resource"_s), 0);
        // Zone ids are re-resolved after a zone is deleted.
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        QCOMPARE(rows(u"asset"_s), 10);
    }

    void albumMembershipOrdering()
    {
        auto lib = Library::open(u":memory:"_s);
        testdata::Options o;
        o.count = 20;
        o.hiddenPercent = 0;
        o.deletedPercent = 0;
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        Album folder{0, A, u"folder"_s, {}, u"Folder"_s, {}, AlbumKind::Folder, SmartAlbum::NotSmart, 0, 0};
        Album al{0, A, u"album"_s, u"t1"_s, u"Album"_s, u"folder"_s, AlbumKind::Album, SmartAlbum::NotSmart, 5, 0};
        QVERIFY(lib->upsertAlbums({al, folder}));
        const qint64 albumId = lib->album(A, u"album"_s)->id;

        auto r = lib->setAlbumMembers(A, u"album"_s,
                                      {{u"A-asset-5"_s, 30, {}, {}}, {u"A-asset-3"_s, 10, {}, {}}, {u"A-asset-9"_s, 20, {}, {}}, {u"missing"_s, 40, {}, {}}});
        QVERIFY(r.ok);
        QCOMPARE(r.written, 3);
        QCOMPARE(r.unresolved.size(), 1);
        QCOMPARE(r.unresolved.first().assetRecordName, u"missing"_s);

        auto names = [&](const View &v) {
            QStringList out;
            for (const Asset &a : lib->page(v, 0, 100)) {
                out << a.recordName;
            }
            return out;
        };
        const View manual = View::album(albumId, View::Order::Manual);
        QCOMPARE(names(manual), (QStringList{u"A-asset-3"_s, u"A-asset-9"_s, u"A-asset-5"_s}));
        QCOMPARE(lib->indexOf(manual, lib->assetId(A, u"A-asset-5"_s)), 2);
        QVERIFY(lib->sections(manual).isEmpty());

        // Reposition and add.
        QVERIFY(lib->addAlbumMembers(A, u"album"_s, {{u"A-asset-5"_s, 5, {}, {}}, {u"A-asset-1"_s, 15, {}, {}}}).ok);
        QCOMPARE(names(manual), (QStringList{u"A-asset-5"_s, u"A-asset-3"_s, u"A-asset-1"_s, u"A-asset-9"_s}));
        QCOMPARE(lib->removeAlbumMembers(A, u"album"_s, {{A, u"A-asset-3"_s}}), 1);
        QCOMPARE(names(manual), (QStringList{u"A-asset-5"_s, u"A-asset-1"_s, u"A-asset-9"_s}));
        // Replace.
        QVERIFY(lib->setAlbumMembers(A, u"album"_s, {{u"A-asset-0"_s, 1, {}, {}}}).ok);
        QCOMPARE(names(manual), QStringList{u"A-asset-0"_s});
        QCOMPARE(lib->album(albumId)->itemCount, 1);

        // Albums containing an asset: one query.
        Album second{0, A, u"album2"_s, {}, u"Beach"_s, {}, AlbumKind::Album, SmartAlbum::NotSmart, 6, 0};
        QVERIFY(lib->upsertAlbums({second}));
        QVERIFY(lib->addAlbumMembers(A, u"album2"_s, {{u"A-asset-0"_s, 1, {}, {}}, {u"A-asset-7"_s, 2, {}, {}}}).ok);
        const QList<Album> containing = lib->albumsContaining(lib->assetId(A, u"A-asset-0"_s));
        QCOMPARE(containing.size(), 2);
        QCOMPARE(containing.at(0).name, u"Album"_s);
        QCOMPARE(containing.at(1).name, u"Beach"_s);
        QCOMPARE(lib->albumsContaining(lib->assetId(A, u"A-asset-7"_s)).size(), 1);
        QVERIFY(lib->albumsContaining(lib->assetId(A, u"A-asset-12"_s)).isEmpty());
        QVERIFY(lib->albumsContaining(999999).isEmpty());
        QVERIFY(lib->deleteAlbums(A, {u"album2"_s}) == 1);

        const QList<Album> all = lib->albums(A);
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.at(0).recordName, u"folder"_s); // top level (no parent) first
        QCOMPARE(all.at(1).parentRecordName, u"folder"_s);
        QCOMPARE(all.at(1).changeTag, u"t1"_s);
    }

    void zonesAndSyncState()
    {
        auto lib = Library::open(u":memory:"_s);
        QVERIFY(lib->upsertZone({0, B, ZoneKind::SharedLibrary, u"_owner"_s, {}, {}, store::ZoneScope::Private}));
        QVERIFY(!lib->zone(B)->lastSync.isValid());
        const QDateTime when = QDateTime(QDate(2026, 12, 1), QTime(8, 0), QTimeZone::UTC);
        QVERIFY(lib->setZoneSyncState(B, u"token-1"_s, when));
        QVERIFY(lib->setZoneSyncState(A, u"token-a"_s, when)); // creates the zone
        const auto z = lib->zone(B);
        QCOMPARE(z->syncToken, u"token-1"_s);
        QCOMPARE(z->lastSync, when);
        QCOMPARE(z->kind, ZoneKind::SharedLibrary);
        QCOMPARE(z->owner, u"_owner"_s);
        QVERIFY(lib->upsertZone({0, B, ZoneKind::SharedLibrary, u"_owner"_s, {}, {}, store::ZoneScope::Private}));
        QCOMPARE(lib->zone(B)->syncToken, u"token-1"_s); // upsertZone keeps the token
        QCOMPARE(lib->zones().size(), 2);
        QCOMPARE(lib->zone(A)->kind, ZoneKind::Private);

        // A page of changes and its token commit together, or not at all.
        testdata::Options o;
        o.count = 5;
        o.zone = B;
        const bool ok = lib->writeTransaction([&] {
            return lib->upsertAssets(testdata::makeAssets(o)).ok && lib->setZoneSyncState(B, u"token-2"_s, when) && false;
        });
        QVERIFY(!ok);
        QCOMPARE(lib->zone(B)->syncToken, u"token-1"_s);
        QCOMPARE(lib->count(View::recentlyDeleted({B})) + lib->count(View::timeline({B})), 0);
        QVERIFY(lib->writeTransaction([&] {
            return lib->upsertAssets(testdata::makeAssets(o)).ok && lib->setZoneSyncState(B, u"token-2"_s, when);
        }));
        QCOMPARE(lib->zone(B)->syncToken, u"token-2"_s);
    }

    void localFiles()
    {
        QTemporaryDir dir;
        auto lib = Library::open(u":memory:"_s);
        testdata::Options o;
        o.count = 3;
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        const QString file = dir.filePath(u"a.heic"_s);
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        const qint64 id = lib->assetId(A, u"A-asset-0"_s);
        QVERIFY(lib->setLocalFile(id, {DownloadState::Downloaded, file, u"sum0"_s, QDateTime::currentDateTimeUtc()}));
        QCOMPARE(lib->verifyLocalFiles(), 0);
        QFile::remove(file);
        QCOMPARE(lib->verifyLocalFiles(), 1);
        QCOMPARE(lib->asset(id)->local.state, DownloadState::Missing);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QCOMPARE(lib->verifyLocalFiles(), 1);
        QCOMPARE(lib->asset(id)->local.state, DownloadState::Downloaded);
        QVERIFY(!lib->asset(id)->isLocalStale());
    }

    void monthKeysFollowTimeZoneChange()
    {
        const QByteArray oldTz = qgetenv("TZ");
        QTemporaryDir dir;
        const QString path = dir.filePath(u"tz.sqlite"_s);
        Asset a;
        a.zone = A;
        a.recordName = u"late"_s;
        a.assetDate = QDateTime(QDate(2024, 3, 31), QTime(23, 30), QTimeZone::UTC);
        qputenv("TZ", "UTC");
        {
            auto lib = Library::open(path);
            QVERIFY(lib->upsertAssets({a}).ok);
            QCOMPARE(lib->sections(View::timeline()), (QList<MonthSection>{{2024, 3, 1, 0}}));
        }
        qputenv("TZ", "Asia/Tokyo"); // UTC+9: already April
        {
            auto lib = Library::open(path);
            QCOMPARE(lib->sections(View::timeline()), (QList<MonthSection>{{2024, 4, 1, 0}}));
        }
        if (oldTz.isNull()) {
            qunsetenv("TZ");
        } else {
            qputenv("TZ", oldTz);
        }
    }

    void viewsAgree_data()
    {
        QTest::addColumn<int>("which");
        const char *names[] = {"timeline all",
                               "timeline A",
                               "timeline B",
                               "timeline A+B",
                               "timeline with hidden",
                               "favorites",
                               "favorites B",
                               "videos",
                               "live photos",
                               "screenshots",
                               "recently deleted",
                               "hidden",
                               "album by date",
                               "album manual",
                               "album with hidden",
                               "unknown zone"};
        for (int i = 0; i < int(std::size(names)); ++i) {
            QTest::newRow(names[i]) << i;
        }
    }

    void viewsAgree()
    {
        QFETCH(int, which);
        auto &lib = m_viewLib;
        auto &model = m_model;
        auto &albumId = m_albumId;
        if (!lib) {
            lib = Library::open(u":memory:"_s);
            testdata::Options oa;
            oa.count = 2400;
            oa.distinctTimes = 300; // many same-timestamp ties
            oa.undatedPerMille = 5;
            oa.hiddenPercent = 8;
            oa.deletedPercent = 8;
            testdata::Options ob = oa;
            ob.zone = B;
            ob.count = 900;
            ob.seed = 2;
            ob.prefix = u"B"_s;
            const QList<Asset> a = testdata::makeAssets(oa);
            const QList<Asset> b = testdata::makeAssets(ob);
            QVERIFY(lib->upsertAssets(a).ok);
            QVERIFY(lib->upsertAssets(b).ok);
            for (Asset x : a + b) {
                x.id = lib->assetId(x.zone, x.recordName);
                QVERIFY(x.id > 0);
                model.assets.append(x);
            }
            QVERIFY(lib->upsertAlbums({Album{0, A, u"alb"_s, {}, u"Alb"_s, {}, AlbumKind::Album, SmartAlbum::NotSmart, 0, 0}}));
            QList<AlbumMember> members;
            for (int i = 0; i < 2400; i += 7) {
                const qint64 pos = (i * 7919) % 1000; // shuffled, with duplicate positions
                members.append({u"A-asset-%1"_s.arg(i), pos, {}, {}});
                model.albumPosition.insert(model.assets.at(i).id, pos);
            }
            QVERIFY(lib->setAlbumMembers(A, u"alb"_s, members).ok);
            albumId = lib->album(A, u"alb"_s)->id;
        }

        View view;
        std::function<bool(const Asset &)> pred;
        const auto visible = [](const Asset &a) {
            return !a.deleted && !a.hidden;
        };
        switch (which) {
        case 0:
            view = View::timeline();
            pred = visible;
            break;
        case 1:
            view = View::timeline({A});
            pred = [&](const Asset &a) {
                return visible(a) && a.zone == A;
            };
            break;
        case 2:
            view = View::timeline({B});
            pred = [&](const Asset &a) {
                return visible(a) && a.zone == B;
            };
            break;
        case 3:
            view = View::timeline({A, B});
            pred = visible;
            break;
        case 4:
            view = View::timeline();
            view.includeHidden = true;
            pred = [](const Asset &a) {
                return !a.deleted;
            };
            break;
        case 5:
            view = View::favorites();
            pred = [&](const Asset &a) {
                return visible(a) && a.favorite;
            };
            break;
        case 6:
            view = View::favorites({B});
            pred = [&](const Asset &a) {
                return visible(a) && a.favorite && a.zone == B;
            };
            break;
        case 7:
            view = View::media(MediaKind::Video);
            pred = [&](const Asset &a) {
                return visible(a) && a.mediaKind == MediaKind::Video;
            };
            break;
        case 8:
            view = *View::forSmartAlbum(SmartAlbum::LivePhotos);
            pred = [&](const Asset &a) {
                return visible(a) && a.mediaKind == MediaKind::LivePhoto;
            };
            break;
        case 9:
            view = View::flagged(AssetFlag::Screenshot);
            pred = [&](const Asset &a) {
                return visible(a) && a.flags.testFlag(AssetFlag::Screenshot);
            };
            break;
        case 10:
            view = View::recentlyDeleted();
            pred = [](const Asset &a) {
                return a.deleted;
            };
            break;
        case 11:
            view = View::hiddenAssets();
            pred = [](const Asset &a) {
                return a.hidden && !a.deleted;
            };
            break;
        case 12:
        case 13:
        case 14:
            view = View::album(albumId, which == 13 ? View::Order::Manual : View::Order::ByDate);
            view.includeHidden = which == 14;
            pred = [&, which](const Asset &a) {
                return model.albumPosition.contains(a.id) && !a.deleted && (which == 14 || !a.hidden);
            };
            break;
        case 15:
            view = View::timeline({u"nope"_s});
            pred = [](const Asset &) {
                return false;
            };
            break;
        }

        QList<Asset> expected;
        for (const Asset &a : std::as_const(model.assets)) {
            if (pred(a)) {
                expected.append(a);
            }
        }
        if (view.order == View::Order::Manual) {
            std::sort(expected.begin(), expected.end(), [&](const Asset &x, const Asset &y) {
                const qint64 px = model.albumPosition.value(x.id), py = model.albumPosition.value(y.id);
                return px != py ? px < py : x.id < y.id;
            });
        } else {
            std::sort(expected.begin(), expected.end(), [](const Asset &x, const Asset &y) {
                return dateKey(x) != dateKey(y) ? dateKey(x) > dateKey(y) : x.id > y.id;
            });
        }
        QList<qint64> expectedIds;
        for (const Asset &a : std::as_const(expected)) {
            expectedIds.append(a.id);
        }
        if (which != 15) {
            QVERIFY2(expected.size() > 5, "dataset too small for this view");
        }

        QCOMPARE(lib->count(view), int(expected.size()));

        QList<qint64> paged;
        for (int offset = 0; offset < expected.size() + 97; offset += 97) {
            paged += lib->pageIds(view, offset, 97);
        }
        QCOMPARE(paged, expectedIds);

        const QList<Asset> fullPage = lib->page(view, 13, 50);
        QCOMPARE(fullPage.size(), qMin<qsizetype>(50, qMax<qsizetype>(0, expected.size() - 13)));
        for (int i = 0; i < fullPage.size(); ++i) {
            QCOMPARE(fullPage.at(i).id, expectedIds.at(13 + i));
            QCOMPARE(fullPage.at(i).resources.size(), 6);
        }

        if (view.order == View::Order::ByDate) {
            const QList<MonthSection> sections = lib->sections(view);
            QCOMPARE(sections, expectedSections(expected));
            int total = 0;
            for (const MonthSection &s : sections) {
                total += s.count;
            }
            QCOMPARE(total, int(expected.size()));
        }

        for (int i = 0; i < expected.size(); i += (expected.size() > 200 ? 37 : 1)) {
            QCOMPARE(lib->indexOf(view, expectedIds.at(i)), i);
        }
        for (const Asset &a : std::as_const(model.assets)) {
            if (!pred(a)) {
                QCOMPARE(lib->indexOf(view, a.id), -1);
                break;
            }
        }
    }

    void queryPlansUseIndexes()
    {
        auto lib = Library::open(u":memory:"_s);
        testdata::Options o;
        o.count = 2000;
        QVERIFY(lib->upsertAssets(testdata::makeAssets(o)).ok);
        QVERIFY(lib->upsertAlbums({Album{0, A, u"alb"_s, {}, u"Alb"_s, {}, AlbumKind::Album, SmartAlbum::NotSmart, 0, 0}}));

        struct Case {
            const char *name;
            View view;
            QString index;
        };
        const QList<Case> cases{
            {"timeline", View::timeline(), u"asset_live"_s},
            {"timeline zones", View::timeline({A, B}), u"asset_live"_s},
            {"timeline+hidden", [] {
                 View v = View::timeline();
                 v.includeHidden = true;
                 return v;
             }(),
             u"asset_live"_s},
            {"favorites", View::favorites({A}), u"asset_fav"_s},
            {"videos", View::media(MediaKind::Video), u"asset_kind"_s},
            {"screenshots", View::flagged(AssetFlag::Screenshot), u"asset_live"_s},
            {"deleted", View::recentlyDeleted(), u"asset_trash"_s},
            {"hidden", View::hiddenAssets(), u"asset_live"_s},
        };
        for (const Case &c : cases) {
            for (auto q : {Library::ViewQuery::Count, Library::ViewQuery::Page, Library::ViewQuery::Sections, Library::ViewQuery::IndexOf}) {
                const QStringList plan = lib->queryPlan(c.view, q);
                const QString text = plan.join(u" | "_s);
                qDebug().noquote() << c.name << int(q) << ":" << text;
                // Count and sections may pick any covering index (the smallest wins);
                // ordered queries must walk the view's own index.
                const bool ordered = q == Library::ViewQuery::Page || q == Library::ViewQuery::IndexOf;
                const QString wanted = ordered ? u"COVERING INDEX "_s + c.index : u"COVERING INDEX asset_"_s;
                QVERIFY2(text.contains(wanted), qPrintable(QString::fromLatin1(c.name) + u": "_s + text));
                if (q != Library::ViewQuery::Sections) {
                    QVERIFY2(!text.contains(u"TEMP B-TREE"_s), qPrintable(QString::fromLatin1(c.name) + u": "_s + text));
                }
            }
        }
        const qint64 albumId = lib->album(A, u"alb"_s)->id;
        for (const View &v : {View::album(albumId), View::album(albumId, View::Order::Manual)}) {
            const QString text = lib->queryPlan(v, Library::ViewQuery::Page).join(u" | "_s);
            qDebug().noquote() << "album" << int(v.order) << ":" << text;
            QVERIFY2(text.contains(u"aa USING"_s), qPrintable(text));
        }
    }
};

QTEST_GUILESS_MAIN(LibraryTest)
#include "tst_library.moc"
