// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mutator.h>

#include <sync/mapper.h>

#include "storeworker_p.h"

#include <icloud/photosclient.h>
#include <icloud/photoswrite.h>
#include <store/library.h>

#include <QHash>
#include <QLoggingCategory>
#include <QPointer>
#include <QSet>

#include <deque>

using namespace Qt::StringLiterals;
using icloud::PhotosError;
using icloud::PhotosResult;

Q_LOGGING_CATEGORY(lcMutator, "nimbus.sync.mutator")

namespace sync
{
namespace
{

icloud::WriteOp writeOp(Mutator::Operation op)
{
    switch (op) {
    case Mutator::Operation::Favorite:
        return icloud::WriteOp::Favorite;
    case Mutator::Operation::CreateAlbum:
        return icloud::WriteOp::CreateAlbum;
    case Mutator::Operation::RenameAlbum:
        return icloud::WriteOp::RenameAlbum;
    case Mutator::Operation::DeleteAlbum:
        return icloud::WriteOp::DeleteAlbum;
    case Mutator::Operation::AddToAlbum:
        return icloud::WriteOp::AddToAlbum;
    case Mutator::Operation::RemoveFromAlbum:
        return icloud::WriteOp::RemoveFromAlbum;
    }
    return icloud::WriteOp::Favorite;
}

icloud::ZoneId zoneIdOf(const store::Zone &z)
{
    icloud::ZoneId id;
    id.zoneName = z.name;
    id.ownerRecordName = z.owner;
    id.database = z.scope == store::ZoneScope::Shared ? icloud::PhotosDatabase::Shared : icloud::PhotosDatabase::Private;
    return id;
}

QString messageFor(const PhotosError &e)
{
    switch (e.kind) {
    case PhotosError::Kind::None:
        return {};
    case PhotosError::Kind::Conflict:
        return u"It was changed on another device at the same time. Try again."_s;
    case PhotosError::Kind::NotFound:
        return u"It no longer exists in iCloud."_s;
    case PhotosError::Kind::OutcomeUnknown:
        return u"iCloud did not answer; the change may not have been saved."_s;
    case PhotosError::Kind::Unsupported:
    case PhotosError::Kind::InvalidInput:
        return e.message;
    case PhotosError::Kind::SessionExpired:
        return u"The iCloud session expired. Sign in again."_s;
    case PhotosError::Kind::Network:
        return u"iCloud cannot be reached."_s;
    case PhotosError::Kind::RateLimited:
        return u"iCloud asked to slow down. Try again later."_s;
    case PhotosError::Kind::PartialFailure:
        return u"Some items could not be changed."_s;
    default:
        return u"iCloud refused the change ("_s + e.toString() + u")."_s;
    }
}

} // namespace

struct Mutator::Private {
    Mutator *q = nullptr;
    icloud::PhotosClient *client = nullptr;
    std::shared_ptr<store::Library> library;
    detail::StoreWorker worker{u"nimbus-mutator-store"_s};
    quint64 nextId = 0;

    struct Op {
        quint64 id = 0;
        Operation kind = Operation::Favorite;
        QStringList keys;
        qint64 albumId = 0;
        QList<qint64> assetIds;
        bool favorite = false;
        QString name;
        QString zoneName;
        // Loaded from the store.
        store::Zone zone;
        icloud::ZoneId zoneId;
        store::Asset asset;
        store::Album album;
        QList<store::Asset> assets;
        QHash<QString, store::AlbumMember> members; // asset record name -> member
        // Album membership edits in progress.
        QHash<QString, store::Asset> byRelation; // relation name -> asset
        QStringList remaining; // relation names still to send
        QStringList retry; // ATOMIC_ERROR: send again once
        QList<icloud::RelationRecord> confirmed; // add: saved relations
        QStringList removed; // remove: relations gone
        QStringList failed; // relation names that failed
        PhotosError lastError;
        int conflictRetries = 0;
        bool resent = false;
        Result result;
    };
    using OpPtr = std::shared_ptr<Op>;

    std::deque<OpPtr> pending;
    QHash<quint64, OpPtr> running;
    QSet<QString> heldKeys;
    QHash<qint64, int> assetBusy;
    QHash<qint64, int> albumBusy;

    // --- queue --------------------------------------------------------------

    bool busy() const
    {
        return !pending.empty() || !running.isEmpty();
    }

