// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photosuploader.h>
#include <icloud/photoswrite.h>
#include <icloud/session.h>

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QMimeDatabase>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QTimeZone>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcUpload, "nimbus.icloud.upload", QtInfoMsg)

namespace icloud
{

UploadTransport::~UploadTransport() = default;

namespace
{

class NoCookieJar : public QNetworkCookieJar
{
public:
    using QNetworkCookieJar::QNetworkCookieJar;
    QList<QNetworkCookie> cookiesForUrl(const QUrl &) const override
    {
        return {};
    }
    bool setCookiesFromUrl(const QList<QNetworkCookie> &, const QUrl &) override
    {
        return false;
    }
};

class NetworkUploadJob : public UploadJob
{
public:
    NetworkUploadJob(QNetworkAccessManager *nam, const QUrl &url, const QString &path, qint64 size)
    {
        m_file = new QFile(path, this);
        if (!m_file->open(QIODevice::ReadOnly)) {
            QTimer::singleShot(0, this, [this]() {
                Q_EMIT finished(0, {}, u"cannot read the file"_s);
            });
            return;
        }
        QNetworkRequest req(url);
        // pyicloud posts the file object without a content type; Qt needs one for
        // a POST, so a neutral one is sent (inferred).
        req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/octet-stream"));
        req.setHeader(QNetworkRequest::ContentLengthHeader, size);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(5 * 60 * 1000);
        m_reply = nam->post(req, m_file);
        m_reply->setParent(this);
        connect(m_reply, &QNetworkReply::uploadProgress, this, &UploadJob::progress);
        connect(m_reply, &QNetworkReply::finished, this, [this]() {
            if (m_aborted) {
                return;
            }
            const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = m_reply->readAll();
            QString error;
            if (status == 0) {
                error = m_reply->errorString();
            }
            Q_EMIT finished(status, body, error);
        });
    }

    void abort() override
    {
        m_aborted = true;
        if (m_reply) {
            m_reply->abort();
        }
    }

private:
    QFile *m_file = nullptr;
    QPointer<QNetworkReply> m_reply;
    bool m_aborted = false;
};

QString makeUuid()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

} // namespace

NetworkUploadTransport::NetworkUploadTransport()
    : m_nam(new QNetworkAccessManager)
{
    m_nam->setCookieJar(new NoCookieJar(m_nam));
}

NetworkUploadTransport::~NetworkUploadTransport()
{
    delete m_nam;
}

UploadJob *NetworkUploadTransport::post(const QUrl &url, const QString &path, qint64 size)
{
    return new NetworkUploadJob(m_nam, url, path, size);
}

struct PhotosUploader::Private {
    PhotosUploader *q = nullptr;
    QPointer<Session> session;
    std::unique_ptr<UploadTransport> transport;
    PhotosClient::ExchangeHook hook;
    qint64 maxBytes = qint64(16) * 1024 * 1024 * 1024;
    quint64 nextId = 0;

    enum class Stage {
        Reserving,
        Sending,
        Registering,
        Done,
    };
    struct Upload {
        quint64 id = 0;
        QString path;
        QString fileName;
        qint64 size = 0;
        qint64 lastModifiedMs = 0;
        ZoneId zone;
        QString uuid;
        Stage stage = Stage::Reserving;
        bool cancelled = false;
        bool hadContext = false;
        QPointer<QObject> context;
        Done done;
        Progress progress;
        QPointer<UploadJob> job;
    };
    using UploadPtr = std::shared_ptr<Upload>;
    QHash<quint64, UploadPtr> uploads;

    QUrl endpoint(const QString &step) const
    {
        QUrl url = serviceUrl(session);
        QString path = url.path();
        if (path.endsWith(u'/')) {
            path.chop(1);
        }
        url.setPath(path + u"/photosupload/"_s + step);
        // pyicloud's base_params carry remapEnums and getCurrentSyncToken
        // (services/photos/service.py:3360); Session adds the client parameters.
        QUrlQuery query;
        query.addQueryItem(u"remapEnums"_s, u"true"_s);
        query.addQueryItem(u"getCurrentSyncToken"_s, u"true"_s);
        url.setQuery(query);
        return url;
    }

