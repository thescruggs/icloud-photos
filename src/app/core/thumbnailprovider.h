// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QHash>
#include <QSet>
#include <QPointer>
#include <QQuickAsyncImageProvider>
#include <QThreadPool>

#include <memory>

class ThumbnailSource;
struct ThumbnailJob;

/**
 * Lives on the GUI thread (the ThumbnailSource's thread). Collects the image
 * requests of QML, asks the source once per (asset, kind), opens the file as
 * soon as it is ready (so eviction cannot break the load) and decodes it on
 * a private pool at the requested size.
 *
 * QML caches every image by URL, including the empty one a failure
 * resolves to. So the broker remembers which assets failed, and
 * retryFailed() announces them with thumbnailsInvalidated(); PhotoModel then
 * gives those rows a new image URL (a revision), and visible cells ask again.
 * The app calls retryFailed() when a retry may help: the source changed, the
 * library was updated, the network came back.
 *
 * Must outlive the QML engine that uses the provider.
 */
class ThumbnailBroker : public QObject
{
    Q_OBJECT
public:
    explicit ThumbnailBroker(ThumbnailSource *source, QObject *parent = nullptr);
    ~ThumbnailBroker() override;

    void setSource(ThumbnailSource *source);

    /// For tests: requests waiting for the source.
    int pendingCount() const;
    /// Total source->request() calls made.
    int sourceRequests() const;
    /// Assets whose last answer was a failure and that were not retried yet.
    int failedCount() const;

    /// Announce every failed asset with thumbnailsInvalidated() and forget the failures.
    void retryFailed();

    // Called through queued invocations from the image reader thread.
    void submit(const std::shared_ptr<ThumbnailJob> &job);
    void cancelJob(const std::shared_ptr<ThumbnailJob> &job);

    /// What a request answered with failed() resolves to: a 1x1 transparent image.
    static QImage unavailableImage();

    /// Decode \a data so it covers \a requested (like PreserveAspectCrop), never upscaling.
    static QImage decode(const QByteArray &data, const QSize &requested, QString *error = nullptr);

Q_SIGNALS:
    /// These assets' thumbnails may load now: give them new image URLs.
    void thumbnailsInvalidated(const QList<qint64> &assetIds);

private:
    void onReady(qint64 assetId, store::ResourceKind kind, const QString &path);
    void onFailed(qint64 assetId, store::ResourceKind kind, const QString &reason);

    QPointer<ThumbnailSource> m_source;
    QHash<QPair<qint64, int>, QList<std::shared_ptr<ThumbnailJob>>> m_pending;
    QThreadPool m_decodePool;
    int m_sourceRequests = 0;
    QSet<qint64> m_failed;
};

/// image://nimbus/<assetId>/<resourceKind>[/<revision>]; the revision only
/// makes the URL unique (see PhotoModel::ThumbnailRole) and is ignored here.
class ThumbnailImageProvider : public QQuickAsyncImageProvider
{
public:
    explicit ThumbnailImageProvider(ThumbnailBroker *broker);

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

private:
    ThumbnailBroker *m_broker;
};
