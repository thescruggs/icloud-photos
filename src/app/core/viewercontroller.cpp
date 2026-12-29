// SPDX-License-Identifier: GPL-3.0-or-later
#include "viewercontroller.h"

#include "appsettings.h"
#include "downloadmanager.h"
#include "photomodel.h"
#include "streamresolver.h"

#include <store/library.h>

#include <KFormat>
#include <KLocalizedString>

#include <QDir>
#include <QFileInfo>
#include <QLocale>
#include <QLoggingCategory>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcViewer, "nimbus.app.viewer", QtInfoMsg)

namespace
{
QString kindText(const store::Asset &a)
{
    QStringList parts;
    switch (a.mediaKind) {
    case store::MediaKind::Video:
        parts << i18nc("@info media kind", "Video");
        break;
    case store::MediaKind::LivePhoto:
        parts << i18nc("@info media kind", "Live Photo");
        break;
    case store::MediaKind::Photo:
        parts << i18nc("@info media kind", "Photo");
        break;
    }
    if (a.flags.testFlag(store::AssetFlag::Screenshot)) {
        parts << i18nc("@info media kind", "Screenshot");
    }
    if (a.flags.testFlag(store::AssetFlag::Panorama)) {
        parts << i18nc("@info media kind", "Panorama");
    }
    if (a.flags.testFlag(store::AssetFlag::Portrait)) {
        parts << i18nc("@info media kind", "Portrait");
    }
    if (a.flags.testFlag(store::AssetFlag::Burst)) {
        parts << i18nc("@info media kind", "Burst");
    }
    if (a.flags.testFlag(store::AssetFlag::SloMo)) {
        parts << i18nc("@info media kind", "Slow motion");
    }
    if (a.flags.testFlag(store::AssetFlag::TimeLapse)) {
        parts << i18nc("@info media kind", "Time-lapse");
    }
    if (a.adjusted) {
        parts << i18nc("@info media kind", "Edited");
    }
    return parts.join(i18nc("separator of media kind words", ", "));
}

QString typeText(const QString &uti)
{
    if (uti == "public.heic"_L1) {
        return u"HEIC"_s;
    }
    if (uti == "public.jpeg"_L1) {
        return u"JPEG"_s;
    }
    if (uti == "public.png"_L1) {
        return u"PNG"_s;
    }
    if (uti == "com.apple.quicktime-movie"_L1) {
        return u"QuickTime"_s;
    }
    if (uti == "public.mpeg-4"_L1) {
        return u"MPEG-4"_s;
    }
    return uti;
}

QString durationText(qint64 ms)
{
    const qint64 total = (ms + 500) / 1000;
    const qint64 h = total / 3600;
    const qint64 m = (total / 60) % 60;
    const qint64 s = total % 60;
    if (h > 0) {
        return u"%1:%2:%3"_s.arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    }
    return u"%1:%2"_s.arg(m).arg(s, 2, 10, QLatin1Char('0'));
}
} // namespace

ViewerController::ViewerController(PhotoModel *photos, QObject *parent)
    : QObject(parent)
    , m_photos(photos)
{
    m_pool.setMaxThreadCount(1);
    m_pool.setObjectName(u"ViewerDetails"_s);
    connect(m_photos, &PhotoModel::countChanged, this, &ViewerController::countChanged);
    connect(m_photos, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex &first, const QModelIndex &last) {
        if (m_pendingIndex >= first.row() && m_pendingIndex <= last.row()) {
            resolvePending();
        }
    });
    connect(m_photos, &PhotoModel::refreshed, this, [this]() {
        if (m_active && m_assetId > 0) {
            m_photos->locate(m_assetId);
        }
    });
    connect(m_photos, &PhotoModel::indexFound, this, [this](qint64 assetId, int row) {
        if (!m_active || assetId != m_assetId) {
            return;
        }
        if (row >= 0) {
            if (row != m_index) {
                m_index = row;
                m_pendingIndex = -1;
                Q_EMIT currentIndexChanged();
                prefetchAround();
            }
        } else if (m_photos->count() > 0) {
            // The asset left the view (deleted elsewhere): show what is now there.
            setCurrentIndex(std::clamp(m_index, 0, m_photos->count() - 1));
        } else {
            close();
        }
    });
    connect(m_photos, &PhotoModel::viewChanged, this, [this]() {
        if (m_active) {
            close();
        }
    });
}

