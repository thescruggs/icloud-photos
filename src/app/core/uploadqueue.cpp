// SPDX-License-Identifier: GPL-3.0-or-later
#include "uploadqueue.h"

#include <sync/uploader.h>

#include <KLocalizedString>
#include <KNotification>

#include <QFileInfo>
#include <QLoggingCategory>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcUploads, "nimbus.app.uploads", QtInfoMsg)

UploadNotifier::~UploadNotifier() = default;

void KNotificationUploadNotifier::notifyFinished(const UploadSummary &s)
{
    auto *n = new KNotification(u"uploadFinished"_s);
    n->setComponentName(u"nimbusphotos"_s);
    const int done = s.uploaded + s.duplicates;
    n->setIconName(s.failed > 0 && done == 0 ? u"dialog-error"_s : u"folder-cloud"_s);
    if (s.failed == 0) {
        n->setTitle(i18ncp("@title notification", "Upload finished", "Uploads finished", done));
        if (done == 1) {
            n->setText(s.duplicates == 1 ? i18nc("@info notification, %1 file name", "%1 was already in your iCloud library", s.firstFileName)
                                         : i18nc("@info notification, %1 file name", "%1 was added to your iCloud library", s.firstFileName));
        } else if (s.duplicates == 0) {
            n->setText(i18ncp("@info notification", "%1 item was added to your iCloud library", "%1 items were added to your iCloud library", s.uploaded));
        } else {
            n->setText(i18ncp("@info notification", "%1 item was added, ", "%1 items were added, ", s.uploaded)
                       + i18ncp("@info notification", "%1 was already in your library.", "%1 were already in your library.", s.duplicates));
        }
    } else if (done > 0) {
        n->setTitle(i18nc("@title notification", "Some uploads failed"));
        n->setText(i18ncp("@info notification", "%1 item was uploaded, ", "%1 items were uploaded, ", done)
                   + i18ncp("@info notification", "%1 failed.", "%1 failed.", s.failed));
    } else {
        n->setTitle(i18ncp("@title notification", "Upload failed", "Uploads failed", s.failed));
        n->setText(i18nc("@info notification", "Open Transfers in Nimbus Photos to see why and try again."));
    }
    n->sendEvent();
}

UploadQueue::UploadQueue(QObject *parent)
    : QAbstractListModel(parent)
{
    qRegisterMetaType<UploadSummary>();
}

UploadQueue::~UploadQueue() = default;

void UploadQueue::setUploader(sync::Uploader *uploader)
{
    if (m_uploader == uploader) {
        return;
    }
    if (m_uploader) {
        disconnect(m_uploader, nullptr, this, nullptr);
    }
    m_uploader = uploader;
    // Whatever the old uploader had not finished is lost with it.
    for (int i = 0; i < m_items.size(); ++i) {
        Item &it = m_items[i];
        if (isActive(it) && it.batch != 0) {
            it.state = State::Failed;
            it.batch = 0;
            it.message = i18nc("@info:status", "Interrupted: iCloud could not be reached. Try again to check whether it arrived.");
            if (it.inRun) {
                ++m_run.failed;
            }
            changed(i);
        }
    }
    if (m_uploader) {
        connect(m_uploader, &sync::Uploader::progress, this, [this](quint64 batch, int, int, qint64 sent, qint64 total) {
            onProgress(batch, sent, total);
        });
        connect(m_uploader, &sync::Uploader::fileFinished, this, [this](quint64 batch, const sync::Uploader::FileResult &r) {
            const bool cancelled = r.error.kind == icloud::PhotosError::Kind::Cancelled;
            onFileFinished(batch, r.ok, r.duplicate, cancelled, r.message, r.assetId, r.addedToAlbum);
        });
    }
    markRunning();
    Q_EMIT statsChanged();
    endRunIfIdle();
}

void UploadQueue::setNotifier(std::unique_ptr<UploadNotifier> notifier)
{
    m_notifier = std::move(notifier);
}

int UploadQueue::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_items.size());
}