    void markBusy(const OpPtr &op, int delta)
    {
        auto bump = [delta](QHash<qint64, int> &map, qint64 id) -> std::optional<bool> {
            const int before = map.value(id);
            const int after = before + delta;
            if (after <= 0) {
                map.remove(id);
            } else {
                map.insert(id, after);
            }
            if ((before == 0) != (after <= 0)) {
                return after > 0;
            }
            return std::nullopt;
        };
        for (qint64 id : std::as_const(op->assetIds)) {
            if (const auto changed = bump(assetBusy, id)) {
                Q_EMIT q->assetBusyChanged(id, *changed);
            }
        }
        if (op->albumId > 0) {
            if (const auto changed = bump(albumBusy, op->albumId)) {
                Q_EMIT q->albumBusyChanged(op->albumId, *changed);
            }
        }
    }

    quint64 submit(OpPtr op)
    {
        const bool wasBusy = busy();
        op->id = ++nextId;
        op->result.id = op->id;
        op->result.operation = op->kind;
        op->result.albumId = op->albumId;
        for (qint64 id : std::as_const(op->assetIds)) {
            op->keys.append(u"asset:"_s + QString::number(id));
        }
        if (op->albumId > 0) {
            op->keys.append(u"album:"_s + QString::number(op->albumId));
        }
        pending.push_back(op);
        markBusy(op, +1);
        if (!wasBusy) {
            Q_EMIT q->busyChanged(true);
        }
        QMetaObject::invokeMethod(
            q,
            [this]() {
                pump();
            },
            Qt::QueuedConnection);
        return op->id;
    }

    void pump()
    {
        QSet<QString> waiting; // keys of earlier ops that still wait: keep call order per record
        for (auto it = pending.begin(); it != pending.end();) {
            const OpPtr op = *it;
            bool blocked = false;
            for (const QString &k : std::as_const(op->keys)) {
                if (heldKeys.contains(k) || waiting.contains(k)) {
                    blocked = true;
                    break;
                }
            }
            if (blocked) {
                for (const QString &k : std::as_const(op->keys)) {
                    waiting.insert(k);
                }
                ++it;
                continue;
            }
            it = pending.erase(it);
            for (const QString &k : std::as_const(op->keys)) {
                heldKeys.insert(k);
            }
            running.insert(op->id, op);
            load(op);
        }
    }

    void finish(const OpPtr &op, const PhotosError &error = {}, const QString &message = {})
    {
        if (!running.contains(op->id)) {
            return;
        }
        running.remove(op->id);
        for (const QString &k : std::as_const(op->keys)) {
            heldKeys.remove(k);
        }
        Result r = op->result;
        r.ok = !error.isError();
        r.error = error;
        r.message = error.isError() ? (message.isEmpty() ? messageFor(error) : message) : QString();
        r.conflictRetries = op->conflictRetries;
        if (r.zone.isEmpty()) {
            r.zone = op->zone.name;
        }
        if (error.isError()) {
            qCInfo(lcMutator) << "operation" << op->kind << "failed:" << error.toString();
        }
        markBusy(op, -1);
        pump();
        Q_EMIT q->finished(r);
        if (!busy()) {
            Q_EMIT q->busyChanged(false);
        }
    }

    void fail(const OpPtr &op, PhotosError::Kind kind, const QString &message)
    {
        finish(op, PhotosError::make(kind, message), message);
    }

    template<typename R, typename W, typename D>
    void onStore(W work, D done)
    {
        std::shared_ptr<store::Library> lib = library;
        worker.run<R>(
            q,
            [lib, work]() -> R {
                return work(*lib);
            },
            done);
    }

    // --- load -----------------------------------------------------------------

    struct Loaded {
        QString error;
        PhotosError::Kind kind = PhotosError::Kind::None;
        store::Zone zone;
        store::Asset asset;
        store::Album album;
        QList<store::Asset> assets;
        QList<store::AlbumMember> members;
    };

