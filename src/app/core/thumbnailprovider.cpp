// SPDX-License-Identifier: GPL-3.0-or-later
#include "thumbnailprovider.h"

#include "thumbnailsource.h"

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QMutex>
#include <QQuickTextureFactory>

#include <atomic>
#include <cmath>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcThumbs, "nimbus.app.thumbnails", QtWarningMsg)

class ThumbnailResponse;

/// One QML image request. Shared between the reader thread (the response),
/// the broker (GUI thread) and a decode worker.
struct ThumbnailJob {
    qint64 assetId = 0;
    store::ResourceKind kind = store::ResourceKind::Thumbnail;
    QSize requested;
    std::atomic<bool> cancelled{false};
    QMutex mutex;
    ThumbnailResponse *response = nullptr; // guarded by mutex; null once the response is gone
};

class ThumbnailResponse : public QQuickImageResponse
{
public:
    ThumbnailResponse(std::shared_ptr<ThumbnailJob> job, ThumbnailBroker *broker)
        : m_job(std::move(job))
        , m_broker(broker)
    {
        QMutexLocker lock(&m_job->mutex);
        m_job->response = this;
    }

    ~ThumbnailResponse() override
    {
        QMutexLocker lock(&m_job->mutex);
        m_job->response = nullptr;
    }

    QQuickTextureFactory *textureFactory() const override
    {
        return QQuickTextureFactory::textureFactoryForImage(m_image);
    }

    QString errorString() const override
    {
        return m_error;
    }

    void cancel() override
    {
        if (m_job->cancelled.exchange(true)) {
            return;
        }
        if (m_broker) {
            QMetaObject::invokeMethod(
                m_broker,
                [broker = m_broker, job = m_job]() {
                    broker->cancelJob(job);
                },
                Qt::QueuedConnection);
        }
        m_error = u"cancelled"_s;
        Q_EMIT finished();
    }

    /// Called with m_job->mutex held, from any thread.
    void deliver(const QImage &image, const QString &error)
    {
        m_image = image;
        m_error = error;
        Q_EMIT finished();
    }

    /// Finish without asking anyone (bad id), after the reader has connected.
    void failLater(const QString &error)
    {
        m_error = error;
        m_job->cancelled = true;
        QMetaObject::invokeMethod(this, &QQuickImageResponse::finished, Qt::QueuedConnection);
    }

private:
    std::shared_ptr<ThumbnailJob> m_job;
    ThumbnailBroker *m_broker;
    QImage m_image;
    QString m_error;
};

namespace
{
void deliver(const std::shared_ptr<ThumbnailJob> &job, const QImage &image, const QString &error)
{
    QMutexLocker lock(&job->mutex);
    if (job->response && !job->cancelled.exchange(true)) {
        job->response->deliver(image, error);
    }
}
} // namespace

// ---- broker -----------------------------------------------------------------

ThumbnailBroker::ThumbnailBroker(ThumbnailSource *source, QObject *parent)
    : QObject(parent)
{
    m_decodePool.setMaxThreadCount(std::max(2, QThread::idealThreadCount() / 2));
    m_decodePool.setObjectName(u"ThumbnailDecode"_s);
    setSource(source);
}

ThumbnailBroker::~ThumbnailBroker()
{
    m_decodePool.clear();
    m_decodePool.waitForDone();
    for (const auto &list : std::as_const(m_pending)) {
        for (const auto &job : list) {
            deliver(job, {}, u"shutting down"_s);
        }
    }
}

void ThumbnailBroker::setSource(ThumbnailSource *source)
{
    if (m_source) {
        disconnect(m_source, nullptr, this, nullptr);
    }
    m_source = source;
    if (m_source) {
        connect(m_source, &ThumbnailSource::ready, this, &ThumbnailBroker::onReady, Qt::QueuedConnection);
        connect(m_source, &ThumbnailSource::failed, this, &ThumbnailBroker::onFailed, Qt::QueuedConnection);
    }
    // Anything waiting on the old source will never be answered: fail it now
    // and let retryFailed() bring it back through the new source.
    const auto pending = std::exchange(m_pending, {});
    const QImage image = unavailableImage();
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        m_failed.insert(it.key().first);
        for (const auto &job : it.value()) {
            deliver(job, image, {});
        }
    }
}

int ThumbnailBroker::failedCount() const
{
    return int(m_failed.size());
}

void ThumbnailBroker::retryFailed()
{
    if (m_failed.isEmpty()) {
        return;
    }
    const QList<qint64> ids(m_failed.cbegin(), m_failed.cend());
    m_failed.clear();
    Q_EMIT thumbnailsInvalidated(ids);
}

int ThumbnailBroker::pendingCount() const
{
    int n = 0;
    for (const auto &list : m_pending) {
        n += int(list.size());
    }
    return n;
}

int ThumbnailBroker::sourceRequests() const
{
    return m_sourceRequests;
}

