// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mediafetcher.h>

#include <sync/downloader.h>
#include <sync/mapper.h>

#include "storeworker_p.h"

#include <icloud/photosclient.h>
#include <store/downloadpaths.h>
#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLoggingCategory>
#include <QMutex>
#include <QPointer>
#include <QSet>
#include <QUrlQuery>

#include <deque>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcFetch, "nimbus.sync.media")

namespace sync
{
namespace
{

/// DownloadPaths decisions and the renames that act on them happen under this lock.
QMutex &pathsLock()
{
    static QMutex mutex;
    return mutex;
}

quint64 thumbKey(qint64 assetId, store::ResourceKind kind)
{
    return (quint64(assetId) << 4) | quint64(kind);
}

/// The CDN URLs carry what looks like an expiry ("e=", seconds since the epoch). Inferred.
bool urlExpired(const QUrl &url)
{
    bool ok = false;
    qint64 e = QUrlQuery(url).queryItemValue(u"e"_s).toLongLong(&ok);
    if (!ok || e <= 0) {
        return false;
    }
    if (e > 100000000000LL) {
        e /= 1000; // milliseconds
    }
    return e < QDateTime::currentSecsSinceEpoch() + 60;
}

/// Statuses after which a fresh URL may help.
bool refreshable(int status)
{
    return status == 401 || status == 403 || status == 404 || status == 410;
}

/// Relative download folder of an asset: "Shared Albums/<album name>" for a
/// shared album's items, empty (year/month) for everything else.
QString downloadFolderFor(const store::Library &lib, const store::Asset &asset, const std::optional<store::Zone> &zone)
{
    if (!zone || zone->kind != store::ZoneKind::SharedStream) {
        return {};
    }
    QString name;
    for (const store::Album &a : lib.albums(asset.zone)) {
        if (a.kind == store::AlbumKind::SharedAlbum) {
            name = a.name;
            break;
        }
    }
    return store::DownloadPaths::sharedAlbumFolder(name);
}

/// What a download saves. Shared album items may come without the original
/// (iCloud keeps copies for shared albums): then the largest rendition offered.
store::ResourceKind downloadKindFor(const store::Asset &asset, store::ResourceKind primary, bool sharedAlbum)
{
    if (!sharedAlbum || primary != store::ResourceKind::Original || asset.resource(primary)) {
        return primary;
    }
    static const QList<store::ResourceKind> photo{store::ResourceKind::Large, store::ResourceKind::Medium, store::ResourceKind::Thumbnail};
    static const QList<store::ResourceKind> video{store::ResourceKind::VideoMedium, store::ResourceKind::VideoSmall};
    for (const store::ResourceKind k : asset.mediaKind == store::MediaKind::Video ? video : photo) {
        if (asset.resource(k)) {
            return k;
        }
    }
    return primary;
}

QString kindName(store::ResourceKind kind)
{
    switch (kind) {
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
        return u"large rendition"_s;
    case store::ResourceKind::OriginalAlt:
        return u"alternate original"_s;
    case store::ResourceKind::Sidecar:
        return u"sidecar"_s;
    }
    return u"resource"_s;
}

} // namespace

struct MediaFetcher::Private {
    MediaFetcher *q = nullptr;
    icloud::PhotosClient *client = nullptr;
    std::shared_ptr<store::Library> library;
    std::shared_ptr<store::ThumbnailCache> cache;
    std::unique_ptr<Downloader> downloader;
    QString baseDir = store::DownloadPaths::defaultBaseDirectory();
    int maxThumbs = 4;
    int maxPending = 300;
    int maxDownloads = 2;
    int urlRefreshes = 0;
    detail::StoreWorker worker{u"nimbus-media"_s};

    // --- thumbnails ---
    struct Thumb {
        qint64 assetId = 0;
        store::ResourceKind kind = store::ResourceKind::Thumbnail; ///< as requested
        store::ResourceRef ref; ///< what is shown for it (ref.resource.kind may be the edited one)
        bool refreshed = false;
        DownloadJob *job = nullptr;
        QByteArray data;
        QBuffer buffer;
    };
    std::deque<quint64> pending; // front = most recent
    QHash<quint64, std::pair<qint64, store::ResourceKind>> pendingRequests;
    QHash<quint64, std::shared_ptr<Thumb>> activeThumbs;

