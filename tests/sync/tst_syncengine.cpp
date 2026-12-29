// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mapper.h>
#include <sync/syncengine.h>

#include <icloud/photosclient.h>
#include <icloud/session.h>
#include <store/library.h>

#include "fakephotos.h"

#include <QSignalSpy>
#include <QTimeZone>
#include <QTemporaryDir>
#include <QTest>

using namespace fake;
using sync::SyncEngine;

namespace
{

PhotoSpec photo(int i)
{
    PhotoSpec s;
    s.asset = u"A-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.filename = u"IMG_%1.HEIC"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.assetDateMs = 1500000000000 + qint64(i) * 60000;
    s.addedDateMs = s.assetDateMs + 1000;
    return s;
}

QStringList names(const QList<store::Asset> &assets)
{
    QStringList out;
    for (const auto &a : assets) {
        out << a.recordName;
    }
    return out;
}

constexpr auto kSharedAlbum = "SharedCollection-5A1B-TEST";

} // namespace

class TestSyncEngine : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<icloud::PhotosClient> client;
    std::shared_ptr<store::Library> lib;
    std::unique_ptr<SyncEngine> engine;

    void makeEngine(SyncEngine::Options opts = {})
    {
        engine = std::make_unique<SyncEngine>(client.get(), lib);
        opts.pollIntervalMs = 0;
        opts.offlineRetryMs = 0;
        opts.indexingRetryDelayMs = 10;
        engine->setOptions(opts);
    }

    bool runOnce(bool expectOk = true)
    {
        QSignalSpy finished(engine.get(), &SyncEngine::finished);
        engine->syncNow();
        if (!finished.wait(15000)) {
            qWarning() << "run did not finish";
            return false;
        }
        if (finished.first().first().toBool() != expectOk) {
            qWarning() << "run result" << finished.first().first().toBool() << engine->lastError();
            return false;
        }
        return true;
    }

    int timelineCount() const
    {
        return lib->count(store::View::timeline());
    }

    store::View allView() const
    {
        store::View v = store::View::timeline();
        v.includeHidden = true;
        return v;
    }

    void addSharedAlbum(int items, const QString &title = u"Hiking Club"_s, int first = 900)
    {
        auto &z = env->server.zone(QString::fromLatin1(kSharedAlbum));
        z.shared = true;
        z.shareTitle = title;
        for (int i = 0; i < items; ++i) {
            PhotoSpec s = photo(first + i);
            s.zone = z.name;
            s.noOriginal = true;
            env->server.addPhoto(s);
        }
    }

    std::optional<store::Album> sharedAlbum() const
    {
        return lib->album(QString::fromLatin1(kSharedAlbum), sync::Mapper::sharedAlbumRecordName());
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<icloud::PhotosClient>(env->session.get());
        icloud::PhotosClient::RetryPolicy policy;
        policy.baseDelayMs = 5;
        policy.maxDelayMs = 50;
        policy.maxNetworkRetries = 1;
        client->setRetryPolicy(policy);
        lib = store::Library::open(dir->filePath(u"library.sqlite"_s));
        QVERIFY(lib);
        makeEngine();
    }

    void cleanup()
    {
        engine.reset();
        client.reset();
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        lib.reset();
        env.reset();
        dir.reset();
    }

    void fullIndex()
    {
        for (int i = 0; i < 250; ++i) {
            PhotoSpec s = photo(i);
            s.hidden = i % 100 == 7; // 3 hidden
            s.deleted = i % 100 == 9; // 3 deleted
            s.favorite = i == 1;
            env->server.addPhoto(s);
        }
        env->server.addAlbum(albumRecord(u"FOLDER"_s, u"Trips"_s, 3));
        env->server.addAlbum(albumRecord(u"ROME"_s, u"Rome"_s, 0, u"FOLDER"_s));
        env->server.sendRelationsWithAlbumQuery = true;
        // Manual order reverses the date order.
        env->server.addRelation(u"A-0003"_s, u"ROME"_s, 100);
        env->server.addRelation(u"A-0002"_s, u"ROME"_s, 200);
        env->server.addRelation(u"A-0001"_s, u"ROME"_s, 300);

        QSignalSpy states(engine.get(), &SyncEngine::stateChanged);
        QSignalSpy assetsChanged(engine.get(), &SyncEngine::assetsChanged);
        QSignalSpy albumsChanged(engine.get(), &SyncEngine::albumsChanged);
        QVERIFY(runOnce());

        QCOMPARE(timelineCount(), 244);
        QCOMPARE(lib->count(store::View::hiddenAssets()), 3);
        QCOMPARE(lib->count(store::View::recentlyDeleted()), 3);
        QCOMPARE(lib->count(store::View::favorites()), 1);
        QCOMPARE(lib->zone(u"PrimarySync"_s)->syncToken, env->server.token(env->server.zone()));
        QCOMPARE(engine->state(), SyncEngine::State::Idle);
        QCOMPARE(engine->indexed(), 250);
        QCOMPARE(engine->total(), 250);
        QVERIFY(assetsChanged.count() >= 3);
        QVERIFY(albumsChanged.count() >= 1);
        QList<SyncEngine::State> seen;
        for (const auto &s : states) {
            seen << s.first().value<SyncEngine::State>();
        }
        QVERIFY(seen.contains(SyncEngine::State::CheckingLibrary));
        QVERIFY(seen.contains(SyncEngine::State::Indexing));
        QCOMPARE(seen.last(), SyncEngine::State::Idle);

        const auto rome = lib->album(u"PrimarySync"_s, u"ROME"_s);
        QVERIFY(rome);
        QCOMPARE(rome->name, u"Rome"_s);
        QCOMPARE(rome->parentRecordName, u"FOLDER"_s);
        QCOMPARE(lib->album(u"PrimarySync"_s, u"FOLDER"_s)->kind, store::AlbumKind::Folder);
        QCOMPARE(names(lib->page(store::View::album(rome->id, store::View::Order::Manual), 0, 10)),
                 (QStringList{u"A-0003"_s, u"A-0002"_s, u"A-0001"_s}));
        int smart = 0;
        for (const auto &a : lib->albums(u"PrimarySync"_s)) {
            smart += a.kind == store::AlbumKind::Smart;
        }
        QVERIFY(smart >= 4);

        const auto report = engine->lastReport();
        QCOMPARE(report.fullIndexZones, QStringList{u"PrimarySync"_s});
        QVERIFY(!report.partial);
        QCOMPARE(report.unresolvedMembers, 0);
        QCOMPARE(report.counts.value(u"PrimarySync/CPLAssetByAssetDateWithoutHiddenOrDeleted"_s), 244);

        // A second run only asks for changes.
        const int queries = int(env->server.matching(u"/records/query"_s).size());
        QVERIFY(runOnce());
        QCOMPARE(int(env->server.matching(u"/records/query"_s).size()), queries);
        QCOMPARE(env->server.matching(u"/changes/zone"_s).size(), 2);
        QVERIFY(engine->lastReport().fullIndexZones.isEmpty());
    }

    void albumMembersWithoutRelations()
    {
        for (int i = 0; i < 5; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.addAlbum(albumRecord(u"AL"_s, u"Album"_s));
        env->server.addRelation(u"A-0004"_s, u"AL"_s, 1);
        env->server.addRelation(u"A-0000"_s, u"AL"_s, 2);
        QVERIFY(runOnce());
        const auto al = lib->album(u"PrimarySync"_s, u"AL"_s);
        QVERIFY(al);
        // Without relation records the query's order is kept (rank order: newest first).
        QCOMPARE(names(lib->page(store::View::album(al->id, store::View::Order::Manual), 0, 10)), (QStringList{u"A-0004"_s, u"A-0000"_s}));
    }

    static QPair<int, QString> rankAndDirection(const HttpRequest &r)
    {
        const QJsonObject q = QJsonDocument::fromJson(r.body).object().value("query"_L1).toObject();
        int startRank = -1;
        QString direction;
        for (const QJsonValue &f : q.value("filterBy"_L1).toArray()) {
            const QJsonObject fo = f.toObject();
            if (fo.value("fieldName"_L1).toString() == "startRank"_L1) {
                startRank = fo.value("fieldValue"_L1).toObject().value("value"_L1).toInt();
            }
            if (fo.value("fieldName"_L1).toString() == "direction"_L1) {
                direction = fo.value("fieldValue"_L1).toObject().value("value"_L1).toString();
            }
        }
        return {startRank, direction};
    }

    QList<HttpRequest> allPhotosQueries() const
    {
        return env->server.matching(u"/records/query"_s, u"CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_s);
    }

    static QList<int> ranks(const QList<HttpRequest> &queries)
    {
        QList<int> out;
        for (const auto &q : queries) {
            out << rankAndDirection(q).first;
        }
        return out;
    }

    void newestFirst()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i));
        }
        QStringList firstPage;
        connect(engine.get(), &SyncEngine::assetsChanged, this, [&]() {
            if (firstPage.isEmpty()) {
                firstPage = names(lib->page(allView(), 0, 1000));
            }
        });
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 250);
        // The first stored page is the newest end of the library: rank 0 is the
        // newest item (as a live run showed), so every list pages ascending from 0.
        QCOMPARE(firstPage.size(), 100);
        QVERIFY(firstPage.contains(u"A-0249"_s));
        QVERIFY(firstPage.contains(u"A-0150"_s));
        QVERIFY(!firstPage.contains(u"A-0149"_s));
        const auto queries = allPhotosQueries();
        QCOMPARE(rankAndDirection(queries.at(0)), (QPair<int, QString>(0, u"ASCENDING"_s)));
        for (const auto &r : queries) {
            QCOMPARE(rankAndDirection(r).second, u"ASCENDING"_s);
        }
        // 0, 100, 200 (read ahead within the count), then the empty end at 250.
        QList<int> seen = ranks(queries);
        std::sort(seen.begin(), seen.end());
        QCOMPARE(seen, (QList<int>{0, 100, 200, 250}));
        for (const auto &r : env->server.matching(u"/records/query"_s, u"CPLAssetAndMasterHiddenByAssetDate"_s)) {
            QCOMPARE(rankAndDirection(r).second, u"ASCENDING"_s);
        }
        QCOMPARE(engine->lastReport().assetPages, 4 + 2); // + the empty hidden and deleted lists
        QVERIFY(engine->lastReport().firstPageMs >= 0);
    }

    void readAheadCommitsInOrder()
    {
        for (int i = 0; i < 1000; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.pageDelayMs = {{0, 120}, {100, 60}}; // later pages answer first
        SyncEngine::Options opts;
        opts.parallelPages = 4;
        client->setMaxConcurrent(4);
        makeEngine(opts);
        QList<int> queriesAtFirstCommit;
        bool contiguous = true;
        connect(engine.get(), &SyncEngine::assetsChanged, this, [&]() {
            if (queriesAtFirstCommit.isEmpty()) {
                queriesAtFirstCommit = ranks(allPhotosQueries());
            }
            // Whatever is stored is always the newest N: commits follow rank order.
            const QStringList stored = names(lib->page(allView(), 0, 2000));
            for (int k = 0; k < stored.size(); ++k) {
                contiguous = contiguous && stored.at(k) == photo(999 - k).asset;
            }
        });
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 1000);
        QVERIFY(contiguous);
        QVERIFY2(queriesAtFirstCommit.size() >= 4, qPrintable(QString::number(queriesAtFirstCommit.size())));
        QList<int> seen = ranks(allPhotosQueries());
        std::sort(seen.begin(), seen.end());
        QCOMPARE(seen.first(), 0);
        QCOMPARE(seen.last(), 1000); // the empty end
        QCOMPARE(int(seen.size()), 11); // no page fetched twice
    }

    void shortPageGetsItsGapRequested()
    {
        for (int i = 0; i < 300; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.shortPages = {{100, 60}}; // the page at 100 holds only ranks 100-159
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 300);
        const QList<int> seen = ranks(allPhotosQueries());
        QVERIFY(seen.contains(160)); // the gap after the short page
        QVERIFY(lib->asset(u"PrimarySync"_s, photo(300 - 1 - 170).asset));
    }

    void resumeAfterInterruption()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i));
        }
        SyncEngine::Options opts;
        opts.assetLimit = 100;
        makeEngine(opts);
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 100);
        // Newest first: the interrupted index holds the newest 100.
        QVERIFY(lib->assetId(u"PrimarySync"_s, u"A-0249"_s) > 0);
        QVERIFY(lib->assetId(u"PrimarySync"_s, u"A-0150"_s) > 0);
        QCOMPARE(lib->assetId(u"PrimarySync"_s, u"A-0149"_s), 0);
        QVERIFY(engine->lastReport().partial);
        QVERIFY(lib->zone(u"PrimarySync"_s)->syncToken.isEmpty()); // not complete: no token yet
        QCOMPARE(allPhotosQueries().size(), 1); // the limit also bounds the read-ahead

        // A new engine (as after a restart) continues below the stored part,
        // overlapping 20 ranks in case photos were deleted meanwhile.
        env->server.requests.clear();
        makeEngine();
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 250);
        const auto queries = allPhotosQueries();
        QVERIFY(!queries.isEmpty());
        QVERIFY(env->server.matching(u"/records/query"_s, u"CheckIndexingState"_s).isEmpty());
        QCOMPARE(rankAndDirection(queries.first()), (QPair<int, QString>(80, u"ASCENDING"_s)));
        QVERIFY(!lib->zone(u"PrimarySync"_s)->syncToken.isEmpty());
    }

    void resumeOfOldDescendingIndexRestartsNewestFirst()
    {
        for (int i = 0; i < 150; ++i) {
            env->server.addPhoto(photo(i));
        }
        // A resume point written by the version that paged descending from count-1.
        store::IndexProgress old;
        old.direction = 1;
        old.nextRank = 49;
        old.topRank = 150;
        old.indexed = 100;
        old.baseline = env->server.token(env->server.zone());
        QVERIFY(lib->setIndexProgress(u"PrimarySync"_s, old));
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 150);
        QCOMPARE(rankAndDirection(allPhotosQueries().first()), (QPair<int, QString>(0, u"ASCENDING"_s)));
        QVERIFY(!lib->indexProgress(u"PrimarySync"_s));
    }

    void resumeNewestFirstWhileLibraryChanges()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i));
        }
        SyncEngine::Options opts;
        opts.assetLimit = 100;
        makeEngine(opts);
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 100);

        // Between the runs: 5 new photos (newest), 3 old ones not yet indexed
        // and 2 already indexed are deleted on the server.
        for (int i = 300; i < 305; ++i) {
            env->server.addPhoto(photo(i));
        }
        for (const QString &gone : {u"A-0010"_s, u"A-0011"_s, u"A-0012"_s, u"A-0200"_s, u"A-0201"_s}) {
            env->server.removePhoto(gone);
        }
        makeEngine();
        QVERIFY(runOnce());
        QVERIFY(runOnce()); // the change feed since the baseline settles the deletions
        QCOMPARE(lib->count(allView()), 250);
        for (int i = 300; i < 305; ++i) {
            QVERIFY(lib->assetId(u"PrimarySync"_s, photo(i).asset) > 0);
        }
        for (const QString &gone : {u"A-0010"_s, u"A-0011"_s, u"A-0012"_s, u"A-0200"_s, u"A-0201"_s}) {
            QCOMPARE(lib->assetId(u"PrimarySync"_s, gone), 0);
        }
        for (int i = 0; i < 250; i += 7) {
            if (i != 10 && i != 11 && i != 12 && i != 200 && i != 201) {
                QVERIFY2(lib->assetId(u"PrimarySync"_s, photo(i).asset) > 0, qPrintable(photo(i).asset));
            }
        }
    }

    void topUpWithoutBaselineToken()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.withholdTokens = true; // no change token: the change feed cannot help
        bool added = false;
        connect(engine.get(), &SyncEngine::assetsChanged, this, [&]() {
            if (!added) {
                added = true; // 5 newer photos arrive while the first phase is paged
                for (int i = 400; i < 405; ++i) {
                    env->server.addPhoto(photo(i));
                }
            }
        });
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 255);
        for (int i = 400; i < 405; ++i) {
            QVERIFY(lib->assetId(u"PrimarySync"_s, photo(i).asset) > 0);
        }
        // The top-up re-read rank 0 after the pass ended.
        QCOMPARE(ranks(allPhotosQueries()).count(0), 2);
    }

    void countLargerThanListStillCompletes()
    {
        for (int i = 0; i < 30; ++i) {
            env->server.addPhoto(photo(i));
        }
        // A count larger than the list: read-ahead pages come back empty, the
        // short first page is followed by its gap, which ends the list.
        env->server.allCountSkew = 500;
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 30);
        QCOMPARE(rankAndDirection(allPhotosQueries().first()), (QPair<int, QString>(0, u"ASCENDING"_s)));
        QVERIFY(ranks(allPhotosQueries()).contains(30));
    }

    void countSmallerThanListStillComplete()
    {
        for (int i = 0; i < 130; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.allCountSkew = -40; // read-ahead stops at 90; the rest is paged one by one
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 130);
    }

    void incremental()
    {
        for (int i = 0; i < 10; ++i) {
            env->server.addPhoto(photo(i));
        }
        QVERIFY(runOnce());
        QCOMPARE(timelineCount(), 10);

        env->server.changesPageSize = 2;
        env->server.addPhoto(photo(100));
        PhotoSpec fav = photo(3);
        fav.favorite = true;
        env->server.updatePhoto(fav);
        PhotoSpec trashed = photo(4);
        trashed.deleted = true;
        env->server.updatePhoto(trashed);
        env->server.removePhoto(u"A-0005"_s);
        env->server.addAlbum(albumRecord(u"NEW"_s, u"New album"_s), u"PrimarySync"_s, true);
        env->server.addRelation(u"A-0100"_s, u"NEW"_s, 7, u"PrimarySync"_s, true);
        QSignalSpy albumsChanged(engine.get(), &SyncEngine::albumsChanged);
        QVERIFY(runOnce());

        QVERIFY(lib->asset(u"PrimarySync"_s, u"A-0100"_s));
        QVERIFY(lib->asset(u"PrimarySync"_s, u"A-0003"_s)->favorite);
        QVERIFY(lib->asset(u"PrimarySync"_s, u"A-0004"_s)->deleted);
        QVERIFY(!lib->asset(u"PrimarySync"_s, u"A-0005"_s));
        QCOMPARE(timelineCount(), 9); // +100, -4 (trashed), -5 (removed)
        const auto album = lib->album(u"PrimarySync"_s, u"NEW"_s);
        QVERIFY(album);
        QCOMPARE(names(lib->page(store::View::album(album->id), 0, 10)), QStringList{u"A-0100"_s});
        QVERIFY(albumsChanged.count() >= 1);
        QCOMPARE(lib->zone(u"PrimarySync"_s)->syncToken, env->server.token(env->server.zone()));
        QVERIFY(engine->lastReport().changePages >= 4);

        // Removing the relation (tombstone) drops the membership.
        auto &z = env->server.zone();
        z.log.append({z.seq++, QJsonObject{{u"recordName"_s, u"A-0100-IN-NEW"_s}, {u"deleted"_s, true}}});
        QVERIFY(runOnce());
        QCOMPARE(lib->count(store::View::album(album->id)), 0);
    }

    void tokenRejectedReindexes()
    {
        for (int i = 0; i < 6; ++i) {
            env->server.addPhoto(photo(i));
        }
        QVERIFY(runOnce());
        auto &z = env->server.zone();
        // The server forgets our token, and changed things we will never hear about.
        z.photos.removeAt(0); // A-0000 gone without a tombstone
        env->server.addPhoto(photo(50), false);
        ++z.seq;
        z.expiredBelow = z.seq;
        QVERIFY(runOnce());
        QVERIFY(!lib->asset(u"PrimarySync"_s, u"A-0000"_s));
        QVERIFY(lib->asset(u"PrimarySync"_s, u"A-0050"_s));
        QCOMPARE(lib->count(allView()), 6);
        const auto report = engine->lastReport();
        QCOMPARE(report.fullIndexZones, QStringList{u"PrimarySync"_s});
        QCOMPARE(report.assetsRemoved, 1);
        QCOMPARE(lib->zone(u"PrimarySync"_s)->syncToken, env->server.token(z));
    }

    void membershipAndMasterRetry()
    {
        env->server.addPhoto(photo(0));
        QVERIFY(runOnce());
        env->server.changesPageSize = 1;
        env->server.addAlbum(albumRecord(u"AL"_s, u"Later"_s), u"PrimarySync"_s, true);
        env->server.addRelation(u"A-0001"_s, u"AL"_s, 5, u"PrimarySync"_s, true); // before its asset
        env->server.addPhoto(photo(1)); // master page, then asset page
        QVERIFY(runOnce());
        const auto asset = lib->asset(u"PrimarySync"_s, u"A-0001"_s);
        QVERIFY(asset);
        QCOMPARE(asset->filename, u"IMG_0001.HEIC"_s); // master applied after its asset arrived
        QVERIFY(asset->resource(store::ResourceKind::Original));
        const auto album = lib->album(u"PrimarySync"_s, u"AL"_s);
        QCOMPARE(names(lib->page(store::View::album(album->id), 0, 10)), QStringList{u"A-0001"_s});
        QCOMPARE(engine->lastReport().unresolvedMembers, 0);
        QCOMPARE(engine->lastReport().unmatchedMasters, 0);
    }

    void stopMidRun()
    {
        for (int i = 0; i < 250; ++i) {
            env->server.addPhoto(photo(i));
        }
        QSignalSpy finished(engine.get(), &SyncEngine::finished);
        connect(engine.get(), &SyncEngine::assetsChanged, engine.get(), [this]() {
            engine->stop();
        });
        engine->syncNow();
        QTRY_COMPARE(engine->state(), SyncEngine::State::Idle);
        QVERIFY(!engine->isRunning());
        const int requests = int(env->server.requests.size());
        QTest::qWait(200);
        QCOMPARE(int(env->server.requests.size()), requests); // nothing more was sent
        QCOMPARE(finished.count(), 0);
        // The committed pages stay (a page already handed to the store is still written).
        QVERIFY(lib->count(allView()) >= 100);
        QCOMPARE(lib->count(allView()) % 100, 0);

        disconnect(engine.get(), &SyncEngine::assetsChanged, engine.get(), nullptr);
        QVERIFY(runOnce());
        QCOMPARE(lib->count(allView()), 250);
    }

    void sessionExpiry()
    {
        env->server.scripted.push_back({u"/zones/list"_s, jsonResponse(401, QJsonObject{})});
        QVERIFY(runOnce(false));
        QCOMPARE(engine->state(), SyncEngine::State::Error);
        QCOMPARE(engine->lastPhotosError().kind, icloud::PhotosError::Kind::SessionExpired);
        QVERIFY(engine->lastError().contains(u"Sign in again"_s));
    }

    void offline()
    {
        HttpResponse broken;
        broken.networkError = true;
        broken.errorString = u"Host unreachable"_s;
        for (int i = 0; i < 3; ++i) {
            env->server.scripted.push_back({u"/zones/list"_s, broken});
        }
        QVERIFY(runOnce(false));
        QCOMPARE(engine->state(), SyncEngine::State::Offline);
        QVERIFY(engine->lastError().startsWith(u"Offline"_s));
    }

    void indexingNotFinished()
    {
        env->server.indexingState = u"RUNNING"_s;
        SyncEngine::Options opts;
        opts.indexingRetries = 1;
        makeEngine(opts);
        QVERIFY(runOnce(false));
        QCOMPARE(engine->state(), SyncEngine::State::Error);
        QCOMPARE(engine->lastPhotosError().kind, icloud::PhotosError::Kind::IndexingNotFinished);
        QCOMPARE(env->server.matching(u"/records/query"_s, u"CheckIndexingState"_s).size(), 2);
        // Once the server is ready the next run indexes.
        env->server.indexingState = u"FINISHED"_s;
        env->server.addPhoto(photo(1));
        QVERIFY(runOnce());
        QCOMPARE(timelineCount(), 1);
    }

    // --- shared albums ----------------------------------------------------

    void sharedAlbumFirstListing()
    {
        for (int i = 0; i < 10; ++i) {
            env->server.addPhoto(photo(i));
        }
        addSharedAlbum(6);
        QVERIFY(runOnce());
        const auto album = sharedAlbum();
        QVERIFY(album);
        QCOMPARE(album->name, u"Hiking Club"_s);
        QCOMPARE(album->kind, store::AlbumKind::SharedAlbum);
        QCOMPARE(lib->count(store::View::album(album->id)), 6);
        QCOMPARE(lib->zone(QString::fromLatin1(kSharedAlbum))->kind, store::ZoneKind::SharedStream);
        QCOMPARE(lib->assetRecordNames(u"PrimarySync"_s).size(), 10);
        // Only the All Photos listing and the share record were asked for.
        QVERIFY(env->server.matching(u"/records/lookup"_s).size() >= 1);
        QVERIFY(engine->lastReport().zones.contains(QString::fromLatin1(kSharedAlbum)));
    }

    void sharedAlbumChangesAndRename()
    {
        addSharedAlbum(3);
        QVERIFY(runOnce());
        QCOMPARE(lib->count(store::View::album(sharedAlbum()->id)), 3);

        // New items arrive through the change feed of the zone.
        PhotoSpec s = photo(950);
        s.zone = QString::fromLatin1(kSharedAlbum);
        s.noOriginal = true;
        env->server.addPhoto(s);
        env->server.removePhoto(photo(900).asset, QString::fromLatin1(kSharedAlbum));
        const int lookupsBefore = int(env->server.matching(u"/records/lookup"_s).size());
        QVERIFY(runOnce());
        QCOMPARE(lib->count(store::View::album(sharedAlbum()->id)), 3);
        QVERIFY(lib->assetRecordNames(QString::fromLatin1(kSharedAlbum)).contains(s.asset));
        QVERIFY(!lib->assetRecordNames(QString::fromLatin1(kSharedAlbum)).contains(photo(900).asset));
        // An incremental run without share changes does not fetch the title again.
        QCOMPARE(int(env->server.matching(u"/records/lookup"_s).size()), lookupsBefore);

        // A renamed album is picked up when albums are refreshed.
        env->server.zone(QString::fromLatin1(kSharedAlbum)).shareTitle = u"Hiking Club 2027"_s;
        SyncEngine::Options o = engine->options();
        o.refreshAlbums = true;
        engine->setOptions(o);
        QVERIFY(runOnce());
        QCOMPARE(sharedAlbum()->name, u"Hiking Club 2027"_s);
        QCOMPARE(lib->count(store::View::album(sharedAlbum()->id)), 3);
    }

    void sharedAlbumWithoutTitle()
    {
        addSharedAlbum(2, QString());
        QVERIFY(runOnce());
        QVERIFY(sharedAlbum());
        QCOMPARE(sharedAlbum()->name, u"Shared Album"_s);
    }

    void leftSharedAlbumIsRemoved()
    {
        env->server.addPhoto(photo(1));
        addSharedAlbum(4);
        QVERIFY(runOnce());
        QVERIFY(sharedAlbum());
        QSignalSpy albumsChanged(engine.get(), &SyncEngine::albumsChanged);
        env->server.zones.remove(QString::fromLatin1(kSharedAlbum));
        QVERIFY(runOnce());
        QVERIFY(!sharedAlbum());
        QVERIFY(!lib->zone(QString::fromLatin1(kSharedAlbum)));
        QVERIFY(lib->assetRecordNames(QString::fromLatin1(kSharedAlbum)).isEmpty());
        QVERIFY(albumsChanged.count() >= 1);
        QCOMPARE(lib->assetRecordNames(u"PrimarySync"_s).size(), 1);
    }

    void sharedDatabaseDownDisturbsNothing()
    {
        env->server.addPhoto(photo(1));
        addSharedAlbum(4);
        QVERIFY(runOnce());
        env->server.sharedDatabaseStatus = 503;
        env->server.addPhoto(photo(2));
        QVERIFY(runOnce()); // the main sync is fine
        QCOMPARE(lib->assetRecordNames(u"PrimarySync"_s).size(), 2);
        // The album is kept: an unanswered list is not a left album.
        QVERIFY(sharedAlbum());
        QCOMPARE(lib->count(store::View::album(sharedAlbum()->id)), 4);
        QVERIFY(engine->lastError().isEmpty());
    }

    void sharedAlbumErrorIsSkipped()
    {
        env->server.addPhoto(photo(1));
        addSharedAlbum(4);
        env->server.interceptor = [](const HttpRequest &r) -> std::optional<HttpResponse> {
            if (r.url.path().endsWith("/records/query"_L1) && r.body.contains(kSharedAlbum)) {
                return jsonResponse(400, QJsonObject{{u"serverErrorCode"_s, u"BAD_REQUEST"_s}, {u"reason"_s, u"nope"_s}});
            }
            return std::nullopt;
        };
        QVERIFY(runOnce());
        QCOMPARE(lib->assetRecordNames(u"PrimarySync"_s).size(), 1);
        bool skipped = false;
        for (const QString &z : engine->lastReport().skippedZones) {
            skipped |= z.startsWith(QString::fromLatin1(kSharedAlbum));
        }
        QVERIFY(skipped);
        QVERIFY(engine->lastError().isEmpty());

        // Next run (the service answers again) lists it.
        env->server.interceptor = nullptr;
        QVERIFY(runOnce());
        QVERIFY(sharedAlbum());
        QCOMPARE(lib->count(store::View::album(sharedAlbum()->id)), 4);
    }

    void sharedAlbumsCanBeLeftOut()
    {
        addSharedAlbum(2);
        SyncEngine::Options o;
        o.includeSharedAlbumZones = false;
        makeEngine(o);
        QVERIFY(runOnce());
        QVERIFY(!sharedAlbum());
    }

    QStringList albumQueryParents() const
    {
        QStringList out;
        for (const auto &r : env->server.matching(u"/records/query"_s, u"CPLContainerRelationLiveByAssetDate"_s)) {
            const QJsonObject q = QJsonDocument::fromJson(r.body).object().value("query"_L1).toObject();
            for (const QJsonValue &f : q.value("filterBy"_L1).toArray()) {
                if (f.toObject().value("fieldName"_L1).toString() == "parentId"_L1) {
                    out << f.toObject().value("fieldValue"_L1).toObject().value("value"_L1).toString();
                }
            }
        }
        return out;
    }

    void albumsCountedSkippedWhenEmptyAndReadInParallel()
    {
        for (int i = 0; i < 20; ++i) {
            env->server.addPhoto(photo(i));
        }
        for (int a = 0; a < 6; ++a) {
            env->server.addAlbum(albumRecord(u"AL%1"_s.arg(a), u"Album %1"_s.arg(a)));
            for (int m = 0; m < a; ++m) { // AL0 is empty
                env->server.addRelation(photo(m * 3).asset, u"AL%1"_s.arg(a), m);
            }
        }
        env->server.pageDelayMs.clear();
        int maxActive = 0;
        int active = 0;
        env->transport->delayMs = [&](const HttpRequest &r) {
            if (r.body.contains("CPLContainerRelationLiveByAssetDate")) {
                maxActive = qMax(maxActive, ++active);
                QTimer::singleShot(30, [&active]() {
                    --active;
                });
                return 30;
            }
            return 0;
        };
        QVERIFY(runOnce());
        for (int a = 0; a < 6; ++a) {
            const auto album = lib->album(u"PrimarySync"_s, u"AL%1"_s.arg(a));
            QVERIFY(album);
            QCOMPARE(album->itemCount, a);
        }
        const QStringList parents = albumQueryParents();
        QVERIFY(!parents.contains(u"AL0"_s)); // counted empty: never queried
        QCOMPARE(parents.size(), 5); // one page each: paging stops at the count, no empty last page
        QCOMPARE(engine->lastReport().albumsSkippedEmpty, 1);
        QCOMPARE(engine->lastReport().albumPages, 5);
        QVERIFY2(maxActive >= 2, qPrintable(QString::number(maxActive)));
        QVERIFY(maxActive <= 3);
        // The counts came in one batch request.
        bool batched = false;
        for (const auto &r : env->server.matching(u"/internal/records/query/batch"_s)) {
            batched = batched || QJsonDocument::fromJson(r.body).object().value("batch"_L1).toArray().size() == 6;
        }
        QVERIFY(batched);
    }

    void albumCountsUnavailableFallsBackToPaging()
    {
        for (int i = 0; i < 4; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.addAlbum(albumRecord(u"AL"_s, u"Album"_s));
        env->server.addRelation(photo(1).asset, u"AL"_s, 1);
        env->server.addAlbum(albumRecord(u"EMPTY"_s, u"Empty"_s));
        // The first batch (the zone counts) works, the album counts fail.
        env->server.interceptor = [](const HttpRequest &r) -> std::optional<HttpResponse> {
            if (r.url.path().endsWith("/batch"_L1) && r.body.contains("CPLContainerRelationNotDeletedByAssetDate")) {
                return jsonResponse(400, QJsonObject{{u"serverErrorCode"_s, u"BAD_REQUEST"_s}});
            }
            return std::nullopt;
        };
        QVERIFY(runOnce());
        QCOMPARE(lib->album(u"PrimarySync"_s, u"AL"_s)->itemCount, 1);
        QCOMPARE(lib->album(u"PrimarySync"_s, u"EMPTY"_s)->itemCount, 0);
        QVERIFY(albumQueryParents().contains(u"EMPTY"_s));
    }

    PhotosServer::StreamAlbum stream(const QString &guid, const QString &name, int items, int first = 500)
    {
        PhotosServer::StreamAlbum a;
        a.guid = guid;
        a.name = name;
        for (int i = 0; i < items; ++i) {
            PhotoSpec s = photo(first + i);
            s.asset = u"%1-%2"_s.arg(guid).arg(i);
            s.kind = i == 0 ? PhotoSpec::Live : PhotoSpec::Photo;
            a.photos.append(s);
        }
        return a;
    }

    void legacySharedStreams()
    {
        env->server.addPhoto(photo(1));
        env->server.streams.append(stream(u"GUID-A"_s, u"Cousins"_s, 3));
        env->server.streams.append(stream(u"GUID-B"_s, u"Garden"_s, 130, 700));
        QSignalSpy albumsChanged(engine.get(), &SyncEngine::albumsChanged);
        QVERIFY(runOnce());
        const auto a = lib->album(u"SharedStream-GUID-A"_s, sync::Mapper::sharedAlbumRecordName());
        QVERIFY(a);
        QCOMPARE(a->name, u"Cousins"_s);
        QCOMPARE(a->kind, store::AlbumKind::SharedAlbum);
        QCOMPARE(a->itemCount, 3);
        QCOMPARE(lib->zone(u"SharedStream-GUID-A"_s)->kind, store::ZoneKind::SharedStream);
        QCOMPARE(lib->zone(u"SharedStream-GUID-A"_s)->syncToken, u"ctag-1"_s);
        QCOMPARE(lib->album(u"SharedStream-GUID-B"_s, sync::Mapper::sharedAlbumRecordName())->itemCount, 130); // two pages
        // The live shape: no assetDate (the master's originalCreationDate), sizes in *FileSize.
        const auto live = lib->asset(u"SharedStream-GUID-A"_s, u"GUID-A-0"_s);
        QVERIFY(live);
        QCOMPARE(live->assetDate, QDateTime::fromMSecsSinceEpoch(photo(500).assetDateMs, QTimeZone::UTC));
        QCOMPARE(live->mediaKind, store::MediaKind::LivePhoto);
        QVERIFY(live->resource(store::ResourceKind::Thumbnail));
        QCOMPARE(live->resource(store::ResourceKind::Thumbnail)->size, 66936);
        QVERIFY(live->resource(store::ResourceKind::Thumbnail)->url.isValid());
        QVERIFY(live->fileSize > 0);
        QCOMPARE(engine->lastReport().stats.skipped, 0);
        // Not part of the library views (the app restricts them to the library zones).
        QCOMPARE(lib->count(store::View::timeline({u"PrimarySync"_s})), 1);
        QVERIFY(albumsChanged.count() >= 2);

        // Unchanged ctags: nothing is read again.
        const auto reads = env->server.matching(u"/webgetassets"_s).size();
        QVERIFY(runOnce());
        QCOMPARE(env->server.matching(u"/webgetassets"_s).size(), reads);

        // A changed album is read again (removed items go); a stream no longer listed goes.
        env->server.streams[0].photos.removeLast();
        env->server.streams[0].ctag = u"ctag-2"_s;
        env->server.streams.removeAt(1);
        QVERIFY(runOnce());
        QCOMPARE(lib->album(u"SharedStream-GUID-A"_s, sync::Mapper::sharedAlbumRecordName())->itemCount, 2);
        QCOMPARE(lib->zone(u"SharedStream-GUID-A"_s)->syncToken, u"ctag-2"_s);
        QVERIFY(!lib->zone(u"SharedStream-GUID-B"_s));
        QVERIFY(!lib->asset(u"SharedStream-GUID-B"_s, u"GUID-B-0"_s));
    }

    void legacySharedStreamsUnavailableDisturbNothing()
    {
        env->server.addPhoto(photo(1));
        env->server.streams.append(stream(u"GUID-A"_s, u"Cousins"_s, 3));
        QVERIFY(runOnce());
        env->server.sharedStreamsStatus = 503;
        QVERIFY(runOnce()); // never fails the run
        QVERIFY(engine->lastError().isEmpty());
        QCOMPARE(lib->album(u"SharedStream-GUID-A"_s, sync::Mapper::sharedAlbumRecordName())->itemCount, 3); // kept
        SyncEngine::Options o;
        o.includeSharedStreams = false;
        makeEngine(o);
        env->server.sharedStreamsStatus = 0;
        env->server.requests.clear();
        QVERIFY(runOnce());
        QVERIFY(env->server.matching(u"/webgetalbumslist"_s).isEmpty());
    }

    void incrementalOnlySkipsUnindexedZones()
    {
        env->server.addPhoto(photo(1));
        SyncEngine::Options opts;
        opts.incrementalOnly = true;
        makeEngine(opts);
        QVERIFY(runOnce());
        QCOMPARE(timelineCount(), 0);
        QCOMPARE(engine->lastReport().skippedZones.size(), 1);
        QVERIFY(env->server.matching(u"/records/query"_s).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestSyncEngine)
#include "tst_syncengine.moc"