    void load(const OpPtr &op)
    {
        const Operation kind = op->kind;
        const qint64 albumId = op->albumId;
        const QList<qint64> assetIds = op->assetIds;
        const QString zoneName = op->zoneName;
        onStore<Loaded>(
            [kind, albumId, assetIds, zoneName](store::Library &lib) {
                Loaded l;
                QString zone = zoneName;
                if (kind == Operation::Favorite) {
                    const auto a = lib.asset(assetIds.value(0));
                    if (!a) {
                        l.kind = PhotosError::Kind::NotFound;
                        l.error = u"The photo is not in the library."_s;
                        return l;
                    }
                    l.asset = *a;
                    zone = a->zone;
                } else if (kind != Operation::CreateAlbum) {
                    const auto al = lib.album(albumId);
                    if (!al) {
                        l.kind = PhotosError::Kind::NotFound;
                        l.error = u"The album is not in the library."_s;
                        return l;
                    }
                    l.album = *al;
                    zone = al->zone;
                    for (qint64 id : assetIds) {
                        if (const auto a = lib.asset(id)) {
                            l.assets.append(*a);
                        }
                    }
                    if (kind == Operation::RemoveFromAlbum) {
                        l.members = lib.albumMembers(al->zone, al->recordName);
                    }
                }
                if (const auto z = lib.zone(zone)) {
                    l.zone = *z;
                } else {
                    l.kind = PhotosError::Kind::NotFound;
                    l.error = u"The library zone is unknown; sync first."_s;
                }
                return l;
            },
            [this, op](const Loaded &l) {
                if (!running.contains(op->id)) {
                    return;
                }
                if (l.kind != PhotosError::Kind::None) {
                    fail(op, l.kind, l.error);
                    return;
                }
                op->zone = l.zone;
                op->zoneId = zoneIdOf(l.zone);
                op->asset = l.asset;
                op->album = l.album;
                op->assets = l.assets;
                op->result.zone = l.zone.name;
                for (const auto &m : l.members) {
                    op->members.insert(m.assetRecordName, m);
                }
                if (op->kind != Operation::CreateAlbum && op->kind != Operation::Favorite) {
                    op->result.albumRecordName = l.album.recordName;
                }
                const QString reason = unsupportedReason(op->kind, l.zone);
                if (!reason.isEmpty()) {
                    fail(op, PhotosError::Kind::Unsupported, reason);
                    return;
                }
                dispatch(op);
            });
    }

    void dispatch(const OpPtr &op)
    {
        switch (op->kind) {
        case Operation::Favorite:
            sendFavorite(op);
            return;
        case Operation::CreateAlbum:
            sendCreate(op);
            return;
        case Operation::RenameAlbum:
        case Operation::DeleteAlbum:
            if (op->album.kind == store::AlbumKind::Smart || op->album.kind == store::AlbumKind::SharedAlbum) {
                fail(op, PhotosError::Kind::InvalidInput, u"Only your own albums can be changed."_s);
                return;
            }
            if (op->kind == Operation::DeleteAlbum && op->album.kind == store::AlbumKind::Folder) {
                fail(op, PhotosError::Kind::Unsupported, u"Deleting folders is not supported."_s);
                return;
            }
            if (op->kind == Operation::RenameAlbum) {
                sendRename(op);
            } else {
                sendDelete(op);
            }
            return;
        case Operation::AddToAlbum:
        case Operation::RemoveFromAlbum:
            startMembership(op);
            return;
        }
    }

    // --- shared steps -----------------------------------------------------------

    /// Store an asset record fetched by lookup (corrects a stale store), then continue.
    void storeFreshAsset(const icloud::PhotoRecord &rec, std::function<void()> next)
    {
        const store::Asset a = Mapper::toAsset(rec);
        onStore<bool>(
            [a](store::Library &lib) {
                return lib.upsertAssets({a}, store::RecordPart::AssetOnly).ok;
            },
            [next](bool) {
                next();
            });
    }

    // --- favorite -----------------------------------------------------------------

    void sendFavorite(const OpPtr &op)
    {
        client->setFavorite(op->zoneId, op->asset.recordName, op->asset.changeTag, op->favorite, q, [this, op](const PhotosResult<icloud::ModifyResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (r.ok()) {
                const icloud::RecordOutcome *o = r.value.outcome(op->asset.recordName);
                if (!o || o->changeTag.isEmpty()) {
                    refreshFavorite(op, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"the answer did not carry the record"_s));
                    return;
                }
                confirmFavorite(op, o->changeTag, o->modifiedMs);
                return;
            }
            if (r.error.kind == PhotosError::Kind::Conflict || r.error.kind == PhotosError::Kind::OutcomeUnknown) {
                refreshFavorite(op, r.error);
                return;
            }
            finish(op, r.error);
        });
    }

