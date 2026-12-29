// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/uploader.h>

#include <sync/mapper.h>
#include <sync/mutator.h>

#include "storeworker_p.h"

#include <icloud/photosclient.h>
#include <icloud/photosuploader.h>
#include <icloud/photoswrite.h>
#include <store/library.h>

#include <QFileInfo>
#include <QLoggingCategory>
#include <QPointer>
#include <QTimer>

#include <deque>

using namespace Qt::StringLiterals;
using icloud::PhotosError;
using icloud::PhotosResult;

Q_LOGGING_CATEGORY(lcUploader, "nimbus.sync.uploader")

namespace sync
{

struct Uploader::Private {
    Uploader *q = nullptr;
    icloud::PhotosClient *client = nullptr;
    std::shared_ptr<store::Library> library;
    QPointer<Mutator> mutator;
    std::unique_ptr<Mutator> ownMutator;
    std::unique_ptr<icloud::PhotosUploader> uploader;
    detail::StoreWorker worker{u"nimbus-upload-store"_s};
    int indexTimeoutMs = 60000;
    int pollMs = 2000;
    quint64 nextId = 0;

    struct Batch {
        quint64 id = 0;
        QStringList paths;
        qint64 albumId = 0;
        int index = 0;
        qint64 total = 0;
        qint64 done = 0; // bytes of finished files
        bool cancelled = false;
        quint64 currentUpload = 0;
        icloud::ZoneId zone;
        QList<FileResult> results;
    };
    using BatchPtr = std::shared_ptr<Batch>;
    std::deque<BatchPtr> batches; // front is running
    bool running = false;

    Mutator *albumMutator()
    {
        if (mutator) {
            return mutator;
        }
        if (!ownMutator) {
            ownMutator = std::make_unique<Mutator>(client, library);
            QObject::connect(ownMutator.get(), &Mutator::albumsChanged, q, &Uploader::albumsChanged);
        }
        return ownMutator.get();
    }

    void start()
    {
        if (running || batches.empty()) {
            return;
        }
        running = true;
        const BatchPtr b = batches.front();
        // The personal library's zone id (owner, database) from the store.
        worker.run<std::optional<store::Zone>>(
            q,
            [lib = library]() {
                return lib->zone(u"PrimarySync"_s);
            },
            [this, b](const std::optional<store::Zone> &z) {
                b->zone = icloud::ZoneId::primary();
                if (z) {
                    b->zone.ownerRecordName = z->owner;
                    b->zone.database = z->scope == store::ZoneScope::Shared ? icloud::PhotosDatabase::Shared : icloud::PhotosDatabase::Private;
                } else {
                    b->zone = client->zoneId(u"PrimarySync"_s);
                }
                nextFile(b);
            });
    }

    void nextFile(const BatchPtr &b)
    {
        if (b->index >= b->paths.size()) {
            batches.pop_front();
            running = false;
            Q_EMIT q->finished(b->id, b->results);
            if (batches.empty()) {
                Q_EMIT q->busyChanged(false);
            } else {
                start();
            }
            return;
        }
        const QString path = b->paths.at(b->index);
        if (b->cancelled) {
            FileResult r;
            r.path = path;
            r.error = PhotosError::make(PhotosError::Kind::Cancelled, u"cancelled"_s);
            r.message = u"Cancelled."_s;
            fileDone(b, r);
            return;
        }
        const qint64 size = QFileInfo(path).size();
        b->currentUpload = uploader->upload(
            path,
            b->zone,
            q,
            [this, b, path, size](const icloud::UploadResult &u) {
                b->currentUpload = 0;
                FileResult r;
                r.path = path;
                r.duplicate = u.duplicate;
                r.assetRecordName = u.registration.assetRecordName;
                if (u.error.isError()) {
                    r.error = u.error;
                    r.message = describe(u.error);
                    fileDone(b, r);
                    return;
                }
                r.ok = true;
                b->done += size;
                hydrate(b, r, u.registration.assetRecordName, u.registration.masterRecordName, pollMs, indexTimeoutMs);
            },
            [this, b, size](qint64 sent, qint64) {
                Q_EMIT q->progress(b->id, b->index, int(b->paths.size()), sent, size, b->done + sent, b->total);
            });
    }

    static QString describe(const PhotosError &e)
    {
        switch (e.kind) {
        case PhotosError::Kind::InvalidInput:
        case PhotosError::Kind::Unsupported:
            return e.message;
        case PhotosError::Kind::Cancelled:
            return u"Cancelled."_s;
        case PhotosError::Kind::OutcomeUnknown:
            return u"iCloud did not answer; the photo may or may not have been added."_s;
        case PhotosError::Kind::SessionExpired:
            return u"The iCloud session expired. Sign in again."_s;
        case PhotosError::Kind::Network:
            return u"iCloud cannot be reached."_s;
        default:
            return u"iCloud refused the upload ("_s + e.toString() + u")."_s;
        }
    }

