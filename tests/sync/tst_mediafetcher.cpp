// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/downloader.h>
#include <sync/mapper.h>
#include <sync/mediafetcher.h>

#include <icloud/photosclient.h>
#include <icloud/photosparser.h>
#include <icloud/session.h>
#include <store/library.h>
#include <store/downloadpaths.h>
#include <store/thumbnailcache.h>

#include "fakephotos.h"

#include <QDirIterator>
#include <ranges>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace fake;
using store::ResourceKind;

namespace
{

class FakeJob : public sync::DownloadJob
{
public:
    using sync::DownloadJob::DownloadJob;
    void abort() override
    {
        aborted = true;
    }
    bool aborted = false;
};

/// Serves bytes per URL. By default every URL answers 200 with a body of the
/// size the URL's checksum asks for ("C<what>-<master>" -> sizes map, else 100 bytes).
class FakeDownloader : public sync::Downloader
{
public:
    struct Answer {
        int status = 200;
        QByteArray body;
    };
    std::function<Answer(const QUrl &)> handler;
    QList<QUrl> requested;
    QList<QPointer<FakeJob>> jobs;
    int delayMs = 0;

    sync::DownloadJob *get(const QUrl &url, QIODevice *sink) override
    {
        requested << url;
        auto *job = new FakeJob;
        jobs << job;
        const Answer a = handler ? handler(url) : Answer{200, QByteArray(100, 'x')};
        QTimer::singleShot(delayMs, job, [job, sink, a]() {
            if (job->aborted) {
                return;
            }
            if (a.status >= 200 && a.status < 300) {
                const qsizetype half = a.body.size() / 2;
                sink->write(a.body.left(half));
                Q_EMIT job->progress(half, a.body.size());
                sink->write(a.body.mid(half));
                Q_EMIT job->progress(a.body.size(), a.body.size());
                Q_EMIT job->finished(a.status, {});
            } else {
                Q_EMIT job->finished(a.status, u"HTTP %1"_s.arg(a.status));
            }
        });
        return job;
    }
};

QString checksumOf(const QUrl &url)
{
    // https://cvws.icloud-content.com/B/<checksum>/${f}?…
    return url.path(QUrl::FullyDecoded).section(u'/', 2, 2);
}

QStringList filesUnder(const QString &dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        out << QFileInfo(it.next()).fileName();
    }
    out.sort();
    return out;
}

} // namespace

class TestMediaFetcher : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<icloud::PhotosClient> client;
    std::shared_ptr<store::Library> lib;
    std::shared_ptr<store::ThumbnailCache> cache;
    FakeDownloader *downloader = nullptr;
    std::unique_ptr<sync::MediaFetcher> fetcher;
    QHash<QString, qint64> sizes; // checksum -> body size served

    /// Put a photo on the server and in the library (optionally with other URLs in the library).
    qint64 addPhoto(PhotoSpec s, std::optional<qint64> storedExpiry = {})
    {
        env->server.addPhoto(s, false);
        sizes.insert(s.checksum(u"orig"_s), s.originalSize);
        sizes.insert(s.checksum(u"live"_s), s.liveSize);
        if (storedExpiry) {
            s.urlExpiry = *storedExpiry;
        }
        icloud::ParseStats st;
        const auto rec = icloud::PhotosParser::parsePhoto(assetRecord(s), masterRecord(s), s.zone, &st);
        const auto r = lib->upsertAssets({sync::Mapper::toAsset(*rec)});
        if (!r.ok) {
            return 0;
        }
        return lib->assetId(s.zone, s.asset);
    }

    PhotoSpec spec(const QString &asset, PhotoSpec::Kind kind = PhotoSpec::Photo)
    {
        PhotoSpec s;
        s.asset = asset;
        s.kind = kind;
        s.originalSize = 1000;
        s.liveSize = 500;
        return s;
    }

    QString downloads() const
    {
        return dir->filePath(u"Pictures"_s);
    }

    /// A shared album zone (kind SharedStream, shared database) and its album in the library.
    QString addSharedAlbumZone(const QString &title = u"Hiking Club"_s)
    {
        const QString name = u"SharedCollection-9F00-TEST"_s;
        env->server.zone(name).shared = true;
        store::Zone z;
        z.name = name;
        z.kind = store::ZoneKind::SharedStream;
        z.scope = store::ZoneScope::Shared;
        z.owner = u"_owner123"_s;
        if (!lib->upsertZone(z)) {
            return {};
        }
        lib->upsertAlbums({sync::Mapper::sharedAlbum(name, title)});
        return name;
    }

    qint64 addSharedPhoto(const QString &zone, const QString &asset, PhotoSpec::Kind kind = PhotoSpec::Photo, std::optional<qint64> storedExpiry = {}, qint64 size = 1000)
    {
        PhotoSpec s = spec(asset, kind);
        s.originalSize = size;
        s.zone = zone;
        s.noOriginal = true;
        sizes.insert(s.checksum(u"large"_s), s.originalSize);
        const qint64 id = addPhoto(s, storedExpiry);
        lib->setAlbumMembers(zone, sync::Mapper::sharedAlbumRecordName(), sync::Mapper::sharedAlbumMembers(lib->assetRecordNames(zone)));
        return id;
    }