QVariant UploadQueue::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const Item &it = m_items.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case FileNameRole:
        return it.fileName;
    case PathRole:
        return it.path;
    case StateRole:
        return int(it.state);
    case ProgressRole:
        if (it.state == State::Finished || it.state == State::Duplicate) {
            return 1.0;
        }
        return it.total > 0 ? double(it.sent) / double(it.total) : 0.0;
    case SentRole:
        return it.sent;
    case TotalRole:
        return it.total;
    case MessageRole:
        return it.message;
    case AlbumIdRole:
        return it.albumId;
    case AssetIdRole:
        return it.assetId;
    case AddedToAlbumRole:
        return it.addedToAlbum;
    default:
        return {};
    }
}

QHash<int, QByteArray> UploadQueue::roleNames() const
{
    return {
        {PathRole, "path"},
        {FileNameRole, "fileName"},
        {StateRole, "uploadState"},
        {ProgressRole, "progress"},
        {SentRole, "sent"},
        {TotalRole, "total"},
        {MessageRole, "message"},
        {AlbumIdRole, "albumId"},
        {AssetIdRole, "assetId"},
        {AddedToAlbumRole, "addedToAlbum"},
    };
}

int UploadQueue::count() const
{
    return int(m_items.size());
}

bool UploadQueue::isActive(const Item &item) const
{
    return item.state == State::Queued || item.state == State::Uploading;
}

int UploadQueue::activeCount() const
{
    return int(std::count_if(m_items.cbegin(), m_items.cend(), [this](const Item &i) {
        return isActive(i);
    }));
}

int UploadQueue::failedCount() const
{
    return int(std::count_if(m_items.cbegin(), m_items.cend(), [](const Item &i) {
        return i.state == State::Failed;
    }));
}

int UploadQueue::finishedCount() const
{
    return int(std::count_if(m_items.cbegin(), m_items.cend(), [](const Item &i) {
        return i.state == State::Finished;
    }));
}

int UploadQueue::duplicateCount() const
{
    return int(std::count_if(m_items.cbegin(), m_items.cend(), [](const Item &i) {
        return i.state == State::Duplicate;
    }));
}

double UploadQueue::progress() const
{
    qint64 sent = 0;
    qint64 total = 0;
    for (const Item &i : m_items) {
        if (!i.inRun) {
            continue;
        }
        total += i.total;
        sent += (i.state == State::Queued || i.state == State::Uploading) ? i.sent : i.total;
    }
    return total > 0 ? double(sent) / double(total) : 0.0;
}

int UploadQueue::add(const QStringList &paths, qint64 albumId)
{
    if (paths.isEmpty()) {
        return 0;
    }
    if (activeCount() == 0) {
        // A new run: the previous one's rows no longer count.
        m_run = {};
        for (Item &i : m_items) {
            i.inRun = false;
        }
    }
    const int first = int(m_items.size());
    beginInsertRows({}, first, first + int(paths.size()) - 1);
    QList<int> toSubmit;
    for (const QString &path : paths) {
        Item it;
        it.path = path;
        it.fileName = QFileInfo(path).fileName();
        it.total = QFileInfo(path).size();
        it.albumId = albumId;
        it.inRun = true;
        if (!m_uploader) {
            it.state = State::Failed;
            it.message = i18nc("@info:status", "iCloud cannot be reached right now.");
        } else if (const QString bad = m_uploader->checkFile(path); !bad.isEmpty()) {
            it.state = State::Failed;
            it.message = bad;
        } else {
            toSubmit << int(m_items.size());
        }
        if (it.state == State::Failed) {
            ++m_run.failed;
            if (m_run.firstFileName.isEmpty()) {
                m_run.firstFileName = it.fileName;
            }
        }
        m_items.append(it);
    }
    endInsertRows();
    m_running = true;
    for (const int row : std::as_const(toSubmit)) {
        submit(row);
    }
    markRunning();
    Q_EMIT countChanged();
    Q_EMIT statsChanged();
    endRunIfIdle();
    return int(toSubmit.size());
}

void UploadQueue::submit(int row)
{
    Item &it = m_items[row];
    it.state = State::Queued;
    it.sent = 0;
    it.message.clear();
    it.batch = m_uploader->upload({it.path}, it.albumId);
    qCDebug(lcUploads) << "queued upload" << it.batch;
}

