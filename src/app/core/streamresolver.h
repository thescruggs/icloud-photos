// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QObject>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <functional>
#include <memory>

namespace store
{
class Library;
}
namespace sync
{
class MediaFetcher;
}

/**
 * The URL a player can stream an asset's rendition from (a video
 * transcode, or a Live Photo's video) without downloading it.
 *
 * While the pipeline runs this asks sync::MediaFetcher::resolveUrl(), which
 * uses the stored signed URL while it looks valid and refreshes it through
 * records/lookup otherwise (or when playback failed). Without a pipeline
 * (offline) only a stored URL that has not expired is handed out. Every URL
 * goes through the optional mapper (developer mode: the fake CDN's local
 * server).
 *
 * Callbacks come on the GUI thread, never synchronously.
 */
class StreamResolver : public QObject
{
    Q_OBJECT
public:
    using Callback = std::function<void(const QUrl &url, store::ResourceKind kind, const QString &error)>;

    explicit StreamResolver(QObject *parent = nullptr);
    ~StreamResolver() override;

    void setLibrary(const std::shared_ptr<store::Library> &library);
    /// The running fetcher (null while no pipeline runs: only stored URLs are used).
    void setFetcher(sync::MediaFetcher *fetcher);
    /// Rewrites every URL handed out (developer mode: the fake CDN's local server).
    void setUrlMapper(std::function<QUrl(const QUrl &)> mapper);

    /// Resolve the first of \a kinds the asset has. done(url, kind, error):
    /// url empty on failure. \a context guards the callback.
    void resolve(qint64 assetId, const QList<store::ResourceKind> &kinds, bool forceRefresh, QObject *context, Callback done);

private:
    QUrl map(const QUrl &url) const;

    std::shared_ptr<store::Library> m_library;
    QPointer<sync::MediaFetcher> m_fetcher;
    std::function<QUrl(const QUrl &)> m_mapper;
    QThreadPool m_pool;
};
