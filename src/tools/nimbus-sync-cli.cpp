// SPDX-License-Identifier: GPL-3.0-or-later
//
// nimbus-sync-cli: run the Nimbus Photos sync against your own iCloud library
// from a terminal, into a scratch database, and print what came back.
//
// It never signs in: it restores the session nimbus-auth-cli saved
// (--session-file). By default it only reads from iCloud. Its default output
// contains no file names, album names, captions, locations or record names,
// so it can be shared; --names shows decoded names for your own checking.
// --dump writes scrubbed raw JSON for the wire-format review.
//
// Shared albums (read-only): --shared-albums lists the CloudKit shared albums
// (SharedCollection zones) and the legacy shared streams with their counts;
// --shared-album NAME_OR_ID --limit N [--thumbs N] syncs one of them into the
// scratch database (CloudKit zone or legacy stream, as the app reads them) and reports the
// renditions offered and every field the parser did not know.
//
// Write commands (--favorite, --create-album, --rename-album, --delete-album,
// --album-add, --album-remove, --upload) change your iCloud library. Each one
// prints its plan first and runs only with --yes-modify-my-library; --dry-run
// prints the scrubbed request instead of sending it. One write per run.

#include <icloud/jsonscrubber.h>
#include <icloud/photosclient.h>
#include <icloud/photosparser.h>
#include <icloud/photosuploader.h>
#include <icloud/photoswrite.h>
#include <icloud/session.h>
#include <icloud/sessiondata.h>
#include <icloud/transport.h>
#include <store/library.h>
#include <store/thumbnailcache.h>
#include <sync/downloader.h>
#include <sync/mapper.h>
#include <sync/mediafetcher.h>
#include <sync/syncengine.h>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>

#include <sys/stat.h>

#include <cstdio>
#include <functional>
#include <memory>

using namespace Qt::StringLiterals;
using icloud::PhotosResult;

namespace
{

/// Test seam: where output lines go (default stdout/stderr).
std::function<void(const QString &, bool error)> g_print;

void out(const QString &line)
{
    if (g_print) {
        g_print(line, false);
        return;
    }
    std::fprintf(stdout, "%s\n", line.toUtf8().constData());
    std::fflush(stdout);
}

/// Test seam: how the run ends (default QCoreApplication::exit).
std::function<void(int)> g_quit;

void quit(int code)
{
    if (g_quit) {
        g_quit(code);
    } else {
        QCoreApplication::exit(code);
    }
}

void err(const QString &line)
{
    if (g_print) {
        g_print(line, true);
        return;
    }
    std::fprintf(stderr, "%s\n", line.toUtf8().constData());
    std::fflush(stderr);
}

QString mask(const QString &id)
{
    if (id.size() <= 4) {
        return u"****"_s;
    }
    return id.left(2) + QString(id.size() - 4, u'*') + id.right(2);
}

QString zoneLabel(const QString &zoneName)
{
    // SharedSync-<uuid> / SharedCollection-<uuid>: keep the kind, hide the id.
    const qsizetype dash = zoneName.indexOf(u'-');
    return dash < 0 ? zoneName : zoneName.left(dash + 1) + mask(zoneName.mid(dash + 1));
}

QString kindName(icloud::PhotosZoneKind kind)
{
    switch (kind) {
    case icloud::PhotosZoneKind::Primary:
        return u"personal library"_s;
    case icloud::PhotosZoneKind::SharedLibrary:
        return u"shared library"_s;
    case icloud::PhotosZoneKind::SharedAlbum:
        return u"shared album"_s;
    case icloud::PhotosZoneKind::Other:
        break;
    }
    return u"other"_s;
}

QString stateName(sync::SyncEngine::State s)
{
    switch (s) {
    case sync::SyncEngine::State::Idle:
        return u"idle"_s;
    case sync::SyncEngine::State::CheckingLibrary:
        return u"checking library"_s;
    case sync::SyncEngine::State::Indexing:
        return u"indexing"_s;
    case sync::SyncEngine::State::Updating:
        return u"updating"_s;
    case sync::SyncEngine::State::Offline:
        return u"offline"_s;
    case sync::SyncEngine::State::Error:
        return u"error"_s;
    }
    return {};
}

void printMap(const QString &title, const QMap<QString, int> &map, int limit = 40)
{
    if (map.isEmpty()) {
        out(u"  %1: none"_s.arg(title));
        return;
    }
    out(u"  %1:"_s.arg(title));
    int n = 0;
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        if (++n > limit) {
            out(u"    … %1 more"_s.arg(map.size() - limit));
            break;
        }
        out(u"    %1  ×%2"_s.arg(it.key()).arg(it.value()));
    }
}

/// Logs CDN transfers in --verbose mode: method, host and a redacted path.
class LoggingDownloader : public sync::Downloader
{
public:
    LoggingDownloader(std::unique_ptr<sync::Downloader> inner, bool verbose)
        : m_inner(inner ? std::move(inner) : std::make_unique<sync::NetworkDownloader>())
        , m_verbose(verbose)
    {
    }
    sync::DownloadJob *get(const QUrl &url, QIODevice *sink) override
    {
        sync::DownloadJob *job = m_inner->get(url, sink);
        ++requests;
        if (m_verbose) {
            const QString host = url.host();
            QElapsedTimer *t = new QElapsedTimer;
            t->start();
            QObject::connect(job, &sync::DownloadJob::finished, job, [host, t](int status, const QString &) {
                out(u"  GET %1 /B/… -> %2 (%3 ms)"_s.arg(host).arg(status).arg(t->elapsed()));
                delete t;
            });
        }
        return job;
    }
    int requests = 0;

private:
    std::unique_ptr<sync::Downloader> m_inner;
    bool m_verbose;
};

struct Options {
    QString sessionFile;
    QString library;
    int limit = 400;
    bool albums = false;
    int thumbs = 0;
    QString download;
    QString outDir;
    bool changes = false;
    bool verbose = false;
    bool names = false;
    QString dumpDir;
    bool sharedAlbums = false; ///< --shared-albums
    QString sharedAlbum; ///< --shared-album NAME_OR_ID

    /// One write command per run (see the header comment).
    struct Write {
        enum class Kind { None, Favorite, CreateAlbum, RenameAlbum, DeleteAlbum, AlbumAdd, AlbumRemove, Upload } kind = Kind::None;
        QString record; ///< asset (favorite) or album record name
        QString name; ///< album name (create, rename)
        bool on = false; ///< favorite on/off
        QStringList assets; ///< album add/remove
        QString file; ///< upload
        QString album; ///< upload --album
    } write;
    bool confirmed = false; ///< --yes-modify-my-library
    bool dryRun = false;
    // Test seams (not command-line options): scripted transport and downloader.
    std::function<icloud::Transport *()> makeTransport;
    std::function<std::unique_ptr<sync::Downloader>()> makeDownloader;
    std::optional<icloud::PhotosClient::RetryPolicy> retryPolicy; ///< tests: shorter backoff
    std::function<std::unique_ptr<icloud::UploadTransport>()> makeUploadTransport;
    int hydratePollMs = 2000; ///< upload: lookup interval (pyicloud constants.py:120-121)
    int hydrateTimeoutMs = 60000;
    QByteArray scrubKey; ///< empty = random per run
};

class Cli : public QObject
{
public:
    explicit Cli(Options o)
        : m_opt(std::move(o))
        , m_scrubber(m_opt.scrubKey)
    {
    }

    int start()
    {
        if (m_opt.write.kind != Options::Write::Kind::None) {
            printPlan();
            if (!m_opt.confirmed && !m_opt.dryRun) {
                err(u"Nothing was sent. This changes your iCloud library: add --yes-modify-my-library to do it, or --dry-run to see the request."_s);
                return 1;
            }
        }
        QFile f(m_opt.sessionFile);
        if (!f.open(QIODevice::ReadOnly)) {
            err(u"Cannot read the session file %1. Create it with: nimbus-auth-cli --session-file %1"_s.arg(m_opt.sessionFile));
            return 1;
        }
        if (f.permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther)) {
            err(u"Warning: %1 is readable by other users; it holds your iCloud session. Run: chmod 600 %1"_s.arg(m_opt.sessionFile));
        }
        const auto data = icloud::SessionData::fromJson(QJsonDocument::fromJson(f.readAll()).object());
        if (!data) {
            err(u"%1 is not a session file written by nimbus-auth-cli."_s.arg(m_opt.sessionFile));
            return 1;
        }
        m_session = std::make_unique<icloud::Session>(m_opt.makeTransport ? m_opt.makeTransport() : nullptr);
        connect(m_session.get(), &icloud::Session::signedIn, this, &Cli::onSignedIn);
        connect(m_session.get(), &icloud::Session::restoreFailed, this, [this](const icloud::AuthError &e) {
            if (e.kind == icloud::AuthError::Kind::SessionExpired) {
                err(u"The saved session has expired. Sign in again with: nimbus-auth-cli --session-file %1"_s.arg(m_opt.sessionFile));
                quit(3);
            } else {
                err(u"Could not restore the session: "_s + e.toString());
                quit(1);
            }
        });
        // Apple rotates cookies; keep the file current so the session lives on.
        connect(m_session.get(), &icloud::Session::sessionDataChanged, this, &Cli::saveSession);
        out(isWrite() ? u"Restoring the saved session (no sign-in)…"_s : u"Restoring the saved session (no sign-in, read-only)…"_s);
        m_session->restore(*data);
        return 0;
    }

