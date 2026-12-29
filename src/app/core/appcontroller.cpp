// SPDX-License-Identifier: GPL-3.0-or-later
#include "appcontroller.h"

#include "accountcontroller.h"
#include "accountstorage.h"
#include "albumsmodel.h"
#include "appsettings.h"
#include "downloadmanager.h"
#include "gridrowsmodel.h"
#include "photomodel.h"
#include "syncadapters.h"
#include "syncstatus.h"
#include "thumbnailprovider.h"
#include "streamresolver.h"
#include "thumbnailsource.h"
#include "uploadqueue.h"
#include "viewercontroller.h"
#include "writecontroller.h"

#include <icloud/photosclient.h>
#include <icloud/photosuploader.h>
#include <store/downloadpaths.h>
#include <store/library.h>
#include <store/thumbnailcache.h>
#include <sync/downloader.h>
#include <sync/mediafetcher.h>
#include <sync/mutator.h>
#include <sync/syncengine.h>
#include <sync/uploader.h>

#include <KIO/OpenFileManagerWindowJob>
#include <KIO/OpenUrlJob>
#include <KLocalizedString>

#include <QCoreApplication>
#include <QDir>
#include <QLoggingCategory>
#include <QPointer>
#include <QThread>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcApp, "nimbus.app", QtInfoMsg)

AppController::AppController(const Setup &setup, QObject *parent)
    : QObject(parent)
    , m_library(setup.library)
    , m_cache(setup.cache)
    , m_account(setup.account)
    , m_storage(setup.storage)
    , m_downloaderFactory(setup.downloaderFactory)
    , m_configurePipeline(setup.configurePipeline)
    , m_uploadTransportFactory(setup.uploadTransportFactory)
    , m_configureWrites(setup.configureWrites)
    , m_demo(setup.demo)
    , m_verifyLocalFiles(setup.verifyLocalFiles)
{
    m_settings = new AppSettings(setup.config, setup.downloadDirectory, this);
    m_photos = new PhotoModel(this);
    m_rows = new GridRowsModel(this);
    m_rows->setSourceModel(m_photos);
    m_albums = new AlbumsModel(AlbumsModel::Filter::UserAlbums, this);
    m_sharedAlbums = new AlbumsModel(AlbumsModel::Filter::SharedAlbums, this);
    // hasAlbums and hasShared follow the album lists, which reload after the zones.
    for (AlbumsModel *model : {m_albums, m_sharedAlbums}) {
        connect(model, &QAbstractItemModel::modelReset, this, &AppController::zonesChanged);
        connect(model, &QAbstractItemModel::rowsInserted, this, &AppController::zonesChanged);
        connect(model, &QAbstractItemModel::rowsRemoved, this, &AppController::zonesChanged);
    }
    m_broker =new ThumbnailBroker(nullptr, this);
    connect(m_broker, &ThumbnailBroker::thumbnailsInvalidated, m_photos, &PhotoModel::invalidateThumbnails);
    setThumbnailSource(new CacheThumbnailSource(m_library, m_cache));
    if (m_storage && m_account) {
        m_engineStatus = new EngineSyncStatus;
        m_engineStatus->setRetryHandler([this]() {
            if (m_account) {
                m_account->retry();
            }
        });
        setSyncStatus(m_engineStatus);
    } else {
        setSyncStatus(setup.sync ? setup.sync : new NullSyncStatus);
    }

    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(1000);
    connect(&m_refreshTimer, &QTimer::timeout, this, &AppController::refreshNow);

    if (m_account) {
        m_account->setParent(this);
        connect(m_account, &AccountController::statusChanged, this, &AppController::onAccountChanged);
        connect(m_account, &AccountController::knownDsidChanged, this, &AppController::onAccountChanged);
        connect(m_account, &AccountController::signedOut, this, &AppController::accountSignedOut);
    }

    m_resolver = new StreamResolver(this);
    m_resolver->setUrlMapper(setup.streamUrlMapper);
    m_downloads = new DownloadManager(this);
    if (setup.notifierFactory) {
        m_downloads->setNotifier(setup.notifierFactory());
    }
    m_downloads->setJobRegistrar(setup.jobRegistrar);
    m_downloads->setDownloadFolder(m_settings->downloadFolder());
    connect(m_downloads, &DownloadManager::downloadFinished, this, [this](qint64 id, const QString &path) {
        m_photos->setLocalFile(id, path);
    });
    m_viewer = new ViewerController(m_photos, this);
    m_viewer->setStreamResolver(m_resolver);
    m_viewer->setSettings(m_settings);
    m_viewer->setDownloads(m_downloads);
    m_viewer->setPrefetcher([this](qint64 id) {
        if (m_fetcher) {
            m_fetcher->requestThumbnail(id, store::ResourceKind::Medium);
        }
    });
    m_writes = new WriteController(m_settings, m_photos, m_albums, this);
    m_writes->uploads()->setNotifier(setup.uploadNotifierFactory ? setup.uploadNotifierFactory() : std::make_unique<KNotificationUploadNotifier>());
    connect(m_writes, &WriteController::favoriteChanged, m_viewer, &ViewerController::noteFavorite);

    connect(m_settings, &AppSettings::downloadFolderChanged, this, &AppController::applySettings);
    connect(m_settings, &AppSettings::syncIntervalChanged, this, &AppController::applySettings);
    connect(m_settings, &AppSettings::cacheLimitChanged, this, [this]() {
        const auto cache = m_cache;
        if (!cache) {
            return;
        }
        const qint64 limit = m_settings->cacheLimitBytes();
        QPointer<AppController> self(this);
        QThread *thread = QThread::create([cache, limit]() {
            cache->setCapacity(limit); // evicts at once when lowered
        });
        thread->setObjectName(u"nimbus-cache-limit"_s);
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        connect(thread, &QThread::finished, this, &AppController::refreshCacheUsage);
        thread->start();
    });

    reloadZones();
    m_albums->setLibrary(m_library);
    m_sharedAlbums->setLibrary(m_library);
    m_photos->setLibrary(m_library);
    m_downloads->setLibrary(m_library);
    m_resolver->setLibrary(m_library);
    m_viewer->setLibrary(m_library);
    m_writes->setLibrary(m_library);
    if (m_cache) {
        m_cache->setCapacity(m_settings->cacheLimitBytes());
    }
    showView(u"library"_s);
    verifyLocalFiles();
}

