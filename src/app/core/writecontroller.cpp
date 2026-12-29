// SPDX-License-Identifier: GPL-3.0-or-later
#include "writecontroller.h"

#include "albumsmodel.h"
#include "appsettings.h"
#include "photomodel.h"
#include "uploadqueue.h"

#include <store/library.h>
#include <sync/mutator.h>
#include <sync/uploader.h>

#include <KLocalizedString>

#include <QLoggingCategory>
#include <QUrl>

using namespace Qt::StringLiterals;
using MOp = sync::Mutator::Operation;

Q_LOGGING_CATEGORY(lcWrites, "nimbus.app.writes", QtInfoMsg)

namespace
{
const QString kPrimary = u"PrimarySync"_s;

MOp toMutatorOp(int op)
{
    switch (op) {
    case WriteController::CreateAlbum:
        return MOp::CreateAlbum;
    case WriteController::RenameAlbum:
        return MOp::RenameAlbum;
    case WriteController::DeleteAlbum:
        return MOp::DeleteAlbum;
    case WriteController::AddToAlbum:
        return MOp::AddToAlbum;
    case WriteController::RemoveFromAlbum:
        return MOp::RemoveFromAlbum;
    default:
        return MOp::Favorite;
    }
}

/// The sync layer's short English texts start in lower case at times.
QString sentence(const QString &text)
{
    if (text.isEmpty()) {
        return text;
    }
    QString out = text;
    out[0] = out.at(0).toUpper();
    if (!out.endsWith(u'.')) {
        out += u'.';
    }
    return out;
}
} // namespace

WriteController::WriteController(AppSettings *settings, PhotoModel *photos, AlbumsModel *albums, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
    , m_photos(photos)
    , m_albums(albums)
    , m_uploads(new UploadQueue(this))
{
    connect(m_settings, &AppSettings::allowLibraryChangesChanged, this, &WriteController::stateChanged);
}

WriteController::~WriteController() = default;

void WriteController::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
    m_zones.clear();
}

void WriteController::setPipeline(sync::Mutator *mutator, sync::Uploader *uploader)
{
    if (m_mutator) {
        disconnect(m_mutator, nullptr, this, nullptr);
    }
    m_mutator = mutator;
    m_uploader = uploader;
    m_zones.clear();
    // Results of the old writers will not come any more.
    const auto pending = std::exchange(m_pending, {});
    QSet<Pending *> groups;
    for (const auto &g : pending) {
        if (!groups.contains(g.get())) {
            groups.insert(g.get());
            Q_EMIT message(i18nc("@info", "The connection to iCloud was lost; the last change may not have been saved."), true);
        }
    }
    if (m_mutator) {
        connect(m_mutator, &sync::Mutator::finished, this, [this](const sync::Mutator::Result &r) {
            onFinished(r.id, int(r.operation), r.ok, r.message, r.albumId, r.assetIds, r.failedAssetIds);
        });
        connect(m_mutator, &sync::Mutator::assetBusyChanged, this, [this]() {
            ++m_busyRevision;
            Q_EMIT busyChanged();
        });
        connect(m_mutator, &sync::Mutator::albumBusyChanged, this, [this]() {
            ++m_busyRevision;
            Q_EMIT busyChanged();
        });
    }
    m_uploads->setUploader(uploader);
    ++m_busyRevision;
    Q_EMIT busyChanged();
    Q_EMIT stateChanged();
}

bool WriteController::isAllowed() const
{
    return m_settings->allowLibraryChanges();
}

bool WriteController::isOnline() const
{
    return m_mutator != nullptr;
}

bool WriteController::isEnabled() const
{
    return isAllowed() && isOnline();
}

QString WriteController::disabledReason() const
{
    if (!isAllowed()) {
        return i18nc("@info:tooltip", "Turn on “Allow changes to my iCloud library” in Settings to use this.");
    }
    if (!isOnline()) {
        return i18nc("@info:tooltip", "iCloud cannot be reached right now.");
    }
    return {};
}

QString WriteController::uploadReason() const
{
    if (const QString r = disabledReason(); !r.isEmpty()) {
        return r;
    }
    if (!m_uploader) {
        return i18nc("@info:tooltip", "iCloud cannot be reached right now.");
    }
    const sync::Uploader::Capability c = m_uploader->capability();
    if (!c.available) {
        return i18nc("@info:tooltip %1 is a reason", "Uploading is not available: %1", sentence(c.reason));
    }
    return {};
}

int WriteController::busyRevision() const
{
    return m_busyRevision;
}

