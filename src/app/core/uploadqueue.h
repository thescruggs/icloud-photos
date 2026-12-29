// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QStringList>

#include <memory>

namespace sync
{
class Uploader;
}

/// What a run of uploads produced, for one completion notification.
struct UploadSummary {
    int uploaded = 0; ///< new in iCloud
    int duplicates = 0; ///< iCloud already had them
    int failed = 0; ///< refused, failed or interrupted (not cancelled)
    QString firstFileName;
};

/// Tells the user that uploads finished. The app uses KNotification
/// (event "uploadFinished"); tests record the calls.
class UploadNotifier
{
public:
    virtual ~UploadNotifier();
    virtual void notifyFinished(const UploadSummary &summary) = 0;
};

class KNotificationUploadNotifier : public UploadNotifier
{
public:
    void notifyFinished(const UploadSummary &summary) override;
};

/**
 * The upload queue, exposed to QML as App.writes.uploads (one row per file).
 *
 * Each file goes to sync::Uploader as its own batch (the uploader runs
 * batches one after the other, in order), so one file can be cancelled
 * without the others. Files are checked first (Uploader::checkFile): a file
 * that cannot be uploaded gets a Failed row with the reason and is never
 * sent. When the uploader goes away (sign-out, going offline) the rows it
 * had not finished fail as interrupted; Try Again sends them again (iCloud
 * recognises a file it already has, so nothing is added twice).
 *
 * A run starts when something is added while nothing is active and ends when
 * nothing is queued or uploading; each run gets one notification.
 */
class UploadQueue : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int activeCount READ activeCount NOTIFY statsChanged)
    Q_PROPERTY(int failedCount READ failedCount NOTIFY statsChanged)
    Q_PROPERTY(int finishedCount READ finishedCount NOTIFY statsChanged)
    Q_PROPERTY(int duplicateCount READ duplicateCount NOTIFY statsChanged)
    /// 0..1 over the active run.
    Q_PROPERTY(double progress READ progress NOTIFY statsChanged)
public:
    enum class State {
        Queued,
        Uploading,
        Finished, ///< new in iCloud
        Duplicate, ///< iCloud already had it
        Failed,
        Cancelled,
    };
    Q_ENUM(State)

    enum Role {
        PathRole = Qt::UserRole + 1,
        FileNameRole,
        StateRole, ///< State as int
        ProgressRole, ///< 0..1
        SentRole,
        TotalRole,
        MessageRole, ///< failure reason or a note (English, from sync::Uploader)
        AlbumIdRole,
        AssetIdRole, ///< local id once stored
        AddedToAlbumRole,
    };
    Q_ENUM(Role)

    explicit UploadQueue(QObject *parent = nullptr);
    ~UploadQueue() override;

    /// The uploader to use (null while no pipeline runs). Not owned.
    void setUploader(sync::Uploader *uploader);
    void setNotifier(std::unique_ptr<UploadNotifier> notifier);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const;
    int activeCount() const;
    int failedCount() const;
    int finishedCount() const;
    int duplicateCount() const;
    double progress() const;

    /// Check and queue files; returns how many were queued (the rest have Failed rows).
    int add(const QStringList &paths, qint64 albumId = 0);
    Q_INVOKABLE void cancel(int row);
    Q_INVOKABLE void cancelAll();
    Q_INVOKABLE void retry(int row);
    /// Remove finished, duplicate, failed and cancelled rows.
    Q_INVOKABLE void clearInactive();
    Q_INVOKABLE int stateAt(int row) const;

Q_SIGNALS:
    void countChanged();
    void statsChanged();
    void runFinished(const UploadSummary &summary);

private:
    struct Item {
        QString path;
        QString fileName;
        State state = State::Queued;
        qint64 sent = 0;
        qint64 total = 0;
        QString message;
        qint64 albumId = 0;
        qint64 assetId = 0;
        bool addedToAlbum = false;
        quint64 batch = 0; ///< uploader batch id while queued or uploading
        bool inRun = false;
    };

    bool isActive(const Item &item) const;
    void submit(int row);
    int rowOfBatch(quint64 batch) const;
    void changed(int row);
    void markRunning();
    void endRunIfIdle();
    void onProgress(quint64 batch, qint64 sent, qint64 total);
    void onFileFinished(quint64 batch, bool ok, bool duplicate, bool cancelled, const QString &message, qint64 assetId, bool addedToAlbum);

    QPointer<sync::Uploader> m_uploader;
    std::unique_ptr<UploadNotifier> m_notifier;
    QList<Item> m_items;
    bool m_running = false;
    UploadSummary m_run;
};

Q_DECLARE_METATYPE(UploadSummary)