    // --- originals ---
    struct Download {
        qint64 assetId = 0;
        store::ResourceKind primary = store::ResourceKind::Original;
        store::Asset asset;
        store::ZoneScope scope = store::ZoneScope::Private;
        QString zoneOwner;
        store::Resource main;
        std::optional<store::Resource> live;
        QString partMain;
        QString partLive;
        int step = 0; // 0 = main, 1 = live video
        bool refreshed = false;
        qint64 doneBytes = 0;
        qint64 totalBytes = 0;
        std::unique_ptr<QFile> file;
        DownloadJob *job = nullptr;
        bool finalizing = false;
        /// A shared album item without its original: a smaller rendition is saved instead.
        bool copyInsteadOfOriginal = false;
    };
    std::deque<std::pair<qint64, store::ResourceKind>> queuedDownloads;
    QHash<qint64, std::shared_ptr<Download>> activeDownloads;

    // --- shared -----------------------------------------------------------

    template<typename R, typename W, typename D>
    void onWorker(W work, D done)
    {
        worker.run<R>(q, std::function<R()>(work), std::function<void(R)>(done));
    }

    /// The zone id to ask about a zone's records. Zone discovery in this
    /// process knows best; before it ran, the scope the store recorded picks
    /// the database (a joined Shared Library lives in the shared one).
    icloud::ZoneId zoneIdFor(const QString &zone, store::ZoneScope scope, const QString &owner) const
    {
        icloud::ZoneId id = client->zoneId(zone);
        if (id.database == icloud::PhotosDatabase::Private && scope == store::ZoneScope::Shared) {
            id.database = icloud::PhotosDatabase::Shared;
            if (id.ownerRecordName.isEmpty()) {
                id.ownerRecordName = owner;
            }
        }
        return id;
    }

    /// Refresh the URLs of kinds through records/lookup, store them, then call done(ok, error).
    void refreshUrls(const store::Asset &asset,
                     const icloud::ZoneId &zoneId,
                     const QList<store::ResourceKind> &kinds,
                     std::function<void(bool, const QString &, QHash<int, store::Resource>)> done)
    {
        QStringList names;
        if (!asset.recordName.isEmpty()) {
            names << asset.recordName;
        }
        if (!asset.masterRecordName.isEmpty()) {
            names << asset.masterRecordName;
        }
        const qint64 assetId = asset.id;
        ++urlRefreshes;
        client->lookup(zoneId, names, q, [this, asset, kinds, assetId, done](const icloud::PhotosResult<icloud::LookupResult> &r) {
            if (!r.ok()) {
                done(false, u"cannot refresh the download URL: "_s + r.error.toString(), {});
                return;
            }
            const icloud::PhotoRecord *record = nullptr;
            for (const auto &p : r.value.photos) {
                if (p.hasMaster && p.masterRecordName == asset.masterRecordName && (!record || p.hasAsset)) {
                    record = &p;
                }
            }
            if (!record) {
                done(false, u"iCloud no longer has this item"_s, {});
                return;
            }
            QHash<int, store::Resource> fresh;
            for (const store::ResourceKind kind : kinds) {
                const icloud::ResourceVersion *v = Mapper::versionFor(*record, kind);
                if (!v || !v->downloadUrl.isValid()) {
                    continue;
                }
                store::Resource res;
                if (const store::Resource *old = asset.resource(kind)) {
                    res = *old;
                }
                res.kind = kind;
                res.url = v->downloadUrl;
                res.urlFetchedAt = QDateTime::currentDateTimeUtc();
                if (v->size > 0) {
                    res.size = v->size;
                }
                if (!v->checksum().isEmpty()) {
                    res.checksum = v->checksum();
                }
                fresh.insert(int(kind), res);
            }
            if (fresh.isEmpty()) {
                done(false, u"iCloud sent no download URL"_s, {});
                return;
            }
            std::shared_ptr<store::Library> lib = library;
            onWorker<bool>(
                [lib, assetId, fresh]() {
                    bool ok = true;
                    for (const auto &res : fresh) {
                        ok = lib->setResourceUrl(assetId, res.kind, res.url, res.urlFetchedAt) && ok;
                    }
                    return ok;
                },
                [done, fresh](bool) {
                    done(true, {}, fresh);
                });
        });
    }

    // --- thumbnails -------------------------------------------------------

    void pumpThumbs()
    {
        while (int(activeThumbs.size()) < maxThumbs && !pending.empty()) {
            const quint64 key = pending.front();
            pending.pop_front();
            const auto req = pendingRequests.take(key);
            startThumb(key, req.first, req.second);
        }
    }