    void report(const QString &operation, const QUrl &url, const QByteArray &body, int status, const QByteArray &response, qint64 elapsed)
    {
        if (!hook) {
            return;
        }
        PhotosClient::Exchange e;
        e.operation = operation;
        e.method = "POST";
        e.url = url;
        e.requestBody = body;
        e.status = status;
        e.responseBody = response;
        e.elapsedMs = elapsed;
        hook(e);
    }

    /// POST JSON through the session. callback(status, json, error) on this thread.
    void postJson(const QString &step, const QJsonObject &body, std::function<void(const ApiResponse &)> callback)
    {
        if (!session) {
            ApiResponse r;
            r.error = AuthError::make(AuthError::Kind::SessionExpired, u"no session"_s);
            QTimer::singleShot(0, q, [callback, r]() {
                callback(r);
            });
            return;
        }
        const QUrl url = endpoint(step);
        const QByteArray bytes = QJsonDocument(body).toJson(QJsonDocument::Compact);
        RequestOptions options;
        options.contentType = QByteArrayLiteral("application/json");
        auto timer = std::make_shared<QElapsedTimer>();
        timer->start();
        session->request(
            "POST",
            url,
            bytes,
            q,
            [this, step, url, bytes, timer, callback](const ApiResponse &r) {
                report(u"photosupload/"_s + step, url, bytes, r.status, r.body, timer->elapsed());
                callback(r);
            },
            options);
    }

    void finish(const UploadPtr &u, const UploadResult &result)
    {
        if (u->stage == Stage::Done) {
            return;
        }
        u->stage = Stage::Done;
        uploads.remove(u->id);
        if (u->job) {
            u->job->deleteLater();
        }
        if (u->hadContext && !u->context) {
            return;
        }
        UploadResult r = result;
        r.fileName = u->fileName;
        u->done(r);
    }

    void fail(const UploadPtr &u, const PhotosError &e)
    {
        UploadResult r;
        r.error = e;
        finish(u, r);
    }

    static PhotosError fromApi(const ApiResponse &r, const QString &what, bool registered)
    {
        if (r.error.kind == AuthError::Kind::SessionExpired) {
            return PhotosError::make(PhotosError::Kind::SessionExpired, u"the iCloud session expired; sign in again"_s, r.status);
        }
        if (r.status == 0) {
            return PhotosError::make(registered ? PhotosError::Kind::OutcomeUnknown : PhotosError::Kind::Network,
                                     what + (registered ? u": no answer (the photo may or may not have been added)"_s : u": no answer"_s));
        }
        if (r.status == 429 || r.status == 503) {
            return PhotosError::make(registered ? PhotosError::Kind::OutcomeUnknown : PhotosError::Kind::RateLimited, what + u": iCloud asked to slow down"_s, r.status);
        }
        if (r.status >= 500) {
            return PhotosError::make(registered ? PhotosError::Kind::OutcomeUnknown : PhotosError::Kind::ServerError, what + u": iCloud service error"_s, r.status);
        }
        return PhotosError::make(PhotosError::Kind::Rejected, what + u" was refused"_s, r.status);
    }

    void reserve(const UploadPtr &u)
    {
        postJson(u"createUploadUrl"_s, createUploadUrlBody(u->zone.zoneName, u->uuid, u->size), [this, u](const ApiResponse &r) {
            if (u->stage == Stage::Done) {
                return;
            }
            if (u->cancelled) {
                fail(u, PhotosError::make(PhotosError::Kind::Cancelled, u"cancelled"_s));
                return;
            }
            if (!r.ok() || r.status < 200 || r.status >= 300) {
                fail(u, fromApi(r, u"reserving the upload"_s, false));
                return;
            }
            const QString target = r.json.object().value("uploadUrls"_L1).toObject().value(u->uuid).toString();
            const QUrl url(target);
            if (target.isEmpty() || !url.isValid()) {
                fail(u, PhotosError::make(PhotosError::Kind::Protocol, u"createUploadUrl did not return an upload URL"_s, r.status));
                return;
            }
            if (url.scheme() != "https"_L1) {
                // upload.py:159-162: the URL carries its own token; never send it in the clear.
                fail(u, PhotosError::make(PhotosError::Kind::Protocol, u"the upload URL is not https; refusing to send the file"_s, r.status));
                return;
            }
            send(u, url);
        });
    }

