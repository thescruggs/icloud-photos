// SPDX-License-Identifier: GPL-3.0-or-later
#include "fakeicloud.h"

#include "fakemedia.h"
#include "fakephotos.h"

#include <sync/downloader.h>

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <QThreadPool>
#include <QTimeZone>

#include <map>

using namespace Qt::StringLiterals;

namespace fakecloud
{
namespace
{

const QString kSharedZone = u"SharedSync-6F2D1C55-FAKE"_s;

class EnvTransport : public icloud::Transport
{
public:
    EnvTransport(Environment *env, std::function<HttpResponse(const HttpRequest &)> handler)
        : m_env(env)
        , m_handler(std::move(handler))
    {
    }

    void send(const HttpRequest &request, Callback callback) override
    {
        HttpResponse response;
        if (!m_env || m_env->isOffline()) {
            response.networkError = true;
            response.errorString = u"the network is unreachable (fake)"_s;
        } else {
            response = m_handler(request);
        }
        QTimer::singleShot(m_env ? m_env->latency() : 0, this, [callback, response]() {
            callback(response);
        });
    }

private:
    QPointer<Environment> m_env;
    std::function<HttpResponse(const HttpRequest &)> m_handler;
};

/// Uploads go to the Environment's FakeUploadTransport of the current account
/// (so tests can hold and release transfers); refused while offline.
class EnvUploadTransport : public icloud::UploadTransport
{
public:
    explicit EnvUploadTransport(Environment *env)
        : m_env(env)
    {
    }
    icloud::UploadJob *post(const QUrl &url, const QString &path, qint64 size) override
    {
        if (!m_env || m_env->isOffline()) {
            auto *job = new fake::FakeUploadJob;
            QPointer<fake::FakeUploadJob> guard(job);
            QTimer::singleShot(0, job, [guard]() {
                if (guard && !guard->aborted) {
                    Q_EMIT guard->finished(0, {}, u"the network is unreachable (fake)"_s);
                }
            });
            return job;
        }
        return m_env->uploadTransport().post(url, path, size);
    }

private:
    QPointer<Environment> m_env;
};

class EnvJob : public sync::DownloadJob
{
public:
    using sync::DownloadJob::DownloadJob;
    void abort() override
    {
        aborted = true;
    }
    bool aborted = false;
};

/// What the fake CDN knows about a requested checksum ("C<what>-<master>").
/// Looked up on the GUI thread (it reads the server's photo list).
struct BodySpec {
    QString checksum;
    QString what;
    QString master;
    int number = -1;
    int kind = fake::PhotoSpec::Photo;
    qint64 size = 1000; ///< declared size of the rendition; -1 = generated JPEG thumbnail
};

BodySpec bodySpecFor(Environment *env, const QString &checksum)
{
    BodySpec b;
    b.checksum = checksum;
    b.what = checksum.section(u'-', 0, 0).mid(1);
    b.master = checksum.section(u'-', 1);
    b.number = FakeMedia::assetNumber(b.master);
    if (b.what == "thumb"_L1 || b.what == "editthumb"_L1 || b.what == "med"_L1) {
        b.size = -1;
        return b;
    }
    if (!env) {
        return b;
    }
    for (const auto &z : std::as_const(env->server().zones)) {
        for (const auto &p : z.photos) {
            if (p.masterName() != b.master) {
                continue;
            }
            b.kind = p.kind;
            if (b.what == "orig"_L1 || b.what == "large"_L1) {
                b.size = p.originalSize;
            } else if (b.what == "live"_L1) {
                b.size = p.liveSize;
            } else if (b.what == "edit"_L1) {
                b.size = 2222222;
            } else if (b.what == "editvid"_L1) {
                b.size = 777777;
            } else if (b.what == "vsmall"_L1) {
                b.size = 503598;
            } else if (b.what == "vmed"_L1) {
                b.size = 1807733;
            }
            return b;
        }
    }
    return b;
}

/// The bytes of a rendition: real media where the fake has it (see
/// FakeMedia), padded to the declared size; filler bytes otherwise. Any thread.
QByteArray makeBody(const BodySpec &b)
{
    if (b.what == "thumb"_L1 || b.what == "editthumb"_L1) {
        return thumbnailJpeg(b.checksum);
    }
    if (b.what == "med"_L1) {
        return FakeMedia::mediumJpeg(b.master, b.number);
    }
    if (b.what == "large"_L1) {
        // A shared album copy (resJPEGLarge): a real JPEG padded to the declared size.
        const QByteArray jpeg = FakeMedia::mediumJpeg(b.master, b.number);
        return jpeg.size() > b.size ? jpeg : FakeMedia::padTo(jpeg, b.size, false);
    }
    QByteArray data;
    bool isoBmff = true;
    if (b.what == "orig"_L1) {
        if (b.kind == fake::PhotoSpec::Video) {
            data = FakeMedia::body(FakeMedia::Kind::VideoOriginal);
        } else {
            data = FakeMedia::body(FakeMedia::isLargeOriginal(b.number) ? FakeMedia::Kind::LargeHeic : FakeMedia::Kind::OriginalHeic);
        }
    } else if (b.what == "live"_L1) {
        data = FakeMedia::body(FakeMedia::Kind::LiveVideo);
    } else if (b.what == "edit"_L1) {
        data = FakeMedia::body(FakeMedia::Kind::EditedJpeg);
        isoBmff = false;
    } else if (b.what == "editvid"_L1 || b.what == "vsmall"_L1 || b.what == "vmed"_L1) {
        data = FakeMedia::body(FakeMedia::Kind::VideoStream);
    }
    if (data.isEmpty() || data.size() > b.size) {
        if (!data.isEmpty()) {
            qWarning("fake CDN: generated %s is larger than its declared size", qPrintable(b.checksum));
        }
        return QByteArray(std::max<qint64>(0, b.size), 'x');
    }
    return FakeMedia::padTo(data, b.size, isoBmff);
}

class EnvDownloader : public sync::Downloader
{
public:
    explicit EnvDownloader(Environment *env)
        : m_env(env)
    {
    }

