// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photosclient.h>
#include <icloud/photosparser.h>
#include <icloud/photoswrite.h>
#include <icloud/session.h>

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QSet>
#include <QTimer>
#include <QUrlQuery>

#include <deque>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcPhotos, "nimbus.icloud.photos", QtInfoMsg)

namespace icloud
{
namespace
{

const QSet<QString> &throttleCodes()
{
    static const QSet<QString> s{u"THROTTLED"_s, u"TRY_AGAIN_LATER"_s, u"ZONE_BUSY"_s};
    return s;
}

const QSet<QString> &tokenExpiredCodes()
{
    // CloudKit Web Services name for CKErrorChangeTokenExpired. Not seen in the
    // reference clients' fixtures: inferred from the CloudKit documentation.
    static const QSet<QString> s{u"CHANGE_TOKEN_EXPIRED"_s, u"SYNC_TOKEN_EXPIRED"_s};
    return s;
}

QJsonObject zoneIdJson(const ZoneId &z)
{
    QJsonObject o{{u"zoneName"_s, z.zoneName}};
    if (!z.ownerRecordName.isEmpty()) {
        o.insert(u"ownerRecordName"_s, z.ownerRecordName);
    }
    if (!z.zoneType.isEmpty()) {
        o.insert(u"zoneType"_s, z.zoneType);
    }
    return o;
}

QJsonObject stringFilter(const QString &field, const QString &value)
{
    return QJsonObject{{u"fieldName"_s, field},
                       {u"comparator"_s, u"EQUALS"_s},
                       {u"fieldValue"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, value}}}};
}

QJsonObject intFilter(const QString &field, qint64 value)
{
    return QJsonObject{{u"fieldName"_s, field},
                       {u"comparator"_s, u"EQUALS"_s},
                       {u"fieldValue"_s, QJsonObject{{u"type"_s, u"INT64"_s}, {u"value"_s, double(value)}}}};
}

QString smartFilterValue(SmartAlbumKind s)
{
    // pyicloud services/photos/service.py PhotoLibrary.SMART_ALBUMS query_filters.
    switch (s) {
    case SmartAlbumKind::Favorites:
        return u"FAVORITE"_s;
    case SmartAlbumKind::Videos:
        return u"VIDEO"_s;
    case SmartAlbumKind::Screenshots:
        return u"SCREENSHOT"_s;
    case SmartAlbumKind::LivePhotos:
        return u"LIVE"_s;
    case SmartAlbumKind::Panoramas:
        return u"PANORAMA"_s;
    case SmartAlbumKind::SloMo:
        return u"SLOMO"_s;
    case SmartAlbumKind::TimeLapse:
        return u"TIMELAPSE"_s;
    case SmartAlbumKind::Bursts:
    case SmartAlbumKind::Hidden:
    case SmartAlbumKind::RecentlyDeleted:
        break;
    }
    return {};
}

/// Retry-After: delta-seconds or an HTTP date. -1 if absent or unparsable.
int parseRetryAfter(const QByteArray &value)
{
    const QByteArray v = value.trimmed();
    if (v.isEmpty()) {
        return -1;
    }
    bool ok = false;
    const double secs = v.toDouble(&ok);
    if (ok) {
        return secs < 0 ? -1 : int(secs * 1000);
    }
    const QDateTime when = QDateTime::fromString(QString::fromLatin1(v), Qt::RFC2822Date);
    if (when.isValid()) {
        return int(qMax<qint64>(0, QDateTime::currentDateTimeUtc().msecsTo(when)));
    }
    return -1;
}

QByteArray headerValue(const HttpHeaders &headers, QByteArrayView name)
{
    for (const auto &h : headers) {
        if (h.first.compare(name, Qt::CaseInsensitive) == 0) {
            return h.second;
        }
    }
    return {};
}

} // namespace

namespace
{
template<typename T>
void failLater(QObject *receiver, QObject *context, const PhotosClient::Callback<T> &callback, const PhotosError &error)
{
    QPointer<QObject> ctx(context);
    const bool hadContext = context != nullptr;
    QTimer::singleShot(0, receiver, [ctx, hadContext, callback, error]() {
        if (hadContext && !ctx) {
            return;
        }
        callback({error, {}});
    });
}
} // namespace

struct PhotosClient::Private {
    PhotosClient *q = nullptr;
    QPointer<Session> session;
    int pageSize = 100;
    int maxConcurrent = 3;
    RetryPolicy policy;
    ExchangeHook hook;
    bool stopped = false;
    ParseStats stats;
    QHash<QString, ZoneId> zones; // zone name -> id with database
    bool sharedListed = false; // the last discoverZones() got the shared database's zone list
    QHash<QString, SharedStreamAlbum> streams; // guid -> album, from the last listSharedStreams()

    struct Raw {
        PhotosError error;
        QJsonObject json;
        int status = 0;
    };

    struct Job {
        quint64 id = 0;
        PhotosDatabase database = PhotosDatabase::Private;
        QString path;
        QJsonObject body;
        QString recordType;
        std::function<void(const Raw &)> done;
        bool hadContext = false;
        QPointer<QObject> context; // a job whose context is gone is dropped unsent
        int attempt = 0;
        int rateRetries = 0;
        int netRetries = 0;
        bool finished = false;
        /// records/modify: never resent after it may have reached the server.
        bool write = false;
        /// Set for requests to another service than the photos database (shared streams).
        QUrl absoluteUrl;
    };
    using JobPtr = std::shared_ptr<Job>;

    std::deque<JobPtr> pending;
    QHash<quint64, JobPtr> inFlight;
    quint64 nextId = 0;
    QTimer resumeTimer;
    qint64 notBeforeMs = 0; // QDateTime ms since epoch

