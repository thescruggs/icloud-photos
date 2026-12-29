// SPDX-License-Identifier: GPL-3.0-or-later
#include "downloadmanager.h"

#include <store/library.h>
#include <sync/mediafetcher.h>

#include <KIO/OpenFileManagerWindowJob>
#include <KIO/OpenUrlJob>
#include <KJob>
#include <KLocalizedString>
#include <KNotification>

#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QUrl>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcDownloads, "nimbus.app.downloads", QtInfoMsg)

DownloadNotifier::~DownloadNotifier() = default;

void KNotificationDownloadNotifier::notifyFinished(const DownloadSummary &s)
{
    auto *n = new KNotification(u"downloadFinished"_s);
    n->setComponentName(u"nimbusphotos"_s);
    n->setIconName(s.failed > 0 && s.finished == 0 ? u"dialog-error"_s : u"folder-download"_s);
    const QString where = QDir::toNativeSeparators(s.folder);
    if (s.finished > 0 && s.failed == 0) {
        n->setTitle(i18ncp("@title notification", "Download finished", "Downloads finished", s.finished));
        n->setText(s.finished == 1 ? i18nc("@info notification, %1 file name, %2 folder", "%1 was saved in %2", s.firstFileName, where)
                                   : i18ncp("@info notification, %2 folder", "%1 item was saved in %2", "%1 items were saved in %2", s.finished, where));
    } else if (s.finished > 0) {
        n->setTitle(i18nc("@title notification", "Some downloads failed"));
        n->setText(i18ncp("@info notification", "%1 item was saved, ", "%1 items were saved, ", s.finished)
                   + i18ncp("@info notification", "%1 failed.", "%1 failed.", s.failed));
    } else {
        n->setTitle(i18ncp("@title notification", "Download failed", "Downloads failed", s.failed));
        n->setText(i18nc("@info notification", "Open the download list in Nimbus Photos to see why and try again."));
    }
    if (s.finished > 0) {
        QList<QUrl> urls;
        for (const QString &p : s.paths) {
            urls << QUrl::fromLocalFile(p);
        }
        n->setUrls(urls);
        const QStringList paths = s.paths;
        const QString folder = s.folder;
        KNotificationAction *open = n->addAction(i18nc("@action:button notification", "Open Folder"));
        QObject::connect(open, &KNotificationAction::activated, [paths, folder]() {
            if (paths.size() == 1) {
                KIO::highlightInFileManager({QUrl::fromLocalFile(paths.constFirst())});
            } else {
                auto *job = new KIO::OpenUrlJob(QUrl::fromLocalFile(folder), u"inode/directory"_s);
                job->start();
            }
        });
    }
    n->sendEvent();
}

/// One batch of downloads, for KIO's job tracker (Plasma's progress popup).
class DownloadBatchJob : public KJob
{
public:
    explicit DownloadBatchJob(DownloadManager *manager)
        : KJob(manager)
        , m_manager(manager)
    {
        setCapabilities(KJob::Killable);
        setFinishedNotificationHidden(true); // the manager sends its own notification
    }

    void start() override
    {
    }

    void update(qint64 received, qint64 total, int filesDone, int filesTotal, const QString &folder)
    {
        if (!m_described) {
            m_described = true;
            Q_EMIT description(this,
                               i18nc("@title job", "Downloading from iCloud"),
                               {i18nc("The destination of a download", "Destination"), QDir::toNativeSeparators(folder)});
        }
        setTotalAmount(KJob::Bytes, qulonglong(std::max<qint64>(0, total)));
        setProcessedAmount(KJob::Bytes, qulonglong(std::max<qint64>(0, received)));
        setTotalAmount(KJob::Items, qulonglong(filesTotal));
        setProcessedAmount(KJob::Items, qulonglong(filesDone));
        setPercent(total > 0 ? qulonglong(received * 100 / total) : 0);
    }

    void finish()
    {
        m_manager = nullptr;
        emitResult();
    }

protected:
    bool doKill() override
    {
        if (m_manager) {
            m_manager->jobKilled();
        }
        m_manager = nullptr;
        return true;
    }

private:
    QPointer<DownloadManager> m_manager;
    bool m_described = false;
};