    sync::DownloadJob *get(const QUrl &url, QIODevice *sink) override
    {
        auto *job = new EnvJob;
        if (!m_env || m_env->isOffline()) {
            QTimer::singleShot(0, job, [job]() {
                if (!job->aborted) {
                    Q_EMIT job->finished(0, u"the network is unreachable (fake)"_s);
                }
            });
            return job;
        }
        m_env->countDownload();
        const int delay = m_env->downloadDelay();
        if (!m_env->isUrlValid(url)) {
            QTimer::singleShot(delay, job, [job]() {
                if (!job->aborted) {
                    Q_EMIT job->finished(410, u"HTTP 410 Gone (fake: the URL expired)"_s);
                }
            });
            return job;
        }
        // https://cvws.icloud-content.com/B/<checksum>/${f}?…
        const BodySpec spec = bodySpecFor(m_env, url.path(QUrl::FullyDecoded).section(u'/', 2, 2));
        const qint64 rate = m_env->downloadRate();
        QPointer<EnvJob> guard(job);
        QThreadPool::globalInstance()->start([guard, spec, delay, sink, rate]() {
            const QByteArray body = makeBody(spec);
            if (!guard) {
                return;
            }
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, body, sink, delay, rate]() {
                    QTimer::singleShot(delay, guard.data(), [guard, body, sink, rate]() {
                        if (!guard || guard->aborted) {
                            return;
                        }
                        if (rate <= 0) {
                            sink->write(body);
                            Q_EMIT guard->progress(body.size(), body.size());
                            Q_EMIT guard->finished(200, {});
                            return;
                        }
                        // Throttled: 10 chunks a second at the configured rate.
                        const qint64 chunk = std::max<qint64>(1024, rate / 10);
                        auto *timer = new QTimer(guard.data());
                        timer->setInterval(100);
                        auto offset = std::make_shared<qint64>(0);
                        QObject::connect(timer, &QTimer::timeout, guard.data(), [guard, body, sink, chunk, offset, timer]() {
                            if (!guard || guard->aborted) {
                                timer->stop();
                                return;
                            }
                            const qint64 n = std::min<qint64>(chunk, body.size() - *offset);
                            sink->write(body.constData() + *offset, n);
                            *offset += n;
                            Q_EMIT guard->progress(*offset, body.size());
                            if (*offset >= body.size()) {
                                timer->stop();
                                Q_EMIT guard->finished(200, {});
                            }
                        });
                        timer->start();
                    });
                },
                Qt::QueuedConnection);
        });
        return job;
    }

private:
    QPointer<Environment> m_env;
};