    void enqueue(PhotosDatabase db,
                 const QString &path,
                 const QJsonObject &body,
                 const QString &recordType,
                 QObject *context,
                 std::function<void(const Raw &)> done,
                 bool write = false,
                 const QUrl &absoluteUrl = {})
    {
        auto job = std::make_shared<Job>();
        job->write = write;
        job->absoluteUrl = absoluteUrl;
        job->hadContext = context != nullptr;
        job->context = context;
        job->id = ++nextId;
        job->database = db;
        job->path = path;
        job->body = body;
        job->recordType = recordType;
        job->done = std::move(done);
        if (stopped) {
            finish(job, PhotosError::make(PhotosError::Kind::SessionExpired, u"the iCloud session expired; sign in again"_s));
            return;
        }
        pending.push_back(job);
        QTimer::singleShot(0, q, [this]() {
            pump();
        });
    }

    /// Complete a job asynchronously with an error.
    void finish(const JobPtr &job, const PhotosError &error)
    {
        if (job->finished) {
            return;
        }
        job->finished = true;
        Raw raw;
        raw.error = error;
        auto done = job->done;
        QTimer::singleShot(0, q, [done, raw]() {
            done(raw);
        });
    }

    void pump()
    {
        if (stopped) {
            return;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now < notBeforeMs) {
            if (!resumeTimer.isActive()) {
                resumeTimer.start(int(notBeforeMs - now));
            }
            return;
        }
        while (!pending.empty() && inFlight.size() < maxConcurrent) {
            JobPtr job = pending.front();
            pending.pop_front();
            if (job->finished) {
                continue;
            }
            if (job->hadContext && !job->context) {
                job->finished = true; // nobody is waiting for the answer
                continue;
            }
            send(job);
        }
    }

    void send(const JobPtr &job)
    {
        if (!session) {
            finish(job, PhotosError::make(PhotosError::Kind::SessionExpired, u"no session"_s));
            return;
        }
        QUrl url = job->absoluteUrl.isValid() ? job->absoluteUrl : q->databaseUrl(job->database);
        if (!url.isValid()) {
            finish(job, PhotosError::make(PhotosError::Kind::SessionExpired, u"the session offers no ckdatabasews service"_s));
            return;
        }
        if (!job->absoluteUrl.isValid()) {
            url.setPath(url.path() + job->path);
        }
        // remapEnums/getCurrentSyncToken: pyicloud services/photos/service.py PhotosService.__init__.
        QUrlQuery query;
        query.addQueryItem(u"remapEnums"_s, u"true"_s);
        query.addQueryItem(u"getCurrentSyncToken"_s, u"true"_s);
        url.setQuery(query);
        const QByteArray body = QJsonDocument(job->body).toJson(QJsonDocument::Compact);
        ++job->attempt;
        inFlight.insert(job->id, job);
        auto timer = std::make_shared<QElapsedTimer>();
        timer->start();
        RequestOptions options;
        options.contentType = QByteArrayLiteral("text/plain");
        QPointer<PhotosClient> guard(q);
        session->request(
            "POST",
            url,
            body,
            q,
            [this, guard, job, timer, url, body](const ApiResponse &r) {
                if (!guard) {
                    return;
                }
                inFlight.remove(job->id);
                if (hook) {
                    Exchange e;
                    e.operation = job->path.mid(1);
                    e.recordType = job->recordType;
                    e.database = job->database;
                    e.method = "POST";
                    e.url = url;
                    e.requestBody = body;
                    e.status = r.status;
                    e.responseBody = r.body;
                    e.elapsedMs = timer->elapsed();
                    e.attempt = job->attempt;
                    hook(e);
                }
                if (!job->finished) {
                    handle(job, r);
                }
                pump();
            },
            options);
    }

    /// Schedule a retry, pausing the whole queue when \a global.
    void retryLater(const JobPtr &job, int delayMs, bool global)
    {
        delayMs = qBound(0, delayMs, policy.maxDelayMs);
        if (global) {
            notBeforeMs = qMax(notBeforeMs, QDateTime::currentMSecsSinceEpoch() + delayMs);
            Q_EMIT q->throttled(delayMs);
            pending.push_front(job);
            resumeTimer.start(delayMs);
        } else {
            QPointer<PhotosClient> guard(q);
            QTimer::singleShot(delayMs, q, [this, guard, job]() {
                if (!guard || job->finished) {
                    return;
                }
                pending.push_front(job);
                pump();
            });
        }
    }

    int backoff(int retry) const
    {
        qint64 d = qint64(policy.baseDelayMs) << qMin(retry, 16);
        return int(qMin<qint64>(d, policy.maxDelayMs));
    }

