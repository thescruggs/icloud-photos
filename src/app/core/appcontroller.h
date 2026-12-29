// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <KSharedConfig>

#include <QObject>
#include <QPointer>
#include <QUrl>
#include <QSet>
#include <QTimer>
#include <QVariantList>

#include <functional>
#include <memory>

namespace icloud
{
class PhotosClient;
class UploadTransport;
}
namespace store
{
class Library;
class ThumbnailCache;
}
namespace sync
{
class Downloader;
class MediaFetcher;
class Mutator;
class SyncEngine;
class Uploader;
}

class AccountController;
class AccountStorage;
class AppSettings;
class DownloadManager;
class DownloadNotifier;
class KJob;
class StreamResolver;
class ViewerController;
class EngineSyncStatus;
class AlbumsModel;
class GridRowsModel;
class PhotoModel;
class SyncStatus;
class ThumbnailBroker;
class ThumbnailSource;
class UploadNotifier;
class WriteController;

/**
 * Root object of the app, exposed to QML as the App singleton. Owns the
 * store handles, the models, the thumbnail pipeline, the sync status and
 * (unless in demo mode) the account.
 *
 * Account mode (Setup::storage set): each Apple account has its own library
 * and thumbnail cache (AccountStorage). The library of the account the
 * AccountController knows (knownDsid()) is opened as soon as that is known,
 * also before the saved session is validated, so an offline start shows the
 * local library. While the account is SignedIn the sync pipeline runs:
 * icloud::PhotosClient + sync::SyncEngine + sync::MediaFetcher, shown
 * through EngineSyncStatus and FetcherThumbnailSource; in any other state it
 * is torn down and cached thumbnails come from CacheThumbnailSource. Signing
 * out removes that account's library and cache off the GUI thread (never
 * downloaded originals); a successful sign-in removes other accounts' data.
 *
 * Demo mode (Setup::library set): a fixed library, no pipeline.
 *
 * The viewer (ViewerController), the download queue (DownloadManager) and
 * the settings (AppSettings) live here too; settings changes are applied
 * live to the running MediaFetcher, ThumbnailCache and SyncEngine.
 */