    /// Look the asset up after a conflict or a lost answer; retry once or conclude.
    void refreshFavorite(const OpPtr &op, const PhotosError &why)
    {
        client->lookup(op->zoneId, {op->asset.recordName}, q, [this, op, why](const PhotosResult<icloud::LookupResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (!r.ok()) {
                finish(op, why);
                return;
            }
            const icloud::PhotoRecord *fresh = nullptr;
            for (const auto &p : r.value.photos) {
                if (p.hasAsset && p.assetRecordName == op->asset.recordName) {
                    fresh = &p;
                }
            }
            if (!fresh) {
                finish(op, PhotosError::make(PhotosError::Kind::NotFound, u"the photo no longer exists"_s));
                return;
            }
            const icloud::PhotoRecord rec = *fresh;
            if (rec.favorite == op->favorite) {
                // Already as asked (our lost write, or another device): nothing to send.
                confirmFavorite(op, rec.assetChangeTag, rec.assetModifiedMs);
                return;
            }
            if (why.kind == PhotosError::Kind::Conflict && op->conflictRetries == 0) {
                ++op->conflictRetries;
                op->asset.changeTag = rec.assetChangeTag;
                storeFreshAsset(rec, [this, op]() {
                    if (running.contains(op->id)) {
                        sendFavorite(op);
                    }
                });
                return;
            }
            storeFreshAsset(rec, [this, op, why]() {
                finish(op, why);
            });
        });
    }

    void confirmFavorite(const OpPtr &op, const QString &changeTag, qint64 modifiedMs)
    {
        store::LocalEdit e;
        e.kind = store::LocalEdit::Kind::AssetFavorite;
        e.zone = op->zone.name;
        e.recordName = op->asset.recordName;
        e.favorite = op->favorite;
        e.changeTag = changeTag;
        e.serverModifiedMs = modifiedMs;
        library->noteLocalEdit(e);
        const qint64 id = op->asset.id;
        const bool fav = op->favorite;
        onStore<bool>(
            [id, fav, changeTag](store::Library &lib) {
                return lib.setFavorite(id, fav, changeTag);
            },
            [this, op](bool ok) {
                if (!ok) {
                    qCWarning(lcMutator) << "the favorite was saved in iCloud but not in the local library; the next sync corrects it";
                }
                op->result.assetIds = {op->asset.id};
                Q_EMIT q->assetsChanged(op->zone.name);
                finish(op);
            });
    }

    // --- albums ---------------------------------------------------------------------