    void handle(const JobPtr &job, const ApiResponse &r)
    {
        const int status = r.status;
        const QJsonObject json = r.json.isObject() ? r.json.object() : QJsonObject();
        QString code = json.value("serverErrorCode"_L1).toString();
        int bodyRetryAfter = -1;
        if (json.contains("retryAfter"_L1)) {
            bodyRetryAfter = int(json.value("retryAfter"_L1).toDouble() * 1000);
        }
        // changes/zone and zones/* report zone failures inside a 200 answer.
        const QJsonArray zonesArr = json.value("zones"_L1).toArray();
        if (code.isEmpty() && job->path == "/changes/zone"_L1) {
            for (const QJsonValue &z : zonesArr) {
                const QJsonObject zo = z.toObject();
                if (zo.contains("serverErrorCode"_L1)) {
                    code = zo.value("serverErrorCode"_L1).toString();
                    if (zo.contains("retryAfter"_L1)) {
                        bodyRetryAfter = int(zo.value("retryAfter"_L1).toDouble() * 1000);
                    }
                    break;
                }
            }
        }

        if (status == 0 && r.error.kind == AuthError::Kind::SessionExpired) {
            // Session::request() refuses to send when not signed in.
            expire();
            return;
        }
        if (r.error.kind == AuthError::Kind::Network || (status == 0 && r.error.isError())) {
            if (job->write) {
                finish(job, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"no answer to the change (it may or may not have been saved): "_s + r.error.message));
                return;
            }
            if (job->netRetries < policy.maxNetworkRetries) {
                ++job->netRetries;
                qCInfo(lcPhotos) << "network error on" << job->path << "- retry" << job->netRetries;
                retryLater(job, backoff(job->netRetries - 1), false);
                return;
            }
            finish(job, PhotosError::make(PhotosError::Kind::Network, r.error.message));
            return;
        }
        if (status == 401 || status == 421 || status == 450 || code == "AUTHENTICATION_REQUIRED"_L1
            || (code == "AUTHENTICATION_FAILED"_L1 && status != 200)) {
            expire();
            return;
        }
        // A write is only resent when the server said it did not process it: 429,
        // or a throttling code. A bare 503 may come from a server that applied it.
        const bool throttledWrite = job->write && (status == 429 || throttleCodes().contains(code));
        if (job->write && status >= 500 && !throttledWrite) {
            finish(job, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"iCloud service error on a change (it may or may not have been saved)"_s, status, code));
            return;
        }
        if ((!job->write && (status == 429 || status == 503 || throttleCodes().contains(code))) || throttledWrite) {
            if (job->rateRetries < policy.maxRetries) {
                int delay = parseRetryAfter(headerValue(r.headers, "Retry-After"));
                if (delay < 0) {
                    delay = bodyRetryAfter;
                }
                if (delay < 0) {
                    delay = backoff(job->rateRetries);
                }
                ++job->rateRetries;
                qCInfo(lcPhotos) << "rate limited on" << job->path << "- waiting" << delay << "ms";
                retryLater(job, delay, true);
                return;
            }
            PhotosError e = PhotosError::make(PhotosError::Kind::RateLimited, u"iCloud asked to slow down; try again later"_s, status, code);
            e.retryAfterMs = bodyRetryAfter;
            finish(job, e);
            return;
        }
        if (tokenExpiredCodes().contains(code)) {
            finish(job, PhotosError::make(PhotosError::Kind::SyncTokenExpired, u"the sync token was refused"_s, status, code));
            return;
        }
        if (code == "ZONE_NOT_FOUND"_L1) {
            finish(job, PhotosError::make(PhotosError::Kind::ZoneNotFound, u"zone not found"_s, status, code));
            return;
        }
        if (status >= 500) {
            if (job->netRetries < policy.maxNetworkRetries) {
                ++job->netRetries;
                retryLater(job, backoff(job->netRetries - 1), false);
                return;
            }
            finish(job, PhotosError::make(PhotosError::Kind::ServerError, u"iCloud service error"_s, status, code));
            return;
        }
        if (status < 200 || status >= 300 || !code.isEmpty()) {
            QString reason = json.value("reason"_L1).toString().left(200);
            if (reason.isEmpty()) {
                reason = u"unexpected answer"_s;
            }
            if (status == 403) {
                reason += u" (access denied: is \"Access iCloud Data on the Web\" off?)"_s;
            }
            const bool refusedWrite = job->write && status >= 400 && status < 500;
            finish(job, PhotosError::make(refusedWrite ? PhotosError::Kind::Rejected : PhotosError::Kind::Protocol, reason, status, code));
            return;
        }
        if (!r.json.isObject()) {
            finish(job, PhotosError::make(PhotosError::Kind::Protocol, u"response is not a JSON object"_s, status));
            return;
        }
        job->finished = true;
        Raw raw;
        raw.json = json;
        raw.status = status;
        job->done(raw);
    }

    void expire()
    {
        if (stopped) {
            return;
        }
        stopped = true;
        qCInfo(lcPhotos) << "session expired: stopping all photo requests";
        failAll(PhotosError::make(PhotosError::Kind::SessionExpired, u"the iCloud session expired; sign in again"_s));
        Q_EMIT q->sessionExpired();
    }

    void failAll(const PhotosError &error)
    {
        const auto queued = pending;
        pending.clear();
        for (const auto &job : queued) {
            finish(job, error);
        }
        const auto running = inFlight;
        for (const auto &job : running) {
            finish(job, error);
        }
        resumeTimer.stop();
        notBeforeMs = 0;
    }

    template<typename T>
    static auto wrap(QObject *context, Callback<T> callback)
    {
        const bool hadContext = context != nullptr;
        QPointer<QObject> ctx(context);
        return [hadContext, ctx, callback](const PhotosResult<T> &result) {
            if (hadContext && !ctx) {
                return;
            }
            callback(result);
        };
    }

    // --- album walk ---
    struct AlbumWalk {
        ZoneId zone;
        QList<AlbumRecord> albums;
        QSet<QString> seen;
        QSet<QString> visitedFolders;
        std::deque<QString> folders; // parent ids still to list ("" = top level)
        QSet<QString> markers;
        std::function<void(const PhotosResult<QList<AlbumRecord>> &)> done;
        bool hadContext = false;
        QPointer<QObject> context;
    };

    void albumPage(const std::shared_ptr<AlbumWalk> &walk, const QString &parent, const QString &marker)
    {
        if (walk->hadContext && !walk->context) {
            return; // the caller is gone: stop walking
        }
        QJsonObject query{{u"recordType"_s, u"CPLAlbumByPositionLive"_s}};
        if (!parent.isEmpty()) {
            query.insert(u"filterBy"_s, QJsonArray{stringFilter(u"parentId"_s, parent)});
        }
        QJsonObject body{{u"query"_s, query}, {u"zoneID"_s, zoneIdJson(walk->zone)}};
        if (!marker.isEmpty()) {
            body.insert(u"continuationMarker"_s, marker);
        }
        enqueue(walk->zone.database, u"/records/query"_s, body, u"CPLAlbumByPositionLive"_s, walk->context.data(), [this, walk, parent](const Raw &raw) {
            if (raw.error.isError()) {
                walk->done({raw.error, {}});
                return;
            }
            ParseStats st;
            const QList<AlbumRecord> page = PhotosParser::parseAlbums(raw.json, walk->zone.zoneName, &st);
            stats.merge(st);
            for (const AlbumRecord &a : page) {
                if (a.isRootFolder() || a.deleted || walk->seen.contains(a.recordName)) {
                    continue;
                }
                walk->seen.insert(a.recordName);
                AlbumRecord copy = a;
                if (copy.parentId.isEmpty() && !parent.isEmpty()) {
                    copy.parentId = parent;
                }
                walk->albums.append(copy);
                if (a.isFolder() && !walk->visitedFolders.contains(a.recordName)) {
                    walk->visitedFolders.insert(a.recordName);
                    walk->folders.push_back(a.recordName);
                }
            }
            const QString next = raw.json.value("continuationMarker"_L1).toString();
            if (!next.isEmpty() && !walk->markers.contains(next)) {
                walk->markers.insert(next);
                albumPage(walk, parent, next);
                return;
            }
            if (walk->folders.empty()) {
                walk->done({{}, walk->albums});
                return;
            }
            const QString folder = walk->folders.front();
            walk->folders.pop_front();
            albumPage(walk, folder, {});
        });
    }
};