AppController::~AppController()
{
    stopPipeline();
    delete m_writes;
    m_writes = nullptr;
    delete m_viewer;
    m_viewer = nullptr;
    delete m_downloads;
    m_downloads = nullptr;
    for (const auto &object : std::as_const(m_dying)) {
        delete object.data();
    }
    // Models stop their loaders before the library goes away.
    delete m_rows;
    delete m_photos;
    delete m_broker;
    delete m_thumbSource;
}

AccountController *AppController::account() const
{
    return m_account;
}

PhotoModel *AppController::photos() const
{
    return m_photos;
}

GridRowsModel *AppController::rows() const
{
    return m_rows;
}

AlbumsModel *AppController::albums() const
{
    return m_albums;
}

AlbumsModel *AppController::sharedAlbums() const
{
    return m_sharedAlbums;
}

SyncStatus *AppController::sync() const
{
    return m_sync;
}

ThumbnailBroker *AppController::thumbnailBroker() const
{
    return m_broker;
}

std::shared_ptr<store::Library> AppController::library() const
{
    return m_library;
}

std::shared_ptr<store::ThumbnailCache> AppController::thumbnailCache() const
{
    return m_cache;
}

bool AppController::isDemo() const
{
    return m_demo;
}

bool AppController::isLibraryAvailable() const
{
    if (!m_account) {
        return bool(m_library);
    }
    if (!m_storage) {
        return m_library && m_account->isSignedIn(); // demo previews of the account pages
    }
    if (!m_library) {
        return false;
    }
    switch (m_account->status()) {
    case AccountController::Status::SignedIn:
    case AccountController::Status::Reconnecting:
    case AccountController::Status::Offline:
    case AccountController::Status::Restoring: // the saved session's library, while it is checked
        return true;
    default:
        return false;
    }
}