private Q_SLOTS:
    void init()
    {
        sizes.clear();
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<icloud::PhotosClient>(env->session.get());
        lib = store::Library::open(dir->filePath(u"library.sqlite"_s));
        QVERIFY(lib);
        cache = store::ThumbnailCache::open(dir->filePath(u"cache"_s));
        QVERIFY(cache);
        auto dl = std::make_unique<FakeDownloader>();
        downloader = dl.get();
        downloader->handler = [this](const QUrl &url) {
            return FakeDownloader::Answer{200, QByteArray(int(sizes.value(checksumOf(url), 100)), 'x')};
        };
        fetcher = std::make_unique<sync::MediaFetcher>(client.get(), lib, cache, std::move(dl));
        fetcher->setDownloadDirectory(downloads());
    }

    void cleanup()
    {
        fetcher.reset();
        client.reset();
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        cache.reset();
        lib.reset();
        env.reset();
        dir.reset();
    }

    void cacheHit()
    {
        const PhotoSpec s = spec(u"A1"_s);
        const qint64 id = addPhoto(s);
        QVERIFY(id > 0);
        const store::ThumbnailKey key{u"PrimarySync"_s, u"A1"_s, ResourceKind::Thumbnail, s.checksum(u"thumb"_s)};
        QVERIFY(cache->put(key, "cached-bytes"));
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        QCOMPARE(ready.first().at(0).toLongLong(), id);
        QCOMPARE(ready.first().at(1).value<ResourceKind>(), ResourceKind::Thumbnail);
        QFile f(ready.first().at(2).toString());
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("cached-bytes"));
        QVERIFY(downloader->requested.isEmpty());
    }

    void downloadIntoCache()
    {
        const PhotoSpec s = spec(u"A1"_s);
        const qint64 id = addPhoto(s);
        sizes.insert(s.checksum(u"med"_s), 4321);
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id, ResourceKind::Medium);
        QVERIFY(ready.wait(3000));
        QCOMPARE(downloader->requested.size(), 1);
        QCOMPARE(downloader->requested.first().host(), u"cvws.icloud-content.com"_s);
        QCOMPARE(checksumOf(downloader->requested.first()), s.checksum(u"med"_s));
        QCOMPARE(QFileInfo(ready.first().at(2).toString()).size(), 4321);
        QVERIFY(!cache->lookup({u"PrimarySync"_s, u"A1"_s, ResourceKind::Medium, s.checksum(u"med"_s)}).isEmpty());
        // Second request: from the cache.
        fetcher->requestThumbnail(id, ResourceKind::Medium);
        QVERIFY(ready.wait(3000));
        QCOMPARE(downloader->requested.size(), 1);
        QVERIFY(env->server.requests.isEmpty()); // no iCloud request at all
    }

    void expiredUrlRefreshedOnce()
    {
        const PhotoSpec s = spec(u"A1"_s);
        const qint64 id = addPhoto(s, 1000); // the stored URLs expired in 1970
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        QCOMPARE(env->server.matching(u"/records/lookup"_s).size(), 1);
        const QJsonArray asked = QJsonDocument::fromJson(env->server.requests.last().body).object().value("records"_L1).toArray();
        QCOMPARE(asked.size(), 2); // asset and master
        QCOMPARE(downloader->requested.size(), 1);
        QVERIFY(downloader->requested.first().toString().contains(u"e=4102444800"_s));
        // The fresh URL is stored.
        const auto stored = lib->asset(id);
        QVERIFY(stored->resource(ResourceKind::Thumbnail)->url.toString().contains(u"e=4102444800"_s));
    }

    void refusedUrlRefreshedOnce()
    {
        const PhotoSpec s = spec(u"A1"_s);
        const qint64 id = addPhoto(s);
        int calls = 0;
        downloader->handler = [&calls](const QUrl &) {
            return ++calls == 1 ? FakeDownloader::Answer{410, {}} : FakeDownloader::Answer{200, "ok"};
        };
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        QCOMPARE(calls, 2);
        QCOMPARE(env->server.matching(u"/records/lookup"_s).size(), 1);

        // Refused again after the refresh: give up, one lookup only.
        const qint64 id2 = addPhoto(spec(u"A2"_s));
        downloader->handler = [](const QUrl &) {
            return FakeDownloader::Answer{410, {}};
        };
        QSignalSpy failed(fetcher.get(), &sync::MediaFetcher::thumbnailFailed);
        fetcher->requestThumbnail(id2);
        QVERIFY(failed.wait(3000));
        QCOMPARE(failed.first().at(2).toString(), u"HTTP 410"_s);
        QCOMPARE(env->server.matching(u"/records/lookup"_s).size(), 2);
    }

    void recencyOrderingAndBound()
    {
        fetcher->setMaxConcurrentThumbnails(1);
        fetcher->setMaxPendingThumbnails(3);
        QList<qint64> ids;
        for (int i = 0; i < 5; ++i) {
            ids << addPhoto(spec(u"A%1"_s.arg(i)));
        }
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        QSignalSpy dropped(fetcher.get(), &sync::MediaFetcher::thumbnailDropped);
        for (const qint64 id : std::as_const(ids)) {
            fetcher->requestThumbnail(id);
        }
        QCOMPARE(fetcher->pendingThumbnails(), 3); // the two oldest were dropped
        QCOMPARE(dropped.count(), 2);
        QCOMPARE(dropped.at(0).at(0).toLongLong(), ids[0]);
        QCOMPARE(dropped.at(1).at(0).toLongLong(), ids[1]);
        QCOMPARE(dropped.at(0).at(1).value<ResourceKind>(), ResourceKind::Thumbnail);
        QTRY_COMPARE(ready.count(), 3);
        QTest::qWait(50);
        QCOMPARE(ready.count(), 3);
        QList<qint64> order;
        for (const auto &args : std::as_const(ready)) {
            order << args.at(0).toLongLong();
        }
        QCOMPARE(order, (QList<qint64>{ids[4], ids[3], ids[2]}));
    }

    void editedThumbnailShown()
    {
        PhotoSpec s = spec(u"E1"_s);
        s.edited = true;
        const qint64 id = addPhoto(s);
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        QCOMPARE(ready.first().at(1).value<ResourceKind>(), ResourceKind::Thumbnail); // as requested
        QCOMPARE(downloader->requested.size(), 1);
        QCOMPARE(checksumOf(downloader->requested.first()), s.checksum(u"editthumb"_s));
        QVERIFY(!cache->lookup({s.zone, s.asset, ResourceKind::EditedThumbnail, s.checksum(u"editthumb"_s)}).isEmpty());
        QVERIFY(cache->lookup({s.zone, s.asset, ResourceKind::Thumbnail, s.checksum(u"thumb"_s)}).isEmpty());
    }

    void sharedLibraryRefreshUsesStoredScope()
    {
        // A joined Shared Library is served by the shared database. Zone
        // discovery has not run in this process: the stored scope decides.
        env->server.zone(u"SharedSync-77"_s).shared = true;
        store::Zone z;
        z.name = u"SharedSync-77"_s;
        z.kind = store::ZoneKind::SharedLibrary;
        z.scope = store::ZoneScope::Shared;
        z.owner = u"_owner123"_s;
        QVERIFY(lib->upsertZone(z));
        PhotoSpec s = spec(u"S1"_s);
        s.zone = z.name;
        const qint64 id = addPhoto(s, 1000); // expired: needs a lookup
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        const auto lookups = env->server.matching(u"/records/lookup"_s);
        QCOMPARE(lookups.size(), 1);
        QVERIFY2(lookups.first().url.path().contains(u"/production/shared/"_s), qPrintable(lookups.first().url.path()));
    }

    void repeatedRequestMovesToFront()
    {
        fetcher->setMaxConcurrentThumbnails(1);
        const qint64 a = addPhoto(spec(u"A"_s));
        const qint64 b = addPhoto(spec(u"B"_s));
        const qint64 c = addPhoto(spec(u"C"_s));
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(a);
        fetcher->requestThumbnail(b);
        fetcher->requestThumbnail(c);
        fetcher->requestThumbnail(a); // scrolled back
        QTRY_COMPARE(ready.count(), 3);
        QCOMPARE(ready.at(0).at(0).toLongLong(), a);
        QCOMPARE(ready.at(1).at(0).toLongLong(), c);
        QCOMPARE(ready.at(2).at(0).toLongLong(), b);
    }

    void cancel()
    {
        const qint64 a = addPhoto(spec(u"A"_s));
        const qint64 b = addPhoto(spec(u"B"_s));
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        QSignalSpy failed(fetcher.get(), &sync::MediaFetcher::thumbnailFailed);
        // Cancelled while queued.
        fetcher->requestThumbnail(a);
        fetcher->cancel(a);
        // Cancelled while downloading.
        downloader->delayMs = 100;
        fetcher->requestThumbnail(b);
        QTRY_COMPARE(downloader->requested.size(), 1);
        fetcher->cancel(b);
        QTest::qWait(250);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 0);
        QVERIFY(downloader->jobs.size() == 1);
        QVERIFY(!downloader->jobs.first() || downloader->jobs.first()->aborted);
        QCOMPARE(fetcher->activeThumbnails(), 0);
    }

    void originalWithLivePair()
    {
        const PhotoSpec s = spec(u"L1"_s, PhotoSpec::Live);
        const qint64 id = addPhoto(s);
        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        QSignalSpy progress(fetcher.get(), &sync::MediaFetcher::downloadProgress);
        fetcher->downloadOriginal(id);
        QVERIFY(finished.wait(3000));
        const QString path = finished.first().at(1).toString();
        const QString paired = finished.first().at(2).toString();
        QCOMPARE(QFileInfo(path).fileName(), u"IMG_0001.HEIC"_s);
        QCOMPARE(QFileInfo(paired).fileName(), u"IMG_0001.MOV"_s);
        QCOMPARE(QFileInfo(path).absolutePath(), QFileInfo(paired).absolutePath());
        QVERIFY(path.startsWith(downloads()));
        QCOMPARE(QFileInfo(path).size(), 1000);
        QCOMPARE(QFileInfo(paired).size(), 500);
        QCOMPARE(filesUnder(downloads()), (QStringList{u"IMG_0001.HEIC"_s, u"IMG_0001.MOV"_s})); // no .part left
        QCOMPARE(progress.last().at(1).toLongLong(), 1500);
        QCOMPARE(progress.last().at(2).toLongLong(), 1500);
        const auto stored = lib->asset(id);
        QCOMPARE(stored->local.state, store::DownloadState::Downloaded);
        QCOMPARE(stored->local.path, path);
        QCOMPARE(stored->local.checksum, s.checksum(u"orig"_s));
        QCOMPARE(downloader->requested.size(), 2);

        // Again: already there, nothing is fetched.
        fetcher->downloadOriginal(id);
        QVERIFY(finished.wait(3000));
        QCOMPARE(finished.last().at(1).toString(), path);
        QCOMPARE(downloader->requested.size(), 2);
    }

    void sizeMismatch()
    {
        const qint64 id = addPhoto(spec(u"A1"_s));
        downloader->handler = [](const QUrl &) {
            return FakeDownloader::Answer{200, QByteArray(999, 'x')};
        };
        QSignalSpy failed(fetcher.get(), &sync::MediaFetcher::downloadFailed);
        fetcher->downloadOriginal(id);
        QVERIFY(failed.wait(3000));
        QVERIFY2(failed.first().at(1).toString().contains(u"size mismatch"_s), qPrintable(failed.first().at(1).toString()));
        QVERIFY(filesUnder(downloads()).isEmpty());
        QCOMPARE(lib->asset(id)->local.state, store::DownloadState::NotDownloaded);
    }

    void nameCollision()
    {
        PhotoSpec a = spec(u"A1"_s);
        PhotoSpec b = spec(u"B1"_s);
        PhotoSpec c = spec(u"C1"_s);
        b.originalSize = 2000;
        c.originalSize = 3000;
        const qint64 idA = addPhoto(a);
        const qint64 idB = addPhoto(b);
        const qint64 idC = addPhoto(c);
        // Someone else's file already has the name.
        const QString folder = downloads() + u'/' + store::DownloadPaths::folderFor(QDateTime::fromMSecsSinceEpoch(a.assetDateMs, QTimeZone::UTC));
        QVERIFY(QDir().mkpath(folder));
        QFile other(folder + u"/IMG_0001.HEIC"_s);
        QVERIFY(other.open(QIODevice::WriteOnly));
        other.write("someone else's photo");
        other.close();

        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        fetcher->downloadOriginal(idA);
        fetcher->downloadOriginal(idB);
        fetcher->downloadOriginal(idC);
        QTRY_COMPARE(finished.count(), 3);
        QSet<QString> paths;
        for (const auto &args : std::as_const(finished)) {
            paths.insert(QFileInfo(args.at(1).toString()).fileName());
        }
        QCOMPARE(paths, (QSet<QString>{u"IMG_0001 (1).HEIC"_s, u"IMG_0001 (2).HEIC"_s, u"IMG_0001 (3).HEIC"_s}));
        QVERIFY(other.open(QIODevice::ReadOnly));
        QCOMPARE(other.readAll(), QByteArray("someone else's photo"));
    }

    void sharedAlbumThumbnailAndExpiredRefresh()
    {
        const QString zone = addSharedAlbumZone();
        QVERIFY(!zone.isEmpty());
        const qint64 id = addSharedPhoto(zone, u"SA1"_s, PhotoSpec::Photo, 1000); // stored URLs expired
        QVERIFY(id > 0);
        QSignalSpy ready(fetcher.get(), &sync::MediaFetcher::thumbnailReady);
        fetcher->requestThumbnail(id);
        QVERIFY(ready.wait(3000));
        const auto lookups = env->server.matching(u"/records/lookup"_s);
        QCOMPARE(lookups.size(), 1);
        QVERIFY2(lookups.first().url.path().contains(u"/production/shared/"_s), qPrintable(lookups.first().url.path()));
        QVERIFY(lookups.first().body.contains(zone.toUtf8()));
        QVERIFY(downloader->requested.first().toString().contains(u"e=4102444800"_s));
    }

    void sharedAlbumDownloadSavesTheCopy()
    {
        const QString zone = addSharedAlbumZone(u"Hiking: Club/2026"_s);
        const qint64 a = addSharedPhoto(zone, u"SA1"_s);
        const qint64 b = addSharedPhoto(zone, u"SA2"_s, PhotoSpec::Photo, {}, 2000); // same file name as SA1, another file
        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        fetcher->downloadOriginal(a);
        fetcher->downloadOriginal(b);
        QTRY_COMPARE(finished.count(), 2);
        QSet<QString> paths;
        for (const auto &args : std::as_const(finished)) {
            const QString path = args.at(1).toString();
            QVERIFY2(path.startsWith(downloads() + u"/Shared Albums/"_s), qPrintable(path));
            QVERIFY(QFileInfo(path).size() == 1000 || QFileInfo(path).size() == 2000);
            paths.insert(path.mid(downloads().size() + 1));
        }
        // The album name is one folder (no slash); the copies are JPEGs; no collision.
        QCOMPARE(paths.size(), 2);
        for (const QString &p : std::as_const(paths)) {
            QCOMPARE(p.count(u'/'), 2);
            QVERIFY2(p.endsWith(u".JPG"_s), qPrintable(p));
        }
        for (const QString &c : downloader->requested | std::views::transform(checksumOf)) {
            QVERIFY2(c.startsWith(u"Clarge-"_s), qPrintable(c));
        }
        const auto stored = lib->asset(a);
        QCOMPARE(stored->local.state, store::DownloadState::Downloaded);
        QVERIFY(stored->local.checksum.isEmpty()); // not the original: never matched as one
    }

    void sharedAlbumLivePhotoKeepsItsVideo()
    {
        const QString zone = addSharedAlbumZone();
        const qint64 id = addSharedPhoto(zone, u"SL1"_s, PhotoSpec::Live);
        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        fetcher->downloadOriginal(id);
        QVERIFY(finished.wait(3000));
        const QString path = finished.first().at(1).toString();
        const QString paired = finished.first().at(2).toString();
        QVERIFY(path.startsWith(downloads() + u"/Shared Albums/Hiking Club/"_s));
        QVERIFY(!paired.isEmpty());
        QCOMPARE(QFileInfo(paired).size(), 500);
    }

    void sharedAlbumRefusedDownloadRefreshed()
    {
        const QString zone = addSharedAlbumZone();
        const qint64 id = addSharedPhoto(zone, u"SA1"_s);
        int calls = 0;
        downloader->handler = [&calls](const QUrl &) {
            return ++calls == 1 ? FakeDownloader::Answer{410, {}} : FakeDownloader::Answer{200, QByteArray(1000, 'x')};
        };
        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        fetcher->downloadOriginal(id);
        QVERIFY(finished.wait(3000));
        QCOMPARE(calls, 2);
        const auto lookups = env->server.matching(u"/records/lookup"_s);
        QCOMPARE(lookups.size(), 1);
        QVERIFY(lookups.first().url.path().contains(u"/production/shared/"_s));
    }

    void cancelDownload()
    {
        const qint64 id = addPhoto(spec(u"A1"_s, PhotoSpec::Live));
        downloader->delayMs = 200;
        QSignalSpy failed(fetcher.get(), &sync::MediaFetcher::downloadFailed);
        QSignalSpy finished(fetcher.get(), &sync::MediaFetcher::downloadFinished);
        fetcher->downloadOriginal(id);
        QTRY_COMPARE(downloader->requested.size(), 1);
        fetcher->cancelDownload(id);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(1).toString(), u"cancelled"_s);
        QTest::qWait(300);
        QCOMPARE(finished.count(), 0);
        QVERIFY(filesUnder(downloads()).isEmpty());
    }

    void networkDownloaderSendsNoCookies()
    {
        sync::NetworkDownloader nd;
        QNetworkCookieJar *jar = nd.manager()->cookieJar();
        const QUrl url(u"https://cvws.icloud-content.com/B/x"_s);
        QNetworkCookie cookie("X-APPLE-WEBAUTH-TOKEN", "secret");
        cookie.setDomain(u".icloud-content.com"_s);
        QVERIFY(!jar->setCookiesFromUrl({cookie}, url));
        QVERIFY(jar->cookiesForUrl(url).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestMediaFetcher)
#include "tst_mediafetcher.moc"
