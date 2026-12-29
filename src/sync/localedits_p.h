// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/library.h>

#include <QHash>
#include <QString>

namespace sync::detail
{

/**
 * Re-apply the server-confirmed local edits noted after \a sinceSeq on top of
 * what a writer just stored from an answer to a request sent at \a sinceSeq.
 * Call inside the writer's transaction, after its own writes.
 *
 * \a fetchedModified: server modification times (ms) of the records the
 * answer carried, by record name. When both that time and the edit's are
 * known and the fetched one is later, the fetched record is newer than the
 * edit and the edit is not replayed. Otherwise the edit is: its answer is at
 * least as new as anything requested before it.
 *
 * Returns false on a store error; \a assetsTouched / \a albumsTouched report
 * whether anything was replayed.
 */
inline bool replayLocalEdits(store::Library &lib,
                             const QString &zone,
                             quint64 sinceSeq,
                             const QHash<QString, qint64> &fetchedModified,
                             bool *assetsTouched = nullptr,
                             bool *albumsTouched = nullptr)
{
    const QList<store::LocalEdit> edits = lib.localEditsSince(sinceSeq, zone);
    for (const store::LocalEdit &e : edits) {
        const qint64 fetched = fetchedModified.value(e.kind == store::LocalEdit::Kind::AlbumUpsert ? e.album.recordName : e.recordName, 0);
        if (fetched > 0 && e.serverModifiedMs > 0 && fetched > e.serverModifiedMs) {
            continue; // the answer holds a later version than the edit
        }
        switch (e.kind) {
        case store::LocalEdit::Kind::AssetFavorite: {
            const qint64 id = lib.assetId(zone, e.recordName);
            if (id > 0) {
                if (!lib.setFavorite(id, e.favorite, e.changeTag)) {
                    return false;
                }
                if (assetsTouched) {
                    *assetsTouched = true;
                }
            }
            break;
        }
        case store::LocalEdit::Kind::AlbumUpsert:
            if (!lib.upsertAlbums({e.album})) {
                return false;
            }
            if (albumsTouched) {
                *albumsTouched = true;
            }
            break;
        case store::LocalEdit::Kind::AlbumDelete:
            if (lib.deleteAlbums(zone, {e.recordName}) < 0) {
                return false;
            }
            if (albumsTouched) {
                *albumsTouched = true;
            }
            break;
        case store::LocalEdit::Kind::MemberAdd:
            if (!lib.album(zone, e.albumRecordName)) {
                break; // the album is gone (deleted meanwhile)
            }
            if (!lib.addAlbumMembers(zone, e.albumRecordName, {e.member}).ok) {
                return false;
            }
            if (albumsTouched) {
                *albumsTouched = true;
            }
            break;
        case store::LocalEdit::Kind::MemberRemove:
            if (lib.removeAlbumMembers(zone, e.albumRecordName, {store::AssetKey{zone, e.recordName}}) < 0) {
                return false;
            }
            if (albumsTouched) {
                *albumsTouched = true;
            }
            break;
        }
    }
    return true;
}

} // namespace sync::detail