    bool isActive(quint64 key, const std::shared_ptr<Thumb> &t) const
    {
        return activeThumbs.value(key) == t;
    }

    void startThumb(quint64 key, qint64 assetId, store::ResourceKind kind)
    {
        auto t = std::make_shared<Thumb>();
        t->assetId = assetId;
        t->kind = kind;
        activeThumbs.insert(key, t);
        struct Loaded {
            std::optional<store::ResourceRef> ref;
            bool known = false;
            QString cached;
        };
        std::shared_ptr<store::Library> lib = library;
        std::shared_ptr<store::ThumbnailCache> c = cache;
        onWorker<Loaded>(
            [lib, c, assetId, kind]() {
                Loaded l;
                // One indexed query instead of a full asset load: the edited
                // rendition when there is one, else the master's.
                l.ref = lib->displayResource(assetId, kind);
                if (l.ref) {
                    l.known = true;
                    l.cached = c->lookup(store::ThumbnailKey::of(*l.ref));
                } else {
                    l.known = lib->asset(assetId).has_value();
                }
                return l;
            },
            [this, key, t](const Loaded &l) {
                if (!isActive(key, t)) {
                    return;
                }
                if (!l.known) {
                    thumbFailed(key, t, u"the item is not in the library"_s);
                    return;
                }
                if (!l.ref) {
                    thumbFailed(key, t, u"iCloud offers no %1 for this item"_s.arg(kindName(t->kind)));
                    return;
                }
                t->ref = *l.ref;
                if (!l.cached.isEmpty()) {
                    thumbDone(key, t, l.cached);
                    return;
                }
                fetchThumb(key, t);
            });
    }

    void fetchThumb(quint64 key, const std::shared_ptr<Thumb> &t)
    {
        const QUrl url = t->ref.resource.url;
        if ((!url.isValid() || urlExpired(url)) && !t->refreshed) {
            refreshThumb(key, t);
            return;
        }
        if (!url.isValid()) {
            thumbFailed(key, t, u"no download URL"_s);
            return;
        }
        t->data.clear();
        t->buffer.close();
        t->buffer.setBuffer(&t->data);
        t->buffer.open(QIODevice::WriteOnly);
        t->job = downloader->get(url, &t->buffer);
        QObject::connect(t->job, &DownloadJob::finished, q, [this, key, t, job = t->job](int status, const QString &error) {
            job->deleteLater();
            if (t->job != job) {
                return;
            }
            t->job = nullptr;
            t->buffer.close();
            if (!isActive(key, t)) {
                return;
            }
            if (!error.isEmpty()) {
                if (refreshable(status) && !t->refreshed) {
                    refreshThumb(key, t);
                } else {
                    thumbFailed(key, t, error);
                }
                return;
            }
            const store::ThumbnailKey cacheKey = store::ThumbnailKey::of(t->ref);
            std::shared_ptr<store::ThumbnailCache> c = cache;
            const QByteArray data = t->data;
            onWorker<QString>(
                [c, cacheKey, data]() {
                    return c->put(cacheKey, data) ? c->lookup(cacheKey) : QString();
                },
                [this, key, t](const QString &path) {
                    if (!isActive(key, t)) {
                        return;
                    }
                    if (path.isEmpty()) {
                        thumbFailed(key, t, u"cannot write the thumbnail cache"_s);
                    } else {
                        thumbDone(key, t, path);
                    }
                });
        });
    }

    void refreshThumb(quint64 key, const std::shared_ptr<Thumb> &t)
    {
        t->refreshed = true;
        store::Asset asset;
        asset.id = t->assetId;
        asset.zone = t->ref.zone;
        asset.recordName = t->ref.recordName;
        asset.masterRecordName = t->ref.masterRecordName;
        asset.resources = {t->ref.resource};
        const store::ResourceKind shown = t->ref.resource.kind;
        refreshUrls(asset, zoneIdFor(t->ref.zone, t->ref.scope, t->ref.zoneOwner), {shown},
                    [this, key, t, shown](bool ok, const QString &error, const QHash<int, store::Resource> &fresh) {
            if (!isActive(key, t)) {
                return;
            }
            if (!ok) {
                thumbFailed(key, t, error);
                return;
            }
            t->ref.resource = fresh.value(int(shown), t->ref.resource);
            fetchThumb(key, t);
        });
    }