bool WriteController::isBusy() const
{
    return m_mutator && m_mutator->isBusy();
}

UploadQueue *WriteController::uploads() const
{
    return m_uploads;
}

std::optional<store::Zone> WriteController::zoneInfo(const QString &zone) const
{
    if (zone.isEmpty() || !m_library) {
        return std::nullopt;
    }
    auto it = m_zones.constFind(zone);
    if (it == m_zones.cend()) {
        it = m_zones.insert(zone, m_library->zone(zone));
    }
    return *it;
}

QString WriteController::zoneReason(int op, const QString &zone) const
{
    if (zone.isEmpty()) {
        return {}; // not known yet: the Mutator checks again
    }
    const auto z = zoneInfo(zone);
    const QString reason = z ? sync::Mutator::unsupportedReason(toMutatorOp(op), *z) : sync::Mutator::unsupportedReason(toMutatorOp(op), zone);
    return sentence(reason);
}

QString WriteController::refusal(int op) const
{
    if (op == Upload) {
        return uploadReason();
    }
    return disabledReason();
}

bool WriteController::refuse(int op)
{
    const QString why = refusal(op);
    if (why.isEmpty()) {
        return false;
    }
    qCInfo(lcWrites) << "write refused:" << op << why;
    Q_EMIT message(why, true);
    return true;
}

bool WriteController::isSharedAlbumZone(const QString &zone) const
{
    const auto z = zoneInfo(zone);
    return z ? z->kind == store::ZoneKind::SharedStream : zone.startsWith("SharedCollection-"_L1);
}

QString WriteController::reasonForZone(int op, const QString &zone) const
{
    // Shared albums are read-only whatever the settings say: give that reason first.
    if (isSharedAlbumZone(zone)) {
        return zoneReason(op, zone);
    }
    if (const QString r = refusal(op); !r.isEmpty()) {
        return r;
    }
    return zoneReason(op, zone);
}

QString WriteController::reasonForSelection(int op) const
{
    const QSet<QString> zones = m_photos->selectedZones();
    for (const QString &zone : zones) {
        if (isSharedAlbumZone(zone)) {
            return zoneReason(op, zone);
        }
    }
    if (const QString r = refusal(op); !r.isEmpty()) {
        return r;
    }
    for (const QString &zone : zones) {
        if (const QString r = zoneReason(op, zone); !r.isEmpty()) {
            return r;
        }
    }
    return {};
}

QString WriteController::reasonForAlbum(int op, qint64 albumId) const
{
    auto album = m_albums->album(albumId);
    if (!album && m_library) {
        album = m_library->album(albumId); // just created, the list not reloaded yet
    }
    if (album && album->kind == store::AlbumKind::SharedAlbum) {
        return i18nc("@info:tooltip", "Shared albums are read-only here: nothing can be added, removed, renamed or deleted.");
    }
    if (const QString r = refusal(op); !r.isEmpty()) {
        return r;
    }
    if (!album) {
        return i18nc("@info:tooltip", "This album is not in the library.");
    }
    if (album->kind == store::AlbumKind::Smart) {
        return i18nc("@info:tooltip", "Only your own albums can be changed.");
    }
    if (op == DeleteAlbum && album->kind == store::AlbumKind::Folder) {
        return i18nc("@info:tooltip", "Folders cannot be deleted here.");
    }
    if ((op == AddToAlbum || op == RemoveFromAlbum) && album->kind == store::AlbumKind::Folder) {
        return i18nc("@info:tooltip", "Folders hold albums, not photos.");
    }
    return zoneReason(op, album->zone);
}

QString WriteController::reasonForAddingTo(qint64 albumId, const QString &assetZone) const
{
    if (const QString r = reasonForAlbum(AddToAlbum, albumId); !r.isEmpty()) {
        return r;
    }
    auto album = m_albums->album(albumId);
    if (!album && m_library) {
        album = m_library->album(albumId);
    }
    const QSet<QString> zones = assetZone.isEmpty() ? m_photos->selectedZones() : QSet<QString>{assetZone};
    for (const QString &zone : zones) {
        if (const QString r = zoneReason(AddToAlbum, zone); !r.isEmpty()) {
            return r;
        }
        if (zone != album->zone) {
            return i18nc("@info:tooltip", "Only items of the album's own library can be added to it.");
        }
    }
    return {};
}

bool WriteController::isAssetBusy(qint64 assetId) const
{
    return m_mutator && m_mutator->isAssetBusy(assetId);
}