DownloadManager::DownloadManager(QObject *parent)
    : QAbstractListModel(parent)
    , m_notifier(std::make_unique<KNotificationDownloadNotifier>())
{
    qRegisterMetaType<DownloadSummary>();
    m_pool.setMaxThreadCount(1);
    m_pool.setObjectName(u"DownloadInfo"_s);
}

DownloadManager::~DownloadManager()
{
    m_pool.clear();
    m_pool.waitForDone();
    if (m_job) {
        auto *job = static_cast<DownloadBatchJob *>(m_job.data());
        m_job = nullptr;
        job->finish();
    }
}

void DownloadManager::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
}

void DownloadManager::setFetcher(sync::MediaFetcher *fetcher)
{
    if (m_fetcher == fetcher) {
        return;
    }
    if (m_fetcher) {
        disconnect(m_fetcher, nullptr, this, nullptr);
    }
    // Downloads given to the old fetcher die with it (it removes their
    // partial files); they go back to the queue for the next one.
    for (int i = 0; i < m_items.size(); ++i) {
        Item &it = m_items[i];
        if (it.submitted) {
            it.submitted = false;
            if (it.state == State::Downloading) {
                it.state = State::Queued;
                it.received = 0;
                changed(i);
            }
        }
    }
    m_fetcher = fetcher;
    if (m_fetcher) {
        connect(m_fetcher, &sync::MediaFetcher::downloadProgress, this, &DownloadManager::onProgress);
        connect(m_fetcher, &sync::MediaFetcher::downloadFinished, this, &DownloadManager::onFinished);
        connect(m_fetcher, &sync::MediaFetcher::downloadFailed, this, &DownloadManager::onFailed);
    }
    pump();
    Q_EMIT statsChanged();
}

void DownloadManager::setNotifier(std::unique_ptr<DownloadNotifier> notifier)
{
    m_notifier = std::move(notifier);
}

void DownloadManager::setJobRegistrar(std::function<void(KJob *)> registrar)
{
    m_registrar = std::move(registrar);
}

void DownloadManager::setMaxActive(int n)
{
    m_maxActive = std::max(1, n);
    pump();
}

int DownloadManager::maxActive() const
{
    return m_maxActive;
}

void DownloadManager::setDownloadFolder(const QString &folder)
{
    m_folder = folder;
}

int DownloadManager::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant DownloadManager::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const Item &it = m_items.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case FileNameRole:
        return it.fileName;
    case AssetIdRole:
        return it.assetId;
    case StateRole:
        return int(it.state);
    case ReceivedRole:
        return it.state == State::Finished ? std::max(it.total, it.received) : it.received;
    case TotalRole:
        return it.total;
    case ProgressRole:
        if (it.state == State::Finished) {
            return 1.0;
        }
        return it.total > 0 ? std::clamp(double(it.received) / double(it.total), 0.0, 1.0) : 0.0;
    case ErrorRole:
        return it.error;
    case PathRole:
        return it.path;
    case PairedPathRole:
        return it.pairedPath;
    case EditedRole:
        return it.edited;
    default:
        return {};
    }
}

QHash<int, QByteArray> DownloadManager::roleNames() const
{
    return {
        {AssetIdRole, "assetId"},
        {FileNameRole, "fileName"},
        {StateRole, "downloadState"},
        {ReceivedRole, "received"},
        {TotalRole, "total"},
        {ProgressRole, "progress"},
        {ErrorRole, "error"},
        {PathRole, "path"},
        {PairedPathRole, "pairedPath"},
        {EditedRole, "edited"},
    };
}

int DownloadManager::count() const
{
    return int(m_items.size());
}

int DownloadManager::activeCount() const
{
    int n = 0;
    for (const Item &it : m_items) {
        n += (it.state == State::Queued || it.state == State::Downloading) ? 1 : 0;
    }
    return n;
}

int DownloadManager::failedCount() const
{
    int n = 0;
    for (const Item &it : m_items) {
        n += it.state == State::Failed ? 1 : 0;
    }
    return n;
}

int DownloadManager::finishedCount() const
{
    int n = 0;
    for (const Item &it : m_items) {
        n += it.state == State::Finished ? 1 : 0;
    }
    return n;
}