sync::SyncEngine *AppController::syncEngine() const
{
    return m_engine;
}

sync::MediaFetcher *AppController::mediaFetcher() const
{
    return m_fetcher;
}

QString AppController::accountKey() const
{
    return m_accountKey;
}

QString AppController::currentView() const
{
    return m_view;
}

QString AppController::currentTitle() const
{
    return m_title;
}

QVariantList AppController::sharedLibraries() const
{
    return m_sharedLibraries;
}

bool AppController::hasShared() const
{
    return !m_sharedLibraries.isEmpty() || m_sharedAlbums->rowCount() > 0;
}

bool AppController::hasAlbums() const
{
    return m_albums->rowCount() > 0;
}

AppSettings *AppController::settings() const
{
    return m_settings;
}

DownloadManager *AppController::downloads() const
{
    return m_downloads;
}

ViewerController *AppController::viewer() const
{
    return m_viewer;
}

WriteController *AppController::writes() const
{
    return m_writes;
}

sync::Mutator *AppController::mutator() const
{
    return m_mutator;
}

sync::Uploader *AppController::uploader() const
{
    return m_uploader;
}

void AppController::writesChangedStore(bool assets, bool albums)
{
    // A confirmed write: show it soon, not after the sync throttle.
    m_assetsDirty = m_assetsDirty || assets;
    m_albumsDirty = m_albumsDirty || albums;
    QTimer::singleShot(0, this, [this]() {
        if (m_assetsDirty || m_albumsDirty) {
            m_refreshTimer.stop();
            refreshNow();
        }
    });
}

StreamResolver *AppController::streamResolver() const
{
    return m_resolver;
}

qint64 AppController::cacheUsage() const
{
    return m_cacheUsage;
}

int AppController::cacheEntries() const
{
    return m_cacheEntries;
}

bool AppController::isOnline() const
{
    return m_fetcher != nullptr;
}

void AppController::applySettings()
{
    const QString folder = m_settings->downloadFolder();
    m_downloads->setDownloadFolder(folder);
    if (m_fetcher) {
        m_fetcher->setDownloadDirectory(folder);
    }
    if (m_engine) {
        sync::SyncEngine::Options o = m_engine->options();
        o.pollIntervalMs = m_settings->syncIntervalMinutes() * 60 * 1000;
        m_engine->setOptions(o);
    }
}

void AppController::verifyLocalFiles()
{
    if (!m_library || !m_verifyLocalFiles) {
        return;
    }
    const auto lib = m_library;
    const quint64 gen = m_libraryGeneration;
    QPointer<AppController> self(this);
    QThread *thread = QThread::create([lib, self, gen]() {
        const int changed = lib->verifyLocalFiles();
        QMetaObject::invokeMethod(
            qApp,
            [self, gen, changed]() {
                if (!self || gen != self->m_libraryGeneration) {
                    return;
                }
                if (changed > 0) {
                    qCInfo(lcApp) << changed << "downloaded files changed on disk";
                    self->m_photos->refresh();
                }
                Q_EMIT self->localFilesVerified(std::max(0, changed));
            },
            Qt::QueuedConnection);
    });
    thread->setObjectName(u"nimbus-verify-files"_s);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void AppController::refreshCacheUsage()
{
    const auto cache = m_cache;
    if (!cache) {
        m_cacheUsage = 0;
        m_cacheEntries = 0;
        Q_EMIT cacheUsageChanged();
        return;
    }
    QPointer<AppController> self(this);
    QThread *thread = QThread::create([cache, self]() {
        const qint64 size = cache->totalSize();
        const int entries = cache->entryCount();
        QMetaObject::invokeMethod(
            qApp,
            [self, cache, size, entries]() {
                if (self && self->m_cache == cache) {
                    self->m_cacheUsage = size;
                    self->m_cacheEntries = entries;
                    Q_EMIT self->cacheUsageChanged();
                }
            },
            Qt::QueuedConnection);
    });
    thread->setObjectName(u"nimbus-cache-usage"_s);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void AppController::clearCache()
{
    const auto cache = m_cache;
    if (!cache) {
        return;
    }
    QPointer<AppController> self(this);
    QThread *thread = QThread::create([cache]() {
        cache->clear();
    });
    thread->setObjectName(u"nimbus-cache-clear"_s);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this]() {
        refreshCacheUsage();
        Q_EMIT cacheCleared();
    });
    thread->start();
}