bool WriteController::isAlbumBusy(qint64 albumId) const
{
    return m_mutator && m_mutator->isAlbumBusy(albumId);
}

bool WriteController::selectionAllFavorite() const
{
    return m_photos->selectionAllFavorite();
}

QList<qint64> WriteController::toIds(const QVariantList &list)
{
    QList<qint64> ids;
    ids.reserve(list.size());
    for (const QVariant &v : list) {
        const qint64 id = v.toLongLong();
        if (id > 0 && !ids.contains(id)) {
            ids << id;
        }
    }
    return ids;
}

QString WriteController::albumNameOf(qint64 albumId) const
{
    QString name = m_albums->albumName(albumId);
    if (name.isEmpty() && m_library) {
        if (const auto album = m_library->album(albumId)) {
            name = album->name;
        }
    }
    return name.isEmpty() ? i18nc("@info a name for an album whose name is unknown", "the album") : name;
}

void WriteController::track(quint64 opId, const std::shared_ptr<Pending> &group)
{
    qCInfo(lcWrites) << "write started:" << group->op << opId;
    m_pending.insert(opId, group);
}

bool WriteController::setFavorite(qint64 assetId, bool favorite)
{
    if (refuse(Favorite) || assetId <= 0) {
        return false;
    }
    // Refused here, with the reason, rather than by the server round trip.
    if (const auto asset = m_library ? m_library->asset(assetId) : std::nullopt) {
        if (const QString why = zoneReason(Favorite, asset->zone); !why.isEmpty()) {
            qCInfo(lcWrites) << "write refused:" << Favorite << why;
            Q_EMIT message(why, true);
            return false;
        }
    }
    auto group = std::make_shared<Pending>();
    group->op = Favorite;
    group->total = 1;
    group->favorite = favorite;
    track(m_mutator->setFavorite(assetId, favorite), group);
    return true;
}

bool WriteController::setFavoriteForSelection(bool favorite)
{
    if (refuse(Favorite)) {
        return false;
    }
    if (const QString why = reasonForSelection(Favorite); !why.isEmpty()) {
        qCInfo(lcWrites) << "write refused:" << Favorite << why;
        Q_EMIT message(why, true);
        return false;
    }
    const QList<qint64> ids = m_photos->selectedIds();
    if (ids.isEmpty()) {
        return false;
    }
    if (ids.size() > MaxFavoriteBatch) {
        Q_EMIT message(i18nc("@info", "Select at most %1 items to change their favorite state at once.", MaxFavoriteBatch), true);
        return false;
    }
    auto group = std::make_shared<Pending>();
    group->op = Favorite;
    group->total = int(ids.size());
    group->favorite = favorite;
    for (const qint64 id : ids) {
        track(m_mutator->setFavorite(id, favorite), group);
    }
    return true;
}

bool WriteController::createAlbum(const QString &name, const QVariantList &assetIds)
{
    if (refuse(CreateAlbum)) {
        return false;
    }
    const QString clean = name.simplified();
    if (clean.isEmpty()) {
        Q_EMIT message(i18nc("@info", "An album needs a name."), true);
        return false;
    }
    auto group = std::make_shared<Pending>();
    group->op = CreateAlbum;
    group->total = 1;
    group->albumName = clean;
    group->addAfterCreate = toIds(assetIds);
    track(m_mutator->createAlbum(clean, kPrimary), group);
    return true;
}

bool WriteController::renameAlbum(qint64 albumId, const QString &name)
{
    const QString clean = name.simplified();
    if (const QString why = reasonForAlbum(RenameAlbum, albumId); !why.isEmpty()) {
        Q_EMIT message(why, true);
        return false;
    }
    if (clean.isEmpty()) {
        Q_EMIT message(i18nc("@info", "An album needs a name."), true);
        return false;
    }
    auto group = std::make_shared<Pending>();
    group->op = RenameAlbum;
    group->total = 1;
    group->albumName = clean;
    track(m_mutator->renameAlbum(albumId, clean), group);
    return true;
}

bool WriteController::deleteAlbum(qint64 albumId)
{
    if (const QString why = reasonForAlbum(DeleteAlbum, albumId); !why.isEmpty()) {
        Q_EMIT message(why, true);
        return false;
    }
    auto group = std::make_shared<Pending>();
    group->op = DeleteAlbum;
    group->total = 1;
    group->albumName = albumNameOf(albumId);
    track(m_mutator->deleteAlbum(albumId), group);
    return true;
}

