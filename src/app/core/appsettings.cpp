// SPDX-License-Identifier: GPL-3.0-or-later
#include "appsettings.h"

#include <store/downloadpaths.h>

#include <KConfigGroup>
#include <kconfig_version.h>

#include <QDir>
#include <QUrl>

#include <algorithm>

using namespace Qt::StringLiterals;

namespace
{
void syncConfig(const KSharedConfigPtr &config)
{
#if KCONFIG_VERSION >= QT_VERSION_CHECK(6, 33, 0)
    config->syncNow();
#else
    config->sync();
#endif
}

constexpr const char *kGroup = "General";
constexpr const char *kDownloadFolder = "DownloadFolder";
constexpr const char *kCacheLimit = "ThumbnailCacheLimitMiB";
constexpr const char *kGridZoom = "GridZoom";
constexpr const char *kSmallVideo = "PreferSmallVideo";
constexpr const char *kSyncInterval = "SyncIntervalMinutes";
constexpr const char *kAllowChanges = "AllowLibraryChanges";
} // namespace

AppSettings::AppSettings(KSharedConfigPtr config, const QString &defaultDownloadFolder, QObject *parent)
    : QObject(parent)
    , m_config(config ? config : KSharedConfig::openConfig())
    , m_defaultFolder(defaultDownloadFolder.isEmpty() ? store::DownloadPaths::defaultBaseDirectory() : defaultDownloadFolder)
{
}

KSharedConfigPtr AppSettings::config() const
{
    return m_config;
}

void AppSettings::write(const char *key, const QVariant &value)
{
    KConfigGroup group(m_config, QLatin1StringView(kGroup));
    group.writeEntry(key, value);
    syncConfig(m_config);
}

QString AppSettings::downloadFolder() const
{
    const QString folder = KConfigGroup(m_config, QLatin1StringView(kGroup)).readPathEntry(kDownloadFolder, QString());
    return folder.isEmpty() ? m_defaultFolder : folder;
}

void AppSettings::setDownloadFolder(const QString &folder)
{
    QString clean = folder;
    if (clean.startsWith("file://"_L1)) {
        clean = QUrl(clean).toLocalFile();
    }
    clean = clean.isEmpty() ? QString() : QDir::cleanPath(clean);
    if (clean == downloadFolder()) {
        return;
    }
    KConfigGroup group(m_config, QLatin1StringView(kGroup));
    if (clean.isEmpty() || clean == m_defaultFolder) {
        group.deleteEntry(kDownloadFolder);
    } else {
        group.writePathEntry(kDownloadFolder, clean);
    }
    syncConfig(m_config);
    Q_EMIT downloadFolderChanged();
}

QString AppSettings::defaultDownloadFolder() const
{
    return m_defaultFolder;
}

int AppSettings::cacheLimitMiB() const
{
    const int v = KConfigGroup(m_config, QLatin1StringView(kGroup)).readEntry(kCacheLimit, DefaultCacheLimitMiB);
    return std::clamp(v, MinCacheLimitMiB, MaxCacheLimitMiB);
}

void AppSettings::setCacheLimitMiB(int mib)
{
    mib = std::clamp(mib, MinCacheLimitMiB, MaxCacheLimitMiB);
    if (mib == cacheLimitMiB()) {
        return;
    }
    write(kCacheLimit, mib);
    Q_EMIT cacheLimitChanged();
}

qint64 AppSettings::cacheLimitBytes() const
{
    return qint64(cacheLimitMiB()) * 1024 * 1024;
}

int AppSettings::gridZoom() const
{
    return std::clamp(KConfigGroup(m_config, QLatin1StringView(kGroup)).readEntry(kGridZoom, DefaultGridZoom), 0, MaxGridZoom);
}

void AppSettings::setGridZoom(int zoom)
{
    zoom = std::clamp(zoom, 0, MaxGridZoom);
    if (zoom == gridZoom()) {
        return;
    }
    write(kGridZoom, zoom);
    Q_EMIT gridZoomChanged();
}

bool AppSettings::preferSmallVideo() const
{
    return KConfigGroup(m_config, QLatin1StringView(kGroup)).readEntry(kSmallVideo, false);
}

void AppSettings::setPreferSmallVideo(bool small)
{
    if (small == preferSmallVideo()) {
        return;
    }
    write(kSmallVideo, small);
    Q_EMIT preferSmallVideoChanged();
}

int AppSettings::syncIntervalMinutes() const
{
    return std::clamp(KConfigGroup(m_config, QLatin1StringView(kGroup)).readEntry(kSyncInterval, DefaultSyncIntervalMinutes), 0, MaxSyncIntervalMinutes);
}

void AppSettings::setSyncIntervalMinutes(int minutes)
{
    minutes = std::clamp(minutes, 0, MaxSyncIntervalMinutes);
    if (minutes == syncIntervalMinutes()) {
        return;
    }
    write(kSyncInterval, minutes);
    Q_EMIT syncIntervalChanged();
}

bool AppSettings::allowLibraryChanges() const
{
    return KConfigGroup(m_config, QLatin1StringView(kGroup)).readEntry(kAllowChanges, false);
}

void AppSettings::setAllowLibraryChanges(bool allow)
{
    if (allow == allowLibraryChanges()) {
        return;
    }
    write(kAllowChanges, allow);
    Q_EMIT allowLibraryChangesChanged();
}

void AppSettings::resetToDefaults()
{
    setDownloadFolder({});
    setCacheLimitMiB(DefaultCacheLimitMiB);
    setGridZoom(DefaultGridZoom);
    setPreferSmallVideo(false);
    setSyncIntervalMinutes(DefaultSyncIntervalMinutes);
    setAllowLibraryChanges(false);
}
