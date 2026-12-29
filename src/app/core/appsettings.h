// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <KSharedConfig>

#include <QObject>
#include <QString>

/**
 * User settings, stored with KConfig (group "General" of nimbusphotosrc, or
 * whatever config the app hands in: developer modes keep theirs in their
 * own directory). Exposed to QML as App.settings. Every setter writes and
 * syncs at once and emits its change signal; AppController applies changes
 * live to the pipeline (MediaFetcher, ThumbnailCache, SyncEngine).
 */
class AppSettings : public QObject
{
    Q_OBJECT
    /// Where originals are downloaded.
    Q_PROPERTY(QString downloadFolder READ downloadFolder WRITE setDownloadFolder NOTIFY downloadFolderChanged)
    Q_PROPERTY(QString defaultDownloadFolder READ defaultDownloadFolder CONSTANT)
    /// Thumbnail (and medium rendition) cache limit in MiB.
    Q_PROPERTY(int cacheLimitMiB READ cacheLimitMiB WRITE setCacheLimitMiB NOTIFY cacheLimitChanged)
    /// Grid zoom step (index into the grid's cell sizes).
    Q_PROPERTY(int gridZoom READ gridZoom WRITE setGridZoom NOTIFY gridZoomChanged)
    /// Streamed (not downloaded) videos use the small rendition instead of the medium one.
    Q_PROPERTY(bool preferSmallVideo READ preferSmallVideo WRITE setPreferSmallVideo NOTIFY preferSmallVideoChanged)
    /// Minutes between automatic syncs; 0 = only when asked.
    Q_PROPERTY(int syncIntervalMinutes READ syncIntervalMinutes WRITE setSyncIntervalMinutes NOTIFY syncIntervalChanged)
    /// Write actions (favorite, albums, upload) may change the iCloud library. Off by default.
    Q_PROPERTY(bool allowLibraryChanges READ allowLibraryChanges WRITE setAllowLibraryChanges NOTIFY allowLibraryChangesChanged)
public:
    static constexpr int DefaultCacheLimitMiB = 2048;
    static constexpr int MinCacheLimitMiB = 64;
    static constexpr int MaxCacheLimitMiB = 512 * 1024;
    static constexpr int DefaultGridZoom = 2;
    static constexpr int MaxGridZoom = 5;
    static constexpr int DefaultSyncIntervalMinutes = 5;
    static constexpr int MaxSyncIntervalMinutes = 24 * 60;

    /// config null = KSharedConfig::openConfig() (nimbusphotosrc).
    /// defaultDownloadFolder empty = store::DownloadPaths::defaultBaseDirectory().
    explicit AppSettings(KSharedConfigPtr config = {}, const QString &defaultDownloadFolder = {}, QObject *parent = nullptr);

    QString downloadFolder() const;
    void setDownloadFolder(const QString &folder);
    QString defaultDownloadFolder() const;

    int cacheLimitMiB() const;
    void setCacheLimitMiB(int mib);
    qint64 cacheLimitBytes() const;

    int gridZoom() const;
    void setGridZoom(int zoom);

    bool preferSmallVideo() const;
    void setPreferSmallVideo(bool small);

    int syncIntervalMinutes() const;
    void setSyncIntervalMinutes(int minutes);

    bool allowLibraryChanges() const;
    void setAllowLibraryChanges(bool allow);

    /// Put every setting back to its default.
    Q_INVOKABLE void resetToDefaults();

    KSharedConfigPtr config() const;

Q_SIGNALS:
    void downloadFolderChanged();
    void cacheLimitChanged();
    void gridZoomChanged();
    void preferSmallVideoChanged();
    void syncIntervalChanged();
    void allowLibraryChangesChanged();

private:
    void write(const char *key, const QVariant &value);

    KSharedConfigPtr m_config;
    QString m_defaultFolder;
};