void AppController::downloadSelection()
{
    m_downloads->download(m_photos->selectedIds());
}

void AppController::downloadAssets(const QVariantList &assetIds)
{
    m_downloads->downloadAssets(assetIds);
}

QVariantList AppController::selectedAssetIds() const
{
    QVariantList out;
    const QList<qint64> ids = m_photos->selectedIds();
    out.reserve(ids.size());
    for (const qint64 id : ids) {
        out << id;
    }
    return out;
}

void AppController::openFile(const QString &path)
{
    if (path.isEmpty()) {
        return;
    }
    auto *job = new KIO::OpenUrlJob(QUrl::fromLocalFile(path));
    job->start();
}

void AppController::showInFolder(const QString &path)
{
    if (!path.isEmpty()) {
        KIO::highlightInFileManager({QUrl::fromLocalFile(path)});
    }
}

void AppController::openDownloadFolder()
{
    const QString folder = m_settings->downloadFolder();
    QDir().mkpath(folder);
    auto *job = new KIO::OpenUrlJob(QUrl::fromLocalFile(folder), u"inode/directory"_s);
    job->start();
}

void AppController::setThumbnailSource(ThumbnailSource *source)
{
    ThumbnailSource *old = m_thumbSource;
    m_thumbSource = source;
    if (m_thumbSource) {
        m_thumbSource->setParent(nullptr);
    }
    m_broker->setSource(m_thumbSource);
    delete old;
}

void AppController::setSyncStatus(SyncStatus *status)
{
    SyncStatus *old = m_sync;
    m_sync = status;
    m_sync->setParent(this);
    connect(m_sync, &SyncStatus::libraryChanged, this, [this]() {
        m_assetsDirty = true;
        if (!m_refreshTimer.isActive()) {
            m_refreshTimer.start();
        }
    });
    connect(m_sync, &SyncStatus::albumsChanged, this, [this]() {
        m_albumsDirty = true;
        if (!m_refreshTimer.isActive()) {
            m_refreshTimer.start();
        }
    });
    // Back from offline or an error: thumbnails that failed may load now.
    connect(m_sync, &SyncStatus::changed, this, [this]() {
        if (m_sync->state() == SyncStatus::State::Idle || m_sync->state() == SyncStatus::State::Syncing) {
            if (m_broker->failedCount() > 0 && m_engine) {
                m_broker->retryFailed();
            }
        }
    });
    if (old == m_engineStatus && old != status) {
        m_engineStatus = nullptr;
    }
    Q_EMIT syncChanged();
    delete old;
}

void AppController::showView(const QString &key)
{
    using store::View;
    View view = View::timeline(m_libraryZones);
    QString title = i18nc("@title:page", "Library");
    QString effective = key;
    if (key == "favorites"_L1) {
        view = View::favorites(m_libraryZones);
        title = i18nc("@title:page", "Favorites");
    } else if (key == "videos"_L1) {
        view = View::media(store::MediaKind::Video, m_libraryZones);
        title = i18nc("@title:page", "Videos");
    } else if (key == "live"_L1) {
        view = View::media(store::MediaKind::LivePhoto, m_libraryZones);
        title = i18nc("@title:page", "Live Photos");
    } else if (key == "screenshots"_L1) {
        view = View::flagged(store::AssetFlag::Screenshot, m_libraryZones);
        title = i18nc("@title:page", "Screenshots");
    } else if (key == "deleted"_L1) {
        view = View::recentlyDeleted(m_libraryZones);
        title = i18nc("@title:page", "Recently Deleted");
    } else if (key.startsWith("album:"_L1)) {
        bool ok = false;
        const qint64 id = key.mid(6).toLongLong(&ok);
        const auto album = ok && m_library ? m_library->album(id) : std::nullopt;
        if (album) {
            view = View::album(id);
            title = album->name;
        } else {
            effective = u"library"_s;
        }
    } else if (key.startsWith("zone:"_L1)) {
        const QString zone = key.mid(5);
        view = View::timeline({zone});
        title = i18nc("@title:page", "Shared Library");
    } else {
        effective = u"library"_s;
    }
    m_photos->setView(view);
    if (effective != m_view || title != m_title) {
        m_view = effective;
        m_title = title;
        Q_EMIT currentViewChanged();
    }
}