    void thumbDone(quint64 key, const std::shared_ptr<Thumb> &t, const QString &path)
    {
        activeThumbs.remove(key);
        Q_EMIT q->thumbnailReady(t->assetId, t->kind, path);
        pumpThumbs();
    }

    void thumbFailed(quint64 key, const std::shared_ptr<Thumb> &t, const QString &reason)
    {
        activeThumbs.remove(key);
        qCDebug(lcFetch) << "thumbnail" << t->assetId << kindName(t->kind) << "failed:" << reason;
        Q_EMIT q->thumbnailFailed(t->assetId, t->kind, reason);
        pumpThumbs();
    }

    void dropThumb(quint64 key)
    {
        if (pendingRequests.remove(key)) {
            pending.erase(std::remove(pending.begin(), pending.end(), key), pending.end());
        }
        if (auto t = activeThumbs.take(key)) {
            if (t->job) {
                DownloadJob *job = t->job;
                t->job = nullptr;
                job->abort();
                job->deleteLater();
            }
        }
    }

    // --- originals --------------------------------------------------------

    void pumpDownloads()
    {
        while (int(activeDownloads.size()) < maxDownloads && !queuedDownloads.empty()) {
            const auto [id, primary] = queuedDownloads.front();
            queuedDownloads.pop_front();
            startDownload(id, primary);
        }
    }

    bool isActive(const std::shared_ptr<Download> &dl) const
    {
        return activeDownloads.value(dl->assetId) == dl;
    }

    void startDownload(qint64 assetId, store::ResourceKind primary)
    {
        auto dl = std::make_shared<Download>();
        dl->assetId = assetId;
        dl->primary = primary;
        activeDownloads.insert(assetId, dl);
        struct Loaded {
            std::optional<store::Asset> asset;
            std::optional<store::Zone> zone;
            store::DownloadPaths::Target target;
            store::ResourceKind kind = store::ResourceKind::Original;
        };
        std::shared_ptr<store::Library> lib = library;
        const QString base = baseDir;
        onWorker<Loaded>(
            [lib, assetId, base, primary]() {
                Loaded l;
                l.kind = primary;
                l.asset = lib->asset(assetId);
                if (l.asset) {
                    l.zone = lib->zone(l.asset->zone);
                    const bool shared = l.zone && l.zone->kind == store::ZoneKind::SharedStream;
                    l.kind = downloadKindFor(*l.asset, primary, shared);
                    const QString folder = downloadFolderFor(*lib, *l.asset, l.zone);
                    QMutexLocker lock(&pathsLock());
                    l.target = store::DownloadPaths::target(*l.asset, base, store::DownloadPaths::CollisionPolicy::Rename, l.kind, folder);
                }
                return l;
            },
            [this, dl](const Loaded &l) {
                if (!isActive(dl)) {
                    return;
                }
                if (!l.asset) {
                    downloadFailed(dl, u"the item is not in the library"_s);
                    return;
                }
                dl->asset = *l.asset;
                const bool wantsOriginal = dl->primary == store::ResourceKind::Original;
                dl->copyInsteadOfOriginal = l.kind != dl->primary;
                dl->primary = l.kind;
                if (l.zone) {
                    dl->scope = l.zone->scope;
                    dl->zoneOwner = l.zone->owner;
                }
                const store::Resource *main = l.asset->resource(dl->primary);
                if (!main) {
                    downloadFailed(dl, u"iCloud offers no %1 for this item"_s.arg(kindName(dl->primary)));
                    return;
                }
                dl->main = *main;
                if (l.asset->mediaKind == store::MediaKind::LivePhoto && wantsOriginal) {
                    if (const store::Resource *live = l.asset->resource(store::ResourceKind::LiveVideo)) {
                        dl->live = *live;
                    }
                }
                if (l.target.alreadyPresent && (!dl->live || l.target.pairedAlreadyPresent)) {
                    finalize(dl); // nothing to fetch: just record it
                    return;
                }
                const QString folder = QFileInfo(l.target.path).absolutePath();
                if (!QDir().mkpath(folder)) {
                    downloadFailed(dl, u"cannot create %1"_s.arg(folder));
                    return;
                }
                dl->partMain = folder + u"/.nimbus-%1-main.part"_s.arg(dl->assetId);
                dl->partLive = folder + u"/.nimbus-%1-live.part"_s.arg(dl->assetId);
                dl->totalBytes = dl->main.size + (dl->live ? dl->live->size : 0);
                transfer(dl);
            });
    }