qint64 DownloadManager::receivedBytes() const
{
    qint64 n = 0;
    for (const Item &it : m_items) {
        if (!it.inBatch) {
            continue;
        }
        if (it.state == State::Finished) {
            n += std::max(it.total, it.received);
        } else if (it.state == State::Downloading) {
            n += it.received;
        }
    }
    return n;
}

qint64 DownloadManager::totalBytes() const
{
    qint64 n = 0;
    for (const Item &it : m_items) {
        if (it.inBatch && (it.state == State::Finished || it.state == State::Downloading || it.state == State::Queued)) {
            n += std::max(it.total, it.received);
        }
    }
    return n;
}

double DownloadManager::progress() const
{
    const qint64 total = totalBytes();
    if (total > 0) {
        return std::clamp(double(receivedBytes()) / double(total), 0.0, 1.0);
    }
    // Sizes not known yet: count items.
    int done = 0;
    int all = 0;
    for (const Item &it : m_items) {
        if (it.inBatch && it.state != State::Failed && it.state != State::Cancelled) {
            ++all;
            done += it.state == State::Finished ? 1 : 0;
        }
    }
    return all > 0 ? double(done) / double(all) : 0.0;
}

bool DownloadManager::isWaiting() const
{
    return !m_fetcher && activeCount() > 0;
}

int DownloadManager::rowOf(qint64 assetId) const
{
    return m_rows.value(assetId, -1);
}

void DownloadManager::reindex()
{
    m_rows.clear();
    for (int i = 0; i < m_items.size(); ++i) {
        m_rows.insert(m_items.at(i).assetId, i);
    }
}

void DownloadManager::changed(int row)
{
    if (row < 0 || row >= m_items.size()) {
        return;
    }
    const QModelIndex idx = index(row);
    Q_EMIT dataChanged(idx, idx);
    Q_EMIT assetChanged(m_items.at(row).assetId);
}

void DownloadManager::downloadAssets(const QVariantList &assetIds, bool edited)
{
    QList<qint64> ids;
    ids.reserve(assetIds.size());
    for (const QVariant &v : assetIds) {
        const qint64 id = v.toLongLong();
        if (id > 0) {
            ids << id;
        }
    }
    download(ids, edited);
}

void DownloadManager::download(const QList<qint64> &assetIds, bool edited)
{
    QList<qint64> toLoad;
    QList<Item> fresh;
    for (const qint64 id : assetIds) {
        if (id <= 0) {
            continue;
        }
        const int row = rowOf(id);
        if (row >= 0) {
            Item &it = m_items[row];
            if (it.state == State::Queued || it.state == State::Downloading) {
                continue;
            }
            beginBatchIfNeeded();
            it.state = State::Queued;
            it.error.clear();
            it.received = 0;
            it.edited = edited;
            it.inBatch = true;
            changed(row);
            continue;
        }
        Item it;
        it.assetId = id;
        it.edited = edited;
        it.fileName = i18nc("@info:status placeholder for a file name being looked up", "Item %1", id);
        it.inBatch = true;
        fresh << it;
        toLoad << id;
    }
    if (!fresh.isEmpty()) {
        beginBatchIfNeeded();
        const int first = int(m_items.size());
        beginInsertRows({}, first, first + int(fresh.size()) - 1);
        m_items.append(fresh);
        for (int i = first; i < m_items.size(); ++i) {
            m_rows.insert(m_items.at(i).assetId, i);
        }
        endInsertRows();
        Q_EMIT countChanged();
        loadInfo(toLoad);
    }
    pump();
    Q_EMIT statsChanged();
    updateJob();
}