/// The fake CDN over plain HTTP on 127.0.0.1, for players that need a URL
/// (QMediaPlayer). GET and HEAD with byte ranges; expired URLs get 410.
class StreamServer : public QObject
{
public:
    explicit StreamServer(Environment *env)
        : QObject(env)
        , m_env(env)
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                serve(socket);
            }
        });
        if (!m_server.listen(QHostAddress::LocalHost, 0)) {
            qWarning("fake CDN: cannot listen on 127.0.0.1: %s", qPrintable(m_server.errorString()));
        }
    }

    quint16 port() const
    {
        return m_server.serverPort();
    }
    int requests = 0;
    int refused = 0;

private:
    void serve(QTcpSocket *socket)
    {
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        auto buffer = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer]() {
            buffer->append(socket->readAll());
            const qsizetype end = buffer->indexOf("\r\n\r\n");
            if (end < 0) {
                if (buffer->size() > 65536) {
                    socket->abort();
                }
                return;
            }
            const QByteArray head = buffer->left(end);
            buffer->clear();
            disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
            answer(socket, head);
        });
    }

    static void reply(QTcpSocket *socket, const QByteArray &status, const QList<QByteArray> &headers, const QByteArray &body, bool head)
    {
        QByteArray out = "HTTP/1.1 " + status + "\r\n";
        for (const QByteArray &h : headers) {
            out += h + "\r\n";
        }
        out += "Connection: close\r\n\r\n";
        socket->write(out);
        if (!head) {
            socket->write(body);
        }
        socket->disconnectFromHost();
    }

    void answer(QTcpSocket *socket, const QByteArray &head)
    {
        ++requests;
        const QList<QByteArray> lines = head.split('\n');
        const QList<QByteArray> request = lines.value(0).trimmed().split(' ');
        const QByteArray method = request.value(0);
        const QUrl url = QUrl(QString::fromLatin1(request.value(1)));
        qint64 from = -1;
        qint64 to = -1;
        for (const QByteArray &line : lines) {
            const QByteArray l = line.trimmed();
            if (l.toLower().startsWith("range: bytes=")) {
                const QByteArray range = l.mid(13);
                const QList<QByteArray> ends = range.split('-');
                from = ends.value(0).toLongLong();
                const QByteArray last = ends.value(1);
                to = last.isEmpty() ? -1 : last.toLongLong();
            }
        }
        const bool isHead = method == "HEAD";
        if (method != "GET" && !isHead) {
            reply(socket, "405 Method Not Allowed", {"Content-Length: 0"}, {}, true);
            return;
        }
        if (!m_env || m_env->isOffline()) {
            socket->abort();
            return;
        }
        if (!m_env->isUrlValid(url)) {
            ++refused;
            reply(socket, "410 Gone", {"Content-Length: 0"}, {}, true);
            return;
        }
        const BodySpec spec = bodySpecFor(m_env, url.path(QUrl::FullyDecoded).section(u'/', 2, 2));
        QPointer<QTcpSocket> guard(socket);
        QThreadPool::globalInstance()->start([guard, spec, from, to, isHead]() {
            const QByteArray body = makeBody(spec);
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, body, from, to, isHead]() {
                    if (!guard) {
                        return;
                    }
                    const QByteArray type = spec_type(body);
                    const qint64 total = body.size();
                    if (from >= 0) {
                        const qint64 last = (to < 0 || to >= total) ? total - 1 : to;
                        if (from >= total || last < from) {
                            reply(guard, "416 Range Not Satisfiable", {"Content-Range: bytes */" + QByteArray::number(total), "Content-Length: 0"}, {}, true);
                            return;
                        }
                        const QByteArray part = body.mid(from, last - from + 1);
                        reply(guard,
                              "206 Partial Content",
                              {"Content-Type: " + type,
                               "Accept-Ranges: bytes",
                               "Content-Range: bytes " + QByteArray::number(from) + '-' + QByteArray::number(last) + '/' + QByteArray::number(total),
                               "Content-Length: " + QByteArray::number(part.size())},
                              part,
                              isHead);
                        return;
                    }
                    reply(guard, "200 OK", {"Content-Type: " + type, "Accept-Ranges: bytes", "Content-Length: " + QByteArray::number(total)}, body, isHead);
                },
                Qt::QueuedConnection);
        });
    }

    static QByteArray spec_type(const QByteArray &body)
    {
        if (body.startsWith("\xFF\xD8")) {
            return "image/jpeg";
        }
        if (body.mid(4, 8) == "ftypheic" || body.mid(4, 8) == "ftypmif1") {
            return "image/heic";
        }
        return "video/quicktime";
    }

    QPointer<Environment> m_env;
    QTcpServer m_server;
};

} // namespace