private:
    // --- setup ------------------------------------------------------------

    void saveSession()
    {
        if (!m_session || m_session->state() != icloud::Session::State::SignedIn) {
            return;
        }
        QSaveFile f(m_opt.sessionFile);
        if (!f.open(QIODevice::WriteOnly)) {
            return;
        }
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        f.write(QJsonDocument(m_session->sessionData().toJson()).toJson());
        if (f.commit()) {
            ::chmod(QFile::encodeName(m_opt.sessionFile).constData(), S_IRUSR | S_IWUSR);
        }
    }

    void onSignedIn()
    {
        if (m_started) {
            return;
        }
        m_started = true;
        m_total.start();
        const QUrl ck = m_session->webserviceUrl(u"ckdatabasews"_s);
        if (!ck.isValid()) {
            err(u"This account's session offers no ckdatabasews service (iCloud Photos unavailable on the web?)."_s);
            quit(1);
            return;
        }
        out(u"Signed in. ckdatabasews host: %1"_s.arg(ck.host()));
        connect(m_session.get(), &icloud::Session::sessionExpired, this, [this]() {
            err(u"The session expired during the run. Sign in again with: nimbus-auth-cli --session-file %1"_s.arg(m_opt.sessionFile));
        });

        m_library = store::Library::open(m_opt.library);
        if (!m_library) {
            err(u"Cannot open the scratch library %1"_s.arg(m_opt.library));
            quit(1);
            return;
        }
        out(u"Scratch library: %1"_s.arg(m_opt.library));

        m_client = std::make_unique<icloud::PhotosClient>(m_session.get());
        if (m_opt.retryPolicy) {
            m_client->setRetryPolicy(*m_opt.retryPolicy);
        }
        connect(m_client.get(), &icloud::PhotosClient::throttled, this, [this](int ms) {
            ++m_throttles;
            out(u"  (iCloud asked us to slow down: waiting %1 ms)"_s.arg(ms));
        });
        m_client->setExchangeHook([this](const icloud::PhotosClient::Exchange &e) {
            onExchange(e);
        });
        if (!m_opt.dumpDir.isEmpty()) {
            if (!QDir().mkpath(m_opt.dumpDir)) {
                err(u"Cannot create %1"_s.arg(m_opt.dumpDir));
                quit(1);
                return;
            }
        }
        if (isWrite()) {
            startWrite();
            return;
        }
        if (m_opt.sharedAlbums || !m_opt.sharedAlbum.isEmpty()) {
            listSharedAlbums();
            return;
        }
        discover();
    }

    void onExchange(const icloud::PhotosClient::Exchange &e)
    {
        m_lastExchange = e;
        QString key = e.recordType.isEmpty() ? e.operation : e.operation + u' ' + e.recordType;
        if (e.database == icloud::PhotosDatabase::Shared) {
            key += u" (shared db)"_s;
        }
        ++m_requestCounts[key];
        if (m_opt.verbose) {
            // Method, host, path and status only: the query string carries account ids.
            out(u"  %1 %2 %3 -> %4 (%5 ms%6)"_s.arg(QString::fromLatin1(e.method),
                                                    e.url.host(),
                                                    accountFreePath(e.url.path()),
                                                    QString::number(e.status),
                                                    QString::number(e.elapsedMs),
                                                    e.attempt > 1 ? u", attempt %1"_s.arg(e.attempt) : QString()));
        }
        if (m_opt.dumpDir.isEmpty() || m_dumped.contains(key)) {
            return;
        }
        m_dumped.insert(key);
        QString stem = key;
        stem.replace(u'/', u'_').replace(u' ', u'_').remove(u'(').remove(u')');
        stem = u"%1-%2"_s.arg(m_dumped.size(), 2, 10, QLatin1Char('0')).arg(stem);
        const QJsonObject request{{u"method"_s, QString::fromLatin1(e.method)},
                                  {u"path"_s, accountFreePath(e.url.path())},
                                  {u"body"_s, m_scrubber.scrub(QJsonDocument::fromJson(e.requestBody).object())}};
        writeFile(m_opt.dumpDir + u'/' + stem + u".request.json"_s, QJsonDocument(request).toJson());
        QByteArray response = m_scrubber.scrubJson(e.responseBody);
        writeFile(m_opt.dumpDir + u'/' + stem + u".response.json"_s, response);
        writeFile(m_opt.dumpDir + u'/' + stem + u".status"_s, QByteArray::number(e.status) + '\n');
    }

public:
    /// A request path without account-specific segments. Only the protocol's
    /// own words survive: the shared streams service puts the dsid
    /// (<host>/<dsid>/sharedstreams/…) or an opaque per-account id (an album's
    /// "albumlocation", <host>/<id>/sharedstreams/…) in the path; all-digit
    /// segments become "<dsid>", every other unknown segment "<id>".
    static QString accountFreePath(const QString &path)
    {
        static const QSet<QString> words{u"database"_s,
                                         u"1"_s,
                                         u"com.apple.photos.cloud"_s,
                                         u"production"_s,
                                         u"private"_s,
                                         u"shared"_s,
                                         u"records"_s,
                                         u"query"_s,
                                         u"modify"_s,
                                         u"lookup"_s,
                                         u"changes"_s,
                                         u"zone"_s,
                                         u"zones"_s,
                                         u"list"_s,
                                         u"internal"_s,
                                         u"batch"_s,
                                         u"photosupload"_s,
                                         u"createUploadUrl"_s,
                                         u"putAsset"_s,
                                         u"sharedstreams"_s,
                                         u"webgetalbumslist"_s,
                                         u"webgetassetcount"_s,
                                         u"webgetassets"_s,
                                         u"webasseturls"_s};
        QStringList parts = path.split(u'/');
        for (QString &part : parts) {
            if (part.isEmpty() || words.contains(part)) {
                continue;
            }
            const bool digits = std::all_of(part.cbegin(), part.cend(), [](QChar c) {
                return c.isDigit();
            });
            part = digits ? u"<dsid>"_s : u"<id>"_s;
        }
        return parts.join(u'/');
    }