void AppController::activate(qint64 assetId, int indexHint)
{
    qCDebug(lcApp) << "activated asset" << assetId;
    m_viewer->open(assetId, indexHint);
    Q_EMIT assetActivated(assetId);
}

void AppController::scheduleRefresh()
{
    m_assetsDirty = true;
    m_albumsDirty = true;
    if (!m_refreshTimer.isActive()) {
        m_refreshTimer.start();
    }
}

void AppController::refreshNow()
{
    const bool albums = std::exchange(m_albumsDirty, false);
    const bool assets = std::exchange(m_assetsDirty, false);
    if (albums) {
        // A shared album appeared or went: the library views must (no longer) leave its zone out.
        if (reloadZones() && !m_view.startsWith("album:"_L1) && !m_view.startsWith("zone:"_L1)) {
            showView(m_view);
        }
        m_albums->reload();
        m_sharedAlbums->reload();
        // The album shown was renamed or deleted (here or on another device).
        if (m_view.startsWith("album:"_L1)) {
            const auto album = m_library ? m_library->album(m_view.mid(6).toLongLong()) : std::nullopt;
            if (!album) {
                showView(u"library"_s);
            } else if (album->name != m_title) {
                m_title = album->name;
                Q_EMIT currentViewChanged();
            }
        }
    }
    if (assets) {
        m_photos->refresh();
        // New rows or fresh download URLs: thumbnails that failed may load now.
        m_broker->retryFailed();
    }
}

bool AppController::reloadZones()
{
    QStringList libraryZones;
    QVariantList shared;
    bool anyStream = false;
    if (m_library) {
        for (const store::Zone &z : m_library->zones()) {
            switch (z.kind) {
            case store::ZoneKind::Private:
                libraryZones << z.name;
                break;
            case store::ZoneKind::SharedLibrary:
                libraryZones << z.name;
                shared.append(QVariantMap{{u"key"_s, QString(u"zone:"_s + z.name)}, {u"title"_s, i18nc("@item:inlistbox", "Shared Library")}});
                break;
            case store::ZoneKind::SharedStream:
                anyStream = true;
                break;
            }
        }
    }
    // Shared albums are not part of the timeline; with none, "all zones" is the same and cheaper.
    const QStringList zones = anyStream ? libraryZones : QStringList();
    const bool zonesChangedForViews = zones != m_libraryZones;
    m_libraryZones = zones;
    m_sharedLibraries = shared;
    Q_EMIT zonesChanged();
    return zonesChangedForViews;
}

void AppController::onAccountChanged()
{
    if (!m_account || !m_storage) {
        Q_EMIT libraryAvailableChanged();
        return;
    }
    const AccountController::Status status = m_account->status();
    const QString dsid = m_account->knownDsid();
    if (!dsid.isEmpty()) {
        openAccountLibrary(dsid);
    }
    if (status == AccountController::Status::SignedIn && m_library) {
        startPipeline();
        // One account at a time: data of any other account (a previous
        // sign-in with another Apple ID, or an older version) goes.
        QStringList others = m_storage->keys();
        others.removeIf([this](const QString &key) {
            return key == m_accountKey || m_removingKeys.contains(key);
        });
        if (!others.isEmpty() || !m_legacyChecked) {
            removeAccountData(others);
        }
    } else if (status != AccountController::Status::SignedIn) {
        stopPipeline();
    }
    if (m_engineStatus) {
        m_engineStatus->setOffline(status == AccountController::Status::Offline);
        m_engineStatus->setConnecting(status == AccountController::Status::Restoring || status == AccountController::Status::Reconnecting);
    }
    Q_EMIT libraryAvailableChanged();
}