PhotosClient::PhotosClient(Session *session, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    d->session = session;
    d->resumeTimer.setSingleShot(true);
    connect(&d->resumeTimer, &QTimer::timeout, this, [this]() {
        d->pump();
    });
    if (session) {
        connect(session, &Session::sessionExpired, this, [this]() {
            d->expire();
        });
    }
}

PhotosClient::~PhotosClient() = default;

Session *PhotosClient::session() const
{
    return d->session;
}

void PhotosClient::setPageSize(int pairs)
{
    d->pageSize = qBound(1, pairs, 100);
}

int PhotosClient::pageSize() const
{
    return d->pageSize;
}

void PhotosClient::setMaxConcurrent(int requests)
{
    d->maxConcurrent = qMax(1, requests);
}

int PhotosClient::maxConcurrent() const
{
    return d->maxConcurrent;
}

void PhotosClient::setRetryPolicy(const RetryPolicy &policy)
{
    d->policy = policy;
}

PhotosClient::RetryPolicy PhotosClient::retryPolicy() const
{
    return d->policy;
}

void PhotosClient::setExchangeHook(ExchangeHook hook)
{
    d->hook = std::move(hook);
}

void PhotosClient::cancelAll()
{
    d->failAll(PhotosError::make(PhotosError::Kind::Cancelled, u"cancelled"_s));
}

void PhotosClient::reset()
{
    d->stopped = false;
}

bool PhotosClient::isStopped() const
{
    return d->stopped;
}

ParseStats PhotosClient::stats() const
{
    return d->stats;
}

void PhotosClient::resetStats()
{
    d->stats = {};
}

QUrl PhotosClient::databaseUrl(PhotosDatabase database) const
{
    if (!d->session) {
        return {};
    }
    QUrl base = d->session->webserviceUrl(u"ckdatabasews"_s);
    if (!base.isValid()) {
        return {};
    }
    // pyicloud services/photos/service.py PhotosService.__init__ (private/shared endpoints).
    QString path = base.path();
    if (path.endsWith(u'/')) {
        path.chop(1);
    }
    path += u"/database/1/com.apple.photos.cloud/production/"_s + (database == PhotosDatabase::Shared ? u"shared"_s : u"private"_s);
    base.setPath(path);
    base.setQuery(QString());
    return base;
}

void PhotosClient::listZones(PhotosDatabase database, QObject *context, Callback<QList<PhotoZone>> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    d->enqueue(database, u"/zones/list"_s, QJsonObject{}, {}, context, [this, database, cb](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        ParseStats st;
        const auto zones = PhotosParser::parseZones(raw.json, database, &st);
        d->stats.merge(st);
        cb({{}, zones});
    });
}

void PhotosClient::discoverZones(QObject *context, Callback<QList<PhotoZone>> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    listZones(PhotosDatabase::Private, this, [this, cb](const PhotosResult<QList<PhotoZone>> &priv) {
        if (!priv.ok()) {
            cb(priv);
            return;
        }
        listZones(PhotosDatabase::Shared, this, [this, cb, priv](const PhotosResult<QList<PhotoZone>> &shared) {
            d->sharedListed = shared.ok();
            if (!shared.ok()) {
                if (shared.error.kind == PhotosError::Kind::SessionExpired || shared.error.kind == PhotosError::Kind::Cancelled) {
                    cb({shared.error, {}});
                    return;
                }
                qCInfo(lcPhotos).noquote() << "shared database zones unavailable:" << shared.error.toString();
            }
            QList<PhotoZone> out;
            QSet<QString> names;
            const QList<PhotoZone> all = priv.value + shared.value;
            for (const PhotoZone &z : all) {
                if (z.deleted || !z.serverErrorCode.isEmpty() || names.contains(z.id.zoneName)) {
                    continue;
                }
                names.insert(z.id.zoneName);
                d->zones.insert(z.id.zoneName, z.id);
                out.append(z);
            }
            cb({{}, out});
        });
    });
}

ZoneId PhotosClient::zoneId(const QString &zoneName) const
{
    const auto it = d->zones.constFind(zoneName);
    if (it != d->zones.cend()) {
        return *it;
    }
    ZoneId z;
    z.zoneName = zoneName;
    return z;
}