    void sendCreate(const OpPtr &op)
    {
        client->createAlbum(op->zoneId, op->name, q, [this, op](const PhotosResult<icloud::ModifyResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (!r.ok()) {
                if (r.error.kind == PhotosError::Kind::OutcomeUnknown) {
                    finish(op, r.error, u"iCloud did not answer; the album may have been created and will then appear after the next sync."_s);
                } else {
                    finish(op, r.error);
                }
                return;
            }
            const icloud::RecordOutcome &o = r.value.outcomes.first();
            store::Album album;
            if (!r.value.albums.isEmpty()) {
                if (const auto a = Mapper::toAlbum(r.value.albums.first())) {
                    album = *a;
                }
            }
            album.zone = op->zone.name;
            album.recordName = o.recordName;
            album.changeTag = o.changeTag;
            album.name = op->name; // what we sent; the answer's albumNameEnc is the same bytes
            album.kind = store::AlbumKind::Album;
            if (album.recordName.isEmpty()) {
                finish(op, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"the answer named no album"_s));
                return;
            }
            confirmAlbum(op, album, o.modifiedMs);
        });
    }

    void confirmAlbum(const OpPtr &op, const store::Album &album, qint64 modifiedMs)
    {
        store::LocalEdit e;
        e.kind = store::LocalEdit::Kind::AlbumUpsert;
        e.zone = album.zone;
        e.recordName = album.recordName;
        e.album = album;
        e.changeTag = album.changeTag;
        e.serverModifiedMs = modifiedMs;
        library->noteLocalEdit(e);
        onStore<qint64>(
            [album](store::Library &lib) -> qint64 {
                if (!lib.upsertAlbums({album})) {
                    return 0;
                }
                const auto stored = lib.album(album.zone, album.recordName);
                return stored ? stored->id : 0;
            },
            [this, op, album](qint64 id) {
                op->result.albumId = id;
                op->result.albumRecordName = album.recordName;
                Q_EMIT q->albumsChanged(album.zone);
                finish(op);
            });
    }

    void sendRename(const OpPtr &op)
    {
        client->renameAlbum(op->zoneId, op->album.recordName, op->album.changeTag, op->name, q, [this, op](const PhotosResult<icloud::ModifyResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (r.ok()) {
                const icloud::RecordOutcome *o = r.value.outcome(op->album.recordName);
                store::Album album = op->album;
                album.name = op->name;
                album.changeTag = o ? o->changeTag : QString();
                if (album.changeTag.isEmpty()) {
                    refreshAlbum(op, PhotosError::make(PhotosError::Kind::OutcomeUnknown, u"the answer did not carry the album"_s));
                    return;
                }
                confirmAlbum(op, album, o->modifiedMs);
                return;
            }
            if (r.error.kind == PhotosError::Kind::Conflict || r.error.kind == PhotosError::Kind::OutcomeUnknown) {
                refreshAlbum(op, r.error);
                return;
            }
            if (r.error.kind == PhotosError::Kind::NotFound) {
                removeLocalAlbum(op, r.error);
                return;
            }
            finish(op, r.error);
        });
    }

    void sendDelete(const OpPtr &op)
    {
        client->deleteAlbum(op->zoneId, op->album.recordName, op->album.changeTag, q, [this, op](const PhotosResult<icloud::ModifyResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (r.ok()) {
                const icloud::RecordOutcome *o = r.value.outcome(op->album.recordName);
                confirmDelete(op, o ? o->modifiedMs : 0);
                return;
            }
            if (r.error.kind == PhotosError::Kind::NotFound) {
                confirmDelete(op, 0); // already gone
                return;
            }
            if (r.error.kind == PhotosError::Kind::Conflict || r.error.kind == PhotosError::Kind::OutcomeUnknown) {
                refreshAlbum(op, r.error);
                return;
            }
            finish(op, r.error);
        });
    }

    /// Look the album up after a conflict or a lost answer (rename and delete).
    void refreshAlbum(const OpPtr &op, const PhotosError &why)
    {
        client->lookupRecords(op->zoneId, {op->album.recordName}, q, [this, op, why](const PhotosResult<icloud::LookupResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (!r.ok()) {
                finish(op, why);
                return;
            }
            const icloud::AlbumRecord *fresh = nullptr;
            for (const auto &a : r.value.albums) {
                if (a.recordName == op->album.recordName) {
                    fresh = &a;
                }
            }
            const bool gone = !fresh || fresh->deleted;
            if (op->kind == Operation::DeleteAlbum) {
                if (gone) {
                    confirmDelete(op, fresh ? fresh->serverModifiedMs : 0);
                    return;
                }
            } else {
                if (gone) {
                    removeLocalAlbum(op, PhotosError::make(PhotosError::Kind::NotFound, u"the album no longer exists"_s));
                    return;
                }
                if (fresh->name == op->name) {
                    store::Album album = op->album;
                    album.name = op->name;
                    album.changeTag = fresh->changeTag;
                    confirmAlbum(op, album, fresh->serverModifiedMs);
                    return;
                }
            }
            if (why.kind == PhotosError::Kind::Conflict && op->conflictRetries == 0) {
                ++op->conflictRetries;
                op->album.changeTag = fresh->changeTag;
                if (op->kind == Operation::DeleteAlbum) {
                    sendDelete(op);
                } else {
                    sendRename(op);
                }
                return;
            }
            finish(op, why);
        });
    }

    void confirmDelete(const OpPtr &op, qint64 modifiedMs)
    {
        store::LocalEdit e;
        e.kind = store::LocalEdit::Kind::AlbumDelete;
        e.zone = op->album.zone;
        e.recordName = op->album.recordName;
        e.serverModifiedMs = modifiedMs;
        library->noteLocalEdit(e);
        removeLocalAlbum(op, {});
    }

    /// Drop the album from the store; finish with \a error (None = success).
    void removeLocalAlbum(const OpPtr &op, const PhotosError &error)
    {
        const QString zone = op->album.zone;
        const QString record = op->album.recordName;
        onStore<int>(
            [zone, record](store::Library &lib) {
                return lib.deleteAlbums(zone, {record});
            },
            [this, op, error, zone](int) {
                Q_EMIT q->albumsChanged(zone);
                finish(op, error);
            });
    }

    // --- membership -------------------------------------------------------------------

    void startMembership(const OpPtr &op)
    {
        if (op->assetIds.isEmpty()) {
            fail(op, PhotosError::Kind::InvalidInput, u"No photos selected."_s);
            return;
        }
        QList<qint64> refused;
        for (const store::Asset &a : std::as_const(op->assets)) {
            if (a.zone != op->album.zone) {
                refused.append(a.id); // a Shared Library item into a personal album: unconfirmed
                continue;
            }
            QString rel = icloud::PhotosWrite::relationName(a.recordName, op->album.recordName);
            if (op->kind == Operation::RemoveFromAlbum) {
                const auto m = op->members.value(a.recordName);
                if (!m.relationRecordName.isEmpty()) {
                    rel = m.relationRecordName;
                }
            }
            op->byRelation.insert(rel, a);
            op->remaining.append(rel);
        }
        for (qint64 id : std::as_const(op->assetIds)) {
            bool known = false;
            for (const auto &a : std::as_const(op->assets)) {
                known = known || a.id == id;
            }
            if (!known) {
                op->result.failedAssetIds.append(id);
            }
        }
        op->result.failedAssetIds += refused;
        if (op->remaining.isEmpty()) {
            fail(op,
                 refused.isEmpty() ? PhotosError::Kind::NotFound : PhotosError::Kind::Unsupported,
                 refused.isEmpty() ? u"None of the photos are in the library."_s : u"Not supported for Shared Library items: they cannot be put in albums of your library."_s);
            return;
        }
        if (!refused.isEmpty()) {
            op->lastError = PhotosError::make(PhotosError::Kind::Unsupported, u"Not supported for Shared Library items."_s);
        }
        sendMembershipChunk(op);
    }

    void sendMembershipChunk(const OpPtr &op)
    {
        if (op->remaining.isEmpty()) {
            if (!op->retry.isEmpty() && !op->resent) {
                op->resent = true; // ATOMIC_ERROR: rejected only because another record of the batch failed
                op->remaining = op->retry;
                op->retry.clear();
            } else {
                op->failed += op->retry;
                op->retry.clear();
                confirmMembership(op);
                return;
            }
        }
        const int n = qMin(int(op->remaining.size()), icloud::PhotosClient::maxBatch());
        const QStringList chunk = op->remaining.mid(0, n);
        op->remaining = op->remaining.mid(n);
        auto handle = [this, op, chunk](const PhotosResult<icloud::ModifyResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (!r.ok() && r.value.outcomes.isEmpty()) {
                if (r.error.kind == PhotosError::Kind::OutcomeUnknown) {
                    checkRelations(op, chunk, chunk, r.error);
                    return;
                }
                op->failed += chunk;
                op->lastError = r.error;
                sendMembershipChunk(op);
                return;
            }
            QStringList conflicted;
            QSet<QString> answered;
            for (const auto &o : r.value.outcomes) {
                answered.insert(o.recordName);
                if (o.ok) {
                    if (op->kind == Operation::RemoveFromAlbum) {
                        op->removed.append(o.recordName);
                    }
                    continue;
                }
                if (o.serverErrorCode == "ATOMIC_ERROR"_L1) {
                    op->retry.append(o.recordName);
                } else if (o.serverErrorCode == "CONFLICT"_L1 && op->kind == Operation::AddToAlbum) {
                    conflicted.append(o.recordName); // the relation exists already (inferred)
                } else if (o.serverErrorCode == "NOT_FOUND"_L1 && op->kind == Operation::RemoveFromAlbum) {
                    op->removed.append(o.recordName); // already gone
                } else {
                    op->failed.append(o.recordName);
                    op->lastError = PhotosError::make(PhotosError::Kind::Rejected, u"iCloud refused the change"_s, 200, o.serverErrorCode);
                }
            }
            if (op->kind == Operation::AddToAlbum) {
                for (const auto &rel : r.value.relations) {
                    op->confirmed.append(rel);
                }
                // Accepted records whose answer did not parse as a relation: use what we sent.
                for (const auto &o : r.value.outcomes) {
                    if (!o.ok) {
                        continue;
                    }
                    bool have = false;
                    for (const auto &rel : std::as_const(op->confirmed)) {
                        have = have || rel.recordName == o.recordName;
                    }
                    if (!have && op->byRelation.contains(o.recordName)) {
                        icloud::RelationRecord rel;
                        rel.recordName = o.recordName;
                        rel.itemId = op->byRelation.value(o.recordName).recordName;
                        rel.containerId = op->album.recordName;
                        rel.position = 1024;
                        rel.changeTag = o.changeTag;
                        op->confirmed.append(rel);
                    }
                }
            }
            for (const QString &name : chunk) {
                if (!answered.contains(name)) {
                    op->failed.append(name);
                }
            }
            if (!conflicted.isEmpty()) {
                checkRelations(op, conflicted, {}, PhotosError::make(PhotosError::Kind::Conflict, u"conflict"_s, 200, u"CONFLICT"_s));
                return;
            }
            sendMembershipChunk(op);
        };
        if (op->kind == Operation::AddToAlbum) {
            QStringList assets;
            for (const QString &rel : chunk) {
                assets.append(op->byRelation.value(rel).recordName);
            }
            client->addToAlbum(op->zoneId, op->album.recordName, assets, q, handle);
        } else {
            client->removeFromAlbum(op->zoneId, chunk, q, handle);
        }
    }

    /// Look relations up: for add, existing ones count as added; for remove,
    /// missing ones count as removed. \a unknown: names whose outcome is unknown.
    void checkRelations(const OpPtr &op, const QStringList &names, const QStringList &unknown, const PhotosError &why)
    {
        client->lookupRecords(op->zoneId, names, q, [this, op, names, unknown, why](const PhotosResult<icloud::LookupResult> &r) {
            if (!running.contains(op->id)) {
                return;
            }
            if (!r.ok()) {
                op->failed += names;
                op->lastError = why;
                sendMembershipChunk(op);
                return;
            }
            QHash<QString, icloud::RelationRecord> found;
            for (const auto &rel : r.value.relations) {
                if (!rel.deleted) {
                    found.insert(rel.recordName, rel);
                }
            }
            for (const QString &name : names) {
                const bool exists = found.contains(name);
                if (op->kind == Operation::AddToAlbum) {
                    if (exists) {
                        op->confirmed.append(found.value(name));
                    } else {
                        op->failed.append(name);
                        op->lastError = unknown.contains(name) ? why : PhotosError::make(PhotosError::Kind::Rejected, u"iCloud refused the change"_s, 200, u"CONFLICT"_s);
                    }
                } else {
                    if (exists) {
                        op->failed.append(name);
                        op->lastError = why;
                    } else {
                        op->removed.append(name);
                    }
                }
            }
            sendMembershipChunk(op);
        });
    }

    void confirmMembership(const OpPtr &op)
    {
        const QString zone = op->album.zone;
        const QString album = op->album.recordName;
        QList<store::AlbumMember> added;
        QList<store::AssetKey> removedKeys;
        QSet<qint64> okIds;
        if (op->kind == Operation::AddToAlbum) {
            QSet<QString> seen;
            for (const auto &rel : std::as_const(op->confirmed)) {
                if (seen.contains(rel.recordName)) {
                    continue;
                }
                seen.insert(rel.recordName);
                store::AlbumMember m = Mapper::toMember(rel);
                if (m.assetRecordName.isEmpty()) {
                    m.assetRecordName = op->byRelation.value(rel.recordName).recordName;
                }
                added.append(m);
                okIds.insert(op->byRelation.value(rel.recordName).id);
                store::LocalEdit e;
                e.kind = store::LocalEdit::Kind::MemberAdd;
                e.zone = zone;
                e.recordName = m.assetRecordName;
                e.albumRecordName = album;
                e.member = m;
                e.serverModifiedMs = rel.serverModifiedMs;
                library->noteLocalEdit(e);
            }
        } else {
            for (const QString &rel : std::as_const(op->removed)) {
                const store::Asset a = op->byRelation.value(rel);
                if (a.id == 0 || okIds.contains(a.id)) {
                    continue;
                }
                okIds.insert(a.id);
                removedKeys.append({zone, a.recordName});
                store::LocalEdit e;
                e.kind = store::LocalEdit::Kind::MemberRemove;
                e.zone = zone;
                e.recordName = a.recordName;
                e.albumRecordName = album;
                library->noteLocalEdit(e);
            }
        }
        for (const QString &rel : std::as_const(op->failed)) {
            const qint64 id = op->byRelation.value(rel).id;
            if (id > 0 && !okIds.contains(id) && !op->result.failedAssetIds.contains(id)) {
                op->result.failedAssetIds.append(id);
            }
        }
        for (qint64 id : std::as_const(op->assetIds)) {
            if (okIds.contains(id)) {
                op->result.assetIds.append(id);
            }
        }
        const bool add = op->kind == Operation::AddToAlbum;
        onStore<bool>(
            [zone, album, added, removedKeys, add](store::Library &lib) {
                return lib.writeTransaction([&]() {
                    if (add) {
                        return added.isEmpty() || lib.addAlbumMembers(zone, album, added).ok;
                    }
                    return removedKeys.isEmpty() || lib.removeAlbumMembers(zone, album, removedKeys) >= 0;
                });
            },
            [this, op, zone](bool ok) {
                if (!ok) {
                    qCWarning(lcMutator) << "album membership saved in iCloud but not in the local library; the next sync corrects it";
                }
                if (!op->result.assetIds.isEmpty()) {
                    Q_EMIT q->albumsChanged(zone);
                }
                if (op->result.failedAssetIds.isEmpty()) {
                    finish(op);
                    return;
                }
                PhotosError e = op->lastError.isError() ? op->lastError : PhotosError::make(PhotosError::Kind::Rejected, u"iCloud refused the change"_s);
                if (!op->result.assetIds.isEmpty()) {
                    e = PhotosError::make(PhotosError::Kind::PartialFailure,
                                          u"%1 of %2 photos could not be changed"_s.arg(op->result.failedAssetIds.size()).arg(op->assetIds.size()),
                                          e.httpStatus,
                                          e.serverErrorCode);
                }
                finish(op, e);
            });
    }
};