class AppController : public QObject
{
    Q_OBJECT
    Q_MOC_INCLUDE("accountcontroller.h")
    Q_MOC_INCLUDE("albumsmodel.h")
    Q_MOC_INCLUDE("gridrowsmodel.h")
    Q_MOC_INCLUDE("photomodel.h")
    Q_MOC_INCLUDE("syncstatus.h")
    Q_MOC_INCLUDE("appsettings.h")
    Q_MOC_INCLUDE("downloadmanager.h")
    Q_MOC_INCLUDE("viewercontroller.h")
    Q_MOC_INCLUDE("writecontroller.h")
    Q_PROPERTY(AccountController *account READ account CONSTANT)
    Q_PROPERTY(PhotoModel *photos READ photos CONSTANT)
    Q_PROPERTY(GridRowsModel *rows READ rows CONSTANT)
    Q_PROPERTY(AlbumsModel *albums READ albums CONSTANT)
    Q_PROPERTY(AlbumsModel *sharedAlbums READ sharedAlbums CONSTANT)
    Q_PROPERTY(SyncStatus *sync READ sync NOTIFY syncChanged)
    Q_PROPERTY(bool demo READ isDemo CONSTANT)
    /// The grid can be shown: signed in, or demo.
    Q_PROPERTY(bool libraryAvailable READ isLibraryAvailable NOTIFY libraryAvailableChanged)
    Q_PROPERTY(QString currentView READ currentView NOTIFY currentViewChanged)
    Q_PROPERTY(QString currentTitle READ currentTitle NOTIFY currentViewChanged)
    /// [{key, title}] for each Shared Library zone.
    Q_PROPERTY(QVariantList sharedLibraries READ sharedLibraries NOTIFY zonesChanged)
    Q_PROPERTY(bool hasShared READ hasShared NOTIFY zonesChanged)
    Q_PROPERTY(bool hasAlbums READ hasAlbums NOTIFY zonesChanged)
    Q_PROPERTY(AppSettings *settings READ settings CONSTANT)
    Q_PROPERTY(DownloadManager *downloads READ downloads CONSTANT)
    Q_PROPERTY(ViewerController *viewer READ viewer CONSTANT)
    /// Write actions (favorite, albums, upload); see WriteController.
    Q_PROPERTY(WriteController *writes READ writes CONSTANT)
    /// Bytes and entries in the thumbnail cache (see refreshCacheUsage()).
    Q_PROPERTY(qint64 cacheUsage READ cacheUsage NOTIFY cacheUsageChanged)
    Q_PROPERTY(int cacheEntries READ cacheEntries NOTIFY cacheUsageChanged)
    /// The pipeline runs, so items can be fetched from iCloud now.
    Q_PROPERTY(bool online READ isOnline NOTIFY onlineChanged)
public:
    struct Setup {
        /// Demo: a fixed library and cache (storage stays null).
        std::shared_ptr<store::Library> library;
        std::shared_ptr<store::ThumbnailCache> cache;
        /// Account mode: per-account libraries and caches.
        std::shared_ptr<AccountStorage> storage;
        AccountController *account = nullptr; ///< null in demo mode; reparented
        SyncStatus *sync = nullptr; ///< demo only; null = NullSyncStatus (or EngineSyncStatus in account mode); reparented
        bool demo = false;
        /// Account mode: makes the MediaFetcher's CDN downloader (null = NetworkDownloader).
        std::function<std::unique_ptr<sync::Downloader>()> downloaderFactory;
        /// Where originals go; empty = store::DownloadPaths::defaultBaseDirectory().
        QString downloadDirectory;
        /// Called after the pipeline objects are created, before the first sync (tests, developer modes).
        std::function<void(icloud::PhotosClient *, sync::SyncEngine *, sync::MediaFetcher *)> configurePipeline;
        /// Where settings are kept; null = KSharedConfig::openConfig() (nimbusphotosrc).
        KSharedConfigPtr config;
        /// Makes the download completion notifier; null = KNotification.
        std::function<std::unique_ptr<DownloadNotifier>()> notifierFactory;
        /// Gets each download batch's KJob (e.g. KIO's job tracker); null = no job.
        std::function<void(KJob *)> jobRegistrar;
        /// Rewrites streaming URLs before they reach the player (developer mode).
        std::function<QUrl(const QUrl &)> streamUrlMapper;
        /// Check recorded downloads against the disk when a library opens (default on).
        bool verifyLocalFiles = true;
        /// Makes the Uploader's byte transport (null = network).
        std::function<std::unique_ptr<icloud::UploadTransport>()> uploadTransportFactory;
        /// Called after the Mutator and Uploader are created (tests, developer modes).
        std::function<void(sync::Mutator *, sync::Uploader *)> configureWrites;
        /// Makes the upload completion notifier; null = KNotification.
        std::function<std::unique_ptr<UploadNotifier>()> uploadNotifierFactory;
    };

    explicit AppController(const Setup &setup, QObject *parent = nullptr);
    ~AppController() override;

    AccountController *account() const;
    PhotoModel *photos() const;
    GridRowsModel *rows() const;
    AlbumsModel *albums() const;
    AlbumsModel *sharedAlbums() const;
    SyncStatus *sync() const;
    ThumbnailBroker *thumbnailBroker() const;
    std::shared_ptr<store::Library> library() const;
    std::shared_ptr<store::ThumbnailCache> thumbnailCache() const;
    bool isDemo() const;
    bool isLibraryAvailable() const;
    QString currentView() const;
    QString currentTitle() const;
    QVariantList sharedLibraries() const;
    bool hasShared() const;
    bool hasAlbums() const;
    AppSettings *settings() const;
    DownloadManager *downloads() const;
    ViewerController *viewer() const;
    WriteController *writes() const;
    StreamResolver *streamResolver() const;
    qint64 cacheUsage() const;
    int cacheEntries() const;
    bool isOnline() const;

    /// The running pipeline (null while the account is not signed in).
    sync::SyncEngine *syncEngine() const;
    sync::MediaFetcher *mediaFetcher() const;
    sync::Mutator *mutator() const;
    sync::Uploader *uploader() const;
    /// Directory key of the open account library (empty in demo mode or when none is open).
    QString accountKey() const;

    /// Takes ownership. The previous source is deleted.
    void setThumbnailSource(ThumbnailSource *source);
    /// Takes ownership. The previous status is deleted.
    void setSyncStatus(SyncStatus *status);

    /// "library", "favorites", "videos", "live", "screenshots", "deleted",
    /// "album:<id>", "zone:<zone name>". Unknown keys fall back to "library".
    Q_INVOKABLE void showView(const QString &key);
    /// A grid item was opened (double click / Enter): opens the viewer.
    Q_INVOKABLE void activate(qint64 assetId, int indexHint = -1);