    void send(const UploadPtr &u, const QUrl &url)
    {
        u->stage = Stage::Sending;
        UploadJob *job = transport->post(url, u->path, u->size);
        u->job = job;
        auto timer = std::make_shared<QElapsedTimer>();
        timer->start();
        QObject::connect(job, &UploadJob::progress, q, [u](qint64 sent, qint64 total) {
            if (u->progress && u->stage == Stage::Sending) {
                u->progress(sent, total > 0 ? total : u->size);
            }
        });
        QObject::connect(job, &UploadJob::finished, q, [this, u, url, timer](int status, const QByteArray &body, const QString &error) {
            if (u->stage != Stage::Sending) {
                return;
            }
            report(u"singleFileUpload"_s, url, {}, status, body, timer->elapsed());
            if (u->job) {
                u->job->deleteLater();
                u->job = nullptr;
            }
            if (status == 0) {
                fail(u, PhotosError::make(PhotosError::Kind::Network, u"sending the file failed: "_s + error));
                return;
            }
            if (status < 200 || status >= 300) {
                fail(u, PhotosError::make(status >= 500 ? PhotosError::Kind::ServerError : PhotosError::Kind::Rejected, u"the upload host refused the file"_s, status));
                return;
            }
            const QJsonObject receipt = QJsonDocument::fromJson(body).object().value("singleFile"_L1).toObject();
            if (receipt.isEmpty()) {
                fail(u, PhotosError::make(PhotosError::Kind::Protocol, u"the upload host returned no receipt"_s, status));
                return;
            }
            if (u->progress) {
                u->progress(u->size, u->size);
            }
            registerAsset(u, receipt);
        });
    }

    void registerAsset(const UploadPtr &u, const QJsonObject &receipt)
    {
        u->stage = Stage::Registering;
        postJson(u"putAsset"_s, putAssetBody(u->zone.zoneName, u->fileName, u->lastModifiedMs, receipt, u->uuid), [this, u](const ApiResponse &r) {
            if (u->stage == Stage::Done) {
                return;
            }
            if (!r.ok() || r.status < 200 || r.status >= 300) {
                fail(u, fromApi(r, u"registering the photo"_s, true));
                return;
            }
            if (!r.json.isArray()) {
                fail(u, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"putAsset returned an unexpected answer"_s, r.status));
                return;
            }
            const QJsonArray entries = r.json.array();
            if (entries.size() != 1) {
                // upload.py:287-294: one file, one result; never take another asset's names.
                fail(u, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"putAsset returned %1 results for one file"_s.arg(entries.size()), r.status));
                return;
            }
            UploadResult result;
            result.registration = parsePutAssetEntry(entries.first().toObject());
            const PutAssetResult &reg = result.registration;
            if (reg.isDuplicate()) {
                result.duplicate = true;
                if (reg.assetRecordName.isEmpty()) {
                    result.error = PhotosError::make(PhotosError::Kind::Protocol, u"duplicate reported without the existing record names"_s, r.status);
                }
                finish(u, result);
                return;
            }
            if (reg.status >= 400) {
                result.error = PhotosError::make(PhotosError::Kind::Rejected,
                                                 u"iCloud refused the photo (status %1%2)"_s.arg(reg.status).arg(reg.retryable ? u", retryable"_s : QString()),
                                                 reg.status);
                finish(u, result);
                return;
            }
            if (reg.assetRecordName.isEmpty() || reg.masterRecordName.isEmpty()) {
                result.error = PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"putAsset answered without record names"_s, r.status);
            }
            finish(u, result);
        });
    }
};