QByteArray thumbnailJpeg(const QString &checksum, int width, int height)
{
    const QByteArray digest = QCryptographicHash::hash(checksum.section(u'-', 1).toUtf8(), QCryptographicHash::Sha1);
    const bool edited = checksum.startsWith("Cedit"_L1);
    auto byte = [&digest](int i) {
        return int(quint8(digest.at(i % digest.size())));
    };
    QImage image(width, height, QImage::Format_RGB32);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    // A "landscape": sky and ground in the asset's own hues.
    const int hue = byte(0) * 360 / 256;
    QLinearGradient sky(0, 0, 0, height);
    sky.setColorAt(0, QColor::fromHsv(hue, 90 + byte(1) % 80, 230));
    sky.setColorAt(1, QColor::fromHsv((hue + 40) % 360, 120, 160));
    p.fillRect(image.rect(), sky);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor::fromHsv((hue + 180) % 360, 140, 200, 220));
    const int r = 20 + byte(2) % 40;
    p.drawEllipse(QPoint(byte(3) * width / 256, 20 + byte(4) * height / 512), r, r);
    QPainterPath hills;
    hills.moveTo(0, height);
    for (int x = 0; x <= width; x += width / 6) {
        hills.lineTo(x, height * 2 / 3 - (byte(5 + x) % 40));
    }
    hills.lineTo(width, height);
    p.setBrush(QColor::fromHsv((hue + 90) % 360, 160, 110));
    p.drawPath(hills);
    if (edited) {
        // Edited renditions look different, so the grid shows which one it got.
        p.setBrush(QColor(255, 255, 255, 60));
        p.drawRect(image.rect());
        p.setPen(QPen(QColor(255, 200, 0), 6));
        p.setBrush(Qt::NoBrush);
        p.drawRect(image.rect().adjusted(3, 3, -3, -3));
    }
    p.end();
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", 80);
    return out;
}

struct Environment::Private {
    std::unique_ptr<FakeApple> apple = std::make_unique<FakeApple>();
    std::map<QString, std::unique_ptr<fake::PhotosServer>> servers; // dsid -> container
    bool offline = false;
    int latency = 0;
    int downloadDelay = 0;
    int downloads = 0;
    qint64 downloadRate = 0;
    qint64 validFrom = 0; ///< URLs whose "e=" is below this are refused (expired)
    int expiries = 0;
    StreamServer *stream = nullptr;
    std::map<QString, std::unique_ptr<fake::FakeUploadTransport>> uploads; // dsid -> byte uploads
    int uploadStepMs = 0;

    fake::PhotosServer &server()
    {
        auto &s = servers[apple->dsid];
        if (!s) {
            s = std::make_unique<fake::PhotosServer>();
        }
        return *s;
    }
};

Environment::Environment(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->apple->code = u"424242"_s;
}

Environment::~Environment() = default;

void Environment::setAccount(const QString &appleId, const QString &dsid)
{
    d->apple->account = appleId;
    d->apple->dsid = dsid;
    // Another person's tokens.
    const QByteArray tag = QCryptographicHash::hash(dsid.toUtf8(), QCryptographicHash::Sha1).toHex().left(8);
    d->apple->sessionToken = u"SESSION-TOKEN-"_s + QString::fromLatin1(tag);
    d->apple->trustToken = u"HSARMTKN-TRUST-"_s + QString::fromLatin1(tag);
    d->apple->webAuthToken = "\"v=2:t=WEBAUTH-" + tag + "\"";
    d->apple->trusted = false;
}

QString Environment::appleId() const
{
    return d->apple->account;
}

QString Environment::dsid() const
{
    return d->apple->dsid;
}

