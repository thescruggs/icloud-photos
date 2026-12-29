// SPDX-License-Identifier: GPL-3.0-or-later
// Runs nimbus-sync-cli's Cli against the scripted iCloud fakes (no network).

#define main nimbus_sync_cli_main
#include "../../src/tools/nimbus-sync-cli.cpp"
#undef main

#include "fakephotos.h"

#include <QDirIterator>
#include <QEventLoop>
#include <QTemporaryDir>
#include <QTest>

using namespace fake;

namespace
{

class FakeJob : public sync::DownloadJob
{
public:
    using sync::DownloadJob::DownloadJob;
    void abort() override
    {
    }
};

/// Answers every CDN URL with the bytes its checksum asks for; never touches the network.
class FakeDownloader : public sync::Downloader
{
public:
    explicit FakeDownloader(QHash<QString, qint64> sizes, QStringList *log)
        : m_sizes(std::move(sizes))
        , m_log(log)
    {
    }
    sync::DownloadJob *get(const QUrl &url, QIODevice *sink) override
    {
        m_log->append(url.host());
        auto *job = new FakeJob;
        const QByteArray body(int(m_sizes.value(url.path(QUrl::FullyDecoded).section(u'/', 2, 2), 64)), 'x');
        QTimer::singleShot(0, job, [job, sink, body]() {
            sink->write(body);
            Q_EMIT job->finished(200, {});
        });
        return job;
    }

private:
    QHash<QString, qint64> m_sizes;
    QStringList *m_log;
};

} // namespace