private:

    static void writeFile(const QString &path, const QByteArray &data)
    {
        QSaveFile f(path);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(data);
            f.commit();
        }
    }

    // --- 1. zones, index state, counts ------------------------------------

    void discover()
    {
        out(u"\n== Zones"_s);
        QElapsedTimer t;
        t.start();
        m_client->discoverZones(this, [this, t](const PhotosResult<QList<icloud::PhotoZone>> &r) {
            if (!r.ok()) {
                fail(u"Zone list failed: "_s + r.error.toString());
                return;
            }
            for (const auto &z : r.value) {
                out(u"  %1  (%2, %3 database, owner %4, change token %5)"_s.arg(zoneLabel(z.id.zoneName),
                                                                               kindName(z.kind),
                                                                               z.id.database == icloud::PhotosDatabase::Private ? u"private"_s : u"shared"_s,
                                                                               mask(z.id.ownerRecordName),
                                                                               z.syncToken.isEmpty() ? u"none"_s : u"present"_s));
                if (z.kind == icloud::PhotosZoneKind::Primary || z.kind == icloud::PhotosZoneKind::SharedLibrary) {
                    m_zones.append(z);
                }
            }
            m_timings.append({u"zones"_s, t.elapsed()});
            m_zoneIndex = 0;
            nextZoneCheck();
        });
    }

    void nextZoneCheck()
    {
        if (m_zoneIndex >= m_zones.size()) {
            runEngine();
            return;
        }
        const icloud::PhotoZone z = m_zones.at(m_zoneIndex);
        QElapsedTimer t;
        t.start();
        m_client->checkIndexingState(z.id, this, [this, z, t](const PhotosResult<icloud::IndexingState> &r) {
            out(u"\n== %1"_s.arg(zoneLabel(z.id.zoneName)));
            if (!r.ok()) {
                out(u"  index state: failed: %1"_s.arg(r.error.toString()));
            } else {
                out(u"  index state: %1%2%3"_s.arg(r.value.state.isEmpty() ? u"(none)"_s : r.value.state,
                                                    r.value.progress >= 0 ? u", progress %1%"_s.arg(r.value.progress) : QString(),
                                                    r.value.error.isEmpty() ? QString() : u", error "_s + r.value.error));
            }
            QStringList ids{icloud::AssetList::all().countId(), icloud::AssetList::hidden().countId(), icloud::AssetList::recentlyDeleted().countId()};
            for (const auto s : icloud::PhotosClient::smartAlbums(z.kind)) {
                const QString id = icloud::AssetList::smartAlbum(s).countId();
                if (!ids.contains(id)) {
                    ids.append(id);
                }
            }
            m_client->countAssets(z.id, ids, this, [this, z, ids, t](const PhotosResult<icloud::CountResult> &c) {
                if (!c.ok()) {
                    out(u"  counts: failed: %1"_s.arg(c.error.toString()));
                } else {
                    out(u"  counts (server):"_s);
                    for (const QString &id : ids) {
                        out(u"    %1 = %2"_s.arg(id, c.value.contains(id) ? QString::number(c.value.value(id)) : u"(missing)"_s));
                        m_serverCounts.insert(z.id.zoneName + u'/' + id, c.value.value(id, -1));
                    }
                }
                m_timings.append({u"index state + counts "_s + zoneLabel(z.id.zoneName), t.elapsed()});
                ++m_zoneIndex;
                nextZoneCheck();
            });
        });
    }

    // --- 2. sync ------------------------------------------------------------

    void runEngine()
    {
        out(u"\n== Sync (%1)"_s.arg(m_opt.changes ? u"changes only"_s : u"limit %1 assets"_s.arg(m_opt.limit)));
        m_engine = std::make_unique<sync::SyncEngine>(m_client.get(), m_library);
        sync::SyncEngine::Options o;
        o.assetLimit = m_opt.changes ? 0 : m_opt.limit;
        o.albums = m_opt.albums;
        o.refreshAlbums = m_opt.albums;
        o.incrementalOnly = m_opt.changes;
        o.includeSharedStreams = false; // --shared-albums / --shared-album read those
        o.pollIntervalMs = 0;
        o.offlineRetryMs = 0;
        m_engine->setOptions(o);
        connect(m_engine.get(), &sync::SyncEngine::stateChanged, this, [](sync::SyncEngine::State s) {
            out(u"  state: %1"_s.arg(stateName(s)));
        });
        connect(m_engine.get(), &sync::SyncEngine::progressChanged, this, [this](int indexed, int total) {
            if (indexed - m_lastProgress >= 200 || (indexed > 0 && indexed == total)) {
                m_lastProgress = indexed;
                out(u"  indexed %1 of %2"_s.arg(indexed).arg(total));
            }
        });
        QElapsedTimer *t = new QElapsedTimer;
        t->start();
        connect(m_engine.get(), &sync::SyncEngine::finished, this, [this, t](bool ok) {
            m_timings.append({u"sync"_s, t->elapsed()});
            delete t;
            m_syncOk = ok;
            printSyncReport();
            if (m_engine->lastPhotosError().kind == icloud::PhotosError::Kind::SessionExpired) {
                m_exitCode = 3;
                finish();
                return;
            }
            afterSync();
        });
        m_engine->syncNow();
    }

    void printSyncReport()
    {
        const auto r = m_engine->lastReport();
        out(u"  result: %1%2"_s.arg(m_syncOk ? u"ok"_s : u"FAILED"_s, m_engine->lastError().isEmpty() ? QString() : u" ("_s + m_engine->lastError() + u')'));
        QStringList synced;
        for (const QString &z : r.zones) {
            synced << zoneLabel(z);
        }
        out(u"  zones synced: %1"_s.arg(synced.isEmpty() ? u"none"_s : synced.join(u", "_s)));
        for (const QString &s : r.skippedZones) {
            out(u"  zone skipped: %1"_s.arg(zoneLabel(s.section(u':', 0, 0)) + u':' + s.section(u':', 1)));
        }
        out(u"  full index: %1%2"_s.arg(r.fullIndexZones.isEmpty() ? u"no"_s : u"yes"_s, r.partial ? u" (stopped at --limit; run again to continue)"_s : QString()));
        out(u"  assets written %1, removed %2; albums written %3, removed %4; memberships %5"_s.arg(r.assetsWritten)
                .arg(r.assetsRemoved)
                .arg(r.albumsWritten)
                .arg(r.albumsRemoved)
                .arg(r.membersWritten));
        out(u"  change pages %1; unresolved memberships %2; unmatched master changes %3"_s.arg(r.changePages).arg(r.unresolvedMembers).arg(r.unmatchedMasters));
        out(u"  asset pages %1, album pages %2 (albums counted empty, not queried: %3); first page stored after %4"_s.arg(r.assetPages)
                .arg(r.albumPages)
                .arg(r.albumsSkippedEmpty)
                .arg(r.firstPageMs >= 0 ? u"%1 ms"_s.arg(r.firstPageMs) : u"-"_s));
        // What the store holds now, in the library zones (not shared albums).
        QStringList zones;
        for (const auto &z : std::as_const(m_zones)) {
            zones << z.id.zoneName;
        }
        store::View all = store::View::timeline(zones);
        all.includeHidden = true;
        out(u"  stored: %1 assets (%2 visible, %3 hidden, %4 recently deleted, %5 favorites, %6 videos, %7 Live Photos, %8 screenshots)"_s
                .arg(m_library->count(all) + m_library->count(store::View::recentlyDeleted(zones)))
                .arg(m_library->count(store::View::timeline(zones)))
                .arg(m_library->count(store::View::hiddenAssets(zones)))
                .arg(m_library->count(store::View::recentlyDeleted(zones)))
                .arg(m_library->count(store::View::favorites(zones)))
                .arg(m_library->count(store::View::media(store::MediaKind::Video, zones)))
                .arg(m_library->count(store::View::media(store::MediaKind::LivePhoto, zones)))
                .arg(m_library->count(store::View::flagged(store::AssetFlag::Screenshot, zones))));
        // Year and month only: enough to see which end of the library came first.
        const int visible = m_library->count(all);
        if (visible > 0) {
            const auto newest = m_library->page(all, 0, 1);
            const auto oldest = m_library->page(all, visible - 1, 1);
            if (!newest.isEmpty() && !oldest.isEmpty()) {
                out(u"  stored asset dates: newest %1, oldest %2"_s.arg(newest.first().assetDate.toString(u"yyyy-MM"_s), oldest.first().assetDate.toString(u"yyyy-MM"_s)));
            }
        }
        if (m_opt.albums) {
            printAlbums();
        }
        if (m_opt.names) {
            out(u"  newest assets (--names): record name, date, file name, type, [kind:WxH/size]"_s);
            for (const auto &a : m_library->page(store::View::timeline(), 0, 10)) {
                QStringList res;
                for (const auto &x : a.resources) {
                    res << u"%1:%2x%3/%4B"_s.arg(int(x.kind)).arg(x.width).arg(x.height).arg(x.size);
                }
                out(u"    %1  %2  %3  %4  [%5]"_s.arg(a.recordName, a.assetDate.toString(Qt::ISODate), a.filename, a.itemType, res.join(u' ')));
            }
        }
    }

    void printAlbums()
    {
        int albums = 0;
        int folders = 0;
        int smart = 0;
        for (const auto &a : m_library->albums()) {
            switch (a.kind) {
            case store::AlbumKind::Folder:
                ++folders;
                break;
            case store::AlbumKind::Smart:
                ++smart;
                break;
            default:
                ++albums;
                break;
            }
        }
        out(u"  albums: %1 albums, %2 folders, %3 local smart albums"_s.arg(albums).arg(folders).arg(smart));
        int n = 0;
        for (const auto &a : m_library->albums()) {
            if (a.kind == store::AlbumKind::Smart) {
                continue;
            }
            const QString label = m_opt.names ? a.name : u"#%1"_s.arg(++n);
            out(u"    %1 %2%3: %4 members%5"_s.arg(a.kind == store::AlbumKind::Folder ? u"folder"_s : u"album"_s,
                                                    label,
                                                    a.parentRecordName.isEmpty() ? QString() : u" (in a folder)"_s,
                                                    QString::number(a.itemCount),
                                                    m_opt.names || !a.name.isEmpty() ? QString() : u", name not decoded"_s));
        }
    }

    // --- shared albums (read-only) -------------------------------------------

    struct CkShared {
        icloud::PhotoZone zone;
        QString title;
        qint64 count = -1;
    };

    QString titleLabel(const QString &title, int n) const
    {
        if (title.isEmpty()) {
            return u"#%1 (no title)"_s.arg(n);
        }
        return m_opt.names ? u"#%1 \"%2\""_s.arg(n).arg(title) : u"#%1 (name hidden; --names shows it)"_s.arg(n);
    }

    void listSharedAlbums()
    {
        out(u"\n== Shared albums (CloudKit: SharedCollection zones)"_s);
        QElapsedTimer t;
        t.start();
        m_client->discoverZones(this, [this, t](const PhotosResult<QList<icloud::PhotoZone>> &r) {
            if (!r.ok()) {
                fail(u"Zone list failed: "_s + r.error.toString());
                return;
            }
            out(u"  shared database: %1"_s.arg(m_client->sharedDatabaseListed() ? u"listed"_s : u"unavailable (albums you joined cannot be listed)"_s));
            for (const auto &z : r.value) {
                if (z.kind == icloud::PhotosZoneKind::SharedAlbum) {
                    m_ckShared.append({z, {}, -1});
                }
            }
            m_timings.append({u"zones"_s, t.elapsed()});
            if (m_ckShared.isEmpty()) {
                out(u"  none"_s);
            }
            m_sharedIndex = 0;
            nextCkShared();
        });
    }

    void nextCkShared()
    {
        if (m_sharedIndex >= m_ckShared.size()) {
            listStreams();
            return;
        }
        const icloud::ZoneId zone = m_ckShared.at(m_sharedIndex).zone.id;
        m_client->fetchZoneShare(zone, this, [this, zone](const PhotosResult<icloud::ZoneShare> &share) {
            CkShared &entry = m_ckShared[m_sharedIndex];
            QString shareText;
            if (!share.ok()) {
                shareText = u"share record: failed: "_s + share.error.toString();
            } else if (!share.value.found) {
                shareText = u"share record: not found"_s;
            } else {
                entry.title = share.value.title;
                for (const QString &f : share.value.fieldNames) {
                    ++m_shareFields[f];
                }
                shareText = u"share record %1, fields: %2"_s.arg(share.value.recordType.isEmpty() ? u"(no type)"_s : share.value.recordType,
                                                                 share.value.fieldNames.isEmpty() ? u"none"_s : share.value.fieldNames.join(u", "_s));
            }
            m_client->countAssets(zone, {icloud::AssetList::all().countId()}, this, [this, zone, shareText](const PhotosResult<icloud::CountResult> &c) {
                CkShared &entry = m_ckShared[m_sharedIndex];
                if (c.ok() && c.value.contains(icloud::AssetList::all().countId())) {
                    entry.count = c.value.value(icloud::AssetList::all().countId());
                }
                out(u"  %1: %2 items; %3, %4 database, owner %5"_s.arg(titleLabel(entry.title, m_sharedIndex + 1),
                                                                         entry.count >= 0 ? QString::number(entry.count)
                                                                                          : u"? (count failed: %1)"_s.arg(c.ok() ? u"missing"_s : c.error.toString()),
                                                                         m_opt.names ? zone.zoneName : zoneLabel(zone.zoneName),
                                                                         zone.database == icloud::PhotosDatabase::Shared ? u"shared"_s : u"private"_s,
                                                                         mask(zone.ownerRecordName)));
                out(u"     %1"_s.arg(shareText));
                ++m_sharedIndex;
                nextCkShared();
            });
        });
    }

    void listStreams()
    {
        out(u"\n== Shared albums (legacy shared streams)"_s);
        if (!m_client->sharedStreamsUrl().isValid()) {
            out(u"  this sign-in offers no \"sharedstreams\" webservice: none to list"_s);
            afterSharedListing();
            return;
        }
        out(u"  sharedstreams host: %1"_s.arg(m_client->sharedStreamsUrl().host()));
        m_client->listSharedStreams(this, [this](const PhotosResult<icloud::SharedStreamList> &r) {
            if (!r.ok()) {
                out(u"  listing failed: %1"_s.arg(r.error.toString()));
                afterSharedListing();
                return;
            }
            m_streams = r.value;
            if (m_streams.albums.isEmpty()) {
                out(u"  none"_s);
            }
            out(u"  malformed entries skipped: %1"_s.arg(m_streams.malformed));
            printMap(u"album keys not read by this client"_s, m_streams.unknownFields);
            m_sharedIndex = 0;
            nextStreamCount();
        });
    }

    void nextStreamCount()
    {
        if (m_sharedIndex >= m_streams.albums.size()) {
            afterSharedListing();
            return;
        }
        const icloud::SharedStreamAlbum album = m_streams.albums.at(m_sharedIndex);
        m_client->countSharedStreamAssets(album, this, [this, album](const PhotosResult<qint64> &c) {
            // Numbered after the CloudKit albums, so "#N" names one album of either kind.
            out(u"  %1: %2 items; guid %3, %4, owner %5, created %6%7"_s.arg(titleLabel(album.name, int(m_ckShared.size()) + m_sharedIndex + 1),
                                                                              c.ok() ? QString::number(c.value) : u"? (count failed: %1)"_s.arg(c.error.toString()),
                                                                              m_opt.names ? album.guid : mask(album.guid),
                                                                              album.sharingType.isEmpty() ? u"sharing type ?"_s : album.sharingType,
                                                                              mask(album.ownerDsid),
                                                                              album.created.isValid() ? album.created.toString(Qt::ISODate) : u"?"_s,
                                                                              album.isPublic ? u", public"_s : QString()));
            ++m_sharedIndex;
            nextStreamCount();
        });
    }

    void afterSharedListing()
    {
        printMap(u"share record fields (CloudKit)"_s, m_shareFields);
        if (m_opt.sharedAlbum.isEmpty()) {
            finish();
            return;
        }
        const QString want = m_opt.sharedAlbum;
        auto matches = [&want](const QString &id, const QString &name) {
            return id == want || (!name.isEmpty() && name.compare(want, Qt::CaseInsensitive) == 0);
        };
        // "#N": the album numbered N in the listing above (no name or id needed).
        int number = 0;
        if (want.startsWith(u'#')) {
            bool ok = false;
            number = want.mid(1).toInt(&ok);
            if (!ok || number <= 0) {
                number = -1;
            }
        }
        QList<CkShared> ck;
        for (qsizetype i = 0; i < m_ckShared.size(); ++i) {
            const CkShared &c = m_ckShared.at(i);
            if (number != 0 ? number == i + 1 : matches(c.zone.id.zoneName, c.title)) {
                ck.append(c);
            }
        }
        QList<icloud::SharedStreamAlbum> legacy;
        for (qsizetype i = 0; i < m_streams.albums.size(); ++i) {
            const auto &a = m_streams.albums.at(i);
            if (number != 0 ? number == m_ckShared.size() + i + 1 : matches(a.guid, a.name)) {
                legacy.append(a);
            }
        }
        if (ck.size() + legacy.size() == 0) {
            fail(u"No shared album has that name, id or number (names compare case-insensitively; ids are zone names or stream guids, shown with --names; #N is the number in the listing)."_s);
            return;
        }
        if (ck.size() + legacy.size() > 1) {
            fail(u"Several shared albums match; give the zone name or guid instead."_s);
            return;
        }
        if (!ck.isEmpty()) {
            syncSharedAlbum(ck.first());
        } else {
            readStream(legacy.first());
        }
    }

    void syncSharedAlbum(const CkShared &album)
    {
        out(u"\n== Shared album %1 (CloudKit, limit %2)"_s.arg(zoneLabel(album.zone.id.zoneName)).arg(m_opt.limit));
        syncSharedZone(album.zone);
    }

    /// A legacy stream goes through the engine like the app reads it: one
    /// "SharedStream-<guid>" pseudo-zone and its local shared album.
    void readStream(const icloud::SharedStreamAlbum &album)
    {
        out(u"\n== Shared album guid %1 (legacy shared streams, limit %2)"_s.arg(mask(album.guid)).arg(m_opt.limit));
        icloud::PhotoZone zone;
        zone.id.zoneName = icloud::PhotosClient::sharedStreamZonePrefix() + album.guid;
        zone.kind = icloud::PhotosZoneKind::Other;
        syncSharedZone(zone);
    }

    void syncSharedZone(const icloud::PhotoZone &shared)
    {
        m_zones = {shared};
        m_engine = std::make_unique<sync::SyncEngine>(m_client.get(), m_library);
        sync::SyncEngine::Options o;
        o.assetLimit = m_opt.limit;
        o.zones = {shared.id.zoneName};
        o.refreshAlbums = true;
        o.pollIntervalMs = 0;
        o.offlineRetryMs = 0;
        m_engine->setOptions(o);
        connect(m_engine.get(), &sync::SyncEngine::stateChanged, this, [](sync::SyncEngine::State s) {
            out(u"  state: %1"_s.arg(stateName(s)));
        });
        auto *t = new QElapsedTimer;
        t->start();
        const QString zone = shared.id.zoneName;
        connect(m_engine.get(), &sync::SyncEngine::finished, this, [this, t, zone](bool ok) {
            m_timings.append({u"shared album sync"_s, t->elapsed()});
            delete t;
            m_syncOk = ok;
            const auto rep = m_engine->lastReport();
            for (const QString &sk : rep.skippedZones) {
                if (!sk.startsWith(zone) && !sk.startsWith(icloud::PhotosClient::sharedStreamZonePrefix() + u'*')) {
                    continue; // the other zones: not selected
                }
                out(u"  skipped: %1"_s.arg(zoneLabel(sk.section(u':', 0, 0)) + u':' + sk.section(u':', 1)));
                m_syncOk = false;
            }
            out(u"  result: %1; assets written %2, removed %3%4"_s.arg(m_syncOk ? u"ok"_s : u"FAILED"_s)
                    .arg(rep.assetsWritten)
                    .arg(rep.assetsRemoved)
                    .arg(rep.partial ? u" (stopped at --limit; run again with the same --library to continue)"_s : QString()));
            printSharedContents(zone);
            if (m_engine->lastPhotosError().kind == icloud::PhotosError::Kind::SessionExpired) {
                m_exitCode = 3;
                finish();
                return;
            }
            m_thumbView = std::nullopt;
            if (const auto a = m_library->album(zone, sync::Mapper::sharedAlbumRecordName())) {
                m_thumbView = store::View::album(a->id);
            }
            afterSync();
        });
        m_engine->syncNow();
    }

    /// Which renditions the stored items of a zone carry (are there true originals?).
    void printSharedContents(const QString &zone)
    {
        const auto album = m_library->album(zone, sync::Mapper::sharedAlbumRecordName());
        if (!album) {
            out(u"  no local album was written for it"_s);
            return;
        }
        out(u"  local album: %1, %2 items"_s.arg(m_opt.names ? u"\""_s + album->name + u"\""_s : u"(name hidden)"_s).arg(album->itemCount));
        QMap<QString, int> kinds;
        QMap<QString, int> media;
        const QList<store::Asset> assets = m_library->page(store::View::album(album->id), 0, 100000);
        for (const store::Asset &a : assets) {
            ++media[a.mediaKind == store::MediaKind::Video ? u"video"_s : (a.mediaKind == store::MediaKind::LivePhoto ? u"Live Photo"_s : u"photo"_s)];
            for (const store::Resource &r : a.resources) {
                ++kinds[u"%1 (%2)"_s.arg(resourceName(r.kind), r.fileType.isEmpty() ? u"?"_s : r.fileType)];
            }
        }
        printMap(u"media kinds"_s, media);
        printMap(u"renditions offered (an \"original\" here is still the album's copy)"_s, kinds);
        if (m_opt.names) {
            for (const store::Asset &a : assets.mid(0, 10)) {
                QStringList res;
                for (const auto &x : a.resources) {
                    res << u"%1:%2x%3/%4B"_s.arg(resourceName(x.kind)).arg(x.width).arg(x.height).arg(x.size);
                }
                out(u"    %1  %2  %3  [%4]"_s.arg(a.recordName, a.assetDate.toString(Qt::ISODate), a.filename, res.join(u' ')));
            }
        }
    }

    static QString resourceName(store::ResourceKind k)
    {
        switch (k) {
        case store::ResourceKind::Thumbnail:
            return u"thumbnail"_s;
        case store::ResourceKind::Medium:
            return u"medium"_s;
        case store::ResourceKind::Original:
            return u"original"_s;
        case store::ResourceKind::Edited:
            return u"edited"_s;
        case store::ResourceKind::VideoSmall:
            return u"small video"_s;
        case store::ResourceKind::VideoMedium:
            return u"medium video"_s;
        case store::ResourceKind::LiveVideo:
            return u"Live Photo video"_s;
        case store::ResourceKind::EditedVideo:
            return u"edited video"_s;
        case store::ResourceKind::EditedThumbnail:
            return u"edited thumbnail"_s;
        case store::ResourceKind::EditedMedium:
            return u"edited medium"_s;
        case store::ResourceKind::Large:
            return u"large"_s;
        case store::ResourceKind::OriginalAlt:
            return u"alternate original"_s;
        case store::ResourceKind::Sidecar:
            return u"sidecar"_s;
        }
        return u"?"_s;
    }

    // --- 3. thumbnails / download ------------------------------------------

    void afterSync()
    {
        if (m_opt.thumbs > 0 || !m_opt.download.isEmpty()) {
            const QString cacheDir = QFileInfo(m_opt.library).absolutePath() + u"/thumbs"_s;
            m_cache = store::ThumbnailCache::open(cacheDir);
            if (!m_cache) {
                fail(u"Cannot open the scratch thumbnail cache %1"_s.arg(cacheDir));
                return;
            }
            auto dl = std::make_unique<LoggingDownloader>(m_opt.makeDownloader ? m_opt.makeDownloader() : nullptr, m_opt.verbose);
            m_downloader = dl.get();
            m_fetcher = std::make_unique<sync::MediaFetcher>(m_client.get(), m_library, m_cache, std::move(dl));
        }
        if (m_opt.thumbs > 0) {
            fetchThumbs();
        } else {
            downloadOne();
        }
    }

    void fetchThumbs()
    {
        const QList<qint64> ids = m_library->pageIds(m_thumbView.value_or(store::View::timeline()), 0, m_opt.thumbs);
        out(u"\n== Thumbnails (%1 newest, cache %2)"_s.arg(ids.size()).arg(m_cache->directory()));
        if (ids.isEmpty()) {
            downloadOne();
            return;
        }
        auto remaining = std::make_shared<int>(int(ids.size()));
        auto t = std::make_shared<QElapsedTimer>();
        t->start();
        auto done = [this, remaining, t]() {
            if (--*remaining == 0) {
                m_timings.append({u"thumbnails"_s, t->elapsed()});
                out(u"  ready %1, failed %2, %3 bytes"_s.arg(m_thumbsOk).arg(m_thumbsFailed).arg(m_thumbBytes));
                printMap(u"failure reasons"_s, m_thumbFailures);
                downloadOne();
            }
        };
        connect(m_fetcher.get(), &sync::MediaFetcher::thumbnailReady, this, [this, done](qint64, store::ResourceKind, const QString &path) {
            ++m_thumbsOk;
            m_thumbBytes += QFileInfo(path).size();
            done();
        });
        connect(m_fetcher.get(), &sync::MediaFetcher::thumbnailFailed, this, [this, done](qint64, store::ResourceKind, const QString &reason) {
            ++m_thumbsFailed;
            ++m_thumbFailures[reason];
            done();
        });
        m_fetcher->setMaxPendingThumbnails(qMax(300, m_opt.thumbs));
        for (const qint64 id : ids) {
            m_fetcher->requestThumbnail(id);
        }
    }

    void downloadOne()
    {
        if (m_opt.download.isEmpty()) {
            finish();
            return;
        }
        out(u"\n== Download"_s);
        // Find the asset in the scratch library, else look it up (read-only).
        for (const auto &z : std::as_const(m_zones)) {
            const qint64 id = m_library->assetId(z.id.zoneName, m_opt.download);
            if (id > 0) {
                startDownload(id);
                return;
            }
        }
        if (m_zones.isEmpty()) {
            fail(u"No zone to look the record up in."_s);
            return;
        }
        const icloud::ZoneId zone = m_zones.first().id;
        out(u"  not in the scratch library; looking it up in %1"_s.arg(zoneLabel(zone.zoneName)));
        m_client->lookup(zone, {m_opt.download}, this, [this, zone](const PhotosResult<icloud::LookupResult> &r) {
            if (!r.ok()) {
                fail(u"Lookup failed: "_s + r.error.toString());
                return;
            }
            const icloud::PhotoRecord *asset = nullptr;
            for (const auto &p : r.value.photos) {
                if (p.hasAsset && p.assetRecordName == m_opt.download) {
                    asset = &p;
                }
            }
            if (!asset) {
                fail(u"iCloud has no asset record with that name (give a CPLAsset record name)."_s);
                return;
            }
            const QString master = asset->masterRecordName;
            m_client->lookup(zone, {m_opt.download, master}, this, [this, zone](const PhotosResult<icloud::LookupResult> &both) {
                if (!both.ok()) {
                    fail(u"Lookup failed: "_s + both.error.toString());
                    return;
                }
                for (const auto &p : both.value.photos) {
                    if (p.hasAsset && p.hasMaster && p.assetRecordName == m_opt.download) {
                        const auto res = m_library->upsertAssets({sync::Mapper::toAsset(p)});
                        if (res.ok) {
                            startDownload(m_library->assetId(zone.zoneName, m_opt.download));
                            return;
                        }
                    }
                }
                fail(u"Could not pair the asset with its master record."_s);
            });
        });
    }

    void startDownload(qint64 id)
    {
        const auto asset = m_library->asset(id);
        out(u"  %1, %2 bytes%3"_s.arg(m_opt.names ? asset->filename : u"(name hidden; --names shows it)"_s)
                .arg(asset->fileSize)
                .arg(asset->mediaKind == store::MediaKind::LivePhoto ? u", Live Photo (video saved alongside)"_s : QString()));
        m_fetcher->setDownloadDirectory(m_opt.outDir);
        QElapsedTimer *t = new QElapsedTimer;
        t->start();
        connect(m_fetcher.get(), &sync::MediaFetcher::downloadProgress, this, [this](qint64, qint64 received, qint64 total) {
            if (received - m_lastDownloadReport >= 4 * 1024 * 1024 || received == total) {
                m_lastDownloadReport = received;
                out(u"  %1 of %2 bytes"_s.arg(received).arg(total));
            }
        });
        connect(m_fetcher.get(), &sync::MediaFetcher::downloadFinished, this, [this, t](qint64, const QString &path, const QString &paired) {
            m_timings.append({u"download"_s, t->elapsed()});
            delete t;
            auto shown = [this](const QString &p) -> QString {
                // Without --names: the folder and the extension only; a shared
                // album's folder is named after the album, so that is hidden too.
                const QFileInfo fi(p);
                if (m_opt.names) {
                    return p;
                }
                QString dir = fi.absolutePath();
                static const QString shared = u"/Shared Albums/"_s;
                const qsizetype at = dir.lastIndexOf(shared);
                if (at >= 0) {
                    dir = dir.left(at + shared.size()) + u"(album name hidden)"_s;
                }
                return dir + u"/(name hidden)."_s + fi.suffix();
            };
            out(u"  saved %1 (%2 bytes)"_s.arg(shown(path)).arg(QFileInfo(path).size()));
            if (!paired.isEmpty()) {
                out(u"  saved %1 (%2 bytes)"_s.arg(shown(paired)).arg(QFileInfo(paired).size()));
            }
            finish();
        });
        connect(m_fetcher.get(), &sync::MediaFetcher::downloadFailed, this, [this, t](qint64, const QString &reason) {
            delete t;
            fail(u"Download failed: "_s + reason);
        });
        m_fetcher->downloadOriginal(id);
    }

    // --- write commands ------------------------------------------------------
    //
    // One write per run against the personal library (PrimarySync). Each prints
    // the record before, the request, the server's answer and the record after
    // (both read back with records/lookup).

    using WK = Options::Write::Kind;

    bool isWrite() const
    {
        return m_opt.write.kind != WK::None;
    }

    /// A record name as printed: in full with --names, else masked.
    QString rec(const QString &name) const
    {
        return m_opt.names ? name : mask(name);
    }

    QString albumLabel(const QString &name) const
    {
        return m_opt.names ? u"\""_s + name + u"\""_s : u"(name hidden; --names shows it)"_s;
    }

    void printPlan() const
    {
        const auto &w = m_opt.write;
        out(u"\n== Write plan%1"_s.arg(m_opt.dryRun ? u" (dry run: nothing will be changed)"_s : QString()));
        switch (w.kind) {
        case WK::Favorite:
            out(u"  Set the favorite flag of photo %1 to %2 (records/modify: update CPLAsset isFavorite)."_s.arg(rec(w.record), w.on ? u"on"_s : u"off"_s));
            break;
        case WK::CreateAlbum:
            out(u"  Create a new top-level album %1 in your personal library (records/modify: create CPLAlbum)."_s.arg(albumLabel(w.name)));
            break;
        case WK::RenameAlbum:
            out(u"  Rename album %1 to %2 (records/modify: update CPLAlbum albumNameEnc)."_s.arg(rec(w.record), albumLabel(w.name)));
            break;
        case WK::DeleteAlbum:
            out(u"  Delete album %1 (records/modify: update CPLAlbum isDeleted=1). Its photos stay in the library."_s.arg(rec(w.record)));
            out(u"  Refused unless the album is empty or was created by this tool with this --library."_s);
            break;
        case WK::AlbumAdd:
            out(u"  Add %1 photo(s) to album %2 (records/modify: create CPLContainerRelation <asset>-IN-<album>)."_s.arg(w.assets.size()).arg(rec(w.record)));
            break;
        case WK::AlbumRemove:
            out(u"  Remove %1 photo(s) from album %2 (records/modify: forceDelete CPLContainerRelation). The photos stay in the library."_s.arg(w.assets.size())
                    .arg(rec(w.record)));
            break;
        case WK::Upload:
            out(u"  Upload %1 (%2 bytes) into your personal library (photosupload: createUploadUrl, bytes, putAsset)%3."_s.arg(
                m_opt.names ? w.file : u"a file"_s,
                QString::number(QFileInfo(w.file).size()),
                w.album.isEmpty() ? QString() : u", then add it to album %1"_s.arg(rec(w.album))));
            break;
        case WK::None:
            break;
        }
    }

    void startWrite()
    {
        out(u"\n== Write"_s);
        m_client->discoverZones(this, [this](const PhotosResult<QList<icloud::PhotoZone>> &r) {
            if (!r.ok()) {
                fail(u"Zone list failed: "_s + r.error.toString());
                return;
            }
            m_zones = r.value;
            for (const auto &z : r.value) {
                if (z.kind == icloud::PhotosZoneKind::Primary && z.id.database == icloud::PhotosDatabase::Private) {
                    m_writeZone = z.id;
                }
            }
            if (!m_writeZone.isValid()) {
                fail(u"No personal library zone (PrimarySync) in this account."_s);
                return;
            }
            switch (m_opt.write.kind) {
            case WK::Favorite:
                writeFavorite();
                return;
            case WK::CreateAlbum:
                writeCreateAlbum();
                return;
            case WK::RenameAlbum:
            case WK::DeleteAlbum:
            case WK::AlbumAdd:
            case WK::AlbumRemove:
                withAlbum(m_opt.write.record, [this](const icloud::AlbumRecord &album) {
                    if (m_opt.write.kind == WK::RenameAlbum) {
                        writeRenameAlbum(album);
                    } else if (m_opt.write.kind == WK::DeleteAlbum) {
                        writeDeleteAlbum(album);
                    } else {
                        writeMembership(album);
                    }
                });
                return;
            case WK::Upload:
                writeUpload();
                return;
            case WK::None:
                finish();
                return;
            }
        });
    }

    void printRequest(const QString &what, const QJsonObject &body)
    {
        out(u"  request: %1"_s.arg(what));
        if (m_opt.dryRun) {
            out(u"  dry run: this is the scrubbed body that would be sent; nothing was sent."_s);
            const QByteArray text = QJsonDocument(m_scrubber.scrub(body).toObject()).toJson(QJsonDocument::Indented);
            for (const QByteArray &line : text.split('\n')) {
                if (!line.isEmpty()) {
                    out(u"    "_s + QString::fromUtf8(line));
                }
            }
        }
    }

    void printAnswer(const icloud::PhotosError &error, const icloud::ModifyResult &result)
    {
        out(u"  server status: HTTP %1%2"_s.arg(m_lastExchange.status).arg(error.isError() ? u" — "_s + error.toString() : QString()));
        for (const auto &o : result.outcomes) {
            if (o.ok) {
                out(u"    %1: %2%3"_s.arg(rec(o.recordName),
                                         o.deleted ? u"deleted"_s : u"saved"_s,
                                         o.changeTag.isEmpty() ? QString() : u", new change tag %1"_s.arg(o.changeTag)));
            } else {
                out(u"    %1: refused (%2)"_s.arg(rec(o.recordName), o.serverErrorCode));
            }
        }
    }

    void printAsset(const QString &label, const icloud::PhotoRecord *p)
    {
        if (!p) {
            out(u"  %1: not found"_s.arg(label));
            return;
        }
        out(u"  %1: favorite %2, change tag %3, modified %4"_s.arg(label,
                                                                 p->favorite ? u"on"_s : u"off"_s,
                                                                 p->assetChangeTag,
                                                                 p->assetModifiedMs > 0 ? QDateTime::fromMSecsSinceEpoch(p->assetModifiedMs, QTimeZone::UTC).toString(Qt::ISODate) : u"?"_s));
    }

    void printAlbum(const QString &label, const icloud::AlbumRecord *a)
    {
        if (!a) {
            out(u"  %1: not found"_s.arg(label));
            return;
        }
        out(u"  %1: album %2, name %3, %4change tag %5"_s.arg(label, rec(a->recordName), albumLabel(a->name), a->deleted ? u"DELETED, "_s : QString(), a->changeTag));
    }

    static const icloud::PhotoRecord *findAsset(const icloud::LookupResult &r, const QString &name)
    {
        for (const auto &p : r.photos) {
            if (p.hasAsset && p.assetRecordName == name) {
                return &p;
            }
        }
        return nullptr;
    }

    static const icloud::AlbumRecord *findAlbum(const icloud::LookupResult &r, const QString &name)
    {
        for (const auto &a : r.albums) {
            if (a.recordName == name) {
                return &a;
            }
        }
        return nullptr;
    }

    /// Read the album back; finish with an error when it is missing or not a plain album.
    void withAlbum(const QString &name, std::function<void(const icloud::AlbumRecord &)> next)
    {
        m_client->lookupRecords(m_writeZone, {name}, this, [this, name, next](const PhotosResult<icloud::LookupResult> &r) {
            if (!r.ok()) {
                fail(u"Lookup failed: "_s + r.error.toString());
                return;
            }
            const icloud::AlbumRecord *a = findAlbum(r.value, name);
            printAlbum(u"before"_s, a);
            if (!a || a->deleted) {
                fail(u"No such album in your personal library (give a CPLAlbum record name; --albums lists them with --names)."_s);
                return;
            }
            if (a->isFolder() || a->isRootFolder()) {
                fail(u"That is a folder; this tool edits albums only."_s);
                return;
            }
            next(*a);
        });
    }

    /// Read records back after a write and print them, then finish.
    void readBack(const QStringList &names, std::function<void(const icloud::LookupResult &)> print)
    {
        m_client->lookupRecords(m_writeZone, names, this, [this, print](const PhotosResult<icloud::LookupResult> &r) {
            if (!r.ok()) {
                fail(u"Read-back failed: "_s + r.error.toString());
                return;
            }
            print(r.value);
            finish();
        });
    }

    void writeFavorite()
    {
        const QString name = m_opt.write.record;
        m_client->lookup(m_writeZone, {name}, this, [this, name](const PhotosResult<icloud::LookupResult> &r) {
            if (!r.ok()) {
                fail(u"Lookup failed: "_s + r.error.toString());
                return;
            }
            const icloud::PhotoRecord *p = findAsset(r.value, name);
            printAsset(u"before"_s, p);
            if (!p) {
                fail(u"Your personal library has no photo with that CPLAsset record name."_s);
                return;
            }
            if (p->favorite == m_opt.write.on) {
                out(u"  already %1: nothing to send."_s.arg(m_opt.write.on ? u"a favorite"_s : u"not a favorite"_s));
                finish();
                return;
            }
            const QString tag = p->assetChangeTag;
            printRequest(u"records/modify — update CPLAsset, fields isFavorite=%1, with the current change tag"_s.arg(m_opt.write.on ? 1 : 0),
                         icloud::PhotosWrite::favoriteRequest(m_writeZone, name, tag, m_opt.write.on));
            if (m_opt.dryRun) {
                finish();
                return;
            }
            m_client->setFavorite(m_writeZone, name, tag, m_opt.write.on, this, [this, name](const PhotosResult<icloud::ModifyResult> &w) {
                printAnswer(w.error, w.value);
                if (!w.ok()) {
                    m_exitCode = 2;
                }
                m_client->lookup(m_writeZone, {name}, this, [this, name](const PhotosResult<icloud::LookupResult> &after) {
                    if (after.ok()) {
                        printAsset(u"after"_s, findAsset(after.value, name));
                    }
                    finish();
                });
            });
        });
    }

    QStringList createdAlbums() const
    {
        return m_library->meta(u"cli.created_albums"_s).value_or(QString()).split(u',', Qt::SkipEmptyParts);
    }

    void writeCreateAlbum()
    {
        const QString name = m_opt.write.name;
        if (!icloud::PhotosWrite::isValidAlbumName(name)) {
            fail(u"That album name is empty or has control characters."_s);
            return;
        }
        printRequest(u"records/modify — create CPLAlbum (the server names the record)"_s,
                     icloud::PhotosWrite::createAlbumRequest(m_writeZone, name, QDateTime::currentMSecsSinceEpoch()));
        if (m_opt.dryRun) {
            finish();
            return;
        }
        m_client->createAlbum(m_writeZone, name, this, [this](const PhotosResult<icloud::ModifyResult> &w) {
            printAnswer(w.error, w.value);
            if (!w.ok() || w.value.outcomes.isEmpty()) {
                m_exitCode = 2;
                finish();
                return;
            }
            const QString album = w.value.outcomes.first().recordName;
            QStringList mine = createdAlbums();
            mine.append(album);
            m_library->setMeta(u"cli.created_albums"_s, mine.join(u','));
            out(u"  new album record: %1 (remembered in this --library, so --delete-album may remove it)"_s.arg(album));
            readBack({album}, [this, album](const icloud::LookupResult &r) {
                printAlbum(u"after"_s, findAlbum(r, album));
            });
        });
    }

    void writeRenameAlbum(const icloud::AlbumRecord &album)
    {
        const QString name = m_opt.write.name;
        if (!icloud::PhotosWrite::isValidAlbumName(name)) {
            fail(u"That album name is empty or has control characters."_s);
            return;
        }
        printRequest(u"records/modify — update CPLAlbum, fields albumNameEnc and userModificationDate, with the current change tag"_s,
                     icloud::PhotosWrite::renameAlbumRequest(m_writeZone, album.recordName, album.changeTag, name, QDateTime::currentMSecsSinceEpoch()));
        if (m_opt.dryRun) {
            finish();
            return;
        }
        const QString record = album.recordName;
        m_client->renameAlbum(m_writeZone, record, album.changeTag, name, this, [this, record](const PhotosResult<icloud::ModifyResult> &w) {
            printAnswer(w.error, w.value);
            if (!w.ok()) {
                m_exitCode = 2;
            }
            readBack({record}, [this, record](const icloud::LookupResult &r) {
                printAlbum(u"after"_s, findAlbum(r, record));
            });
        });
    }

    void writeDeleteAlbum(const icloud::AlbumRecord &album)
    {
        const bool mine = createdAlbums().contains(album.recordName);
        m_client->queryAssets(m_writeZone, icloud::AssetList::album(album.recordName), 0, this, [this, album, mine](const PhotosResult<icloud::AssetPage> &page) {
            if (!page.ok()) {
                fail(u"Could not check whether the album is empty: "_s + page.error.toString());
                return;
            }
            const bool empty = page.value.assetRecords == 0;
            out(u"  album holds %1; %2 created by this tool in this --library"_s.arg(empty ? u"no photos"_s : u"photos"_s, mine ? u"was"_s : u"was not"_s));
            if (!empty && !mine) {
                fail(u"Refusing to delete an album that holds photos and was not created by this tool. Delete it in Photos instead."_s);
                return;
            }
            printRequest(u"records/modify — update CPLAlbum, fields isDeleted=1, with the current change tag"_s,
                         icloud::PhotosWrite::deleteAlbumRequest(m_writeZone, album.recordName, album.changeTag));
            if (m_opt.dryRun) {
                finish();
                return;
            }
            const QString record = album.recordName;
            m_client->deleteAlbum(m_writeZone, record, album.changeTag, this, [this, record](const PhotosResult<icloud::ModifyResult> &w) {
                printAnswer(w.error, w.value);
                if (!w.ok()) {
                    m_exitCode = 2;
                }
                readBack({record}, [this, record](const icloud::LookupResult &r) {
                    printAlbum(u"after"_s, findAlbum(r, record));
                });
            });
        });
    }

    void writeMembership(const icloud::AlbumRecord &album)
    {
        const bool add = m_opt.write.kind == WK::AlbumAdd;
        QStringList relations;
        for (const QString &a : std::as_const(m_opt.write.assets)) {
            relations << icloud::PhotosWrite::relationName(a, album.recordName);
        }
        if (relations.size() > icloud::PhotosClient::maxBatch()) {
            fail(u"At most %1 photos per run."_s.arg(icloud::PhotosClient::maxBatch()));
            return;
        }
        auto printMembers = [this, relations](const QString &label, const icloud::LookupResult &r) {
            QSet<QString> present;
            for (const auto &rel : r.relations) {
                if (!rel.deleted) {
                    present.insert(rel.recordName);
                }
            }
            for (int i = 0; i < relations.size(); ++i) {
                out(u"  %1: photo %2 %3 the album"_s.arg(label, rec(m_opt.write.assets.at(i)), present.contains(relations.at(i)) ? u"is in"_s : u"is not in"_s));
            }
        };
        m_client->lookupRecords(m_writeZone, relations, this, [this, add, album, relations, printMembers](const PhotosResult<icloud::LookupResult> &before) {
            if (!before.ok()) {
                fail(u"Lookup failed: "_s + before.error.toString());
                return;
            }
            printMembers(u"before"_s, before.value);
            const QJsonObject body = add ? icloud::PhotosWrite::addToAlbumRequest(m_writeZone, album.recordName, m_opt.write.assets)
                                         : icloud::PhotosWrite::removeRelationsRequest(m_writeZone, relations);
            printRequest(add ? u"records/modify — create CPLContainerRelation x%1 (atomic)"_s.arg(relations.size())
                             : u"records/modify — forceDelete CPLContainerRelation x%1 (atomic)"_s.arg(relations.size()),
                         body);
            if (m_opt.dryRun) {
                finish();
                return;
            }
            auto done = [this, relations, printMembers](const PhotosResult<icloud::ModifyResult> &w) {
                printAnswer(w.error, w.value);
                if (!w.ok()) {
                    m_exitCode = 2;
                }
                readBack(relations, [printMembers](const icloud::LookupResult &r) {
                    printMembers(u"after"_s, r);
                });
            };
            if (add) {
                m_client->addToAlbum(m_writeZone, album.recordName, m_opt.write.assets, this, done);
            } else {
                m_client->removeFromAlbum(m_writeZone, relations, this, done);
            }
        });
    }

    void writeUpload()
    {
        m_uploader = std::make_unique<icloud::PhotosUploader>(m_session.get(), m_opt.makeUploadTransport ? m_opt.makeUploadTransport() : nullptr);
        m_uploader->setExchangeHook([this](const icloud::PhotosClient::Exchange &e) {
            onExchange(e);
        });
        if (!m_uploader->isAvailable()) {
            fail(u"This session offers no photosupload service; uploads are not available."_s);
            return;
        }
        const QString why = m_uploader->checkFile(m_opt.write.file);
        if (!why.isEmpty()) {
            fail(u"Not uploading: "_s + why);
            return;
        }
        const QFileInfo fi(m_opt.write.file);
        const QString uuid = u"(client-uuid)"_s;
        out(u"  request 1: photosupload/createUploadUrl"_s);
        printRequest(u"createUploadUrl body"_s, icloud::PhotosUploader::createUploadUrlBody(m_writeZone.zoneName, uuid, fi.size()));
        out(u"  request 2: POST the file bytes to the reserved https URL (no cookies)"_s);
        out(u"  request 3: photosupload/putAsset"_s);
        printRequest(u"putAsset body (receipt from request 2)"_s,
                     icloud::PhotosUploader::putAssetBody(m_writeZone.zoneName,
                                                          fi.fileName(),
                                                          fi.lastModified().toMSecsSinceEpoch(),
                                                          QJsonObject{{u"receipt"_s, u"(from the upload host)"_s}},
                                                          u"(import-group-uuid)"_s));
        if (!m_opt.write.album.isEmpty()) {
            out(u"  request 4: records/modify — create CPLContainerRelation into the album"_s);
        }
        if (m_opt.dryRun) {
            finish();
            return;
        }
        auto lastReport = std::make_shared<int>(-1);
        m_uploader->upload(
            m_opt.write.file,
            m_writeZone,
            this,
            [this](const icloud::UploadResult &u) {
                out(u"  putAsset status: %1%2"_s.arg(u.registration.status).arg(u.error.isError() ? u" — "_s + u.error.toString() : QString()));
                if (u.error.isError()) {
                    if (u.error.kind == icloud::PhotosError::Kind::OutcomeUnknown) {
                        err(u"iCloud did not answer the registration: the photo may or may not have been added. Check Photos before retrying."_s);
                    }
                    m_exitCode = 2;
                    finish();
                    return;
                }
                if (u.duplicate) {
                    out(u"  iCloud already holds this file (duplicate); nothing new was added. Existing asset %1"_s.arg(rec(u.registration.assetRecordName)));
                } else {
                    out(u"  new asset %1, master %2"_s.arg(rec(u.registration.assetRecordName), rec(u.registration.masterRecordName)));
                }
                hydrate(u.registration.assetRecordName, u.registration.masterRecordName, 0);
            },
            [lastReport](qint64 sent, qint64 total) {
                const int pct = total > 0 ? int(sent * 100 / total) : 0;
                if (pct / 25 != *lastReport / 25 || sent == total) {
                    *lastReport = pct;
                    out(u"  sent %1 of %2 bytes"_s.arg(sent).arg(total));
                }
            });
    }

    /// Poll records/lookup until the new asset is queryable (pyicloud service.py:1081-1126).
    void hydrate(const QString &asset, const QString &master, int waited)
    {
        m_client->lookup(m_writeZone, {master, asset}, this, [this, asset, master, waited](const PhotosResult<icloud::LookupResult> &r) {
            const icloud::PhotoRecord *p = r.ok() ? findAsset(r.value, asset) : nullptr;
            if (p && p->hasMaster) {
                printAsset(u"after"_s, p);
                if (m_opt.write.album.isEmpty()) {
                    finish();
                    return;
                }
                m_client->addToAlbum(m_writeZone, m_opt.write.album, {asset}, this, [this, asset](const PhotosResult<icloud::ModifyResult> &w) {
                    out(u"  add to album:"_s);
                    printAnswer(w.error, w.value);
                    if (!w.ok()) {
                        m_exitCode = 2;
                    }
                    finish();
                });
                return;
            }
            if (waited >= m_opt.hydrateTimeoutMs) {
                out(u"  not queryable yet after %1 s; it should appear in Photos shortly%2."_s.arg(waited / 1000).arg(
                    m_opt.write.album.isEmpty() ? QString() : u" (not added to the album: run --album-add later)"_s));
                finish();
                return;
            }
            QTimer::singleShot(m_opt.hydratePollMs, this, [this, asset, master, waited]() {
                hydrate(asset, master, waited + m_opt.hydratePollMs);
            });
        });
    }

    // --- summary ------------------------------------------------------------

    void fail(const QString &message)
    {
        err(message);
        m_exitCode = qMax(m_exitCode, 2);
        finish();
    }

    void finish()
    {
        const icloud::ParseStats st = m_client ? m_client->stats() : icloud::ParseStats();
        out(u"\n== Summary"_s);
        out(u"  records seen %1: photos parsed %2, albums %3, relations %4, tombstones %5, skipped %6"_s.arg(st.recordsSeen)
                .arg(st.photosParsed)
                .arg(st.albumsParsed)
                .arg(st.relationsParsed)
                .arg(st.tombstones)
                .arg(st.skipped));
        printMap(u"skip reasons"_s, st.skipReasons);
        printMap(u"ignored record types"_s, st.otherRecordTypes);
        printMap(u"unknown fields"_s, st.unknownFields);
        printMap(u"unknown resource keys"_s, st.unknownResourcePrefixes);
        printMap(u"asset subtypes"_s, st.assetSubtypes);
        out(u"  locations: %1 decoded, %2 undecodable"_s.arg(st.locationsDecoded).arg(st.locationsUndecodable));
        printMap(u"location outcomes (per asset record read, shapes only)"_s, st.locationOutcomes);
        printMap(u"location plist keys"_s, st.locationKeys);
        printMap(u"media kind, item type and subtypes (per asset+master read)"_s, st.kindSubtypes, 80);
        out(u"  file names not decodable: %1"_s.arg(st.filenamesUndecodable));
        printMap(u"requests"_s, m_requestCounts);
        if (m_downloader) {
            out(u"  CDN downloads: %1"_s.arg(m_downloader->requests));
        }
        out(u"  throttled: %1 times"_s.arg(m_throttles));
        out(u"  timing:"_s);
        for (const auto &t : std::as_const(m_timings)) {
            out(u"    %1: %2 ms"_s.arg(t.first).arg(t.second));
        }
        out(u"    total: %1 ms"_s.arg(m_total.elapsed()));
        if (!m_opt.dumpDir.isEmpty()) {
            out(u"  scrubbed JSON dumps: %1 (%2 request types). Look through them before sharing."_s.arg(m_opt.dumpDir).arg(m_dumped.size()));
        }
        saveSession();
        if (!m_syncOk && m_exitCode == 0) {
            m_exitCode = 2;
        }
        quit(m_exitCode);
    }

    Options m_opt;
    std::unique_ptr<icloud::Session> m_session;
    std::shared_ptr<store::Library> m_library;
    std::shared_ptr<store::ThumbnailCache> m_cache;
    std::unique_ptr<icloud::PhotosClient> m_client;
    std::unique_ptr<sync::SyncEngine> m_engine;
    std::unique_ptr<sync::MediaFetcher> m_fetcher;
    LoggingDownloader *m_downloader = nullptr;
    icloud::JsonScrubber m_scrubber;
    QSet<QString> m_dumped;
    QMap<QString, int> m_requestCounts;
    QList<icloud::PhotoZone> m_zones;
    QHash<QString, qint64> m_serverCounts;
    QList<QPair<QString, qint64>> m_timings;
    QElapsedTimer m_total;
    int m_zoneIndex = 0;
    int m_throttles = 0;
    int m_lastProgress = 0;
    qint64 m_lastDownloadReport = 0;
    int m_thumbsOk = 0;
    int m_thumbsFailed = 0;
    qint64 m_thumbBytes = 0;
    QMap<QString, int> m_thumbFailures;
    bool m_started = false;
    bool m_syncOk = true;
    int m_exitCode = 0;
    // Shared albums.
    QList<CkShared> m_ckShared;
    icloud::SharedStreamList m_streams;
    QMap<QString, int> m_shareFields;
    int m_sharedIndex = 0;
    std::optional<store::View> m_thumbView;
    // Write mode.
    icloud::PhotosClient::Exchange m_lastExchange;
    icloud::ZoneId m_writeZone;
    std::unique_ptr<icloud::PhotosUploader> m_uploader;
};