fake::PhotoSpec Environment::photo(int i, const LibrarySpec &spec)
{
    fake::PhotoSpec s;
    s.asset = u"%1-%2"_s.arg(spec.prefix).arg(i, 6, 10, QLatin1Char('0'));
    QRandomGenerator rng(spec.seed * 7919u + quint32(i));
    // Newest first by index: ~4 items a day going back from mid-December 2026.
    const qint64 newest = QDateTime(QDate(2026, 12, 20), QTime(17, 30), QTimeZone::UTC).toMSecsSinceEpoch();
    s.assetDateMs = newest - qint64(i) * 6 * 3600 * 1000 - qint64(rng.bounded(5 * 3600)) * 1000;
    s.addedDateMs = s.assetDateMs + 60000;
    s.filename = u"IMG_%1.HEIC"_s.arg(i % 10000, 4, 10, QLatin1Char('0'));
    if (i % 13 == 5) {
        s.kind = fake::PhotoSpec::Video;
        s.durationMs = 3000 + qint64(rng.bounded(90000));
        s.filename = u"IMG_%1.MOV"_s.arg(i % 10000, 4, 10, QLatin1Char('0'));
    } else if (i % 7 == 3) {
        s.kind = fake::PhotoSpec::Live;
    }
    s.screenshot = s.kind == fake::PhotoSpec::Photo && i % 29 == 11;
    s.favorite = i % 17 == 2;
    s.hidden = i % 211 == 100;
    s.deleted = i % 251 == 120;
    s.edited = i % 23 == 4;
    s.originalSize = 1500000 + qint64(rng.bounded(3000000));
    return s;
}

void Environment::populate(const LibrarySpec &spec)
{
    fake::PhotosServer &srv = d->server();
    // The scripted server ranks every ...ByAssetDate list newest first (rank 0),
    // like iCloud, so a first index fills the grid from the newest photos down.
    // Insertion order does not matter for the ranks.
    for (int i = spec.assets - 1; i >= 0; --i) {
        srv.addPhoto(photo(i, spec), false);
    }
    if (spec.sharedLibraryAssets > 0) {
        srv.zone(kSharedZone).shared = true;
        LibrarySpec shared = spec;
        shared.prefix = spec.prefix + u"S"_s;
        for (int i = spec.sharedLibraryAssets - 1; i >= 0; --i) {
            fake::PhotoSpec s = photo(i * 3 + 1, shared);
            s.zone = kSharedZone;
            srv.addPhoto(s, false);
        }
    }
    // CloudKit shared albums: SharedCollection zones of the shared database, each
    // with a share record title. Their photos come as copies (no resOriginal).
    static const QStringList titles{u"Cousins' Wedding"_s, u"Hiking Club"_s, u"Grandma's 90th"_s, u"Book Club"_s};
    for (int n = 0; n < spec.sharedAlbums; ++n) {
        const QString zoneName = u"SharedCollection-5A1B%1C3D-FAKE"_s.arg(n, 2, 10, QLatin1Char('0'));
        auto &zone = srv.zone(zoneName);
        zone.shared = true;
        zone.shareTitle = n < titles.size() ? titles.at(n) : u"Shared Album %1"_s.arg(n + 1);
        LibrarySpec album = spec;
        album.prefix = spec.prefix + u"SA"_s + QString::number(n);
        for (int i = spec.sharedAlbumAssets - 1; i >= 0; --i) {
            fake::PhotoSpec s = photo(i * 5 + n, album);
            s.zone = zoneName;
            s.hidden = false;
            s.deleted = false;
            s.edited = false;
            s.favorite = false;
            s.noOriginal = s.kind != fake::PhotoSpec::Video;
            srv.addPhoto(s, false);
        }
    }
    srv.sharedDatabaseStatus = spec.sharedUnavailable ? 503 : 0;
    if (spec.albums && spec.assets > 0) {
        srv.addAlbum(fake::albumRecord(u"%1-FOLDER-TRIPS"_s.arg(spec.prefix), u"Trips"_s, 3));
        srv.addAlbum(fake::albumRecord(u"%1-ALBUM-ROME"_s.arg(spec.prefix), u"Rome"_s, 0, u"%1-FOLDER-TRIPS"_s.arg(spec.prefix), 1));
        srv.addAlbum(fake::albumRecord(u"%1-ALBUM-LISBON"_s.arg(spec.prefix), u"Lisbon"_s, 0, u"%1-FOLDER-TRIPS"_s.arg(spec.prefix), 2));
        srv.addAlbum(fake::albumRecord(u"%1-ALBUM-FAMILY"_s.arg(spec.prefix), u"Family"_s, 0, {}, 3));
        for (int i = 0; i < spec.assets; ++i) {
            const fake::PhotoSpec s = photo(i, spec);
            if (s.deleted) {
                continue;
            }
            if (i % 31 == 0) {
                srv.addRelation(s.asset, u"%1-ALBUM-ROME"_s.arg(spec.prefix), i);
            } else if (i % 37 == 0) {
                srv.addRelation(s.asset, u"%1-ALBUM-LISBON"_s.arg(spec.prefix), i);
            } else if (i % 11 == 0) {
                srv.addRelation(s.asset, u"%1-ALBUM-FAMILY"_s.arg(spec.prefix), i);
            }
        }
    }
}