bool WriteController::addToAlbum(qint64 albumId, const QVariantList &assetIds)
{
    if (const QString why = reasonForAlbum(AddToAlbum, albumId); !why.isEmpty()) {
        Q_EMIT message(why, true);
        return false;
    }
    const QList<qint64> ids = toIds(assetIds);
    if (ids.isEmpty()) {
        return false;
    }
    // Items of a shared album are refused up front (read-only); other per-item
    // refusals come from the Mutator.
    if (m_library) {
        for (const qint64 id : ids) {
            const auto asset = m_library->asset(id);
            if (asset && isSharedAlbumZone(asset->zone)) {
                Q_EMIT message(zoneReason(AddToAlbum, asset->zone), true);
                return false;
            }
        }
    }
    auto group = std::make_shared<Pending>();
    group->op = AddToAlbum;
    group->total = 1;
    group->albumName = albumNameOf(albumId);
    track(m_mutator->addToAlbum(albumId, ids), group);
    return true;
}

bool WriteController::removeFromAlbum(qint64 albumId, const QVariantList &assetIds)
{
    if (const QString why = reasonForAlbum(RemoveFromAlbum, albumId); !why.isEmpty()) {
        Q_EMIT message(why, true);
        return false;
    }
    const QList<qint64> ids = toIds(assetIds);
    if (ids.isEmpty()) {
        return false;
    }
    auto group = std::make_shared<Pending>();
    group->op = RemoveFromAlbum;
    group->total = 1;
    group->albumName = albumNameOf(albumId);
    track(m_mutator->removeFromAlbum(albumId, ids), group);
    return true;
}

bool WriteController::upload(const QVariantList &files, qint64 albumId)
{
    if (refuse(Upload)) {
        return false;
    }
    if (albumId > 0) {
        if (const QString why = reasonForAlbum(AddToAlbum, albumId); !why.isEmpty()) {
            Q_EMIT message(why, true);
            return false;
        }
    }
    QStringList paths;
    for (const QVariant &v : files) {
        const QUrl url = v.metaType().id() == QMetaType::QUrl ? v.toUrl() : QUrl(v.toString());
        QString path;
        if (url.isLocalFile()) {
            path = url.toLocalFile();
        } else if (url.scheme().isEmpty()) {
            path = v.toString();
        }
        if (!path.isEmpty() && !paths.contains(path)) {
            paths << path;
        }
    }
    if (paths.isEmpty()) {
        Q_EMIT message(i18nc("@info", "Only files on this computer can be uploaded."), true);
        return false;
    }
    const int queued = m_uploads->add(paths, albumId);
    if (queued < paths.size()) {
        const int rejected = int(paths.size()) - queued;
        Q_EMIT message(i18ncp("@info", "%1 file cannot be uploaded; see Transfers for the reason.", "%1 files cannot be uploaded; see Transfers for the reasons.", rejected),
                       true);
    }
    return queued > 0;
}

void WriteController::onFinished(quint64 id,
                                 int operation,
                                 bool ok,
                                 const QString &text,
                                 qint64 albumId,
                                 const QList<qint64> &assetIds,
                                 const QList<qint64> &failedIds)
{
    const auto group = m_pending.take(id);
    if (!group) {
        return; // not ours (e.g. the uploader's album adds)
    }
    ++group->done;
    const QString reason = sentence(text);
    qCInfo(lcWrites) << "write finished:" << operation << (ok ? "ok" : "failed") << text;
    switch (MOp(operation)) {
    case MOp::Favorite:
        if (ok) {
            ++group->succeeded;
            for (const qint64 asset : assetIds) {
                m_photos->setFavorite(asset, group->favorite);
                Q_EMIT favoriteChanged(asset, group->favorite);
            }
            // Bindings that depend on favorite states (e.g. "Favorite" vs
            // "Unfavorite" for the selection) re-evaluate with the revision.
            ++m_busyRevision;
            Q_EMIT busyChanged();
        } else {
            ++group->failed;
        }
        break;
    case MOp::AddToAlbum:
    case MOp::RemoveFromAlbum:
        group->succeeded += int(assetIds.size());
        group->failed += int(failedIds.size());
        if (!ok && failedIds.isEmpty() && assetIds.isEmpty()) {
            group->failed = std::max(group->failed, 1);
        }
        break;
    case MOp::CreateAlbum:
        if (ok) {
            ++group->succeeded;
            Q_EMIT albumCreated(albumId, group->albumName);
            if (!group->addAfterCreate.isEmpty() && m_mutator) {
                // Continue in the same group: one message at the end.
                auto add = std::make_shared<Pending>();
                add->op = AddToAlbum;
                add->total = 1;
                add->albumName = group->albumName;
                track(m_mutator->addToAlbum(albumId, group->addAfterCreate), add);
            }
        } else {
            ++group->failed;
        }
        break;
    case MOp::RenameAlbum:
        if (ok) {
            ++group->succeeded;
            Q_EMIT albumRenamed(albumId, group->albumName);
        } else {
            ++group->failed;
        }
        break;
    case MOp::DeleteAlbum:
        if (ok) {
            ++group->succeeded;
            Q_EMIT albumDeleted(albumId);
        } else {
            ++group->failed;
        }
        break;
    }
    if (!ok && group->firstError.isEmpty()) {
        group->firstError = reason;
    }
    if (group->done >= group->total) {
        finishGroup(group);
    }
}