void DownloadManager::loadInfo(const QList<qint64> &ids)
{
    if (!m_library || ids.isEmpty()) {
        return;
    }
    struct Info {
        qint64 id = 0;
        QString name;
        qint64 size = 0;
    };
    const auto lib = m_library;
    // The pool is ours and waited for in the destructor: "self" outlives the job.
    DownloadManager *self = this;
    m_pool.start([self, lib, ids]() {
        QList<Info> infos;
        infos.reserve(ids.size());
        for (const qint64 id : ids) {
            const auto a = lib->asset(id);
            if (!a) {
                continue;
            }
            Info info;
            info.id = id;
            info.name = a->filename.isEmpty() ? a->recordName : a->filename;
            info.size = a->fileSize;
            if (a->mediaKind == store::MediaKind::LivePhoto) {
                if (const store::Resource *live = a->resource(store::ResourceKind::LiveVideo)) {
                    info.size += live->size;
                }
            }
            infos << info;
        }
        QMetaObject::invokeMethod(
            self,
            [self, infos]() {
                for (const Info &info : infos) {
                    const int row = self->rowOf(info.id);
                    if (row < 0) {
                        continue;
                    }
                    Item &it = self->m_items[row];
                    it.fileName = info.name;
                    if (it.total <= 0) {
                        it.total = info.size;
                    }
                    self->changed(row);
                }
                Q_EMIT self->statsChanged();
                self->updateJob();
            },
            Qt::QueuedConnection);
    });
}

void DownloadManager::pump()
{
    if (!m_fetcher) {
        return;
    }
    int running = 0;
    for (const Item &it : std::as_const(m_items)) {
        running += it.submitted ? 1 : 0;
    }
    for (int i = 0; i < m_items.size() && running < m_maxActive; ++i) {
        Item &it = m_items[i];
        if (it.state != State::Queued || it.submitted) {
            continue;
        }
        it.submitted = true;
        it.state = State::Downloading;
        ++running;
        changed(i);
        m_fetcher->downloadOriginal(it.assetId, it.edited ? store::ResourceKind::Edited : store::ResourceKind::Original);
    }
}

void DownloadManager::onProgress(qint64 assetId, qint64 received, qint64 total)
{
    const int row = rowOf(assetId);
    if (row < 0 || !m_items.at(row).submitted) {
        return;
    }
    Item &it = m_items[row];
    it.received = received;
    if (total > 0) {
        it.total = total;
    }
    changed(row);
    Q_EMIT statsChanged();
    updateJob();
}

void DownloadManager::onFinished(qint64 assetId, const QString &path, const QString &paired)
{
    const int row = rowOf(assetId);
    if (row < 0 || !m_items.at(row).submitted) {
        return;
    }
    Item &it = m_items[row];
    it.submitted = false;
    it.state = State::Finished;
    it.path = path;
    it.pairedPath = paired;
    it.error.clear();
    if (it.total <= 0) {
        it.total = QFileInfo(path).size() + (paired.isEmpty() ? 0 : QFileInfo(paired).size());
    }
    it.received = it.total;
    if (it.inBatch) {
        ++m_batch.finished;
        m_batch.paths << path;
        if (m_batch.firstFileName.isEmpty()) {
            m_batch.firstFileName = QFileInfo(path).fileName();
        }
    }
    changed(row);
    Q_EMIT downloadFinished(assetId, path, paired);
    pump();
    Q_EMIT statsChanged();
    updateJob();
    endBatchIfIdle();
}

void DownloadManager::onFailed(qint64 assetId, const QString &reason)
{
    const int row = rowOf(assetId);
    if (row < 0 || !m_items.at(row).submitted) {
        return;
    }
    Item &it = m_items[row];
    it.submitted = false;
    it.received = 0;
    if (reason == "cancelled"_L1) {
        it.state = State::Cancelled;
        it.error.clear();
    } else {
        it.state = State::Failed;
        it.error = reason;
        if (it.inBatch) {
            ++m_batch.failed;
        }
        qCInfo(lcDownloads) << "download of" << assetId << "failed:" << reason;
    }
    changed(row);
    pump();
    Q_EMIT statsChanged();
    updateJob();
    endBatchIfIdle();
}

void DownloadManager::cancel(qint64 assetId)
{
    const int row = rowOf(assetId);
    if (row < 0) {
        return;
    }
    Item &it = m_items[row];
    if (it.state == State::Queued && !it.submitted) {
        it.state = State::Cancelled;
        changed(row);
        Q_EMIT statsChanged();
        updateJob();
        endBatchIfIdle();
        return;
    }
    if (it.submitted && m_fetcher) {
        m_fetcher->cancelDownload(assetId); // answers with downloadFailed("cancelled")
    }
}

