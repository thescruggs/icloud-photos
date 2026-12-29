// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QMutex>
#include <QObject>
#include <QSet>
#include <QThreadPool>

#include <memory>

namespace store
{
class Library;
class ThumbnailCache;
}

/**
 * Where the grid gets thumbnail files from: CacheThumbnailSource (cache
 * only, while no MediaFetcher runs) or FetcherThumbnailSource
 * (syncadapters.h, around sync::MediaFetcher). Thumbnail and Medium requests
 * are answered with the asset's edited rendition when it has one.
 *
 * Contract: request() and cancel() are called on the thread the source lives
 * on (the GUI thread). Each request() is answered by exactly one ready() or
 * failed() unless it is cancelled first; an answer after cancel() is
 * harmless. Signals may be emitted from any thread. The file at \a path must
 * exist when ready() is emitted; the consumer opens it right away, so a
 * later cache eviction cannot break a load in progress.
 */
class ThumbnailSource : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

    virtual void request(qint64 assetId, store::ResourceKind kind) = 0;
    virtual void cancel(qint64 assetId, store::ResourceKind kind) = 0;

Q_SIGNALS:
    void ready(qint64 assetId, store::ResourceKind kind, const QString &path);
    void failed(qint64 assetId, store::ResourceKind kind, const QString &reason);
};

/**
 * Serves only what is already in the ThumbnailCache (no network): finds the
 * rendition to show with Library::displayResource() (one query), then
 * ThumbnailCache::lookup(). "failed" when the file is not cached.
 * Lookups run on a private thread pool.
 */
class CacheThumbnailSource : public ThumbnailSource
{
    Q_OBJECT
public:
    CacheThumbnailSource(std::shared_ptr<store::Library> library, std::shared_ptr<store::ThumbnailCache> cache, QObject *parent = nullptr);
    ~CacheThumbnailSource() override;

    void request(qint64 assetId, store::ResourceKind kind) override;
    void cancel(qint64 assetId, store::ResourceKind kind) override;

private:
    std::shared_ptr<store::Library> m_library;
    std::shared_ptr<store::ThumbnailCache> m_cache;
    QMutex m_mutex;
    QSet<QPair<qint64, int>> m_cancelled;
    QThreadPool m_pool;
};