bool AppController::openAccountLibrary(const QString &dsid)
{
    const QString key = m_storage->keyFor(dsid);
    if (key.isEmpty()) {
        qCWarning(lcApp) << "cannot derive the account directory";
        return false;
    }
    if (key == m_accountKey && m_library) {
        return true;
    }
    if (m_removingKeys.contains(key)) {
        return false; // reopened (empty) once the removal finished
    }
    closeLibrary();
    const AccountStorage::Opened opened = m_storage->open(key);
    if (!opened.library) {
        qCCritical(lcApp) << "cannot open the account library:" << opened.error;
        return false;
    }
    m_accountKey = key;
    useLibrary(opened.library, opened.cache);
    qCInfo(lcApp) << "opened the account library";
    return true;
}

void AppController::useLibrary(const std::shared_ptr<store::Library> &library, const std::shared_ptr<store::ThumbnailCache> &cache)
{
    ++m_libraryGeneration;
    m_library = library;
    m_cache = cache;
    if (m_cache) {
        m_cache->setCapacity(m_settings->cacheLimitBytes());
    }
    m_viewer->setLibrary(m_library);
    m_downloads->setLibrary(m_library);
    m_resolver->setLibrary(m_library);
    m_writes->setLibrary(m_library);
    setThumbnailSource(new CacheThumbnailSource(m_library, m_cache));
    if (m_engineStatus) {
        m_engineStatus->setLibrary(m_library);
    }
    reloadZones();
    m_albums->setLibrary(m_library);
    m_sharedAlbums->setLibrary(m_library);
    m_photos->setLibrary(m_library);
    showView(u"library"_s);
    m_broker->retryFailed();
    verifyLocalFiles();
    refreshCacheUsage();
    Q_EMIT libraryReplaced();
    Q_EMIT libraryAvailableChanged();
}

void AppController::closeLibrary()
{
    stopPipeline();
    if (!m_library && !m_cache) {
        return;
    }
    if (m_cache) {
        m_cache->flush();
    }
    useLibrary(nullptr, nullptr);
}

void AppController::startPipeline()
{
    if (m_engine || !m_account || !m_library || !m_cache) {
        return;
    }
    qCInfo(lcApp) << "starting sync";
    m_client = new icloud::PhotosClient(m_account->session(), this);
    m_engine = new sync::SyncEngine(m_client, m_library, this);
    m_fetcher = new sync::MediaFetcher(m_client, m_library, m_cache, m_downloaderFactory ? m_downloaderFactory() : nullptr, this);
    m_fetcher->setDownloadDirectory(m_settings->downloadFolder());
    {
        sync::SyncEngine::Options o = m_engine->options();
        o.pollIntervalMs = m_settings->syncIntervalMinutes() * 60 * 1000;
        m_engine->setOptions(o);
    }
    if (m_configurePipeline) {
        m_configurePipeline(m_client, m_engine, m_fetcher);
    }
    setThumbnailSource(new FetcherThumbnailSource(m_fetcher));
    if (m_engineStatus) {
        m_engineStatus->setEngine(m_engine);
    }
    m_resolver->setFetcher(m_fetcher);
    m_downloads->setFetcher(m_fetcher);
    m_mutator = new sync::Mutator(m_client, m_library, this);
    m_uploader = new sync::Uploader(m_client, m_library, m_mutator, m_uploadTransportFactory ? m_uploadTransportFactory() : nullptr, this);
    auto assetsWritten = [this]() {
        writesChangedStore(true, false);
    };
    auto albumsWritten = [this]() {
        writesChangedStore(true, true);
    };
    connect(m_mutator, &sync::Mutator::assetsChanged, this, assetsWritten);
    connect(m_mutator, &sync::Mutator::albumsChanged, this, albumsWritten);
    connect(m_uploader, &sync::Uploader::assetsChanged, this, assetsWritten);
    connect(m_uploader, &sync::Uploader::albumsChanged, this, albumsWritten);
    if (m_configureWrites) {
        m_configureWrites(m_mutator, m_uploader);
    }
    m_writes->setPipeline(m_mutator, m_uploader);
    m_broker->retryFailed();
    m_engine->start();
    Q_EMIT onlineChanged();
}

