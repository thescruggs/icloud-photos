// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QObject>
#include <QUrl>

#include <functional>
#include <memory>

namespace icloud
{
class PhotosClient;
}
namespace store
{
class Library;
class ThumbnailCache;
}

namespace sync
{

class Downloader;

/**
 * Thumbnails on demand and original downloads.
 *
 * Threading: create and use on the thread that owns the PhotosClient
 * (normally the GUI thread). Store reads, cache writes and file renames run
 * on a worker thread the fetcher owns.
 *
 * Thumbnails (and Medium renditions) come from the ThumbnailCache, else from
 * the CDN into the cache. For Thumbnail and Medium the asset's edited
 * rendition is used when it has one (store::Library::displayResource());
 * signals still name the kind that was requested. Requests wait in a bounded
 * LIFO queue: the most recent request goes first, a repeated request moves to
 * the front, and when the queue is full the oldest request is dropped with
 * thumbnailDropped() (and no other answer).
 *
 * Download URLs expire. A URL that is past its "e=" expiry (inferred) or
 * that the CDN refuses (401/403/404/410) is refreshed once through
 * PhotosClient::lookup, stored with Library::setResourceUrl, and retried.
 *
 * Originals: streamed to a hidden ".part" file in the target folder, size
 * verified, then renamed to the name DownloadPaths picks (computed under one
 * lock so two downloads never take the same name). A Live Photo's video is
 * saved alongside with the same stem. The result is recorded with
 * Library::setLocalFile.
 *
 * Streaming: resolveUrl() hands out a URL a player can stream a rendition
 * from (a video transcode, a Live Photo's video), refreshed the same way
 * when it expired or when the caller says playback failed.
 */
class MediaFetcher : public QObject
{
    Q_OBJECT

public:
    /// downloader null = a NetworkDownloader (no cookies, no client parameters).
    MediaFetcher(icloud::PhotosClient *client,
                 std::shared_ptr<store::Library> library,
                 std::shared_ptr<store::ThumbnailCache> cache,
                 std::unique_ptr<Downloader> downloader = {},
                 QObject *parent = nullptr);
    ~MediaFetcher() override;

    /// Where originals go (default DownloadPaths::defaultBaseDirectory()).
    void setDownloadDirectory(const QString &dir);
    QString downloadDirectory() const;
    void setMaxConcurrentThumbnails(int n); ///< default 4
    void setMaxPendingThumbnails(int n); ///< default 300
    void setMaxConcurrentDownloads(int n); ///< default 2

    int pendingThumbnails() const;
    int activeThumbnails() const;

    using UrlCallback = std::function<void(const QUrl &url, store::ResourceKind kind, const QString &error)>;
    /**
     * A fresh URL for the first of \a kinds the asset has. The stored URL is
     * used while it looks valid (urlLooksExpired()); else, or when
     * \a forceRefresh (playback of it failed), it is refreshed through
     * records/lookup and stored. done(url, kind, error) follows once, on this
     * object's thread and never synchronously, unless \a context is gone;
     * url is empty on failure and error then says why (English).
     */
    void resolveUrl(qint64 assetId, const QList<store::ResourceKind> &kinds, bool forceRefresh, QObject *context, UrlCallback done);
    /// Inferred: the "e=" query item (seconds or milliseconds) is less than a minute away.
    static bool urlLooksExpired(const QUrl &url);
    /// records/lookup URL refreshes made so far (thumbnails, downloads and resolveUrl).
    int urlRefreshCount() const;

public Q_SLOTS:
    /// kind: Thumbnail or Medium (any kind works; larger ones are cached too).
    void requestThumbnail(qint64 assetId, store::ResourceKind kind = store::ResourceKind::Thumbnail);
    /// Forget a request; no signal follows for it.
    void cancel(qint64 assetId, store::ResourceKind kind = store::ResourceKind::Thumbnail);
    void cancelAllThumbnails();

    /// primary: Original (default) or Edited. Live Photos also get their video.
    void downloadOriginal(qint64 assetId, store::ResourceKind primary = store::ResourceKind::Original);
    /// Stop a download and remove its partial files; downloadFailed(assetId, "cancelled") follows.
    void cancelDownload(qint64 assetId);

Q_SIGNALS:
    void thumbnailReady(qint64 assetId, store::ResourceKind kind, const QString &path);
    void thumbnailFailed(qint64 assetId, store::ResourceKind kind, const QString &reason);
    /// A queued request was pushed out of the full queue; nothing else follows for it.
    void thumbnailDropped(qint64 assetId, store::ResourceKind kind);
    void downloadProgress(qint64 assetId, qint64 received, qint64 total);
    /// pairedVideoPath is set for Live Photos.
    void downloadFinished(qint64 assetId, const QString &path, const QString &pairedVideoPath);
    void downloadFailed(qint64 assetId, const QString &reason);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace sync