void ThumbnailBroker::submit(const std::shared_ptr<ThumbnailJob> &job)
{
    if (job->cancelled) {
        return;
    }
    if (!m_source) {
        deliver(job, {}, u"no thumbnail source"_s);
        return;
    }
    auto &list = m_pending[{job->assetId, int(job->kind)}];
    const bool first = list.isEmpty();
    list.append(job);
    if (first) {
        ++m_sourceRequests;
        m_source->request(job->assetId, job->kind);
    }
}

void ThumbnailBroker::cancelJob(const std::shared_ptr<ThumbnailJob> &job)
{
    const QPair<qint64, int> key{job->assetId, int(job->kind)};
    auto it = m_pending.find(key);
    if (it == m_pending.end()) {
        return;
    }
    it->removeAll(job);
    if (it->isEmpty()) {
        m_pending.erase(it);
        if (m_source) {
            m_source->cancel(job->assetId, job->kind);
        }
    }
}

void ThumbnailBroker::onReady(qint64 assetId, store::ResourceKind kind, const QString &path)
{
    m_failed.remove(assetId);
    QList<std::shared_ptr<ThumbnailJob>> jobs = m_pending.take({assetId, int(kind)});
    jobs.removeIf([](const auto &j) {
        return j->cancelled.load();
    });
    if (jobs.isEmpty()) {
        return;
    }
    // Open now: an open file survives the cache deleting it.
    auto file = std::make_shared<QFile>(path);
    if (!file->open(QIODevice::ReadOnly)) {
        for (const auto &job : std::as_const(jobs)) {
            deliver(job, {}, u"cannot open thumbnail file"_s);
        }
        return;
    }
    m_decodePool.start([file, jobs]() {
        const QByteArray data = file->readAll();
        file->close();
        for (const auto &job : jobs) {
            if (job->cancelled) {
                continue;
            }
            QString error;
            const QImage image = decode(data, job->requested, &error);
            deliver(job, image, error);
        }
    });
}

QImage ThumbnailBroker::unavailableImage()
{
    QImage image(1, 1, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    return image;
}

void ThumbnailBroker::onFailed(qint64 assetId, store::ResourceKind kind, const QString &reason)
{
    // Not an error for QML (which would log every missing thumbnail): a 1x1
    // transparent image, which the cell shows as "no thumbnail".
    qCDebug(lcThumbs) << "thumbnail unavailable" << assetId << int(kind) << reason;
    const QList<std::shared_ptr<ThumbnailJob>> jobs = m_pending.take({assetId, int(kind)});
    if (!jobs.isEmpty()) {
        m_failed.insert(assetId);
    }
    const QImage image = unavailableImage();
    for (const auto &job : jobs) {
        deliver(job, image, {});
    }
}

QImage ThumbnailBroker::decode(const QByteArray &data, const QSize &requested, QString *error)
{
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    QSize size = reader.size();
    if (reader.transformation().testFlag(QImageIOHandler::TransformationRotate90) && size.isValid()) {
        size.transpose(); // scaledSize applies before the rotation
    }
    if (size.isValid() && (requested.width() > 0 || requested.height() > 0)) {
        double scale = 1.0;
        if (requested.width() > 0 && requested.height() > 0) {
            scale = std::max(double(requested.width()) / size.width(), double(requested.height()) / size.height());
        } else if (requested.width() > 0) {
            scale = double(requested.width()) / size.width();
        } else {
            scale = double(requested.height()) / size.height();
        }
        if (scale < 1.0) {
            QSize scaled(std::max(1, int(std::ceil(size.width() * scale))), std::max(1, int(std::ceil(size.height() * scale))));
            if (reader.transformation().testFlag(QImageIOHandler::TransformationRotate90)) {
                scaled.transpose();
            }
            reader.setScaledSize(scaled);
        }
    }
    QImage image = reader.read();
    if (image.isNull() && error) {
        *error = reader.errorString();
        qCDebug(lcThumbs) << "decode failed:" << *error;
    }
    return image;
}

// ---- provider -----------------------------------------------------------------

ThumbnailImageProvider::ThumbnailImageProvider(ThumbnailBroker *broker)
    : m_broker(broker)
{
}

QQuickImageResponse *ThumbnailImageProvider::requestImageResponse(const QString &id, const QSize &requestedSize)
{
    auto job = std::make_shared<ThumbnailJob>();
    job->requested = requestedSize;
    auto *response = new ThumbnailResponse(job, m_broker);

    const QStringList parts = id.split(u'/');
    bool okId = false;
    bool okKind = false;
    if (parts.size() == 2 || parts.size() == 3) {
        job->assetId = parts[0].toLongLong(&okId);
        const int kind = parts[1].toInt(&okKind);
        okKind = okKind && kind >= 0 && kind <= int(store::LastResourceKind);
        job->kind = store::ResourceKind(kind);
    }
    if (!okId || !okKind || job->assetId <= 0) {
        response->failLater(u"bad thumbnail id"_s);
        return response;
    }
    QMetaObject::invokeMethod(
        m_broker,
        [broker = m_broker, job]() {
            broker->submit(job);
        },
        Qt::QueuedConnection);
    return response;
}