ViewerController::~ViewerController()
{
    m_pool.clear();
    m_pool.waitForDone();
}

void ViewerController::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
    if (m_active) {
        close();
    }
}

void ViewerController::setStreamResolver(StreamResolver *resolver)
{
    m_resolver = resolver;
}

void ViewerController::setSettings(AppSettings *settings)
{
    m_settings = settings;
}

void ViewerController::setDownloads(DownloadManager *downloads)
{
    if (m_downloads) {
        disconnect(m_downloads, nullptr, this, nullptr);
    }
    m_downloads = downloads;
    if (m_downloads) {
        connect(m_downloads, &DownloadManager::assetChanged, this, [this](qint64 id) {
            if (id == m_assetId) {
                Q_EMIT downloadChanged();
            }
        });
        connect(m_downloads, &DownloadManager::downloadFinished, this, [this](qint64 id) {
            if (id == m_assetId) {
                reloadDetails();
            }
        });
    }
}

void ViewerController::setPrefetcher(std::function<void(qint64)> prefetch)
{
    m_prefetch = std::move(prefetch);
}

void ViewerController::setPrefetchDistance(int n)
{
    m_prefetchDistance = std::max(0, n);
}

bool ViewerController::isActive() const
{
    return m_active;
}

int ViewerController::currentIndex() const
{
    return m_index;
}

int ViewerController::count() const
{
    return m_photos->count();
}

qint64 ViewerController::assetId() const
{
    return m_assetId;
}

int ViewerController::mediaKind() const
{
    return m_mediaKind;
}

bool ViewerController::detailsLoaded() const
{
    return m_detailsLoaded;
}

QVariantMap ViewerController::details() const
{
    return m_details;
}

QString ViewerController::localPath() const
{
    return m_localPath;
}

QString ViewerController::localVideoPath() const
{
    return m_localVideoPath;
}

int ViewerController::originalWidth() const
{
    return m_width;
}

int ViewerController::originalHeight() const
{
    return m_height;
}

QUrl ViewerController::videoSource() const
{
    return m_videoSource;
}

bool ViewerController::isVideoLoading() const
{
    return m_videoLoading;
}

QString ViewerController::videoError() const
{
    return m_videoError;
}

QString ViewerController::videoVariant() const
{
    return m_videoVariant;
}

int ViewerController::downloadState() const
{
    return m_downloads ? m_downloads->stateOf(m_assetId) : -1;
}

double ViewerController::downloadProgress() const
{
    return m_downloads ? m_downloads->progressOf(m_assetId) : 0.0;
}

bool ViewerController::isFavorite() const
{
    return m_favorite;
}

QString ViewerController::zone() const
{
    return m_zone;
}

void ViewerController::noteFavorite(qint64 assetId, bool favorite)
{
    if (assetId != m_assetId) {
        return;
    }
    m_details[u"favorite"_s] = favorite;
    if (m_favorite != favorite) {
        m_favorite = favorite;
        Q_EMIT favoriteChanged();
    }
    Q_EMIT detailsChanged();
}

void ViewerController::open(qint64 assetId, int indexHint)
{
    if (assetId <= 0) {
        return;
    }
    const bool wasActive = m_active;
    m_active = true;
    if (indexHint >= 0 && indexHint < m_photos->count() && m_photos->assetIdAt(indexHint) == assetId) {
        m_index = indexHint;
        m_pendingIndex = -1;
        Q_EMIT currentIndexChanged();
    } else {
        m_photos->locate(assetId); // indexFound sets the row
    }
    setAsset(assetId);
    prefetchAround();
    if (!wasActive) {
        Q_EMIT activeChanged();
    }
}

void ViewerController::close()
{
    if (!m_active) {
        return;
    }
    m_active = false;
    m_pendingIndex = -1;
    resetVideo();
    Q_EMIT activeChanged();
    Q_EMIT closed(m_index);
}