bool samePath(const QString &a, const QString &b)
{
    const QString ca = QFileInfo(a).canonicalFilePath();
    const QString cb = QFileInfo(b).canonicalFilePath();
    if (!ca.isEmpty() && ca == cb) {
        return true;
    }
    return QFileInfo(a).absoluteFilePath() == QFileInfo(b).absoluteFilePath();
}

} // namespace

int main(int argc, char **argv)
{
    ::umask(077);
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(u"nimbus-sync-cli"_s);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        u"Sync your iCloud photo library into a scratch database, read-only, using the session saved by nimbus-auth-cli. "
        u"Default output holds no names, captions, locations or record names. "
        u"The WRITE commands change your library: each prints its plan and needs --yes-modify-my-library (or --dry-run)."_s);
    parser.addHelpOption();
    const QCommandLineOption sessionFile(u"session-file"_s, u"Session saved by nimbus-auth-cli --session-file PATH (required)."_s, u"PATH"_s);
    const QCommandLineOption library(u"library"_s, u"Scratch SQLite database (default: a new temporary directory). Never the app's database."_s, u"PATH"_s);
    const QCommandLineOption limit(u"limit"_s, u"Stop the first index after N assets (default 400; 0 = whole library). Run again to continue."_s, u"N"_s, u"400"_s);
    const QCommandLineOption albums(u"albums"_s, u"Also list albums, folders and memberships."_s);
    const QCommandLineOption thumbs(u"thumbs"_s, u"Fetch thumbnails of the N newest assets into a scratch cache next to the library."_s, u"N"_s);
    const QCommandLineOption download(u"download"_s, u"Download the original of the asset with this CPLAsset record name (needs --out)."_s, u"RECORDNAME"_s);
    const QCommandLineOption outDir(u"out"_s, u"Directory for --download."_s, u"DIR"_s);
    const QCommandLineOption changes(u"changes"_s, u"Only fetch changes since the token stored in --library by an earlier run."_s);
    const QCommandLineOption verbose(u"verbose"_s, u"Print each request: method, host, path, status (never query strings or bodies)."_s);
    const QCommandLineOption names(u"names"_s, u"Show decoded file and album names (keep this output to yourself)."_s);
    const QCommandLineOption dump(u"dump"_s, u"Write scrubbed raw JSON of the first exchange of each request type into DIR."_s, u"DIR"_s);
    const QCommandLineOption sharedAlbumsOpt(u"shared-albums"_s, u"List shared albums (CloudKit and legacy shared streams) with their item counts. Read-only."_s);
    const QCommandLineOption sharedAlbumOpt(
        u"shared-album"_s, u"Read one shared album (title, zone name, stream guid, or #N as numbered by --shared-albums) into the scratch library: --limit N items, --thumbs N. Read-only."_s, u"NAME_OR_ID"_s);
    // Write commands (one per run). Extra values (on|off, NAME, ASSET...) are positional.
    const QCommandLineOption favorite(u"favorite"_s, u"WRITE: set the favorite flag: --favorite RECORDNAME on|off."_s, u"RECORDNAME"_s);
    const QCommandLineOption createAlbum(u"create-album"_s, u"WRITE: create a top-level album named NAME."_s, u"NAME"_s);
    const QCommandLineOption renameAlbum(u"rename-album"_s, u"WRITE: rename an album: --rename-album RECORD NAME."_s, u"RECORD"_s);
    const QCommandLineOption deleteAlbum(
        u"delete-album"_s, u"WRITE: delete an album (refused unless it is empty or was created by this tool with this --library)."_s, u"RECORD"_s);
    const QCommandLineOption albumAdd(u"album-add"_s, u"WRITE: add photos to an album: --album-add ALBUM ASSET..."_s, u"ALBUM"_s);
    const QCommandLineOption albumRemove(u"album-remove"_s, u"WRITE: remove photos from an album: --album-remove ALBUM ASSET..."_s, u"ALBUM"_s);
    const QCommandLineOption upload(u"upload"_s, u"WRITE: upload a photo or video file into your personal library."_s, u"FILE"_s);
    const QCommandLineOption uploadAlbum(u"album"_s, u"With --upload: also add the new photo to this album (record name)."_s, u"ALBUM"_s);
    const QCommandLineOption yes(u"yes-modify-my-library"_s, u"Required for a write command to change your iCloud library."_s);
    const QCommandLineOption dryRun(u"dry-run"_s, u"With a write command: print the scrubbed request instead of sending it."_s);
    parser.addOptions({sessionFile, library, limit, albums, thumbs, download, outDir, changes, verbose, names, dump, sharedAlbumsOpt, sharedAlbumOpt, favorite, createAlbum, renameAlbum,
                       deleteAlbum, albumAdd, albumRemove, upload, uploadAlbum, yes, dryRun});
    parser.addPositionalArgument(u"values"_s, u"on|off for --favorite, NAME for --rename-album, ASSET... for --album-add/--album-remove."_s, u"[values...]"_s);
    parser.process(app);

    Options o;
    o.sessionFile = parser.value(sessionFile);
    if (o.sessionFile.isEmpty()) {
        err(u"--session-file is required. Create one with: nimbus-auth-cli --session-file PATH"_s);
        return 1;
    }
    if (!QFileInfo::exists(o.sessionFile)) {
        err(u"No session file at %1. Create it with: nimbus-auth-cli --session-file %1"_s.arg(o.sessionFile));
        return 1;
    }
    bool ok = false;
    o.limit = parser.value(limit).toInt(&ok);
    if (!ok || o.limit < 0) {
        err(u"--limit needs a number >= 0"_s);
        return 1;
    }
    o.albums = parser.isSet(albums);
    if (parser.isSet(thumbs)) {
        o.thumbs = parser.value(thumbs).toInt(&ok);
        if (!ok || o.thumbs < 0) {
            err(u"--thumbs needs a number >= 0"_s);
            return 1;
        }
    }
    o.download = parser.value(download);
    o.outDir = parser.value(outDir);
    if (!o.download.isEmpty() && o.outDir.isEmpty()) {
        err(u"--download needs --out DIR"_s);
        return 1;
    }
    o.changes = parser.isSet(changes);
    o.verbose = parser.isSet(verbose);
    o.names = parser.isSet(names);
    o.dumpDir = parser.value(dump);
    o.sharedAlbums = parser.isSet(sharedAlbumsOpt);
    o.sharedAlbum = parser.value(sharedAlbumOpt);
    if ((o.sharedAlbums || !o.sharedAlbum.isEmpty()) && (o.changes || o.albums)) {
        err(u"--shared-albums and --shared-album go without --changes and --albums."_s);
        return 1;
    }
    if (o.sharedAlbums && !o.download.isEmpty()) {
        err(u"--download goes with --shared-album NAME_OR_ID (or a library run), not --shared-albums."_s);
        return 1;
    }
    if (o.sharedAlbums && o.thumbs > 0) {
        err(u"--thumbs goes with --shared-album NAME_OR_ID, not --shared-albums."_s);
        return 1;
    }

    // Write command.
    {
        using WK = Options::Write::Kind;
        const QStringList rest = parser.positionalArguments();
        int commands = 0;
        int wantRest = 0; // -1 = one or more
        auto pick = [&](const QCommandLineOption &opt, WK kind, int positional) {
            if (parser.isSet(opt)) {
                ++commands;
                o.write.kind = kind;
                o.write.record = parser.value(opt);
                wantRest = positional;
            }
        };
        pick(favorite, WK::Favorite, 1);
        pick(createAlbum, WK::CreateAlbum, 0);
        pick(renameAlbum, WK::RenameAlbum, 1);
        pick(deleteAlbum, WK::DeleteAlbum, 0);
        pick(albumAdd, WK::AlbumAdd, -1);
        pick(albumRemove, WK::AlbumRemove, -1);
        pick(upload, WK::Upload, 0);
        if (commands > 1) {
            err(u"One write command per run."_s);
            return 1;
        }
        if (commands == 0 && !rest.isEmpty()) {
            err(u"Unexpected arguments: %1"_s.arg(rest.join(u' ')));
            return 1;
        }
        if ((wantRest >= 0 && rest.size() != wantRest) || (wantRest < 0 && rest.isEmpty())) {
            err(u"Wrong number of values for the write command (see --help)."_s);
            return 1;
        }
        switch (o.write.kind) {
        case WK::Favorite:
            if (rest.first() != "on"_L1 && rest.first() != "off"_L1) {
                err(u"--favorite RECORDNAME needs on or off"_s);
                return 1;
            }
            o.write.on = rest.first() == "on"_L1;
            break;
        case WK::CreateAlbum:
            o.write.name = o.write.record;
            o.write.record.clear();
            break;
        case WK::RenameAlbum:
            o.write.name = rest.first();
            break;
        case WK::AlbumAdd:
        case WK::AlbumRemove:
            o.write.assets = rest;
            break;
        case WK::Upload:
            o.write.file = o.write.record;
            o.write.record.clear();
            o.write.album = parser.value(uploadAlbum);
            break;
        default:
            break;
        }
        if (parser.isSet(uploadAlbum) && o.write.kind != WK::Upload) {
            err(u"--album goes with --upload"_s);
            return 1;
        }
        o.confirmed = parser.isSet(yes);
        o.dryRun = parser.isSet(dryRun);
        if ((o.confirmed || o.dryRun) && o.write.kind == WK::None) {
            err(u"--yes-modify-my-library and --dry-run go with a write command"_s);
            return 1;
        }
        if (o.write.kind != WK::None && (o.thumbs > 0 || !o.download.isEmpty() || o.changes || o.albums || o.sharedAlbums || !o.sharedAlbum.isEmpty())) {
            err(u"A write command runs alone (no --thumbs, --download, --changes or --albums)."_s);
            return 1;
        }
    }

    std::unique_ptr<QTemporaryDir> tmp;
    o.library = parser.value(library);
    if (o.library.isEmpty()) {
        if (o.changes) {
            err(u"--changes needs the --library of an earlier run"_s);
            return 1;
        }
        tmp = std::make_unique<QTemporaryDir>(QDir::tempPath() + u"/nimbus-sync-cli-XXXXXX"_s);
        tmp->setAutoRemove(false); // keep it for --changes and for a look with sqlite3
        if (!tmp->isValid()) {
            err(u"Cannot create a temporary directory"_s);
            return 1;
        }
        o.library = tmp->filePath(u"library.sqlite"_s);
    }
    // The app's own locations, as the app names itself (src/app/main.cpp, KAboutData).
    QCoreApplication::setApplicationName(u"nimbusphotos"_s);
    QCoreApplication::setOrganizationDomain(u"thescruggs.org"_s);
    const QString appLibrary = store::Library::defaultPath();
    const QString appDataDir = QFileInfo(appLibrary).absolutePath();
    const QString appCache = store::ThumbnailCache::defaultDirectory();
    QCoreApplication::setApplicationName(u"nimbus-sync-cli"_s);
    QCoreApplication::setOrganizationDomain(QString());
    auto inside = [](const QString &path, const QString &dir) {
        const QString p = QFileInfo(path).absoluteFilePath();
        const QString d = QFileInfo(dir).absoluteFilePath();
        return p == d || p.startsWith(d + u'/');
    };
    if (samePath(o.library, appLibrary) || inside(o.library, appDataDir) || inside(o.library, appCache)) {
        err(u"Refusing to use the app's own data (%1). Pick a scratch path."_s.arg(appDataDir));
        return 1;
    }
    if (o.changes && !QFileInfo::exists(o.library)) {
        err(u"%1 does not exist; --changes continues an earlier run's library"_s.arg(o.library));
        return 1;
    }

    if (o.verbose) {
        QLoggingCategory::setFilterRules(u"nimbus.icloud.*=true\nnimbus.icloud.photos.debug=false\nnimbus.sync.*.debug=false"_s);
    } else {
        QLoggingCategory::setFilterRules(u"nimbus.icloud.*.info=false\nnimbus.sync.*.info=false"_s);
    }

    if (o.write.kind == Options::Write::Kind::None) {
        out(u"nimbus-sync-cli: read-only; restores the saved session, never signs in."_s);
    } else {
        out(o.dryRun ? u"nimbus-sync-cli: write command, DRY RUN (reads only; prints the request instead of sending it)."_s
                     : u"nimbus-sync-cli: write command: this run CHANGES your iCloud library."_s);
    }
    Cli cli(o);
    int rc = 0;
    QTimer::singleShot(0, &cli, [&cli, &rc]() {
        rc = cli.start();
        if (rc != 0) {
            QCoreApplication::exit(rc);
        }
    });
    const int code = app.exec();
    return rc != 0 ? rc : code;
}
