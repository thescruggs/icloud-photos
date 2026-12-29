// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QStringList>
#include <QThreadPool>

#include <functional>
#include <memory>

class KJob;

namespace store
{
class Library;
}
namespace sync
{
class MediaFetcher;
}

/// What a batch of downloads produced, for one completion notification.
struct DownloadSummary {
    int finished = 0;
    int failed = 0;
    QString folder; ///< the folder holding the finished files (their common parent, else the download folder)
    QStringList paths; ///< finished files (primary resources)
    QString firstFileName;
};

/// Tells the user that downloads finished. The app uses KNotification
/// (event "downloadFinished"); tests record the calls.
class DownloadNotifier
{
public:
    virtual ~DownloadNotifier();
    virtual void notifyFinished(const DownloadSummary &summary) = 0;
};

/// KNotification "downloadFinished" with an "Open Folder" action (KIO).
class KNotificationDownloadNotifier : public DownloadNotifier
{
public:
    void notifyFinished(const DownloadSummary &summary) override;
};

/**
 * The download queue, exposed to QML as App.downloads (one row per asset).
 *
 * Wraps sync::MediaFetcher::downloadOriginal: the manager keeps its own
 * queue and hands the fetcher at most maxActive() downloads at a time, so
 * "queued" and "downloading" are known exactly and a pipeline restart
 * (sign-out, session expiry, going offline) puts running items back in the
 * queue: they continue once a fetcher is set again.
 *
 * A batch starts when something is queued while nothing is; it ends when
 * nothing is queued or running. Each batch gets one KJob (registered with
 * the job tracker, so Plasma shows its progress; killing it cancels all) and
 * one completion notification for all of its finished and failed items
 * (cancelled ones do not count). File names and sizes are read from the
 * library on a worker thread.
 */
class DownloadManager : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /// Queued or downloading.
    Q_PROPERTY(int activeCount READ activeCount NOTIFY statsChanged)
    Q_PROPERTY(int failedCount READ failedCount NOTIFY statsChanged)
    Q_PROPERTY(int finishedCount READ finishedCount NOTIFY statsChanged)
    /// Bytes of the current batch (finished items count fully).
    Q_PROPERTY(qint64 receivedBytes READ receivedBytes NOTIFY statsChanged)
    Q_PROPERTY(qint64 totalBytes READ totalBytes NOTIFY statsChanged)
    /// 0..1 over the current batch.
    Q_PROPERTY(double progress READ progress NOTIFY statsChanged)
    /// Items are queued but no fetcher runs (offline or signed out).
    Q_PROPERTY(bool waiting READ isWaiting NOTIFY statsChanged)
public:
    enum class State {
        Queued,
        Downloading,
        Finished,
        Failed,
        Cancelled,
    };
    Q_ENUM(State)

    enum Role {
        AssetIdRole = Qt::UserRole + 1,
        FileNameRole,
        StateRole, ///< State as int
        ReceivedRole,
        TotalRole,
        ProgressRole, ///< 0..1
        ErrorRole, ///< failure reason, for people
        PathRole, ///< the downloaded file
        PairedPathRole, ///< Live Photo video next to it
        EditedRole, ///< the edited version was asked for
    };
    Q_ENUM(Role)

    explicit DownloadManager(QObject *parent = nullptr);
    ~DownloadManager() override;

    void setLibrary(const std::shared_ptr<store::Library> &library);
    /// The fetcher to use (null while no pipeline runs). Not owned.
    void setFetcher(sync::MediaFetcher *fetcher);
    void setNotifier(std::unique_ptr<DownloadNotifier> notifier);
    /// Called with each batch's KJob right after it is created (e.g. to
    /// register it with KIO's job tracker). Null = no job is created.
    void setJobRegistrar(std::function<void(KJob *)> registrar);
    void setMaxActive(int n);
    int maxActive() const;
    /// Folder named by the notification when it cannot be derived from the files.
    void setDownloadFolder(const QString &folder);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const;
    int activeCount() const;
    int failedCount() const;
    int finishedCount() const;
    qint64 receivedBytes() const;
    qint64 totalBytes() const;
    double progress() const;
    bool isWaiting() const;

    /// Queue originals (or the edited versions). Assets already queued or
    /// downloading are left alone; finished, failed or cancelled rows are queued again.
    void download(const QList<qint64> &assetIds, bool edited = false);
    Q_INVOKABLE void downloadAssets(const QVariantList &assetIds, bool edited = false);
    Q_INVOKABLE void cancel(qint64 assetId);
    Q_INVOKABLE void cancelAll();
    Q_INVOKABLE void retry(qint64 assetId);
    Q_INVOKABLE void retryFailed();
    /// Remove finished, failed and cancelled rows.
    Q_INVOKABLE void clearInactive();
    /// State of an asset's row as int, -1 when it has none.
    Q_INVOKABLE int stateOf(qint64 assetId) const;
    Q_INVOKABLE double progressOf(qint64 assetId) const;
    Q_INVOKABLE QString errorOf(qint64 assetId) const;

    /// The KJob of the running batch (tests), or null.
    KJob *currentJob() const;

Q_SIGNALS:
    void countChanged();
    void statsChanged();
    /// An asset's row changed state or progress (for the viewer).
    void assetChanged(qint64 assetId);
    void downloadFinished(qint64 assetId, const QString &path, const QString &pairedVideoPath);
    void batchFinished(const DownloadSummary &summary);

private:
    struct Item {
        qint64 assetId = 0;
        QString fileName;
        State state = State::Queued;
        qint64 received = 0;
        qint64 total = 0;
        QString error;
        QString path;
        QString pairedPath;
        bool edited = false;
        bool submitted = false; ///< handed to the current fetcher
        bool inBatch = false; ///< counts towards the running batch's progress
    };

    int rowOf(qint64 assetId) const;
    void changed(int row);
    void pump();
    void loadInfo(const QList<qint64> &ids);
    void onProgress(qint64 assetId, qint64 received, qint64 total);
    void onFinished(qint64 assetId, const QString &path, const QString &paired);
    void onFailed(qint64 assetId, const QString &reason);
    void beginBatchIfNeeded();
    void endBatchIfIdle();
    void updateJob();
    void reindex();
    void jobKilled();
    friend class DownloadBatchJob;

    std::shared_ptr<store::Library> m_library;
    QPointer<sync::MediaFetcher> m_fetcher;
    std::unique_ptr<DownloadNotifier> m_notifier;
    std::function<void(KJob *)> m_registrar;
    QList<Item> m_items;
    QHash<qint64, int> m_rows;
    int m_maxActive = 2;
    QString m_folder;
    bool m_batchRunning = false;
    DownloadSummary m_batch;
    QPointer<KJob> m_job;
    QThreadPool m_pool;
};

Q_DECLARE_METATYPE(DownloadSummary)