Mutator::Mutator(icloud::PhotosClient *client, std::shared_ptr<store::Library> library, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    qRegisterMetaType<sync::Mutator::Result>();
    d->q = this;
    d->client = client;
    d->library = std::move(library);
}

Mutator::~Mutator() = default;

QString Mutator::unsupportedReason(Operation op, const store::Zone &zone)
{
    return icloud::PhotosWrite::unsupportedReason(writeOp(op), zoneIdOf(zone));
}

QString Mutator::unsupportedReason(Operation op, const QString &zoneName, store::ZoneScope scope)
{
    store::Zone z;
    z.name = zoneName;
    z.scope = scope;
    return unsupportedReason(op, z);
}

bool Mutator::isBusy() const
{
    return d->busy();
}

bool Mutator::isAssetBusy(qint64 assetId) const
{
    return d->assetBusy.contains(assetId);
}

bool Mutator::isAlbumBusy(qint64 albumId) const
{
    return d->albumBusy.contains(albumId);
}

quint64 Mutator::setFavorite(qint64 assetId, bool favorite)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::Favorite;
    op->assetIds = {assetId};
    op->favorite = favorite;
    return d->submit(op);
}

quint64 Mutator::createAlbum(const QString &name, const QString &zone)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::CreateAlbum;
    op->name = name;
    op->zoneName = zone;
    return d->submit(op);
}

quint64 Mutator::renameAlbum(qint64 albumId, const QString &name)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::RenameAlbum;
    op->albumId = albumId;
    op->name = name;
    return d->submit(op);
}

quint64 Mutator::deleteAlbum(qint64 albumId)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::DeleteAlbum;
    op->albumId = albumId;
    return d->submit(op);
}

quint64 Mutator::addToAlbum(qint64 albumId, const QList<qint64> &assetIds)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::AddToAlbum;
    op->albumId = albumId;
    op->assetIds = assetIds;
    return d->submit(op);
}

quint64 Mutator::removeFromAlbum(qint64 albumId, const QList<qint64> &assetIds)
{
    auto op = std::make_shared<Private::Op>();
    op->kind = Operation::RemoveFromAlbum;
    op->albumId = albumId;
    op->assetIds = assetIds;
    return d->submit(op);
}

} // namespace sync