void PhotosClient::checkIndexingState(const ZoneId &zone, QObject *context, Callback<IndexingState> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // pyicloud queries.py check_indexing_state_query; icloudpd photos.py ensure_indexing_checked.
    const QJsonObject body{{u"query"_s, QJsonObject{{u"recordType"_s, u"CheckIndexingState"_s}}}, {u"zoneID"_s, zoneIdJson(zone)}};
    d->enqueue(zone.database, u"/records/query"_s, body, u"CheckIndexingState"_s, context, [cb](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        const auto state = PhotosParser::parseIndexingState(raw.json);
        if (!state) {
            cb({PhotosError::make(PhotosError::Kind::Protocol, u"no CheckIndexingState record in the answer"_s, raw.status), {}});
            return;
        }
        cb({{}, *state});
    });
}

void PhotosClient::queryAssets(const ZoneId &zone, const AssetList &list, int startRank, QObject *context, Callback<AssetPage> callback)
{
    queryAssets(zone, list, startRank, QueryDirection::Ascending, context, std::move(callback));
}

void PhotosClient::queryAssets(const ZoneId &zone, const AssetList &list, int startRank, QueryDirection direction, QObject *context, Callback<AssetPage> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // icloudpd photos.py PhotoAlbum._list_query_gen: startRank + direction ASCENDING,
    // resultsLimit = 2 x page size (an asset and its master per item). DESCENDING:
    // pyicloud queries.py list_query (the "direction" filter) as used by
    // services/photos/service.py PhotoAlbum.photos (startRank = count - 1, then down).
    const bool desc = direction == QueryDirection::Descending;
    QJsonArray filters{intFilter(u"startRank"_s, startRank), stringFilter(u"direction"_s, desc ? u"DESCENDING"_s : u"ASCENDING"_s)};
    if (list.kind == AssetList::Kind::SmartAlbum) {
        const QString v = smartFilterValue(list.smart);
        if (!v.isEmpty()) {
            filters.append(stringFilter(u"smartAlbum"_s, v));
        }
    } else if (list.kind == AssetList::Kind::Album) {
        filters.append(stringFilter(u"parentId"_s, list.albumRecordName));
    }
    const QString recordType = list.recordType();
    const QJsonObject body{{u"query"_s, QJsonObject{{u"recordType"_s, recordType}, {u"filterBy"_s, filters}}},
                           {u"resultsLimit"_s, d->pageSize * 2},
                           {u"desiredKeys"_s, PhotosParser::desiredKeys()},
                           {u"zoneID"_s, zoneIdJson(zone)}};
    const QString zoneName = zone.zoneName;
    d->enqueue(zone.database, u"/records/query"_s, body, recordType, context, [this, cb, zoneName, startRank, direction](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        AssetPage page = PhotosParser::parseAssetPage(raw.json, zoneName, startRank);
        page.direction = direction;
        d->stats.merge(page.stats);
        cb({{}, page});
    });
}

void PhotosClient::countAssets(const ZoneId &zone, const QStringList &countIds, QObject *context, Callback<CountResult> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // pyicloud client.py batch_count / icloudpd photos.py _count_query_gen, one batch entry per id.
    QJsonArray batch;
    for (const QString &id : countIds) {
        batch.append(QJsonObject{
            {u"resultsLimit"_s, 1},
            {u"query"_s,
             QJsonObject{{u"recordType"_s, u"HyperionIndexCountLookup"_s},
                         {u"filterBy"_s,
                          QJsonObject{{u"fieldName"_s, u"indexCountID"_s},
                                      {u"comparator"_s, u"IN"_s},
                                      {u"fieldValue"_s, QJsonObject{{u"type"_s, u"STRING_LIST"_s}, {u"value"_s, QJsonArray{id}}}}}}}},
            {u"zoneWide"_s, true},
            {u"zoneID"_s, zoneIdJson(zone)},
        });
    }
    d->enqueue(zone.database, u"/internal/records/query/batch"_s, QJsonObject{{u"batch"_s, batch}}, u"HyperionIndexCountLookup"_s, context,
               [cb, countIds](const Private::Raw &raw) {
                   if (raw.error.isError()) {
                       cb({raw.error, {}});
                       return;
                   }
                   cb({{}, PhotosParser::parseCounts(raw.json, countIds)});
               });
}

void PhotosClient::listAlbums(const ZoneId &zone, QObject *context, Callback<QList<AlbumRecord>> callback)
{
    auto walk = std::make_shared<Private::AlbumWalk>();
    walk->zone = zone;
    walk->done = Private::wrap(context, std::move(callback));
    walk->hadContext = context != nullptr;
    walk->context = context;
    d->albumPage(walk, {}, {});
}

void PhotosClient::fetchChanges(const ZoneId &zone, const QString &syncToken, QObject *context, Callback<ZoneChanges> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // pyicloud common/cloudkit/client.py iter_changes + services/photos/service.py iter_changes.
    QJsonObject zoneReq{{u"zoneID"_s, zoneIdJson(zone)}, {u"reverse"_s, false}};
    if (!syncToken.isEmpty()) {
        zoneReq.insert(u"syncToken"_s, syncToken);
    }
    const QJsonObject body{{u"zones"_s, QJsonArray{zoneReq}}};
    d->enqueue(zone.database, u"/changes/zone"_s, body, {}, context, [this, cb, zone](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        const QJsonArray zones = raw.json.value("zones"_L1).toArray();
        QJsonObject entry;
        for (const QJsonValue &z : zones) {
            if (z.toObject().value("zoneID"_L1).toObject().value("zoneName"_L1).toString() == zone.zoneName || zones.size() == 1) {
                entry = z.toObject();
                break;
            }
        }
        if (entry.isEmpty()) {
            cb({PhotosError::make(PhotosError::Kind::Protocol, u"changes/zone answer has no entry for the zone"_s, raw.status), {}});
            return;
        }
        ZoneChanges changes = PhotosParser::parseZoneChanges(entry, zone);
        if (changes.syncToken.isEmpty()) {
            cb({PhotosError::make(PhotosError::Kind::Protocol, u"changes/zone answer has no syncToken"_s, raw.status), {}});
            return;
        }
        d->stats.merge(changes.stats);
        cb({{}, changes});
    });
}