FakeApple &Environment::apple()
{
    return *d->apple;
}

fake::PhotosServer &Environment::server()
{
    return d->server();
}

QString Environment::password() const
{
    return QString::fromLatin1(d->apple->password);
}

QString Environment::code() const
{
    return d->apple->code;
}

icloud::Transport *Environment::createTransport()
{
    return new EnvTransport(this, [this](const HttpRequest &r) {
        if (r.url.host() == "p42-ckdatabasews.icloud.com"_L1) {
            return d->server().handlePhotos(r);
        }
        if (r.url.host() == "p42-uploadphotos.icloud.com"_L1) {
            return d->server().handleUpload(r);
        }
        if (r.url.host() == "p42-sharedstreams.icloud.com"_L1) {
            return d->server().handleSharedStreams(r, d->apple->dsid);
        }
        return d->apple->handle(r);
    });
}

std::unique_ptr<icloud::UploadTransport> Environment::createUploadTransport()
{
    return std::make_unique<EnvUploadTransport>(this);
}

fake::FakeUploadTransport &Environment::uploadTransport()
{
    auto &t = d->uploads[d->apple->dsid];
    if (!t) {
        t = std::make_unique<fake::FakeUploadTransport>(&d->server());
        t->stepMs = d->uploadStepMs;
    }
    return *t;
}

void Environment::setUploadStepDelay(int milliseconds)
{
    d->uploadStepMs = milliseconds;
    for (auto &[dsid, t] : d->uploads) {
        t->stepMs = milliseconds;
    }
}

std::unique_ptr<sync::Downloader> Environment::createDownloader()
{
    return std::make_unique<EnvDownloader>(this);
}

icloud::SessionData Environment::savedSession() const
{
    icloud::SessionData data;
    data.accountName = d->apple->account;
    data.dsid = d->apple->dsid;
    data.trustToken = d->apple->trustToken;
    QNetworkCookie c("X-APPLE-WEBAUTH-TOKEN", d->apple->webAuthToken);
    c.setDomain(u".icloud.com"_s);
    c.setPath(u"/"_s);
    data.cookies = {c};
    return data;
}

void Environment::setOffline(bool offline)
{
    d->offline = offline;
}

bool Environment::isOffline() const
{
    return d->offline;
}

void Environment::setLatency(int milliseconds)
{
    d->latency = milliseconds;
}

int Environment::latency() const
{
    return d->latency;
}

void Environment::setDownloadDelay(int milliseconds)
{
    d->downloadDelay = milliseconds;
}

int Environment::downloadDelay() const
{
    return d->downloadDelay;
}

int Environment::downloadCount() const
{
    return d->downloads;
}

void Environment::countDownload()
{
    ++d->downloads;
}

void Environment::setDownloadRate(qint64 bytesPerSecond)
{
    d->downloadRate = bytesPerSecond;
}

qint64 Environment::downloadRate() const
{
    return d->downloadRate;
}

void Environment::expireUrls()
{
    ++d->expiries;
    const qint64 expiry = 4102444800LL + qint64(d->expiries) * 1000;
    for (auto &z : d->server().zones) {
        for (auto &p : z.photos) {
            p.urlExpiry = expiry;
        }
    }
    d->validFrom = expiry;
}

bool Environment::isUrlValid(const QUrl &url) const
{
    if (d->validFrom <= 0) {
        return true;
    }
    bool ok = false;
    const qint64 e = QUrlQuery(url).queryItemValue(u"e"_s).toLongLong(&ok);
    return ok && e >= d->validFrom;
}

QUrl Environment::streamUrl(const QUrl &cdnUrl)
{
    if (!d->stream) {
        d->stream = new StreamServer(this);
    }
    if (cdnUrl.host() != "cvws.icloud-content.com"_L1) {
        return {};
    }
    QUrl local = cdnUrl;
    local.setScheme(u"http"_s);
    local.setHost(u"127.0.0.1"_s);
    local.setPort(d->stream->port());
    return local;
}

int Environment::streamRequests() const
{
    return d->stream ? d->stream->requests : 0;
}

int Environment::streamRefusals() const
{
    return d->stream ? d->stream->refused : 0;
}

QStringList Environment::failures() const
{
    QStringList out = d->apple->failures;
    for (const auto &[dsid, server] : d->servers) {
        out += server->failures;
    }
    return out;
}

} // namespace fakecloud