void WriteController::finishGroup(const std::shared_ptr<Pending> &g)
{
    const QString why = g->firstError.isEmpty() ? i18nc("@info", "iCloud refused the change.") : g->firstError;
    switch (g->op) {
    case Favorite:
        if (g->failed == 0) {
            if (g->total > 1) {
                Q_EMIT message(g->favorite ? i18ncp("@info", "Added %1 item to Favorites.", "Added %1 items to Favorites.", g->succeeded)
                                           : i18ncp("@info", "Removed %1 item from Favorites.", "Removed %1 items from Favorites.", g->succeeded),
                               false);
            }
        } else if (g->total == 1) {
            Q_EMIT message(i18nc("@info %1 is a reason", "The favorite could not be changed. %1", why), true);
        } else {
            Q_EMIT message(i18ncp("@info %2 is a reason", "%1 item could not be changed. %2", "%1 items could not be changed. %2", g->failed, why), true);
        }
        break;
    case CreateAlbum:
        if (g->failed == 0) {
            if (g->addAfterCreate.isEmpty()) {
                Q_EMIT message(i18nc("@info", "Created the album “%1”.", g->albumName), false);
            }
        } else {
            Q_EMIT message(i18nc("@info %2 is a reason", "The album “%1” could not be created. %2", g->albumName, why), true);
        }
        break;
    case RenameAlbum:
        if (g->failed > 0) {
            Q_EMIT message(i18nc("@info %1 is a reason", "The album could not be renamed. %1", why), true);
        }
        break;
    case DeleteAlbum:
        if (g->failed == 0) {
            Q_EMIT message(i18nc("@info", "Deleted the album “%1”. Its photos are still in your library.", g->albumName), false);
        } else {
            Q_EMIT message(i18nc("@info %2 is a reason", "The album “%1” could not be deleted. %2", g->albumName, why), true);
        }
        break;
    case AddToAlbum:
        if (g->failed == 0) {
            Q_EMIT message(i18ncp("@info", "Added %1 item to “%2”.", "Added %1 items to “%2”.", g->succeeded, g->albumName), false);
        } else if (g->succeeded > 0) {
            Q_EMIT message(i18ncp("@info %2 album, %3 count, %4 reason",
                                  "Added %1 item to “%2”; %3 could not be added. %4",
                                  "Added %1 items to “%2”; %3 could not be added. %4",
                                  g->succeeded,
                                  g->albumName,
                                  g->failed,
                                  why),
                           true);
        } else {
            Q_EMIT message(i18ncp("@info %2 album, %3 reason", "%1 item could not be added to “%2”. %3", "%1 items could not be added to “%2”. %3", g->failed, g->albumName, why),
                           true);
        }
        break;
    case RemoveFromAlbum:
        if (g->failed == 0) {
            Q_EMIT message(i18ncp("@info", "Removed %1 item from “%2”.", "Removed %1 items from “%2”.", g->succeeded, g->albumName), false);
        } else if (g->succeeded > 0) {
            Q_EMIT message(i18ncp("@info %2 album, %3 count, %4 reason",
                                  "Removed %1 item from “%2”; %3 could not be removed. %4",
                                  "Removed %1 items from “%2”; %3 could not be removed. %4",
                                  g->succeeded,
                                  g->albumName,
                                  g->failed,
                                  why),
                           true);
        } else {
            Q_EMIT message(
                i18ncp("@info %2 album, %3 reason", "%1 item could not be removed from “%2”. %3", "%1 items could not be removed from “%2”. %3", g->failed, g->albumName, why),
                true);
        }
        break;
    default:
        break;
    }
}