void PhotosClient::lookup(const ZoneId &zone, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback)
{
    if (zone.zoneName.startsWith(sharedStreamZonePrefix())) {
        lookupInSharedStream(zone.zoneName.mid(sharedStreamZonePrefix().size()), recordNames, context, std::move(callback));
        return;
    }
    auto cb = Private::wrap(context, std::move(callback));
    QJsonArray records;
    for (const QString &n : recordNames) {
        records.append(QJsonObject{{u"recordName"_s, n}});
    }
    // pyicloud common/cloudkit/client.py lookup; desired keys as in service.py _refresh_download_url.
    const QJsonObject body{{u"records"_s, records}, {u"zoneID"_s, zoneIdJson(zone)}, {u"desiredKeys"_s, PhotosParser::desiredKeys()}};
    const QString zoneName = zone.zoneName;
    d->enqueue(zone.database, u"/records/lookup"_s, body, {}, context, [this, cb, zoneName](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        LookupResult result = PhotosParser::parseLookup(raw.json, zoneName);
        d->stats.merge(result.stats);
        cb({{}, result});
    });
}

void PhotosClient::lookupRecords(const ZoneId &zone, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    QJsonArray records;
    for (const QString &n : recordNames) {
        records.append(QJsonObject{{u"recordName"_s, n}});
    }
    // No desiredKeys: every field (albums and relations need theirs).
    const QJsonObject body{{u"records"_s, records}, {u"zoneID"_s, zoneIdJson(zone)}};
    const QString zoneName = zone.zoneName;
    d->enqueue(zone.database, u"/records/lookup"_s, body, {}, context, [this, cb, zoneName](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        LookupResult result = PhotosParser::parseLookup(raw.json, zoneName);
        d->stats.merge(result.stats);
        cb({{}, result});
    });
}

bool PhotosClient::sharedDatabaseListed() const
{
    return d->sharedListed;
}

void PhotosClient::fetchZoneShare(const ZoneId &zone, QObject *context, Callback<ZoneShare> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // pyicloud services/photos/service.py:101 (ZONE_SHARE_RECORD_NAME) and :1243-1246: records/lookup
    // of "cloudkit.zoneshare" in the album's zone. No desiredKeys (the reference sends none).
    const QJsonObject body{{u"records"_s, QJsonArray{QJsonObject{{u"recordName"_s, u"cloudkit.zoneshare"_s}}}}, {u"zoneID"_s, zoneIdJson(zone)}};
    d->enqueue(zone.database, u"/records/lookup"_s, body, u"cloudkit.share"_s, context, [cb](const Private::Raw &raw) {
        if (raw.error.isError()) {
            cb({raw.error, {}});
            return;
        }
        cb({{}, PhotosParser::parseZoneShare(raw.json)});
    });
}

// --- Legacy shared streams (shared albums before CloudKit) --------------------

QUrl PhotosClient::sharedStreamsUrl() const
{
    if (!d->session) {
        return {};
    }
    const QUrl base = d->session->webserviceUrl(u"sharedstreams"_s);
    const QString dsid = d->session->dsid();
    if (!base.isValid() || dsid.isEmpty()) {
        return {};
    }
    // pyicloud services/photos/service.py:3392-3393: <sharedstreams url>/<dsid>/sharedstreams/webgetalbumslist.
    QUrl url = base;
    QString path = url.path();
    if (path.endsWith(u'/')) {
        path.chop(1);
    }
    url.setPath(path + u'/' + dsid + u"/sharedstreams/webgetalbumslist"_s);
    url.setQuery(QString());
    return url;
}

void PhotosClient::listSharedStreams(QObject *context, Callback<SharedStreamList> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    const QUrl url = sharedStreamsUrl();
    if (!url.isValid()) {
        failLater<SharedStreamList>(this, context, cb, PhotosError::make(PhotosError::Kind::ServiceUnavailable, u"this account's sign-in offers no shared streams service"_s));
        return;
    }
    // pyicloud services/photos/shared_streams.py:67-71: POST {} as text, answer {"albums": [...]}.
    d->enqueue(
        PhotosDatabase::Private,
        u"/sharedstreams/webgetalbumslist"_s,
        QJsonObject{},
        {},
        context,
        [this, cb](const Private::Raw &raw) {
            if (raw.error.isError()) {
                cb({raw.error, {}});
                return;
            }
            if (!raw.json.value("albums"_L1).isArray()) {
                cb({PhotosError::make(PhotosError::Kind::Protocol, u"webgetalbumslist answer has no albums list"_s, raw.status), {}});
                return;
            }
            const SharedStreamList list = PhotosParser::parseSharedStreamAlbums(raw.json);
            d->streams.clear();
            for (const SharedStreamAlbum &a : list.albums) {
                d->streams.insert(a.guid, a);
            }
            cb({{}, list});
        },
        false,
        url);
}

namespace
{
QUrl streamAlbumUrl(const SharedStreamAlbum &album, const QString &endpoint)
{
    // pyicloud services/photos/shared_streams.py:210, 213-214: <albumlocation><endpoint>.
    if (!PhotosParser::isTrustedSharedStreamUrl(album.location)) {
        return {};
    }
    QUrl url = album.location;
    QString path = url.path();
    if (!path.endsWith(u'/')) {
        path += u'/';
    }
    url.setPath(path + endpoint);
    url.setQuery(QString());
    return url;
}
} // namespace