    store::Resource &currentResource(const std::shared_ptr<Download> &dl)
    {
        return dl->step == 0 ? dl->main : *dl->live;
    }

    void refreshDownload(const std::shared_ptr<Download> &dl)
    {
        dl->refreshed = true;
        QList<store::ResourceKind> kinds{dl->primary};
        if (dl->live) {
            kinds << store::ResourceKind::LiveVideo;
        }
        refreshUrls(dl->asset, zoneIdFor(dl->asset.zone, dl->scope, dl->zoneOwner), kinds, [this, dl](bool ok, const QString &error, const QHash<int, store::Resource> &fresh) {
            if (!isActive(dl)) {
                return;
            }
            if (!ok) {
                downloadFailed(dl, error);
                return;
            }
            dl->main = fresh.value(int(dl->primary), dl->main);
            if (dl->live) {
                dl->live = fresh.value(int(store::ResourceKind::LiveVideo), *dl->live);
            }
            transfer(dl);
        });
    }

    void transfer(const std::shared_ptr<Download> &dl)
    {
        const store::Resource &res = currentResource(dl);
        if ((!res.url.isValid() || urlExpired(res.url)) && !dl->refreshed) {
            refreshDownload(dl);
            return;
        }
        if (!res.url.isValid()) {
            downloadFailed(dl, u"no download URL"_s);
            return;
        }
        const QString part = dl->step == 0 ? dl->partMain : dl->partLive;
        dl->file = std::make_unique<QFile>(part);
        if (!dl->file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            downloadFailed(dl, u"cannot write %1: %2"_s.arg(part, dl->file->errorString()));
            return;
        }
        dl->job = downloader->get(res.url, dl->file.get());
        DownloadJob *job = dl->job;
        QObject::connect(job, &DownloadJob::progress, q, [this, dl, job](qint64 received, qint64) {
            if (dl->job == job) {
                Q_EMIT q->downloadProgress(dl->assetId, dl->doneBytes + received, qMax(dl->totalBytes, dl->doneBytes + received));
            }
        });
        QObject::connect(job, &DownloadJob::finished, q, [this, dl, job](int status, const QString &error) {
            job->deleteLater();
            if (dl->job != job) {
                return;
            }
            dl->job = nullptr;
            dl->file->close();
            if (!isActive(dl)) {
                return;
            }
            if (!error.isEmpty()) {
                if (refreshable(status) && !dl->refreshed) {
                    refreshDownload(dl);
                } else {
                    downloadFailed(dl, error);
                }
                return;
            }
            const store::Resource &res = currentResource(dl);
            const qint64 got = QFileInfo(dl->file->fileName()).size();
            if (res.size > 0 && got != res.size) {
                downloadFailed(dl, u"size mismatch for the %1: got %2 bytes, expected %3"_s.arg(kindName(res.kind)).arg(got).arg(res.size));
                return;
            }
            dl->doneBytes += got;
            if (dl->step == 0 && dl->live) {
                dl->step = 1;
                transfer(dl);
                return;
            }
            finalize(dl);
        });
    }