    /// Queue the originals of the selected items (or of \a assetIds).
    Q_INVOKABLE void downloadSelection();
    Q_INVOKABLE void downloadAssets(const QVariantList &assetIds);
    /// The selected asset ids (for menus acting on the selection).
    Q_INVOKABLE QVariantList selectedAssetIds() const;
    /// Open a downloaded file with its default application (KIO).
    Q_INVOKABLE void openFile(const QString &path);
    /// Show a file selected in the file manager (KIO).
    Q_INVOKABLE void showInFolder(const QString &path);
    Q_INVOKABLE void openDownloadFolder();
    /// Re-read cacheUsage / cacheEntries (off the GUI thread).
    Q_INVOKABLE void refreshCacheUsage();
    /// Empty the thumbnail cache (off the GUI thread).
    Q_INVOKABLE void clearCache();

public Q_SLOTS:
    /// Re-read everything after the store changed (throttled).
    void scheduleRefresh();

Q_SIGNALS:
    void syncChanged();
    void libraryAvailableChanged();
    void currentViewChanged();
    void zonesChanged();
    void assetActivated(qint64 assetId);
    /// A different account library was opened or the library was closed.
    void libraryReplaced();
    /// The local data of a signed-out (or replaced) account is gone from disk.
    void accountDataRemoved();
    void cacheUsageChanged();
    void onlineChanged();
    /// The recorded downloads were checked against the disk; changed = rows flipped.
    void localFilesVerified(int changed);
    /// clearCache() finished.
    void cacheCleared();

private:
    void onAccountChanged();
    void accountSignedOut();
    bool openAccountLibrary(const QString &dsid);
    void closeLibrary();
    void useLibrary(const std::shared_ptr<store::Library> &library, const std::shared_ptr<store::ThumbnailCache> &cache);
    void startPipeline();
    void stopPipeline();
    void afterPipelineGone(std::function<void()> fn);
    void removeAccountData(const QStringList &keys);
    /// Re-reads the zones; true when the zones the library views use changed.
    bool reloadZones();
    void refreshNow();
    void applySettings();
    void verifyLocalFiles();
    void writesChangedStore(bool assets, bool albums);

    std::shared_ptr<store::Library> m_library;
    std::shared_ptr<store::ThumbnailCache> m_cache;
    AccountController *m_account = nullptr;
    PhotoModel *m_photos = nullptr;
    GridRowsModel *m_rows = nullptr;
    AlbumsModel *m_albums = nullptr;
    AlbumsModel *m_sharedAlbums = nullptr;
    SyncStatus *m_sync = nullptr;
    EngineSyncStatus *m_engineStatus = nullptr; ///< == m_sync in account mode
    ThumbnailSource *m_thumbSource = nullptr;
    std::shared_ptr<AccountStorage> m_storage;
    QString m_accountKey;
    std::function<std::unique_ptr<sync::Downloader>()> m_downloaderFactory;
    std::function<void(icloud::PhotosClient *, sync::SyncEngine *, sync::MediaFetcher *)> m_configurePipeline;
    icloud::PhotosClient *m_client = nullptr;
    sync::SyncEngine *m_engine = nullptr;
    sync::MediaFetcher *m_fetcher = nullptr;
    sync::Mutator *m_mutator = nullptr;
    sync::Uploader *m_uploader = nullptr;
    std::function<std::unique_ptr<icloud::UploadTransport>()> m_uploadTransportFactory;
    std::function<void(sync::Mutator *, sync::Uploader *)> m_configureWrites;
    QList<QPointer<QObject>> m_dying; ///< pipeline objects scheduled for deletion
    QList<std::function<void()>> m_afterPipelineGone;
    QSet<QString> m_removingKeys;
    bool m_legacyChecked = false;
    bool m_assetsDirty = false;
    bool m_albumsDirty = false;
    ThumbnailBroker *m_broker = nullptr;
    bool m_demo = false;
    QString m_view = QStringLiteral("library");
    QString m_title;
    QStringList m_libraryZones; ///< zones of the main timeline (not shared streams); empty = all
    QVariantList m_sharedLibraries;
    QTimer m_refreshTimer;
    AppSettings *m_settings = nullptr;
    DownloadManager *m_downloads = nullptr;
    ViewerController *m_viewer = nullptr;
    WriteController *m_writes = nullptr;
    StreamResolver *m_resolver = nullptr;
    qint64 m_cacheUsage = 0;
    int m_cacheEntries = 0;
    bool m_verifyLocalFiles = true;
    quint64 m_libraryGeneration = 0;
};