class TestSyncCli : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<SignedInSession> env;
    QHash<QString, qint64> sizes;
    QStringList cdnHosts;
    QStringList lines;

    QString sessionFile() const
    {
        return dir->filePath(u"session.json"_s);
    }

    Options options()
    {
        Options o;
        o.sessionFile = sessionFile();
        o.library = dir->filePath(u"scratch/library.sqlite"_s);
        QDir().mkpath(dir->filePath(u"scratch"_s));
        o.makeTransport = [this]() -> icloud::Transport * {
            auto *t = new ScriptedTransport;
            t->handler = [this](const HttpRequest &r) {
                if (r.url.host() == "p42-ckdatabasews.icloud.com"_L1) {
                    return env->server.handlePhotos(r);
                }
                if (r.url.host() == "p42-uploadphotos.icloud.com"_L1) {
                    return env->server.handleUpload(r);
                }
                if (r.url.host() == "p42-sharedstreams.icloud.com"_L1) {
                    return env->server.handleSharedStreams(r, env->apple.dsid);
                }
                return env->apple.handle(r);
            };
            return t;
        };
        o.makeUploadTransport = [this]() -> std::unique_ptr<icloud::UploadTransport> {
            return std::make_unique<FakeUploadTransport>(&env->server);
        };
        o.hydratePollMs = 5;
        o.hydrateTimeoutMs = 2000;
        o.makeDownloader = [this]() {
            return std::make_unique<FakeDownloader>(sizes, &cdnHosts);
        };
        return o;
    }

    int run(const Options &o)
    {
        lines.clear();
        g_print = [this](const QString &line, bool error) {
            lines << (error ? u"ERR "_s : QString()) + line;
        };
        Cli cli(o);
        QEventLoop loop;
        g_quit = [&loop](int code) {
            loop.exit(code);
        };
        QTimer::singleShot(0, &cli, [&cli, &loop]() {
            const int rc = cli.start();
            if (rc != 0) {
                loop.exit(rc);
            }
        });
        QTimer::singleShot(20000, &loop, [&loop]() {
            loop.exit(99);
        });
        const int rc = loop.exec();
        g_print = nullptr;
        g_quit = nullptr;
        if (qEnvironmentVariableIsSet("NIMBUS_SHOW_CLI")) {
            for (const QString &line : std::as_const(lines)) {
                std::fprintf(stderr, "%s\n", line.toUtf8().constData());
            }
        }
        return rc;
    }

    QString output() const
    {
        return lines.join(u'\n');
    }

    void addSharedAlbums()
    {
        auto &z = env->server.zone(u"SharedCollection-77AA-CLI"_s);
        z.shared = true;
        z.shareTitle = u"Hiking Club"_s;
        for (int i = 0; i < 4; ++i) {
            PhotoSpec s;
            s.zone = z.name;
            s.asset = u"S-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
            s.filename = u"IMG_9%1.HEIC"_s.arg(i, 3, 10, QLatin1Char('0'));
            s.assetDateMs = 1600000000000 + qint64(i) * 60000;
            s.noOriginal = true;
            s.originalSize = 2000 + i;
            env->server.addPhoto(s);
            sizes.insert(s.checksum(u"large"_s), s.originalSize);
        }
        PhotosServer::StreamAlbum a;
        a.guid = u"0E1D2C3B-STREAM-CLI"_s;
        a.name = u"Old Stream"_s;
        for (int i = 0; i < 3; ++i) {
            PhotoSpec s;
            s.asset = u"L-%1"_s.arg(i);
            s.filename = u"IMG_8%1.JPG"_s.arg(i);
            a.photos.append(s);
        }
        env->server.streams.append(a);
        env->server.sharedStreamExtraKeys = {u"futurekey"_s};
    }

    bool sentWrites() const
    {
        return !env->server.matching(u"/records/modify"_s).isEmpty() || !env->server.matching(u"/upload"_s).isEmpty();
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<SignedInSession>();
        // The session file nimbus-auth-cli would have written.
        icloud::SessionData data;
        data.accountName = env->apple.account;
        QNetworkCookie c("X-APPLE-WEBAUTH-TOKEN", env->apple.webAuthToken);
        c.setDomain(u".icloud.com"_s);
        c.setPath(u"/"_s);
        data.cookies = {c};
        QFile f(sessionFile());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(data.toJson()).toJson());
        f.close();
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        for (int i = 0; i < 30; ++i) {
            PhotoSpec s;
            s.asset = u"A-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
            s.filename = u"IMG_%1.HEIC"_s.arg(i, 4, 10, QLatin1Char('0'));
            s.assetDateMs = 1500000000000 + qint64(i) * 60000;
            s.kind = i == 3 ? PhotoSpec::Live : (i == 4 ? PhotoSpec::Video : PhotoSpec::Photo);
            s.hidden = i == 5;
            s.deleted = i == 6;
            s.favorite = i == 7;
            s.caption = i == 8 ? u"Private caption"_s : QString();
            s.withLocation = i == 9;
            s.originalSize = 1000 + i;
            s.liveSize = 500;
            env->server.addPhoto(s);
            sizes.insert(s.checksum(u"orig"_s), s.originalSize);
            sizes.insert(s.checksum(u"live"_s), s.liveSize);
        }
        env->server.addAlbum(albumRecord(u"FOLDER-X"_s, u"Secret Folder"_s, 3));
        env->server.addAlbum(albumRecord(u"ALBUM-X"_s, u"Secret Album"_s, 0, u"FOLDER-X"_s));
        env->server.addRelation(u"A-0001"_s, u"ALBUM-X"_s, 1);
        env->server.addRelation(u"A-0002"_s, u"ALBUM-X"_s, 2);
    }

    void cleanup()
    {
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        QVERIFY2(env->apple.failures.isEmpty(), qPrintable(env->apple.failures.join(u'\n')));
        env.reset();
        dir.reset();
    }

    void fullRun()
    {
        Options o = options();
        o.albums = true;
        o.thumbs = 5;
        o.download = u"A-0003"_s;
        o.outDir = dir->filePath(u"out"_s);
        o.verbose = true;
        o.scrubKey = "fixed key: random placeholders could match a probe by chance";
        o.dumpDir = qEnvironmentVariableIsSet("NIMBUS_KEEP_DUMP") ? qEnvironmentVariable("NIMBUS_KEEP_DUMP") : dir->filePath(u"dump"_s);
        const int rc = run(o);
        const QString text = output();
        QVERIFY2(rc == 0, qPrintable(text));
        QVERIFY(text.contains(u"== Zones"_s));
        QVERIFY(text.contains(u"PrimarySync  (personal library, private database"_s));
        QVERIFY(text.contains(u"index state: FINISHED"_s));
        QVERIFY(text.contains(u"CPLAssetByAssetDateWithoutHiddenOrDeleted = 28"_s));
        QVERIFY(text.contains(u"result: ok"_s));
        QVERIFY2(text.contains(u"stored: 30 assets (28 visible, 1 hidden, 1 recently deleted, 1 favorites, 1 videos, 1 Live Photos"_s), qPrintable(text));
        QVERIFY(text.contains(u"albums: 1 albums, 1 folders"_s));
        QVERIFY(text.contains(u"album #2 (in a folder): 2 members"_s) || text.contains(u"album #1 (in a folder): 2 members"_s));
        QVERIFY(text.contains(u"ready 5, failed 0"_s));
        QVERIFY(text.contains(u"saved "_s));
        QVERIFY(text.contains(u"(name hidden).HEIC (1003 bytes)"_s));
        QVERIFY(text.contains(u"(name hidden).MOV (500 bytes)"_s));
        QVERIFY(text.contains(u"POST p42-ckdatabasews.icloud.com /database/1/com.apple.photos.cloud/production/private/records/query -> 200"_s));
        QVERIFY(text.contains(u"GET cvws.icloud-content.com /B/… -> 200"_s));
        QVERIFY(text.contains(u"== Summary"_s));
        QVERIFY(text.contains(u"skip reasons: none"_s));
        QVERIFY(text.contains(u"locations: 1 decoded"_s));
        // Nothing personal in the default output.
        for (const QString &secret : {u"IMG_00"_s, u"A-00"_s, u"Secret"_s, u"Private caption"_s, u"dsid"_s, u"8181818181"_s, u"_owner123"_s, u"TOKEN-"_s}) {
            QVERIFY2(!text.contains(secret), qPrintable(u"output contains "_s + secret));
        }
        // Downloads went to the fake CDN only.
        for (const QString &host : std::as_const(cdnHosts)) {
            QCOMPARE(host, u"cvws.icloud-content.com"_s);
        }
        QCOMPARE(cdnHosts.size(), 7); // 5 thumbnails + original + Live video

        // Dumps: one request/response pair per request type, scrubbed.
        QStringList dumped;
        QByteArray all;
        QDirIterator it(o.dumpDir, QDir::Files);
        while (it.hasNext()) {
            const QString p = it.next();
            dumped << QFileInfo(p).fileName();
            QFile f(p);
            QVERIFY(f.open(QIODevice::ReadOnly));
            all += f.readAll();
        }
        QVERIFY2(dumped.size() >= 3 * 6, qPrintable(dumped.join(u' ')));
        QVERIFY(all.contains("CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"));
        QVERIFY(all.contains("CPLAlbumByPositionLive"));
        QVERIFY(all.contains("HyperionIndexCountLookup"));
        for (const char *secret : {"IMG_00", "A-00", "M-A-00", "TOKEN-", "_owner123", "8181818181", "dsid", "CHECKSUM", "Corig-"}) {
            QVERIFY2(!all.contains(secret), secret);
        }
        QVERIFY(!all.contains(QByteArray("Secret Album").toBase64()));
        QVERIFY(!all.contains(QByteArray("IMG_0003.HEIC").toBase64()));
    }

    void sharedAlbumsList()
    {
        addSharedAlbums();
        Options o = options();
        o.sharedAlbums = true;
        o.scrubKey = "fixed key: random placeholders could match a probe by chance";
        o.dumpDir = dir->filePath(u"dump"_s);
        const int rc = run(o);
        const QString text = output();
        QVERIFY2(rc == 0, qPrintable(text));
        QVERIFY2(text.contains(u"== Shared albums (CloudKit: SharedCollection zones)"_s), qPrintable(text));
        QVERIFY(text.contains(u"shared database: listed"_s));
        QVERIFY2(text.contains(u"#1 (name hidden; --names shows it): 4 items; SharedCollection-"_s), qPrintable(text));
        QVERIFY(text.contains(u"share record cloudkit.share, fields: cloudkit.title"_s));
        QVERIFY(text.contains(u"== Shared albums (legacy shared streams)"_s));
        // Numbered after the CloudKit albums, so "#2" names it for --shared-album.
        QVERIFY2(text.contains(u"#2 (name hidden; --names shows it): 3 items; guid "_s), qPrintable(text));
        QVERIFY(text.contains(u"malformed entries skipped: 1"_s));
        QVERIFY(text.contains(u"futurekey"_s));
        for (const QString &secret : {u"Hiking"_s, u"Old Stream"_s, u"STREAM-CLI"_s, u"8181818181"_s, u"_owner123"_s, u"77AA-CLI"_s}) {
            QVERIFY2(!text.contains(secret), qPrintable(u"output contains "_s + secret));
        }
        QVERIFY(!sentWrites());
        // Read-only: no sync, nothing stored.
        QVERIFY(env->server.matching(u"/records/query"_s, u"CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_s).isEmpty());

        QByteArray all;
        QStringList dumped;
        QDirIterator it(o.dumpDir, QDir::Files);
        while (it.hasNext()) {
            const QString p = it.next();
            dumped << QFileInfo(p).fileName();
            QFile f(p);
            QVERIFY(f.open(QIODevice::ReadOnly));
            all += f.readAll();
        }
        QVERIFY2(dumped.join(u' ').contains(u"webgetalbumslist"_s), qPrintable(dumped.join(u' ')));
        QVERIFY2(dumped.join(u' ').contains(u"webgetassetcount"_s), qPrintable(dumped.join(u' ')));
        QVERIFY(all.contains("cloudkit.title"));
        for (const char *secret : {"Hiking", "Old Stream", "STREAM-CLI", "8181818181", "_owner123", "ctag-1"}) {
            QVERIFY2(!all.contains(secret), secret);
        }

        // --names shows the titles.
        o.names = true;
        o.dumpDir.clear();
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"#1 \"Hiking Club\": 4 items"_s));
        QVERIFY(output().contains(u"#2 \"Old Stream\": 3 items"_s));
        // ...and the ids to pass to --shared-album.
        QVERIFY(output().contains(u"SharedCollection-77AA-CLI, shared database"_s));
        QVERIFY(output().contains(u"guid 0E1D2C3B-STREAM-CLI,"_s));
    }

    void sharedAlbumSync()
    {
        addSharedAlbums();
        Options o = options();
        o.sharedAlbum = u"hiking club"_s; // titles compare case-insensitively
        o.limit = 10;
        o.thumbs = 2;
        const int rc = run(o);
        const QString text = output();
        QVERIFY2(rc == 0, qPrintable(text));
        QVERIFY(text.contains(u"== Shared album SharedCollection-"_s));
        QVERIFY2(text.contains(u"result: ok; assets written 4"_s), qPrintable(text));
        QVERIFY(text.contains(u"local album: (name hidden), 4 items"_s));
        QVERIFY2(text.contains(u"large (public.jpeg)  ×4"_s), qPrintable(text));
        QVERIFY(!text.contains(u"original (public.heic)"_s));
        QVERIFY(text.contains(u"ready 2, failed 0"_s));
        QVERIFY(!sentWrites());
        // Only that zone was synced.
        for (const auto &r : env->server.matching(u"/records/query"_s)) {
            QVERIFY2(!r.body.contains("PrimarySync"), r.body.constData());
        }
        for (const QString &host : std::as_const(cdnHosts)) {
            QCOMPARE(host, u"cvws.icloud-content.com"_s);
        }
    }

    void sharedStreamRead()
    {
        addSharedAlbums();
        Options o = options();
        cdnHosts.clear();
        for (const PhotoSpec &p : std::as_const(env->server.streams.first().photos)) {
            sizes.insert(p.checksum(u"orig"_s), p.originalSize);
        }
        o.sharedAlbum = u"#2"_s; // the stream, by its number in the listing
        o.limit = 0;
        o.thumbs = 1;
        o.download = u"L-1"_s;
        o.outDir = dir->filePath(u"out"_s);
        o.verbose = true;
        const int rc = run(o);
        const QString text = output();
        QVERIFY2(rc == 0, qPrintable(text));
        QVERIFY(text.contains(u"(legacy shared streams, limit 0)"_s));
        QVERIFY2(text.contains(u"result: ok; assets written 3"_s), qPrintable(text));
        QVERIFY(text.contains(u"local album: (name hidden), 3 items"_s));
        QVERIFY2(text.contains(u"ready 1, failed 0"_s), qPrintable(text));
        QVERIFY2(text.contains(u"skip reasons: none"_s), qPrintable(text));
        // Saved into the album's own folder.
        QVERIFY2(text.contains(u"/Shared Albums/(album name hidden)/(name hidden).JPG"_s), qPrintable(text));
        QVERIFY(!text.contains(u"Old Stream"_s));
        QVERIFY(QDir(dir->filePath(u"out/Shared Albums/Old Stream"_s)).entryList(QDir::Files).size() == 1);
        QCOMPARE(cdnHosts.size(), 2);
        // The album location's opaque id never shows.
        QVERIFY(text.contains(u"/<id>/sharedstreams/webgetassets -> 200"_s));
        QVERIFY(!text.contains(PhotosServer::streamLocationId()));
        QVERIFY(!sentWrites());
    }

    void accountFreePaths()
    {
        QCOMPARE(Cli::accountFreePath(u"/8181818181/sharedstreams/webgetalbumslist"_s), u"/<dsid>/sharedstreams/webgetalbumslist"_s);
        QCOMPARE(Cli::accountFreePath(u"/B8xJNHZ-opaque-Location-Id9/sharedstreams/webgetassetcount"_s), u"/<id>/sharedstreams/webgetassetcount"_s);
        QCOMPARE(Cli::accountFreePath(u"/database/1/com.apple.photos.cloud/production/private/records/query"_s),
                 u"/database/1/com.apple.photos.cloud/production/private/records/query"_s);
        QCOMPARE(Cli::accountFreePath(u"/somethingelse/photosupload/putAsset"_s), u"/<id>/photosupload/putAsset"_s);
    }

    void sharedAlbumUnknownName()
    {
        addSharedAlbums();
        Options o = options();
        o.sharedAlbum = u"Nope"_s;
        QVERIFY(run(o) != 0);
        QVERIFY(output().contains(u"No shared album has that name, id or number"_s));
    }

    void sharedAlbumsWithoutSharedDatabase()
    {
        addSharedAlbums();
        env->server.sharedDatabaseStatus = 503;
        env->server.sharedStreamsStatus = 503;
        Options o = options();
        icloud::PhotosClient::RetryPolicy fast;
        fast.baseDelayMs = 5;
        fast.maxDelayMs = 20;
        o.retryPolicy = fast;
        o.sharedAlbums = true;
        const int rc = run(o);
        const QString text = output();
        QVERIFY2(rc == 0, qPrintable(text));
        QVERIFY(text.contains(u"shared database: unavailable"_s));
        QVERIFY(text.contains(u"listing failed:"_s));
    }

    void changesRun()
    {
        Options o = options();
        o.limit = 0;
        QCOMPARE(run(o), 0);
        PhotoSpec s;
        s.asset = u"NEW-1"_s;
        env->server.addPhoto(s);
        Options c = options();
        c.changes = true;
        const int rc = run(c);
        QVERIFY2(rc == 0, qPrintable(output()));
        QVERIFY(output().contains(u"Sync (changes only)"_s));
        QVERIFY(output().contains(u"full index: no"_s));
        QVERIFY(output().contains(u"stored: 31 assets"_s));
        QVERIFY(env->server.matching(u"/changes/zone"_s).size() >= 2);
    }

    void limitIsResumable()
    {
        Options o = options();
        o.limit = 10;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"stopped at --limit"_s));
    }

    void expiredSession()
    {
        env->apple.validateAccepts = false;
        env->apple.accountLoginAcceptsSavedToken = false;
        const int rc = run(options());
        QCOMPARE(rc, 3);
        QVERIFY2(output().contains(u"Sign in again with: nimbus-auth-cli --session-file"_s), qPrintable(output()));
        QVERIFY(env->server.requests.isEmpty());
    }

    // --- write commands -------------------------------------------------------

    Options writeOptions(Options::Write::Kind kind, const QString &record = {})
    {
        Options o = options();
        o.write.kind = kind;
        o.write.record = record;
        return o;
    }

    int modifyCount() const
    {
        return int(env->server.matching(u"/records/modify"_s).size());
    }

    void writeNeedsConfirmation()
    {
        Options o = writeOptions(Options::Write::Kind::Favorite, u"A-0001"_s);
        o.write.on = true;
        QCOMPARE(run(o), 1);
        QVERIFY(output().contains(u"Write plan"_s));
        QVERIFY(output().contains(u"records/modify: update CPLAsset isFavorite"_s));
        QVERIFY(output().contains(u"Nothing was sent"_s));
        QVERIFY(env->server.requests.isEmpty()); // not even the session was restored
        QVERIFY(!output().contains(u"A-0001"_s)); // record names masked without --names
        QVERIFY(!env->server.isFavorite(u"A-0001"_s));
    }

    void dryRunSendsNothing()
    {
        Options o = writeOptions(Options::Write::Kind::Favorite, u"A-0001"_s);
        o.write.on = true;
        o.dryRun = true;
        QCOMPARE(run(o), 0);
        QVERIFY2(output().contains(u"dry run: this is the scrubbed body"_s), qPrintable(output()));
        QVERIFY(output().contains(u"\"isFavorite\""_s));
        QVERIFY(output().contains(u"before: favorite off"_s));
        QCOMPARE(modifyCount(), 0);
        QVERIFY(!env->server.isFavorite(u"A-0001"_s));

        // Album names stay out of the printed body.
        o = writeOptions(Options::Write::Kind::CreateAlbum);
        o.write.name = u"My Secret Trip"_s;
        o.dryRun = true;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"\"albumNameEnc\""_s));
        QVERIFY(!output().contains(u"My Secret Trip"_s));
        QVERIFY(!output().contains(QString::fromLatin1(QByteArray("My Secret Trip").toBase64())));
        QCOMPARE(modifyCount(), 0);

        // Upload: nothing reaches the upload service.
        QFile f(dir->filePath(u"pic.jpg"_s));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00", 11) + QByteArray(500, 'x'));
        f.close();
        o = writeOptions(Options::Write::Kind::Upload);
        o.write.file = f.fileName();
        o.dryRun = true;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"photosupload/putAsset"_s));
        QVERIFY(env->server.uploadRequests.isEmpty());
    }

    void favoriteLive()
    {
        Options o = writeOptions(Options::Write::Kind::Favorite, u"A-0001"_s);
        o.write.on = true;
        o.confirmed = true;
        o.dumpDir = dir->filePath(u"dump"_s);
        QCOMPARE(run(o), 0);
        QVERIFY(env->server.isFavorite(u"A-0001"_s));
        QVERIFY2(output().contains(u"before: favorite off"_s), qPrintable(output()));
        QVERIFY(output().contains(u"server status: HTTP 200"_s));
        QVERIFY(output().contains(u"after: favorite on"_s));
        QCOMPARE(modifyCount(), 1);
        bool dumped = false;
        for (const QString &name : QDir(o.dumpDir).entryList(QDir::Files)) {
            dumped = dumped || (name.contains(u"records_modify"_s) && name.endsWith(u".request.json"_s));
        }
        QVERIFY(dumped);
        // Again: already on, nothing sent.
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"nothing to send"_s));
        QCOMPARE(modifyCount(), 1);
    }

    void albumCommands()
    {
        // Create (remembered in the scratch library).
        Options o = writeOptions(Options::Write::Kind::CreateAlbum);
        o.write.name = u"Scratch"_s;
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY2(output().contains(u"new album record: ALBUM-NEW-1"_s), qPrintable(output()));
        QVERIFY(output().contains(u"after: album ALBUM-NEW-1, name \"Scratch\""_s));

        o = writeOptions(Options::Write::Kind::AlbumAdd, u"ALBUM-NEW-1"_s);
        o.write.assets = {u"A-0003"_s, u"A-0004"_s};
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"before: photo A-0003 is not in the album"_s));
        QVERIFY(output().contains(u"after: photo A-0004 is in the album"_s));
        QVERIFY(env->server.hasRelation(u"A-0003"_s, u"ALBUM-NEW-1"_s));

        o = writeOptions(Options::Write::Kind::AlbumRemove, u"ALBUM-NEW-1"_s);
        o.write.assets = {u"A-0003"_s};
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"after: photo A-0003 is not in the album"_s));
        QVERIFY(!env->server.hasRelation(u"A-0003"_s, u"ALBUM-NEW-1"_s));

        o = writeOptions(Options::Write::Kind::RenameAlbum, u"ALBUM-NEW-1"_s);
        o.write.name = u"Scratch 2"_s;
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"after: album ALBUM-NEW-1, name \"Scratch 2\""_s));

        // An album that holds photos and was not made here is refused...
        const int before = modifyCount();
        o = writeOptions(Options::Write::Kind::DeleteAlbum, u"ALBUM-X"_s);
        o.confirmed = true;
        QCOMPARE(run(o), 2);
        QVERIFY(output().contains(u"Refusing to delete"_s));
        QCOMPARE(modifyCount(), before);
        // ...a folder too...
        o = writeOptions(Options::Write::Kind::DeleteAlbum, u"FOLDER-X"_s);
        o.confirmed = true;
        QCOMPARE(run(o), 2);
        QCOMPARE(modifyCount(), before);
        // ...the one created by this tool (still holding A-0004) is deleted.
        o = writeOptions(Options::Write::Kind::DeleteAlbum, u"ALBUM-NEW-1"_s);
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY2(output().contains(u"after: album ALBUM-NEW-1, name \"Scratch 2\", DELETED"_s), qPrintable(output()));
        QCOMPARE(modifyCount(), before + 1);
    }

    void uploadLive()
    {
        QFile f(dir->filePath(u"pic.jpg"_s));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00", 11) + QByteArray(5000, 'y'));
        f.close();
        Options o = writeOptions(Options::Write::Kind::Upload);
        o.write.file = f.fileName();
        o.write.album = u"ALBUM-X"_s;
        o.confirmed = true;
        o.names = true;
        QCOMPARE(run(o), 0);
        QVERIFY2(output().contains(u"new asset UP-1"_s), qPrintable(output()));
        QVERIFY(output().contains(u"after: favorite off"_s));
        QVERIFY(output().contains(u"sent 5011 of 5011 bytes"_s));
        QVERIFY(env->server.hasRelation(u"UP-1"_s, u"ALBUM-X"_s));
        // Same file again: a duplicate, nothing new.
        o.write.album.clear();
        QCOMPARE(run(o), 0);
        QVERIFY(output().contains(u"duplicate"_s));
        QCOMPARE(env->server.uploadCounter, 1);
    }
};

QTEST_GUILESS_MAIN(TestSyncCli)
#include "tst_synccli.moc"
