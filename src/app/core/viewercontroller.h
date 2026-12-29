// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QObject>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>
#include <QVariantMap>

#include <functional>
#include <memory>

namespace store
{
class Library;
}
class AppSettings;
class DownloadManager;
class PhotoModel;
class StreamResolver;

/**
 * State of the full-screen viewer, exposed to QML as App.viewer.
 *
 * The viewer walks the same PhotoModel the grid shows: currentIndex is a
 * row of it, assetId the asset there. Rows whose page is not loaded yet
 * resolve as soon as the page arrives; when the model refreshes (a sync
 * inserted items above) the viewer keeps its asset and finds its new row.
 *
 * Details of the current asset (file name, date, size, kind, location,
 * albums, download state, the local file if the original is downloaded and
 * still there) are read on a worker thread. Moving to an item asks the
 * prefetcher for the medium rendition of its neighbours, so stepping
 * through is instant.
 *
 * Video: loadVideo() picks the local file when the original is downloaded,
 * else a streaming URL (StreamResolver: the small or medium transcode as
 * the settings say, a Live Photo's video for Live Photos). When playback
 * fails, playbackFailed() refreshes the URL once and retries.
 */
class ViewerController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ isActive NOTIFY activeChanged)
    Q_PROPERTY(int currentIndex READ currentIndex WRITE setCurrentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(qint64 assetId READ assetId NOTIFY currentChanged)
    /// store::MediaKind of the current asset (from the grid row; 0 until known).
    Q_PROPERTY(int mediaKind READ mediaKind NOTIFY currentChanged)
    /// Details of the current asset have been read.
    Q_PROPERTY(bool detailsLoaded READ detailsLoaded NOTIFY detailsChanged)
    Q_PROPERTY(QVariantMap details READ details NOTIFY detailsChanged)
    /// The downloaded original, when it exists on disk; else empty.
    Q_PROPERTY(QString localPath READ localPath NOTIFY detailsChanged)
    /// A Live Photo's downloaded video next to the still; else empty.
    Q_PROPERTY(QString localVideoPath READ localVideoPath NOTIFY detailsChanged)
    /// Original pixel size (from the library), 0 when unknown.
    Q_PROPERTY(int originalWidth READ originalWidth NOTIFY detailsChanged)
    Q_PROPERTY(int originalHeight READ originalHeight NOTIFY detailsChanged)
    /// What loadVideo() found: a file:// or http(s):// URL, empty before or on failure.
    Q_PROPERTY(QUrl videoSource READ videoSource NOTIFY videoChanged)
    Q_PROPERTY(bool videoLoading READ isVideoLoading NOTIFY videoChanged)
    Q_PROPERTY(QString videoError READ videoError NOTIFY videoChanged)
    /// "local", "small", "medium", "original", "live" or empty.
    Q_PROPERTY(QString videoVariant READ videoVariant NOTIFY videoChanged)
    /// DownloadManager::State of the current asset's download row, -1 when none.
    Q_PROPERTY(int downloadState READ downloadState NOTIFY downloadChanged)
    Q_PROPERTY(double downloadProgress READ downloadProgress NOTIFY downloadChanged)
    /// The current asset is a favorite (as the library or a confirmed write says).
    Q_PROPERTY(bool favorite READ isFavorite NOTIFY favoriteChanged)
    /// Zone of the current asset (empty until known).
    Q_PROPERTY(QString zone READ zone NOTIFY favoriteChanged)
public:
    explicit ViewerController(PhotoModel *photos, QObject *parent = nullptr);
    ~ViewerController() override;

    void setLibrary(const std::shared_ptr<store::Library> &library);
    void setStreamResolver(StreamResolver *resolver);
    void setSettings(AppSettings *settings);
    void setDownloads(DownloadManager *downloads);
    /// Asked for the medium rendition of the neighbours (and the current item).
    void setPrefetcher(std::function<void(qint64 assetId)> prefetch);
    /// How many neighbours on each side to prefetch (default 1).
    void setPrefetchDistance(int n);

    bool isActive() const;
    int currentIndex() const;
    void setCurrentIndex(int index);
    int count() const;
    qint64 assetId() const;
    int mediaKind() const;
    bool detailsLoaded() const;
    QVariantMap details() const;
    QString localPath() const;
    QString localVideoPath() const;
    int originalWidth() const;
    int originalHeight() const;
    QUrl videoSource() const;
    bool isVideoLoading() const;
    QString videoError() const;
    QString videoVariant() const;
    int downloadState() const;
    double downloadProgress() const;
    bool isFavorite() const;
    QString zone() const;
    /// A write confirmed a favorite change (any asset; the current one is updated).
    void noteFavorite(qint64 assetId, bool favorite);

    /// Open the viewer on an asset. indexHint: its row in the grid's model, if known.
    Q_INVOKABLE void open(qint64 assetId, int indexHint = -1);
    /// Leave the viewer; closed(index) tells the grid where to return.
    Q_INVOKABLE void close();
    Q_INVOKABLE bool next();
    Q_INVOKABLE bool previous();
    /// Find the playable source of the current video or Live Photo video.
    Q_INVOKABLE void loadVideo();
    /// The player could not play videoSource: refresh a streaming URL once, then give up.
    Q_INVOKABLE void playbackFailed(const QString &error);
    /// Re-read the current asset's details (e.g. after its download finished).
    Q_INVOKABLE void reloadDetails();

    /// The local path for a Live Photo's video next to \a stillPath, if such a file exists.
    static QString pairedVideoFor(const QString &stillPath);

Q_SIGNALS:
    void activeChanged();
    void currentIndexChanged();
    void countChanged();
    void currentChanged();
    void detailsChanged();
    void videoChanged();
    void downloadChanged();
    void favoriteChanged();
    void closed(int index);

private:
    void setAsset(qint64 assetId);
    void resolvePending();
    void prefetchAround();
    void resetVideo();
    void resolveVideo(bool force);

    PhotoModel *m_photos;
    std::shared_ptr<store::Library> m_library;
    QPointer<StreamResolver> m_resolver;
    QPointer<AppSettings> m_settings;
    QPointer<DownloadManager> m_downloads;
    std::function<void(qint64)> m_prefetch;
    int m_prefetchDistance = 1;

    bool m_active = false;
    int m_index = -1;
    int m_pendingIndex = -1; ///< row whose page is loading
    qint64 m_assetId = 0;
    int m_mediaKind = 0;
    quint64 m_generation = 0; ///< bumps with every asset change
    bool m_detailsLoaded = false;
    QVariantMap m_details;
    QString m_localPath;
    QString m_localVideoPath;
    int m_width = 0;
    int m_height = 0;
    bool m_favorite = false;
    QString m_zone;

    QUrl m_videoSource;
    bool m_videoLoading = false;
    QString m_videoError;
    QString m_videoVariant;
    bool m_videoRefreshed = false;

    QThreadPool m_pool;
};