void ViewerController::setCurrentIndex(int index)
{
    const int n = m_photos->count();
    if (n <= 0) {
        return;
    }
    index = std::clamp(index, 0, n - 1);
    if (index == m_index && m_pendingIndex < 0 && m_assetId > 0) {
        return;
    }
    m_index = index;
    Q_EMIT currentIndexChanged();
    const qint64 id = m_photos->assetIdAt(index);
    if (id > 0) {
        m_pendingIndex = -1;
        setAsset(id);
        prefetchAround();
    } else {
        m_pendingIndex = index; // its page is loading; dataChanged resolves it
    }
}

bool ViewerController::next()
{
    if (m_index < 0 || m_index + 1 >= m_photos->count()) {
        return false;
    }
    setCurrentIndex(m_index + 1);
    return true;
}

bool ViewerController::previous()
{
    if (m_index <= 0) {
        return false;
    }
    setCurrentIndex(m_index - 1);
    return true;
}

void ViewerController::resolvePending()
{
    if (m_pendingIndex < 0) {
        return;
    }
    const qint64 id = m_photos->assetIdAt(m_pendingIndex);
    if (id > 0) {
        m_pendingIndex = -1;
        setAsset(id);
        prefetchAround();
    }
}

void ViewerController::prefetchAround()
{
    if (!m_prefetch || m_index < 0) {
        return;
    }
    if (m_assetId > 0) {
        m_prefetch(m_assetId);
    }
    for (int d = 1; d <= m_prefetchDistance; ++d) {
        for (const int i : {m_index + d, m_index - d}) {
            if (i < 0 || i >= m_photos->count()) {
                continue;
            }
            const qint64 id = m_photos->assetIdAt(i); // 0 = page loading; it is asked for then
            if (id > 0) {
                m_prefetch(id);
            }
        }
    }
}

void ViewerController::setAsset(qint64 assetId)
{
    if (assetId == m_assetId && m_detailsLoaded) {
        return;
    }
    m_assetId = assetId;
    ++m_generation;
    m_mediaKind = 0;
    m_favorite = false;
    m_zone.clear();
    if (m_index >= 0 && m_photos->assetIdAt(m_index) == assetId) {
        const QModelIndex idx = m_photos->index(m_index);
        m_mediaKind = m_photos->data(idx, PhotoModel::MediaKindRole).toInt();
        m_favorite = m_photos->data(idx, PhotoModel::FavoriteRole).toBool();
        m_zone = m_photos->data(idx, PhotoModel::ZoneRole).toString();
    }
    m_detailsLoaded = false;
    m_details.clear();
    m_localPath.clear();
    m_localVideoPath.clear();
    m_width = 0;
    m_height = 0;
    resetVideo();
    Q_EMIT currentChanged();
    Q_EMIT detailsChanged();
    Q_EMIT downloadChanged();
    Q_EMIT favoriteChanged();
    reloadDetails();
}