void AppController::stopPipeline()
{
    if (!m_engine) {
        return;
    }
    qCInfo(lcApp) << "stopping sync";
    if (m_engineStatus) {
        m_engineStatus->setEngine(nullptr);
    }
    // Back to cached thumbnails only; the fetcher's adapter goes with the old source.
    setThumbnailSource(new CacheThumbnailSource(m_library, m_cache));
    m_downloads->setFetcher(nullptr);
    m_resolver->setFetcher(nullptr);
    m_writes->setPipeline(nullptr, nullptr);
    m_engine->stop();
    m_fetcher->cancelAllThumbnails();
    // This may run inside a signal of these very objects (a session that
    // expired): delete them from the event loop, and run whatever waits for
    // them (removing the account's files) only once they are gone.
    for (QObject *o : {static_cast<QObject *>(m_uploader),
                       static_cast<QObject *>(m_mutator),
                       static_cast<QObject *>(m_fetcher),
                       static_cast<QObject *>(m_engine),
                       static_cast<QObject *>(m_client)}) {
        disconnect(o, nullptr, this, nullptr);
        m_dying.append(o);
        connect(o, &QObject::destroyed, this, [this]() {
            m_dying.removeIf([](const QPointer<QObject> &p) {
                return p.isNull();
            });
            if (m_dying.isEmpty()) {
                const auto waiting = std::exchange(m_afterPipelineGone, {});
                for (const auto &fn : waiting) {
                    fn();
                }
            }
        });
        o->deleteLater();
    }
    m_uploader = nullptr;
    m_mutator = nullptr;
    m_fetcher = nullptr;
    m_engine = nullptr;
    m_client = nullptr;
    Q_EMIT onlineChanged();
}

void AppController::afterPipelineGone(std::function<void()> fn)
{
    m_dying.removeIf([](const QPointer<QObject> &p) {
        return p.isNull();
    });
    if (m_dying.isEmpty()) {
        fn();
    } else {
        m_afterPipelineGone.append(std::move(fn));
    }
}

void AppController::removeAccountData(const QStringList &keys)
{
    const bool legacy = !m_legacyChecked;
    m_legacyChecked = true;
    if (keys.isEmpty() && !legacy) {
        return;
    }
    const std::shared_ptr<AccountStorage> storage = m_storage;
    QPointer<AppController> self(this);
    for (const QString &key : keys) {
        m_removingKeys.insert(key);
    }
    afterPipelineGone([storage, keys, legacy, self]() {
        QThread *thread = QThread::create([storage, keys, legacy]() {
            for (const QString &key : keys) {
                storage->remove(key);
            }
            if (legacy) {
                storage->removeLegacy();
            }
        });
        thread->setObjectName(u"nimbus-remove-account"_s);
        QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        if (self) {
            QObject::connect(thread, &QThread::finished, self, [self, keys]() {
                for (const QString &key : keys) {
                    self->m_removingKeys.remove(key);
                }
                if (!keys.isEmpty()) {
                    Q_EMIT self->accountDataRemoved();
                    self->onAccountChanged(); // the same account may have signed in again meanwhile
                }
            });
        }
        thread->start();
    });
}

void AppController::accountSignedOut()
{
    if (!m_storage) {
        return;
    }
    // Keep nothing of the account: its library and thumbnails go (off the GUI
    // thread, once the pipeline is gone). Downloaded originals stay.
    qCInfo(lcApp) << "signed out; removing the account's local library and thumbnails";
    const QString key = m_accountKey;
    closeLibrary();
    m_accountKey.clear();
    if (!key.isEmpty()) {
        removeAccountData({key});
    }
    Q_EMIT libraryAvailableChanged();
}