    void finalize(const std::shared_ptr<Download> &dl)
    {
        dl->finalizing = true;
        struct Result {
            QString error;
            QString path;
            QString paired;
        };
        std::shared_ptr<store::Library> lib = library;
        const QString base = baseDir;
        const qint64 id = dl->assetId;
        const store::ResourceKind primary = dl->primary;
        const QString partMain = dl->partMain;
        const QString partLive = dl->live ? dl->partLive : QString();
        // A substitute rendition never matches the original's checksum: record none, so
        // the file does not look "changed in iCloud since".
        const QString checksum = dl->copyInsteadOfOriginal ? QString() : dl->main.checksum;
        const bool wantPaired = dl->live.has_value();
        onWorker<Result>(
            [lib, base, id, primary, partMain, partLive, checksum, wantPaired]() {
                Result r;
                const auto asset = lib->asset(id);
                if (!asset) {
                    r.error = u"the item was removed from the library"_s;
                    QFile::remove(partMain);
                    QFile::remove(partLive);
                    return r;
                }
                const QString folder = downloadFolderFor(*lib, *asset, lib->zone(asset->zone));
                QMutexLocker lock(&pathsLock());
                const auto target = store::DownloadPaths::target(*asset, base, store::DownloadPaths::CollisionPolicy::Rename, primary, folder);
                auto place = [&r](const QString &part, const QString &dest, bool present) {
                    if (present) {
                        if (!part.isEmpty()) {
                            QFile::remove(part); // the same file is already there
                        }
                        return true;
                    }
                    if (part.isEmpty() || !QFile::exists(part)) {
                        r.error = u"nothing was downloaded for %1"_s.arg(dest);
                        return false;
                    }
                    if (!QFile::rename(part, dest)) {
                        r.error = u"cannot move the file to %1"_s.arg(dest);
                        QFile::remove(part);
                        return false;
                    }
                    return true;
                };
                if (!place(partMain, target.path, target.alreadyPresent)) {
                    QFile::remove(partLive);
                    return r;
                }
                if (wantPaired && !target.pairedVideoPath.isEmpty() && !place(partLive, target.pairedVideoPath, target.pairedAlreadyPresent)) {
                    return r;
                }
                store::LocalFile local;
                local.state = store::DownloadState::Downloaded;
                local.path = target.path;
                local.checksum = checksum;
                local.downloadedAt = QDateTime::currentDateTimeUtc();
                if (!lib->setLocalFile(id, local)) {
                    r.error = u"cannot record the download in the library"_s;
                    return r;
                }
                r.path = target.path;
                r.paired = wantPaired ? target.pairedVideoPath : QString();
                return r;
            },
            [this, dl](const Result &r) {
                if (!isActive(dl)) {
                    return;
                }
                activeDownloads.remove(dl->assetId);
                if (r.error.isEmpty()) {
                    Q_EMIT q->downloadFinished(dl->assetId, r.path, r.paired);
                } else {
                    Q_EMIT q->downloadFailed(dl->assetId, r.error);
                }
                pumpDownloads();
            });
    }

    void removeParts(const std::shared_ptr<Download> &dl)
    {
        if (dl->file) {
            dl->file->close();
        }
        if (!dl->partMain.isEmpty()) {
            QFile::remove(dl->partMain);
        }
        if (!dl->partLive.isEmpty()) {
            QFile::remove(dl->partLive);
        }
    }