PhotosUploader::PhotosUploader(Session *session, std::unique_ptr<UploadTransport> transport, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    d->session = session;
    d->transport = transport ? std::move(transport) : std::make_unique<NetworkUploadTransport>();
}

PhotosUploader::~PhotosUploader()
{
    for (const auto &u : std::as_const(d->uploads)) {
        u->stage = Private::Stage::Done;
        if (u->job) {
            u->job->abort();
            delete u->job;
        }
    }
}

QUrl PhotosUploader::serviceUrl(const Session *session)
{
    // pyicloud endpoints.py: webservice "photosupload" (createUploadUrl, putAsset, uploadStatus).
    return session ? session->webserviceUrl(u"photosupload"_s) : QUrl();
}

bool PhotosUploader::isAvailable() const
{
    return serviceUrl(d->session).isValid() && !serviceUrl(d->session).host().isEmpty();
}

void PhotosUploader::setMaxFileSize(qint64 bytes)
{
    d->maxBytes = bytes;
}

qint64 PhotosUploader::maxFileSize() const
{
    return d->maxBytes;
}

QString PhotosUploader::checkFile(const QString &path) const
{
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        return u"no such file"_s;
    }
    if (!fi.isReadable()) {
        return u"the file is not readable"_s;
    }
    if (fi.size() <= 0) {
        return u"the file is empty"_s;
    }
    if (fi.size() > d->maxBytes) {
        return u"the file is larger than %1 MiB"_s.arg(d->maxBytes / (1024 * 1024));
    }
    // Images and videos only (inferred: iCloud Photos takes photos and videos).
    const QMimeType type = QMimeDatabase().mimeTypeForFile(fi, QMimeDatabase::MatchDefault);
    const QString name = type.name();
    if (!name.startsWith("image/"_L1) && !name.startsWith("video/"_L1)) {
        return u"not a photo or video (%1)"_s.arg(name);
    }
    return {};
}

void PhotosUploader::setExchangeHook(PhotosClient::ExchangeHook hook)
{
    d->hook = std::move(hook);
}

quint64 PhotosUploader::upload(const QString &path, const ZoneId &zone, QObject *context, Done done, Progress progress)
{
    auto u = std::make_shared<Private::Upload>();
    u->id = ++d->nextId;
    u->path = path;
    const QFileInfo fi(path);
    u->fileName = fi.fileName();
    u->size = fi.size();
    u->lastModifiedMs = fi.lastModified(QTimeZone::UTC).toMSecsSinceEpoch();
    u->zone = zone;
    u->uuid = makeUuid();
    u->hadContext = context != nullptr;
    u->context = context;
    u->done = std::move(done);
    u->progress = std::move(progress);
    d->uploads.insert(u->id, u);

    PhotosError refusal;
    const QString unsupported = PhotosWrite::unsupportedReason(WriteOp::Upload, zone);
    if (!unsupported.isEmpty()) {
        refusal = PhotosError::make(PhotosError::Kind::Unsupported, unsupported);
    } else if (!isAvailable()) {
        refusal = PhotosError::make(PhotosError::Kind::Unsupported, u"this iCloud session offers no photo upload service"_s);
    } else if (const QString bad = checkFile(path); !bad.isEmpty()) {
        refusal = PhotosError::make(PhotosError::Kind::InvalidInput, bad);
    }
    if (refusal.isError()) {
        QTimer::singleShot(0, this, [this, u, refusal]() {
            d->fail(u, refusal);
        });
        return u->id;
    }
    QTimer::singleShot(0, this, [this, u]() {
        if (u->stage != Private::Stage::Reserving) {
            return;
        }
        if (u->cancelled) {
            d->fail(u, PhotosError::make(PhotosError::Kind::Cancelled, u"cancelled"_s));
            return;
        }
        d->reserve(u);
    });
    return u->id;
}