void PhotosClient::countSharedStreamAssets(const SharedStreamAlbum &album, QObject *context, Callback<qint64> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    const QUrl url = streamAlbumUrl(album, u"webgetassetcount"_s);
    if (!url.isValid() || album.guid.isEmpty()) {
        failLater<qint64>(this, context, cb, PhotosError::make(PhotosError::Kind::InvalidInput, u"the shared album has no usable location"_s));
        return;
    }
    // pyicloud services/photos/shared_streams.py:216-225: {"albumguid"} -> {"albumassetcount": N}.
    d->enqueue(
        PhotosDatabase::Private,
        u"/sharedstreams/webgetassetcount"_s,
        QJsonObject{{u"albumguid"_s, album.guid}},
        {},
        context,
        [cb](const Private::Raw &raw) {
            if (raw.error.isError()) {
                cb({raw.error, {}});
                return;
            }
            const QJsonValue v = raw.json.value("albumassetcount"_L1);
            bool ok = v.isDouble();
            qint64 n = ok ? qint64(v.toDouble()) : v.toString().toLongLong(&ok);
            if (!ok || n < 0) {
                cb({PhotosError::make(PhotosError::Kind::Protocol, u"webgetassetcount answer has no albumassetcount"_s, raw.status), {}});
                return;
            }
            cb({{}, n});
        },
        false,
        url);
}

void PhotosClient::querySharedStreamAssets(const SharedStreamAlbum &album, int offset, int count, QObject *context, Callback<AssetPage> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    const QUrl url = streamAlbumUrl(album, u"webgetassets"_s);
    if (!url.isValid() || album.guid.isEmpty() || offset < 0 || count <= 0) {
        failLater<AssetPage>(this, context, cb, PhotosError::make(PhotosError::Kind::InvalidInput, u"the shared album has no usable location"_s));
        return;
    }
    // pyicloud services/photos/shared_streams.py:172-180: limit is offset + page size, both as
    // strings. The answer is read as CloudKit CPLMaster/CPLAsset records, as pyicloud does
    // (service.py:1680-1695 -> _process_photo_list_response); that shape comes from its
    // hand-written tests only, so the parse statistics say what really came back.
    const QJsonObject body{{u"albumguid"_s, album.guid},
                           {u"albumctag"_s, album.ctag},
                           {u"limit"_s, QString::number(offset + count)},
                           {u"offset"_s, QString::number(offset)}};
    const QString zoneName = u"SharedStream-"_s + album.guid;
    d->enqueue(
        PhotosDatabase::Private,
        u"/sharedstreams/webgetassets"_s,
        body,
        {},
        context,
        [this, cb, zoneName, offset](const Private::Raw &raw) {
            if (raw.error.isError()) {
                cb({raw.error, {}});
                return;
            }
            AssetPage page = PhotosParser::parseAssetPage(raw.json, zoneName, offset);
            if (!raw.json.value("records"_L1).isArray()) {
                QStringList keys = raw.json.keys();
                page.stats.skip(u"webgetassets answer without \"records\" (keys: %1)"_s.arg(keys.join(u", "_s)));
            }
            d->stats.merge(page.stats);
            cb({{}, page});
        },
        false,
        url);
}

QString PhotosClient::sharedStreamZonePrefix()
{
    return u"SharedStream-"_s;
}

std::optional<SharedStreamAlbum> PhotosClient::sharedStream(const QString &guid) const
{
    const auto it = d->streams.constFind(guid);
    if (it == d->streams.cend()) {
        return std::nullopt;
    }
    return *it;
}

void PhotosClient::lookupInSharedStream(const QString &guid, const QStringList &recordNames, QObject *context, Callback<LookupResult> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    // The service has no lookup by record name; its webgetassets answers carry
    // fresh download URLs, so read the album's pages until every name was seen.
    struct Walk {
        SharedStreamAlbum album;
        QSet<QString> wanted;
        LookupResult result;
        int offset = 0;
    };
    auto walk = std::make_shared<Walk>();
    for (const QString &n : recordNames) {
        walk->wanted.insert(n);
    }
    QPointer<QObject> ctx(context);
    const bool hadContext = context != nullptr;
    auto step = std::make_shared<std::function<void()>>();
    *step = [this, walk, cb, ctx, hadContext, step]() {
        if (hadContext && !ctx) {
            *step = nullptr; // the caller is gone: stop walking (also breaks the self-reference)
            return;
        }
        constexpr int kPage = 100;
        querySharedStreamAssets(walk->album, walk->offset, kPage, ctx.data(), [this, walk, cb, step](const PhotosResult<AssetPage> &r) {
            if (!r.ok()) {
                *step = nullptr;
                cb({r.error, {}});
                return;
            }
            for (const PhotoRecord &p : r.value.photos) {
                const bool asset = walk->wanted.remove(p.assetRecordName);
                const bool master = walk->wanted.remove(p.masterRecordName);
                if (asset || master) {
                    walk->result.photos.append(p);
                }
            }
            walk->result.stats.merge(r.value.stats);
            if (walk->wanted.isEmpty() || r.value.assetRecords < kPage) {
                walk->result.notFound = QStringList(walk->wanted.cbegin(), walk->wanted.cend());
                const LookupResult result = walk->result;
                *step = nullptr;
                cb({{}, result});
                return;
            }
            walk->offset += r.value.assetRecords;
            auto next = *step;
            next();
        });
    };
    auto begin = [walk, step](const SharedStreamAlbum &album) {
        walk->album = album;
        auto first = *step;
        first();
    };
    if (const auto album = sharedStream(guid)) {
        begin(*album);
        return;
    }
    // Not listed by this client yet (e.g. a thumbnail before the first sync): list first.
    listSharedStreams(context, [this, guid, cb, begin, step](const PhotosResult<SharedStreamList> &r) {
        if (!r.ok()) {
            *step = nullptr;
            cb({r.error, {}});
            return;
        }
        const auto album = sharedStream(guid);
        if (!album) {
            *step = nullptr;
            cb({PhotosError::make(PhotosError::Kind::NotFound, u"the shared album is no longer offered"_s), {}});
            return;
        }
        begin(*album);
    });
}

// --- Writes ------------------------------------------------------------------