    void downloadFailed(const std::shared_ptr<Download> &dl, const QString &reason)
    {
        removeParts(dl);
        activeDownloads.remove(dl->assetId);
        qCInfo(lcFetch) << "download" << dl->assetId << "failed:" << reason;
        Q_EMIT q->downloadFailed(dl->assetId, reason);
        pumpDownloads();
    }
};

MediaFetcher::MediaFetcher(icloud::PhotosClient *client,
                           std::shared_ptr<store::Library> library,
                           std::shared_ptr<store::ThumbnailCache> cache,
                           std::unique_ptr<Downloader> downloader,
                           QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    d->client = client;
    d->library = std::move(library);
    d->cache = std::move(cache);
    d->downloader = downloader ? std::move(downloader) : std::make_unique<NetworkDownloader>();
}

MediaFetcher::~MediaFetcher()
{
    for (const auto &t : std::as_const(d->activeThumbs)) {
        if (t->job) {
            t->job->abort();
            delete t->job;
            t->job = nullptr;
        }
    }
    for (const auto &dl : std::as_const(d->activeDownloads)) {
        if (dl->job) {
            dl->job->abort();
            delete dl->job;
            dl->job = nullptr;
        }
        if (!dl->finalizing) {
            d->removeParts(dl);
        }
    }
}

void MediaFetcher::setDownloadDirectory(const QString &dir)
{
    d->baseDir = dir;
}

QString MediaFetcher::downloadDirectory() const
{
    return d->baseDir;
}

void MediaFetcher::setMaxConcurrentThumbnails(int n)
{
    d->maxThumbs = qMax(1, n);
}

void MediaFetcher::setMaxPendingThumbnails(int n)
{
    d->maxPending = qMax(1, n);
}

void MediaFetcher::setMaxConcurrentDownloads(int n)
{
    d->maxDownloads = qMax(1, n);
}

int MediaFetcher::pendingThumbnails() const
{
    return int(d->pending.size());
}

int MediaFetcher::activeThumbnails() const
{
    return int(d->activeThumbs.size());
}

bool MediaFetcher::urlLooksExpired(const QUrl &url)
{
    return urlExpired(url);
}

int MediaFetcher::urlRefreshCount() const
{
    return d->urlRefreshes;
}

void MediaFetcher::resolveUrl(qint64 assetId, const QList<store::ResourceKind> &kinds, bool forceRefresh, QObject *context, UrlCallback done)
{
    struct Loaded {
        std::optional<store::Asset> asset;
        std::optional<store::Zone> zone;
    };
    QPointer<QObject> ctx(context);
    auto answer = [ctx, done](const QUrl &url, store::ResourceKind kind, const QString &error) {
        if (ctx) {
            done(url, kind, error);
        }
    };
    d->onWorker<Loaded>(
        [lib = d->library, assetId]() {
            Loaded l;
            l.asset = lib->asset(assetId);
            if (l.asset) {
                l.zone = lib->zone(l.asset->zone);
            }
            return l;
        },
        [this, kinds, forceRefresh, answer](const Loaded &l) {
            if (!l.asset) {
                answer({}, store::ResourceKind::Original, u"the item is not in the library"_s);
                return;
            }
            const store::Resource *res = nullptr;
            for (const store::ResourceKind k : kinds) {
                if ((res = l.asset->resource(k))) {
                    break;
                }
            }
            if (!res) {
                answer({}, store::ResourceKind::Original, u"iCloud offers no such version of this item"_s);
                return;
            }
            const store::ResourceKind kind = res->kind;
            if (!forceRefresh && res->url.isValid() && !urlExpired(res->url)) {
                answer(res->url, kind, {});
                return;
            }
            const store::Zone zone = l.zone.value_or(store::Zone{});
            d->refreshUrls(*l.asset, d->zoneIdFor(l.asset->zone, zone.scope, zone.owner), {kind}, [answer, kind](bool ok, const QString &error, const QHash<int, store::Resource> &fresh) {
                if (!ok) {
                    answer({}, kind, error);
                    return;
                }
                answer(fresh.value(int(kind)).url, kind, {});
            });
        });
}

void MediaFetcher::requestThumbnail(qint64 assetId, store::ResourceKind kind)
{
    const quint64 key = thumbKey(assetId, kind);
    if (d->activeThumbs.contains(key)) {
        return;
    }
    if (d->pendingRequests.contains(key)) {
        d->pending.erase(std::remove(d->pending.begin(), d->pending.end(), key), d->pending.end());
    }
    d->pending.push_front(key);
    d->pendingRequests.insert(key, {assetId, kind});
    while (int(d->pending.size()) > d->maxPending) {
        const auto dropped = d->pendingRequests.take(d->pending.back());
        d->pending.pop_back();
        Q_EMIT thumbnailDropped(dropped.first, dropped.second);
    }
    // Let a burst of requests (a scrolling view) queue up before picking the newest.
    QMetaObject::invokeMethod(
        this,
        [this]() {
            d->pumpThumbs();
        },
        Qt::QueuedConnection);
}

void MediaFetcher::cancel(qint64 assetId, store::ResourceKind kind)
{
    d->dropThumb(thumbKey(assetId, kind));
    d->pumpThumbs();
}

void MediaFetcher::cancelAllThumbnails()
{
    const auto keys = d->activeThumbs.keys();
    for (const quint64 key : keys) {
        d->dropThumb(key);
    }
    d->pending.clear();
    d->pendingRequests.clear();
}

void MediaFetcher::downloadOriginal(qint64 assetId, store::ResourceKind primary)
{
    if (d->activeDownloads.contains(assetId)) {
        return;
    }
    for (const auto &queued : d->queuedDownloads) {
        if (queued.first == assetId) {
            return;
        }
    }
    d->queuedDownloads.emplace_back(assetId, primary);
    d->pumpDownloads();
}

void MediaFetcher::cancelDownload(qint64 assetId)
{
    for (auto it = d->queuedDownloads.begin(); it != d->queuedDownloads.end(); ++it) {
        if (it->first == assetId) {
            d->queuedDownloads.erase(it);
            Q_EMIT downloadFailed(assetId, u"cancelled"_s);
            return;
        }
    }
    const auto dl = d->activeDownloads.value(assetId);
    if (!dl || dl->finalizing) {
        return; // unknown, or already being moved into place
    }
    if (dl->job) {
        DownloadJob *job = dl->job;
        dl->job = nullptr;
        job->abort();
        job->deleteLater();
    }
    d->downloadFailed(dl, u"cancelled"_s);
}

} // namespace sync