void DownloadManager::cancelAll()
{
    // Queued ones first, so cancelling the running ones does not start them.
    QList<qint64> running;
    for (int i = 0; i < m_items.size(); ++i) {
        Item &it = m_items[i];
        if (it.state == State::Queued && !it.submitted) {
            it.state = State::Cancelled;
            changed(i);
        } else if (it.submitted) {
            running << it.assetId;
        }
    }
    for (const qint64 id : std::as_const(running)) {
        if (m_fetcher) {
            m_fetcher->cancelDownload(id);
        }
    }
    Q_EMIT statsChanged();
    updateJob();
    endBatchIfIdle();
}

void DownloadManager::jobKilled()
{
    m_job = nullptr; // KJob::kill() finishes it
    cancelAll();
}

void DownloadManager::retry(qint64 assetId)
{
    const int row = rowOf(assetId);
    if (row < 0) {
        return;
    }
    const State s = m_items.at(row).state;
    if (s == State::Failed || s == State::Cancelled) {
        download({assetId}, m_items.at(row).edited);
    }
}

void DownloadManager::retryFailed()
{
    for (const Item &it : std::as_const(m_items)) {
        if (it.state == State::Failed) {
            retry(it.assetId);
        }
    }
}

void DownloadManager::clearInactive()
{
    for (int i = int(m_items.size()) - 1; i >= 0; --i) {
        const State s = m_items.at(i).state;
        if (s == State::Finished || s == State::Failed || s == State::Cancelled) {
            beginRemoveRows({}, i, i);
            m_items.removeAt(i);
            endRemoveRows();
        }
    }
    reindex();
    Q_EMIT countChanged();
    Q_EMIT statsChanged();
}

int DownloadManager::stateOf(qint64 assetId) const
{
    const int row = rowOf(assetId);
    return row < 0 ? -1 : int(m_items.at(row).state);
}

double DownloadManager::progressOf(qint64 assetId) const
{
    const int row = rowOf(assetId);
    return row < 0 ? 0.0 : data(index(row), ProgressRole).toDouble();
}

QString DownloadManager::errorOf(qint64 assetId) const
{
    const int row = rowOf(assetId);
    return row < 0 ? QString() : m_items.at(row).error;
}

KJob *DownloadManager::currentJob() const
{
    return m_job;
}

void DownloadManager::beginBatchIfNeeded()
{
    if (m_batchRunning) {
        return;
    }
    m_batchRunning = true;
    m_batch = {};
    for (Item &it : m_items) {
        it.inBatch = false; // the previous batch's rows no longer count
    }
    if (m_registrar) {
        auto *job = new DownloadBatchJob(this);
        m_job = job;
        m_registrar(job);
        job->start();
    }
}

void DownloadManager::updateJob()
{
    if (!m_job) {
        return;
    }
    int done = 0;
    int all = 0;
    for (const Item &it : std::as_const(m_items)) {
        if (it.inBatch && it.state != State::Cancelled) {
            ++all;
            done += (it.state == State::Finished || it.state == State::Failed) ? 1 : 0;
        }
    }
    static_cast<DownloadBatchJob *>(m_job.data())->update(receivedBytes(), totalBytes(), done, all, m_folder);
}

void DownloadManager::endBatchIfIdle()
{
    if (!m_batchRunning || activeCount() > 0) {
        return;
    }
    m_batchRunning = false;
    DownloadSummary summary = m_batch;
    // The folder to open: the common parent of the finished files.
    QString folder;
    for (const QString &p : std::as_const(summary.paths)) {
        const QString dir = QFileInfo(p).absolutePath();
        if (folder.isEmpty()) {
            folder = dir;
        } else {
            while (!folder.isEmpty() && dir != folder && !dir.startsWith(folder + u'/')) {
                const QString up = QFileInfo(folder).absolutePath();
                folder = up == folder ? QString() : up;
            }
        }
    }
    summary.folder = folder.isEmpty() ? m_folder : folder;
    if (m_job) {
        auto *job = static_cast<DownloadBatchJob *>(m_job.data());
        m_job = nullptr;
        job->finish();
    }
    if (summary.finished > 0 || summary.failed > 0) {
        if (m_notifier) {
            m_notifier->notifyFinished(summary);
        }
        Q_EMIT batchFinished(summary);
    }
}