void ViewerController::reloadDetails()
{
    if (!m_library || m_assetId <= 0) {
        return;
    }
    struct Result {
        bool found = false;
        QVariantMap details;
        QString localPath;
        QString localVideo;
        int width = 0;
        int height = 0;
        int kind = 0;
    };
    const auto lib = m_library;
    const qint64 id = m_assetId;
    const quint64 gen = m_generation;
    ViewerController *that = this; // the pool is ours and waited for in the destructor
    m_pool.start([that, lib, id, gen]() {
        Result r;
        const auto a = lib->asset(id);
        if (a) {
            r.found = true;
            r.kind = int(a->mediaKind);
            r.width = a->width;
            r.height = a->height;
            QVariantMap d;
            d[u"fileName"_s] = a->filename.isEmpty() ? a->recordName : a->filename;
            const QDateTime local = a->assetDate.toLocalTime();
            d[u"date"_s] = local;
            d[u"dateText"_s] = a->assetDate.isValid() ? QLocale().toString(local.date(), QLocale::LongFormat) : QString();
            d[u"timeText"_s] = a->assetDate.isValid() ? QLocale().toString(local.time(), QLocale::ShortFormat) : QString();
            if (a->width > 0 && a->height > 0) {
                d[u"dimensionsText"_s] = i18nc("@info image size in pixels, %1 width, %2 height, %3 megapixels",
                                               "%1 × %2 (%3 MP)",
                                               a->width,
                                               a->height,
                                               QLocale().toString(double(a->width) * double(a->height) / 1e6, 'f', 1));
            }
            if (a->fileSize > 0) {
                d[u"sizeText"_s] = KFormat().formatByteSize(double(a->fileSize));
            }
            d[u"kindText"_s] = kindText(*a);
            d[u"typeText"_s] = typeText(a->itemType);
            if (a->mediaKind == store::MediaKind::Video && a->durationMs > 0) {
                d[u"durationText"_s] = durationText(a->durationMs);
            }
            if (a->location) {
                d[u"locationText"_s] = u"%1, %2"_s.arg(QLocale().toString(a->location->latitude, 'f', 5), QLocale().toString(a->location->longitude, 'f', 5));
                d[u"latitude"_s] = a->location->latitude;
                d[u"longitude"_s] = a->location->longitude;
            }
            if (!a->caption.isEmpty()) {
                d[u"caption"_s] = a->caption;
            }
            d[u"favorite"_s] = a->favorite;
            d[u"edited"_s] = a->adjusted;
            const auto zone = lib->zone(a->zone);
            d[u"shared"_s] = zone && zone->kind != store::ZoneKind::Private;
            // A shared album's items are iCloud's shared copies, not your originals.
            const bool sharedAlbum = zone && zone->kind == store::ZoneKind::SharedStream;
            d[u"sharedAlbum"_s] = sharedAlbum;
            d[u"zone"_s] = a->zone;
            // Download state, checked against the disk.
            int state = int(a->local.state);
            if (a->local.state == store::DownloadState::Downloaded) {
                if (QFileInfo::exists(a->local.path)) {
                    r.localPath = a->local.path;
                    if (a->mediaKind == store::MediaKind::LivePhoto) {
                        r.localVideo = pairedVideoFor(a->local.path);
                    }
                } else {
                    state = int(store::DownloadState::Missing);
                }
            }
            d[u"downloadState"_s] = state;
            d[u"localPath"_s] = r.localPath;
            d[u"localStale"_s] = !r.localPath.isEmpty() && a->isLocalStale();
            // Albums (and shared albums) holding it: one query.
            QStringList albums;
            for (const store::Album &album : lib->albumsContaining(id)) {
                if (album.kind == store::AlbumKind::Album || album.kind == store::AlbumKind::SharedAlbum) {
                    albums << album.name;
                }
                if (album.kind == store::AlbumKind::SharedAlbum) {
                    d[u"sharedAlbumName"_s] = album.name;
                }
            }
            d[u"albums"_s] = albums;
            if (sharedAlbum) {
                // What a download saves: the original only if iCloud offers one for it.
                d[u"copyKind"_s] = a->resource(store::ResourceKind::Original) ? u"original"_s : u"reduced"_s;
            }
            r.details = d;
        }
        QMetaObject::invokeMethod(
            that,
            [that, r, id, gen]() {
                if (gen != that->m_generation || id != that->m_assetId) {
                    return;
                }
                that->m_detailsLoaded = r.found;
                that->m_details = r.details;
                that->m_localPath = r.localPath;
                that->m_localVideoPath = r.localVideo;
                that->m_width = r.width;
                that->m_height = r.height;
                if (r.found && r.kind != that->m_mediaKind) {
                    that->m_mediaKind = r.kind;
                    Q_EMIT that->currentChanged();
                }
                if (r.found) {
                    const bool favorite = r.details.value(u"favorite"_s).toBool();
                    const QString zone = r.details.value(u"zone"_s).toString();
                    if (favorite != that->m_favorite || zone != that->m_zone) {
                        that->m_favorite = favorite;
                        that->m_zone = zone;
                        Q_EMIT that->favoriteChanged();
                    }
                }
                Q_EMIT that->detailsChanged();
            },
            Qt::QueuedConnection);
    });
}