void UploadQueue::markRunning()
{
    // The uploader runs batches in the order they were queued: the oldest
    // active row is the one being uploaded.
    for (int i = 0; i < m_items.size(); ++i) {
        Item &it = m_items[i];
        if (isActive(it) && it.batch != 0) {
            if (it.state != State::Uploading) {
                it.state = State::Uploading;
                changed(i);
            }
            return;
        }
    }
}

int UploadQueue::rowOfBatch(quint64 batch) const
{
    for (int i = 0; i < m_items.size(); ++i) {
        if (m_items.at(i).batch == batch) {
            return i;
        }
    }
    return -1;
}

void UploadQueue::changed(int row)
{
    const QModelIndex idx = index(row);
    Q_EMIT dataChanged(idx, idx);
}

void UploadQueue::onProgress(quint64 batch, qint64 sent, qint64 total)
{
    const int row = rowOfBatch(batch);
    if (row < 0) {
        return;
    }
    Item &it = m_items[row];
    it.state = State::Uploading;
    it.sent = sent;
    if (total > 0) {
        it.total = total;
    }
    changed(row);
    Q_EMIT statsChanged();
}

void UploadQueue::onFileFinished(quint64 batch, bool ok, bool duplicate, bool cancelled, const QString &message, qint64 assetId, bool addedToAlbum)
{
    const int row = rowOfBatch(batch);
    if (row < 0) {
        return;
    }
    Item &it = m_items[row];
    it.batch = 0;
    it.message = message;
    it.assetId = assetId;
    it.addedToAlbum = addedToAlbum;
    if (cancelled) {
        it.state = State::Cancelled;
    } else if (ok) {
        it.state = duplicate ? State::Duplicate : State::Finished;
        it.sent = it.total;
        if (it.inRun) {
            ++(duplicate ? m_run.duplicates : m_run.uploaded);
        }
    } else {
        it.state = State::Failed;
        if (it.inRun) {
            ++m_run.failed;
        }
    }
    if (it.inRun && !cancelled && m_run.firstFileName.isEmpty()) {
        m_run.firstFileName = it.fileName;
    }
    qCInfo(lcUploads) << "upload" << batch << "finished:" << int(it.state) << message;
    changed(row);
    markRunning();
    Q_EMIT statsChanged();
    endRunIfIdle();
}

void UploadQueue::endRunIfIdle()
{
    if (!m_running || activeCount() > 0) {
        return;
    }
    m_running = false;
    const UploadSummary s = m_run;
    if (s.uploaded + s.duplicates + s.failed == 0) {
        return; // all cancelled
    }
    if (m_notifier) {
        m_notifier->notifyFinished(s);
    }
    Q_EMIT runFinished(s);
}

void UploadQueue::cancel(int row)
{
    if (row < 0 || row >= m_items.size()) {
        return;
    }
    Item &it = m_items[row];
    if (!isActive(it)) {
        return;
    }
    if (m_uploader && it.batch != 0) {
        m_uploader->cancel(it.batch); // fileFinished (cancelled) follows, maybe at once
        return;
    }
    it.state = State::Cancelled;
    it.batch = 0;
    changed(row);
    Q_EMIT statsChanged();
    endRunIfIdle();
}

void UploadQueue::cancelAll()
{
    // Newest first, so the running one does not hand over to a queued one meanwhile.
    for (int i = int(m_items.size()) - 1; i >= 0; --i) {
        cancel(i);
    }
}

void UploadQueue::retry(int row)
{
    if (row < 0 || row >= m_items.size()) {
        return;
    }
    const Item it = m_items.at(row);
    if (it.state != State::Failed && it.state != State::Cancelled) {
        return;
    }
    beginRemoveRows({}, row, row);
    m_items.removeAt(row);
    endRemoveRows();
    add({it.path}, it.albumId);
}

void UploadQueue::clearInactive()
{
    for (int i = int(m_items.size()) - 1; i >= 0; --i) {
        if (!isActive(m_items.at(i))) {
            beginRemoveRows({}, i, i);
            m_items.removeAt(i);
            endRemoveRows();
        }
    }
    Q_EMIT countChanged();
    Q_EMIT statsChanged();
}

int UploadQueue::stateAt(int row) const
{
    return row >= 0 && row < m_items.size() ? int(m_items.at(row).state) : -1;
}