    /// Poll records/lookup until the asset and its master are queryable, then store them.
    void hydrate(const BatchPtr &b, FileResult r, const QString &asset, const QString &master, int delay, int remaining)
    {
        if (asset.isEmpty() || master.isEmpty()) {
            r.message = u"Uploaded; it will appear after the next sync."_s;
            fileDone(b, r);
            return;
        }
        client->lookup(b->zone, {master, asset}, q, [this, b, r, asset, master, delay, remaining](const PhotosResult<icloud::LookupResult> &lr) mutable {
            if (lr.ok()) {
                for (const auto &p : lr.value.photos) {
                    if (p.hasAsset && p.hasMaster && p.assetRecordName == asset) {
                        storeAsset(b, r, p);
                        return;
                    }
                }
            } else if (lr.error.kind == PhotosError::Kind::SessionExpired) {
                r.message = u"Uploaded; it will appear after the next sync."_s;
                fileDone(b, r);
                return;
            }
            if (remaining <= 0) {
                r.message = u"Uploaded; iCloud is still processing it. It will appear after the next sync."_s;
                fileDone(b, r);
                return;
            }
            const int wait = qMin(delay, remaining);
            QTimer::singleShot(wait, q, [this, b, r, asset, master, delay, remaining, wait]() {
                hydrate(b, r, asset, master, qMin(delay * 2, pollMs * 4), remaining - wait);
            });
        });
    }

    void storeAsset(const BatchPtr &b, FileResult r, const icloud::PhotoRecord &p)
    {
        const store::Asset a = Mapper::toAsset(p);
        worker.run<qint64>(
            q,
            [lib = library, a]() -> qint64 {
                if (!lib->upsertAssets({a}).ok) {
                    return 0;
                }
                return lib->assetId(a.zone, a.recordName);
            },
            [this, b, r, zone = a.zone](qint64 id) mutable {
                r.assetId = id;
                if (id > 0) {
                    Q_EMIT q->assetsChanged(zone);
                }
                if (b->albumId <= 0) {
                    fileDone(b, r);
                    return;
                }
                if (id <= 0) {
                    r.message = u"Uploaded, but not added to the album: the photo is not in the library yet."_s;
                    fileDone(b, r);
                    return;
                }
                addToAlbum(b, r);
            });
    }

    void addToAlbum(const BatchPtr &b, FileResult r)
    {
        Mutator *m = albumMutator();
        const quint64 op = m->addToAlbum(b->albumId, {r.assetId});
        auto conn = std::make_shared<QMetaObject::Connection>();
        *conn = QObject::connect(m, &Mutator::finished, q, [this, b, r, op, conn](const Mutator::Result &res) mutable {
            if (res.id != op) {
                return;
            }
            QObject::disconnect(*conn);
            r.addedToAlbum = res.ok;
            if (!res.ok) {
                r.message = u"Uploaded, but not added to the album: "_s + res.message;
            }
            fileDone(b, r);
        });
    }

    void fileDone(const BatchPtr &b, const FileResult &r)
    {
        b->results.append(r);
        ++b->index;
        Q_EMIT q->fileFinished(b->id, r);
        nextFile(b);
    }
};

Uploader::Uploader(icloud::PhotosClient *client, std::shared_ptr<store::Library> library, Mutator *mutator, std::unique_ptr<icloud::UploadTransport> transport, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    qRegisterMetaType<sync::Uploader::FileResult>();
    qRegisterMetaType<QList<sync::Uploader::FileResult>>();
    d->q = this;
    d->client = client;
    d->library = std::move(library);
    d->mutator = mutator;
    d->uploader = std::make_unique<icloud::PhotosUploader>(client ? client->session() : nullptr, std::move(transport));
}

Uploader::~Uploader() = default;

Uploader::Capability Uploader::capability() const
{
    Capability c;
    c.maxFileSize = d->uploader->maxFileSize();
    c.available = d->uploader->isAvailable();
    if (!c.available) {
        c.reason = u"This iCloud session offers no photo upload service."_s;
    }
    return c;
}

QString Uploader::checkFile(const QString &path) const
{
    return d->uploader->checkFile(path);
}

void Uploader::setMaxFileSize(qint64 bytes)
{
    d->uploader->setMaxFileSize(bytes);
}

void Uploader::setIndexTimeout(int ms)
{
    d->indexTimeoutMs = qMax(0, ms);
}

void Uploader::setPollInterval(int ms)
{
    d->pollMs = qMax(1, ms);
}

bool Uploader::isBusy() const
{
    return !d->batches.empty();
}

quint64 Uploader::upload(const QStringList &paths, qint64 albumId)
{
    auto b = std::make_shared<Private::Batch>();
    b->id = ++d->nextId;
    b->paths = paths;
    b->albumId = albumId;
    for (const QString &p : paths) {
        b->total += QFileInfo(p).size();
    }
    const bool wasBusy = isBusy();
    d->batches.push_back(b);
    if (!wasBusy) {
        Q_EMIT busyChanged(true);
    }
    QTimer::singleShot(0, this, [this]() {
        d->start();
    });
    return b->id;
}

void Uploader::cancel(quint64 batchId)
{
    for (const auto &b : d->batches) {
        if (b->id != batchId) {
            continue;
        }
        b->cancelled = true;
        if (b->currentUpload) {
            d->uploader->cancel(b->currentUpload);
        }
    }
}

} // namespace sync