QString ViewerController::pairedVideoFor(const QString &stillPath)
{
    const QFileInfo still(stillPath);
    const QString stem = still.absolutePath() + u'/' + still.completeBaseName();
    for (const char *ext : {".MOV", ".mov", ".MP4", ".mp4"}) {
        const QString candidate = stem + QLatin1StringView(ext);
        if (QFileInfo::exists(candidate)) {
            return candidate;
        }
    }
    return {};
}

void ViewerController::resetVideo()
{
    const bool had = !m_videoSource.isEmpty() || m_videoLoading || !m_videoError.isEmpty();
    m_videoSource.clear();
    m_videoLoading = false;
    m_videoError.clear();
    m_videoVariant.clear();
    m_videoRefreshed = false;
    if (had) {
        Q_EMIT videoChanged();
    }
}

void ViewerController::loadVideo()
{
    if (m_assetId <= 0) {
        return;
    }
    if (!m_videoSource.isEmpty() || m_videoLoading) {
        return;
    }
    resolveVideo(false);
}

void ViewerController::resolveVideo(bool force)
{
    const bool live = m_mediaKind == int(store::MediaKind::LivePhoto);
    // Downloaded: the local file (no network, any quality).
    const QString local = live ? m_localVideoPath : (m_mediaKind == int(store::MediaKind::Video) ? m_localPath : QString());
    if (!local.isEmpty() && !force) {
        m_videoSource = QUrl::fromLocalFile(local);
        m_videoVariant = u"local"_s;
        m_videoLoading = false;
        m_videoError.clear();
        Q_EMIT videoChanged();
        return;
    }
    if (!m_resolver) {
        m_videoError = i18nc("@info", "This video cannot be streamed right now.");
        Q_EMIT videoChanged();
        return;
    }
    QList<store::ResourceKind> kinds;
    if (live) {
        kinds = {store::ResourceKind::LiveVideo};
    } else {
        const bool small = m_settings && m_settings->preferSmallVideo();
        kinds = small ? QList<store::ResourceKind>{store::ResourceKind::VideoSmall, store::ResourceKind::VideoMedium}
                      : QList<store::ResourceKind>{store::ResourceKind::VideoMedium, store::ResourceKind::VideoSmall};
        kinds << store::ResourceKind::Original;
    }
    m_videoLoading = true;
    m_videoError.clear();
    m_videoSource.clear();
    Q_EMIT videoChanged();
    const qint64 id = m_assetId;
    const quint64 gen = m_generation;
    m_resolver->resolve(id, kinds, force, this, [this, id, gen](const QUrl &url, store::ResourceKind kind, const QString &error) {
        if (gen != m_generation || id != m_assetId) {
            return;
        }
        m_videoLoading = false;
        if (url.isEmpty()) {
            qCInfo(lcViewer) << "cannot stream" << id << error;
            m_videoError = error;
        } else {
            m_videoSource = url;
            switch (kind) {
            case store::ResourceKind::VideoSmall:
                m_videoVariant = u"small"_s;
                break;
            case store::ResourceKind::VideoMedium:
                m_videoVariant = u"medium"_s;
                break;
            case store::ResourceKind::LiveVideo:
                m_videoVariant = u"live"_s;
                break;
            default:
                m_videoVariant = u"original"_s;
                break;
            }
        }
        Q_EMIT videoChanged();
    });
}

void ViewerController::playbackFailed(const QString &error)
{
    if (m_videoVariant == "local"_L1 || m_videoRefreshed) {
        qCInfo(lcViewer) << "playback failed:" << error;
        m_videoError = error.isEmpty() ? i18nc("@info", "The video cannot be played.") : error;
        m_videoSource.clear();
        Q_EMIT videoChanged();
        return;
    }
    // A signed URL that expired answers with an HTTP error: get a fresh one, once.
    qCInfo(lcViewer) << "playback failed, refreshing the streaming address:" << error;
    m_videoRefreshed = true;
    resolveVideo(true);
}