bool PhotosUploader::cancel(quint64 id)
{
    const auto u = d->uploads.value(id);
    if (!u) {
        return false;
    }
    switch (u->stage) {
    case Private::Stage::Reserving:
        u->cancelled = true; // finishes when the reservation answers (or before it is sent)
        return true;
    case Private::Stage::Sending:
        if (u->job) {
            u->job->abort();
        }
        d->fail(u, PhotosError::make(PhotosError::Kind::Cancelled, u"cancelled"_s));
        return true;
    case Private::Stage::Registering:
    case Private::Stage::Done:
        break;
    }
    return false;
}

void PhotosUploader::uploadStatus(const QStringList &jobIds, QObject *context, PhotosClient::Callback<QHash<QString, UploadJobStatus>> callback)
{
    QPointer<QObject> ctx(context);
    const bool hadContext = context != nullptr;
    // upload.py:208-237: {"uploadJobIds": [...]}; unknown ids answer errorCode 404.
    d->postJson(u"uploadStatus"_s, QJsonObject{{u"uploadJobIds"_s, QJsonArray::fromStringList(jobIds)}}, [ctx, hadContext, callback](const ApiResponse &r) {
        if (hadContext && !ctx) {
            return;
        }
        if (!r.ok() || !r.json.isObject()) {
            callback({Private::fromApi(r, u"upload status"_s, false), {}});
            return;
        }
        QHash<QString, UploadJobStatus> out;
        const QJsonObject o = r.json.object();
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QJsonObject e = it.value().toObject();
            UploadJobStatus s;
            s.progress = e.contains("progress"_L1) ? e.value("progress"_L1).toInt() : -1;
            s.errorCode = e.value("errorCode"_L1).toInt();
            out.insert(it.key(), s);
        }
        callback({{}, out});
    });
}

QJsonObject PhotosUploader::createUploadUrlBody(const QString &zoneName, const QString &clientUuid, qint64 size)
{
    // models.py PhotosCreateUploadUrlRequest; pyicloud test asserts {"zoneName", "assets": {uuid: size}}.
    return QJsonObject{{u"zoneName"_s, zoneName}, {u"assets"_s, QJsonObject{{clientUuid, double(size)}}}};
}

QJsonObject PhotosUploader::putAssetBody(const QString &zoneName,
                                         const QString &fileName,
                                         qint64 lastModifiedMs,
                                         const QJsonObject &receipt,
                                         const QString &importGroup,
                                         const QDateTime &now)
{
    // models.py PhotosPutAssetRequest / PhotosPutAssetFile; upload.py:273-286.
    const QJsonObject file{{u"fileName"_s, fileName},
                           {u"lastModDate"_s, double(lastModifiedMs)},
                           {u"timeZoneOffset"_s, webTimeZoneOffset(now)},
                           {u"singleFileUploadRequest"_s, receipt}};
    return QJsonObject{{u"zoneName"_s, zoneName},
                       {u"files"_s, QJsonArray{file}},
                       {u"localTimeZoneId"_s, localTimeZoneId()},
                       {u"importGroup"_s, importGroup}};
}

int PhotosUploader::webTimeZoneOffset(const QDateTime &local)
{
    return -(local.offsetFromUtc() / 60);
}

QString PhotosUploader::localTimeZoneId()
{
    const QByteArray id = QTimeZone::systemTimeZoneId();
    return id.isEmpty() ? u"UTC"_s : QString::fromLatin1(id);
}

PutAssetResult PhotosUploader::parsePutAssetEntry(const QJsonObject &entry)
{
    PutAssetResult r;
    r.uploadJobId = entry.value("uploadJobId"_L1).toString();
    r.masterRecordName = entry.value("cplMaster"_L1).toString();
    r.assetRecordName = entry.value("cplAsset"_L1).toString();
    const QJsonObject resp = entry.value("response"_L1).toObject();
    r.status = resp.value("status"_L1).toInt();
    r.retryable = resp.value("isRetryable"_L1).toBool();
    r.errorMessage = resp.value("errorMessage"_L1).toString().left(200);
    return r;
}

} // namespace icloud