void PhotosClient::modify(const ZoneId &zone, const QJsonObject &body, const QString &label, QObject *context, Callback<ModifyResult> callback)
{
    auto cb = Private::wrap(context, std::move(callback));
    const QString zoneName = zone.zoneName;
    // pyicloud services/photos/service.py: POST {endpoint}/records/modify, Content-Type text/plain
    // (CONTENT_TYPE_TEXT), with the service params (remapEnums, getCurrentSyncToken, client params).
    d->enqueue(
        zone.database,
        u"/records/modify"_s,
        body,
        label,
        context,
        [cb, zoneName](const Private::Raw &raw) {
            if (raw.error.isError()) {
                cb({raw.error, {}});
                return;
            }
            ModifyResult result = PhotosWrite::parseModifyResponse(raw.json, zoneName);
            if (result.outcomes.isEmpty()) {
                cb({PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"the change was answered without any record"_s, raw.status), result});
                return;
            }
            cb({PhotosWrite::errorFor(result), result});
        },
        true);
}

bool PhotosClient::refuse(WriteOp op, const ZoneId &zone, QObject *context, const Callback<ModifyResult> &callback)
{
    const QString reason = PhotosWrite::unsupportedReason(op, zone);
    if (reason.isEmpty()) {
        return false;
    }
    failLater(this, context, callback, PhotosError::make(PhotosError::Kind::Unsupported, reason));
    return true;
}

void PhotosClient::setFavorite(const ZoneId &zone, const QString &assetRecordName, const QString &changeTag, bool favorite, QObject *context,
                               Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::Favorite, zone, context, callback)) {
        return;
    }
    if (assetRecordName.isEmpty() || changeTag.isEmpty()) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"a favorite change needs the asset record name and change tag"_s));
        return;
    }
    modify(zone, PhotosWrite::favoriteRequest(zone, assetRecordName, changeTag, favorite), u"CPLAsset isFavorite"_s, context, std::move(callback));
}

void PhotosClient::createAlbum(const ZoneId &zone, const QString &name, QObject *context, Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::CreateAlbum, zone, context, callback)) {
        return;
    }
    if (!PhotosWrite::isValidAlbumName(name)) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"album names must not be blank or contain control characters"_s));
        return;
    }
    modify(zone, PhotosWrite::createAlbumRequest(zone, name, QDateTime::currentMSecsSinceEpoch()), u"CPLAlbum create"_s, context, std::move(callback));
}

void PhotosClient::renameAlbum(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, const QString &name, QObject *context,
                               Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::RenameAlbum, zone, context, callback)) {
        return;
    }
    if (!PhotosWrite::isValidAlbumName(name) || albumRecordName.isEmpty() || changeTag.isEmpty()) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"a rename needs the album, its change tag and a valid name"_s));
        return;
    }
    modify(zone,
           PhotosWrite::renameAlbumRequest(zone, albumRecordName, changeTag, name, QDateTime::currentMSecsSinceEpoch()),
           u"CPLAlbum rename"_s,
           context,
           std::move(callback));
}

void PhotosClient::deleteAlbum(const ZoneId &zone, const QString &albumRecordName, const QString &changeTag, QObject *context, Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::DeleteAlbum, zone, context, callback)) {
        return;
    }
    if (albumRecordName.isEmpty() || changeTag.isEmpty()) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"a delete needs the album and its change tag"_s));
        return;
    }
    modify(zone, PhotosWrite::deleteAlbumRequest(zone, albumRecordName, changeTag), u"CPLAlbum delete"_s, context, std::move(callback));
}

void PhotosClient::addToAlbum(const ZoneId &zone, const QString &albumRecordName, const QStringList &assetRecordNames, QObject *context,
                              Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::AddToAlbum, zone, context, callback)) {
        return;
    }
    if (albumRecordName.isEmpty() || assetRecordNames.isEmpty() || assetRecordNames.size() > maxBatch()) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"add needs an album and 1 to %1 assets"_s.arg(maxBatch())));
        return;
    }
    modify(zone, PhotosWrite::addToAlbumRequest(zone, albumRecordName, assetRecordNames), u"CPLContainerRelation create"_s, context, std::move(callback));
}

void PhotosClient::removeFromAlbum(const ZoneId &zone, const QStringList &relationRecordNames, QObject *context, Callback<ModifyResult> callback)
{
    if (refuse(WriteOp::RemoveFromAlbum, zone, context, callback)) {
        return;
    }
    if (relationRecordNames.isEmpty() || relationRecordNames.size() > maxBatch()) {
        failLater(this, context, callback, PhotosError::make(PhotosError::Kind::InvalidInput, u"remove needs 1 to %1 relations"_s.arg(maxBatch())));
        return;
    }
    modify(zone, PhotosWrite::removeRelationsRequest(zone, relationRecordNames), u"CPLContainerRelation forceDelete"_s, context, std::move(callback));
}

int PhotosClient::maxBatch()
{
    // CloudKit Web Services documents 200 operations per modify request; stay well below.
    return 100;
}

QList<SmartAlbumKind> PhotosClient::smartAlbums(PhotosZoneKind kind)
{
    // pyicloud constants.py SUPPORTED_SHARED_LIBRARY_SMART_ALBUMS.
    if (kind == PhotosZoneKind::SharedLibrary) {
        return {SmartAlbumKind::Favorites};
    }
    if (kind != PhotosZoneKind::Primary) {
        return {};
    }
    return {SmartAlbumKind::Favorites,
            SmartAlbumKind::Videos,
            SmartAlbumKind::Screenshots,
            SmartAlbumKind::LivePhotos,
            SmartAlbumKind::Panoramas,
            SmartAlbumKind::SloMo,
            SmartAlbumKind::TimeLapse,
            SmartAlbumKind::Bursts,
            SmartAlbumKind::Hidden,
            SmartAlbumKind::RecentlyDeleted};
}

} // namespace icloud
