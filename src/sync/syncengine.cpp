// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/syncengine.h>

#include <sync/mapper.h>

#include "localedits_p.h"
#include "storeworker_p.h"

#include <icloud/photosclient.h>
#include <store/library.h>

#include <QElapsedTimer>
#include <QHash>
#include <QLoggingCategory>
#include <QMap>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <limits>

using namespace Qt::StringLiterals;
using icloud::AssetList;
using icloud::PhotosError;
using icloud::PhotosResult;

Q_LOGGING_CATEGORY(lcSync, "nimbus.sync.engine")

namespace sync
{
namespace
{

struct PendingMember {
    QString album;
    store::AlbumMember member;
};

struct ChangeResult {
    bool ok = true;
    int written = 0;
    int removed = 0;
    int albumsWritten = 0;
    int albumsRemoved = 0;
    int members = 0;
    bool assetsTouched = false;
    bool albumsTouched = false;
    QList<store::Asset> unmatched;
    QList<PendingMember> unresolved;
};

/// Ranks re-read when an index resumes after an interruption, to cover items
/// that shifted down while it was stopped (items deleted meanwhile). Also the
/// margin of the top-up pass.
constexpr int kResumeOverlap = 20;

/// Most count ids per HyperionIndexCountLookup batch request.
constexpr int kCountBatch = 50;

/// IndexProgress::direction values. 0: ascending pass of a phase. 1: written by
/// versions that paged All Photos descending from count-1 (on the real service
/// that is oldest first); such a resume point restarts the phase. 2: top-up of
/// the first phase (ranks 0 .. IndexProgress::topRank, the newest items).
constexpr int kAscending = 0;
constexpr int kLegacyDescending = 1;
constexpr int kTopUp = 2;

/// Server modification times of the records of a page, for replayLocalEdits.
QHash<QString, qint64> modifiedTimes(const QList<icloud::PhotoRecord> &photos, const QList<icloud::AlbumRecord> &albums = {})
{
    QHash<QString, qint64> out;
    for (const auto &p : photos) {
        if (p.hasAsset && p.assetModifiedMs > 0) {
            out.insert(p.assetRecordName, p.assetModifiedMs);
        }
    }
    for (const auto &a : albums) {
        if (a.serverModifiedMs > 0) {
            out.insert(a.recordName, a.serverModifiedMs);
        }
    }
    return out;
}

/// Apply one /changes/zone page and store its token, all in one transaction.
/// Local edits confirmed after \a editSeq (the request's start) are replayed on top.
ChangeResult applyChanges(store::Library &lib, const icloud::ZoneChanges &c, const QList<store::Asset> &pendingMasters, quint64 editSeq)
{
    ChangeResult res;
    const QString zone = c.zone.zoneName;
    res.ok = lib.writeTransaction([&]() {
        // Assets first, so relations in the same page resolve.
        const Mapper::PhotoBatch batch = Mapper::split(c.photos);
        const Mapper::ApplyResult applied = Mapper::applyPhotos(lib, batch, pendingMasters);
        if (!applied.ok) {
            return false;
        }
        res.written += applied.written;
        res.unmatched = applied.unmatchedMasters;
        res.assetsTouched = !c.photos.isEmpty();

        QList<store::Album> albums;
        QStringList deletedAlbums;
        for (const auto &a : c.albums) {
            if (a.deleted) {
                deletedAlbums.append(a.recordName);
            } else if (const auto album = Mapper::toAlbum(a)) {
                albums.append(*album);
            }
        }
        if (!albums.isEmpty()) {
            if (!lib.upsertAlbums(albums)) {
                return false;
            }
            res.albumsWritten += int(albums.size());
        }

        QHash<QString, QList<store::AlbumMember>> added;
        QHash<QString, QList<store::AssetKey>> removedMembers;
        for (const auto &r : c.relations) {
            if (r.itemId.isEmpty() || r.containerId.isEmpty()) {
                continue;
            }
            if (r.deleted) {
                removedMembers[r.containerId].append({zone, r.itemId});
            } else {
                added[r.containerId].append(Mapper::toMember(r));
            }
        }

        QStringList tombAssets;
        for (const auto &t : c.tombstones) {
            QString asset;
            QString album;
            if (Mapper::splitRelationName(t.recordName, &asset, &album)) {
                removedMembers[album].append({zone, asset});
            } else {
                tombAssets.append(t.recordName);
            }
        }
        if (!tombAssets.isEmpty()) {
            // A tombstone carries no record type: try every kind of record it can name.
            const int a = lib.deleteAssets(zone, tombAssets);
            const int m = lib.deleteAssetsByMaster(zone, tombAssets);
            deletedAlbums += tombAssets;
            if (a < 0 || m < 0) {
                return false;
            }
            res.removed += a + m;
            res.assetsTouched = res.assetsTouched || a + m > 0;
        }
        if (!deletedAlbums.isEmpty()) {
            const int n = lib.deleteAlbums(zone, deletedAlbums);
            if (n < 0) {
                return false;
            }
            res.albumsRemoved += n;
        }
        for (auto it = added.cbegin(); it != added.cend(); ++it) {
            const auto r = lib.addAlbumMembers(zone, it.key(), it.value());
            if (!r.ok) {
                return false;
            }
            res.members += r.written;
            for (const auto &m : r.unresolved) {
                res.unresolved.append({it.key(), m});
            }
        }
        for (auto it = removedMembers.cbegin(); it != removedMembers.cend(); ++it) {
            const int n = lib.removeAlbumMembers(zone, it.key(), it.value());
            if (n < 0) {
                return false;
            }
            res.members += n;
        }
        res.albumsTouched = res.albumsWritten + res.albumsRemoved + res.members > 0 || !c.relations.isEmpty();
        if (!detail::replayLocalEdits(lib, zone, editSeq, modifiedTimes(c.photos, c.albums), &res.assetsTouched, &res.albumsTouched)) {
            return false;
        }
        return lib.setZoneSyncState(zone, c.syncToken, QDateTime::currentDateTimeUtc());
    });
    return res;
}

} // namespace

struct SyncEngine::Private {
    SyncEngine *q = nullptr;
    icloud::PhotosClient *client = nullptr;
    std::shared_ptr<store::Library> library;
    Options options;
    State state = State::Idle;
    int indexed = 0;
    int total = 0;
    QString lastError;
    PhotosError lastPhotosError;
    Report report;

    detail::StoreWorker worker{u"nimbus-sync-store"_s};

    quint64 generation = 0;
    bool running = false;
    bool polling = false;
    std::unique_ptr<QObject> runContext; // context of this run's requests
    QTimer pollTimer;
    QTimer retryTimer;
    QElapsedTimer runTimer;
    Report current;
    bool runOk = true;
    QList<icloud::PhotoZone> zones;
    int zoneIndex = 0;
    int assetsThisRun = 0;
    /// Bumped whenever the paging or album work of a zone is abandoned (phase
    /// end, zone end, failure): answers of read-ahead requests from before are dropped.
    quint64 epoch = 0;

    // Legacy shared streams, synced after every zone.
    QList<icloud::SharedStreamAlbum> streams;
    int streamIndex = 0;
    QHash<QString, QString> streamTokens; ///< zone name -> stored ctag
    QSet<QString> streamAlbums; ///< zones that have their local album
    QList<icloud::PhotoRecord> streamPhotos;
    int streamOffset = 0;

    // State of the zone being synced.
    struct ZoneRun {
        icloud::PhotoZone zone;
        QString token;
        store::IndexProgress progress;
        bool indexing = false;
        bool fullIndexed = false;
        bool partial = false;
        int indexingChecks = 0;
        int allCount = -1; ///< server count of the first phase
        QHash<int, qint64> phaseCounts; ///< phase index -> server count (read-ahead bound)
        quint64 albumEditSeq = 0; ///< local edit sequence when the current album's listing began
        QList<AssetList> phases;
        QList<store::Asset> pendingMasters;
        QList<PendingMember> unresolved;
        QList<icloud::AlbumRecord> albums;
        QHash<QString, qint64> albumCounts; ///< album record name -> member count (when the batch count answered)
        int albumIndex = 0; ///< next album to start
        int albumsActive = 0; ///< albums being read or stored

        /// Paging of the current phase: pages are fetched ahead in parallel
        /// (ranks are known from the count) and committed strictly in rank
        /// order, so the stored resume point is always contiguous.
        struct Pager {
            struct Ready {
                icloud::AssetPage page;
                quint64 editSeq = 0;
            };
            int cursor = 0; ///< rank after the pages handed to the store
            int dispatchRank = 0; ///< next read-ahead rank
            int knownEnd = -1; ///< server count of the phase (-1: unknown: no read-ahead)
            int limitEnd = std::numeric_limits<int>::max(); ///< read-ahead bound from Options::assetLimit
            int stopAt = -1; ///< top-up: the pass ends at this rank
            QMap<int, Ready> ready; ///< fetched, not committed, by start rank
            QSet<int> inflight; ///< start ranks of requests in flight
            bool committing = false;
            bool ended = false; ///< the phase's end was handed to the store
            int endedPhase = 0;
            bool endedTopUp = false;
        } pg;
        bool assetsTouched = false; ///< assets of the zone were written or removed in this run
        bool shareChanged = false; ///< the change feed carried the zone's share record
    } z;

    struct AlbumJob {
        icloud::AlbumRecord album;
        qint64 count = -1;
        int rank = 0;
        quint64 editSeq = 0;
        QList<icloud::PhotoRecord> photos;
        QList<icloud::RelationRecord> relations;
    };

    bool inSharedAlbum() const
    {
        return z.zone.kind == icloud::PhotosZoneKind::SharedAlbum;
    }

    // --- plumbing ---------------------------------------------------------

    template<typename T, typename F>
    icloud::PhotosClient::Callback<T> guard(F f)
    {
        const quint64 g = generation;
        return [this, g, f](const PhotosResult<T> &r) {
            if (g == generation) {
                f(r);
            }
        };
    }

    template<typename R, typename W, typename D>
    void onStore(W work, D done)
    {
        const quint64 g = generation;
        std::shared_ptr<store::Library> lib = library;
        worker.run<R>(
            q,
            [lib, work]() -> R {
                return work(*lib);
            },
            [this, g, done](R r) {
                if (g == generation) {
                    done(r);
                }
            });
    }

    void setState(State s)
    {
        if (state != s) {
            state = s;
            Q_EMIT q->stateChanged(s);
        }
    }

    void setError(const PhotosError &e, const QString &text)
    {
        lastPhotosError = e;
        if (lastError != text) {
            lastError = text;
            Q_EMIT q->lastErrorChanged(text);
        }
    }

    void setProgress(int i, int t)
    {
        if (i != indexed || t != total) {
            indexed = i;
            total = t;
            Q_EMIT q->progressChanged(i, t);
        }
    }

    QObject *ctx() const
    {
        return runContext.get();
    }

    // --- run --------------------------------------------------------------

    void beginRun()
    {
        if (running) {
            return;
        }
        retryTimer.stop();
        pollTimer.stop();
        running = true;
        ++generation;
        runContext = std::make_unique<QObject>();
        current = Report();
        runOk = true;
        zones.clear();
        zoneIndex = 0;
        assetsThisRun = 0;
        streams.clear();
        streamIndex = 0;
        ++epoch;
        runTimer.start();
        setProgress(0, 0);
        setState(State::CheckingLibrary);
        if (client->isStopped()) {
            client->reset(); // a new run after "sign in again" gets a fresh queue
        }
        discover();
    }

    void discover()
    {
        if (!running) {
            return; // stopped from a slot
        }
        client->discoverZones(ctx(), guard<QList<icloud::PhotoZone>>([this](const PhotosResult<QList<icloud::PhotoZone>> &r) {
            if (!r.ok()) {
                fatal(r.error);
                return;
            }
            QList<store::Zone> storeZones;
            QList<store::Album> smart;
            QList<icloud::PhotoZone> sharedAlbums; // synced after the libraries, so they never hold them up
            QSet<QString> listed;
            for (const auto &zone : r.value) {
                listed.insert(zone.id.zoneName);
                const QString name = zone.id.zoneName;
                QString reason;
                if (!options.zones.isEmpty() && !options.zones.contains(name)) {
                    reason = u"not selected"_s;
                } else if (zone.kind == icloud::PhotosZoneKind::Other) {
                    reason = u"not a photo library zone"_s;
                } else if (zone.kind == icloud::PhotosZoneKind::SharedAlbum && !options.includeSharedAlbumZones) {
                    reason = u"shared album zone (not synced yet)"_s;
                }
                if (!reason.isEmpty()) {
                    current.skippedZones.append(name + u": "_s + reason);
                    continue;
                }
                if (zone.kind == icloud::PhotosZoneKind::SharedAlbum) {
                    sharedAlbums.append(zone);
                } else {
                    zones.append(zone);
                }
                storeZones.append(Mapper::toZone(zone));
                smart += Mapper::smartAlbums(name, zone.kind);
            }
            zones += sharedAlbums;
            // Shared albums the user left (or that were deleted) are gone from the zone
            // lists. Only trust their absence when both databases answered and every
            // zone was asked for.
            const bool pruneSharedAlbums = client->sharedDatabaseListed() && options.zones.isEmpty() && options.includeSharedAlbumZones;
            struct Stored {
                bool ok = false;
                int removedAlbums = 0;
            };
            onStore<Stored>(
                [storeZones, smart, listed, pruneSharedAlbums](store::Library &lib) {
                    Stored res;
                    res.ok = lib.writeTransaction([&]() {
                        for (const auto &zone : storeZones) {
                            if (!lib.upsertZone(zone)) { // keeps the stored token
                                return false;
                            }
                        }
                        if (pruneSharedAlbums) {
                            for (const store::Zone &zone : lib.zones()) {
                                if (zone.kind == store::ZoneKind::SharedStream && zone.name.startsWith("SharedCollection-"_L1) && !listed.contains(zone.name)) {
                                    if (!lib.deleteZone(zone.name)) {
                                        return false;
                                    }
                                    ++res.removedAlbums;
                                }
                            }
                        }
                        return smart.isEmpty() || lib.upsertAlbums(smart);
                    });
                    return res;
                },
                [this](const Stored &res) {
                    if (!res.ok) {
                        fatal(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store the zones"_s));
                        return;
                    }
                    current.albumsRemoved += res.removedAlbums;
                    nextZone(); // continue first: a slot may stop() the run
                    if (res.removedAlbums > 0) {
                        qCInfo(lcSync) << res.removedAlbums << "shared album(s) no longer offered: removed";
                        Q_EMIT q->albumsChanged(QString());
                        Q_EMIT q->assetsChanged(QString());
                    }
                });
        }));
    }

    void nextZone()
    {
        if (!running) {
            return; // stopped from a slot
        }
        if (zoneIndex >= zones.size()) {
            streamsPhase();
            return;
        }
        ++epoch;
        z = ZoneRun();
        z.zone = zones.at(zoneIndex);
        z.phases = {AssetList::all()};
        // A shared album zone holds one flat list: only All Photos (pyicloud
        // services/photos/service.py:814-822).
        if (options.hiddenAndDeleted && z.zone.kind != icloud::PhotosZoneKind::SharedAlbum) {
            z.phases << AssetList::hidden() << AssetList::recentlyDeleted();
        }
        current.zones.append(z.zone.id.zoneName);
        const QString name = z.zone.id.zoneName;
        struct Loaded {
            QString token;
            std::optional<store::IndexProgress> progress;
            bool hasAssets = false;
        };
        onStore<Loaded>(
            [name](store::Library &lib) {
                Loaded l;
                if (const auto zone = lib.zone(name)) {
                    l.token = zone->syncToken;
                }
                l.progress = lib.indexProgress(name);
                l.hasAssets = lib.hasAssets(name);
                return l;
            },
            [this](const Loaded &l) {
                if (l.progress) {
                    qCInfo(lcSync) << z.zone.id.zoneName << "resuming the index at phase" << l.progress->phase << "rank" << l.progress->nextRank;
                    z.progress = *l.progress;
                    if (z.progress.direction == kLegacyDescending) {
                        // A resume point of the old descending pass (which on the real
                        // service read the oldest first): start the phase again newest first.
                        z.progress.direction = kAscending;
                        z.progress.nextRank = 0;
                        z.progress.topRank = -1;
                    } else {
                        // Ranks shift down by the items deleted while stopped: re-read a few.
                        z.progress.nextRank = qMax(0, z.progress.nextRank - kResumeOverlap);
                    }
                    z.indexing = true;
                    setState(State::Indexing);
                    setProgress(indexed + l.progress->indexed, total);
                    countThenPage();
                } else if (!l.token.isEmpty()) {
                    z.token = l.token;
                    setState(State::Updating);
                    fetchChanges();
                } else if (options.incrementalOnly) {
                    current.skippedZones.append(z.zone.id.zoneName + u": no change token yet (run a full index first)"_s);
                    zoneDone();
                } else {
                    beginFullIndex(l.hasAssets);
                }
            });
    }

    // --- full index -------------------------------------------------------

    void beginFullIndex(bool reindex)
    {
        if (!running) {
            return; // stopped from a slot
        }
        setState(State::CheckingLibrary);
        z.indexing = true;
        z.progress = store::IndexProgress();
        z.progress.reindex = reindex;
        checkIndexing();
    }

    void checkIndexing()
    {
        if (!running) {
            return; // stopped from a slot
        }
        ++z.indexingChecks;
        client->checkIndexingState(z.zone.id, ctx(), guard<icloud::IndexingState>([this](const PhotosResult<icloud::IndexingState> &r) {
            if (!r.ok()) {
                zoneFailed(r.error);
                return;
            }
            if (!r.value.isFinished()) {
                if (z.indexingChecks <= options.indexingRetries) {
                    QTimer::singleShot(options.indexingRetryDelayMs, ctx(), [this]() {
                        checkIndexing();
                    });
                    return;
                }
                zoneFailed(PhotosError::make(PhotosError::Kind::IndexingNotFinished,
                                             u"iCloud is still preparing this library (state %1, %2%); try again later"_s.arg(r.value.state).arg(r.value.progress)));
                return;
            }
            // The token from before paging: replaying changes from it catches whatever changes while paging.
            z.progress.baseline = !z.zone.syncToken.isEmpty() ? z.zone.syncToken : r.value.syncToken;
            const QString name = z.zone.id.zoneName;
            const store::IndexProgress p = z.progress;
            onStore<bool>(
                [name, p](store::Library &lib) {
                    return lib.writeTransaction([&]() {
                        return lib.setIndexProgress(name, p) && (!p.reindex || lib.clearSeen(name));
                    });
                },
                [this](bool ok) {
                    if (!ok) {
                        zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store the index progress"_s));
                        return;
                    }
                    setState(State::Indexing);
                    countThenPage();
                });
        }));
    }

    void countThenPage()
    {
        if (!running) {
            return; // stopped from a slot
        }
        QStringList ids;
        for (const auto &list : std::as_const(z.phases)) {
            ids.append(list.countId());
        }
        client->countAssets(z.zone.id, ids, ctx(), guard<icloud::CountResult>([this, ids](const PhotosResult<icloud::CountResult> &r) {
            if (!r.ok()) {
                if (isFatal(r.error)) {
                    zoneFailed(r.error); // fatal for libraries; a shared album is only skipped
                    return;
                }
                qCInfo(lcSync) << "counts unavailable:" << r.error.toString();
            } else {
                int sum = 0;
                z.allCount = int(r.value.value(AssetList::all().countId(), -1));
                for (int i = 0; i < z.phases.size(); ++i) {
                    const auto it = r.value.constFind(z.phases.at(i).countId());
                    if (it != r.value.cend()) {
                        z.phaseCounts.insert(i, *it);
                    }
                }
                for (auto it = r.value.cbegin(); it != r.value.cend(); ++it) {
                    current.counts.insert(z.zone.id.zoneName + u'/' + it.key(), it.value());
                    sum += int(it.value());
                }
                setProgress(indexed, total + sum);
            }
            startPhase();
        }));
    }

    // Ranks: on the real service rank 0 of All Photos is the NEWEST item (a live
    // run paging DESCENDING from count-1 got 1999-2009 first), so every phase is
    // paged ascending from rank 0: the newest photos are committed first and the
    // grid fills from the top. Hidden, Recently Deleted and album lists use the
    // same queries and are read whole, so their order only affects which items
    // arrive first.

    void startPhase()
    {
        if (!running) {
            return; // stopped from a slot
        }
        ++epoch;
        z.pg = ZoneRun::Pager();
        if (z.progress.phase >= z.phases.size()) {
            indexComplete();
            return;
        }
        if (z.progress.direction == kLegacyDescending) {
            z.progress.direction = kAscending;
            z.progress.nextRank = 0;
            z.progress.topRank = -1;
        }
        const int phase = z.progress.phase;
        z.pg.cursor = z.progress.nextRank;
        z.pg.dispatchRank = z.pg.cursor;
        if (z.progress.direction == kTopUp) {
            z.pg.stopAt = qMax(0, z.progress.topRank);
            z.pg.knownEnd = z.pg.stopAt;
        } else {
            z.pg.knownEnd = int(z.phaseCounts.value(phase, -1));
            if (phase == 0 && z.progress.topRank < 0) {
                z.progress.topRank = qMax(0, z.allCount); // the count when this pass began, for the top-up
            }
        }
        if (options.assetLimit > 0) {
            z.pg.limitEnd = z.pg.cursor + qMax(0, options.assetLimit - assetsThisRun);
        }
        pump();
    }

    int parallelPages() const
    {
        return qMax(1, options.parallelPages);
    }

    /// Commit what can be committed in order, then keep up to parallelPages() requests in flight.
    void pump()
    {
        if (!running) {
            return;
        }
        ZoneRun::Pager &pg = z.pg;
        if (!pg.committing && !pg.ended) {
            // The fetched page that covers the cursor (pages may hold fewer items
            // than asked, so a later read-ahead page can start beyond the cursor).
            auto best = pg.ready.end();
            for (auto it = pg.ready.begin(); it != pg.ready.end() && it.key() <= pg.cursor;) {
                const icloud::AssetPage &p = it->page;
                if (p.assetRecords > 0 && p.nextRank() <= pg.cursor) {
                    it = pg.ready.erase(it); // entirely before the cursor
                    continue;
                }
                if (best == pg.ready.end() || p.assetRecords == 0 || (best->page.assetRecords > 0 && p.nextRank() > best->page.nextRank())) {
                    best = it;
                }
                ++it;
            }
            if (best != pg.ready.end()) {
                const ZoneRun::Pager::Ready r = *best;
                pg.ready.erase(best);
                commitPage(r.page, r.editSeq);
            }
        }
        if (pg.ended) {
            if (!pg.committing) {
                phaseEnded();
            }
            return;
        }
        if (!pg.committing && options.assetLimit > 0 && assetsThisRun >= options.assetLimit) {
            ++epoch; // drop the read-ahead
            z.partial = true;
            current.partial = true;
            qCInfo(lcSync) << z.zone.id.zoneName << "asset limit reached; the index stays resumable";
            albumsPhase();
            return;
        }
        const bool atStop = pg.stopAt >= 0 && pg.cursor >= pg.stopAt;
        if (atStop && !pg.committing) {
            // Top-up done: hand an empty "end" to the store so the phase advances.
            icloud::AssetPage end;
            end.startRank = pg.cursor;
            commitPage(end, library->localEditSequence());
            return;
        }
        // The cursor itself (already past any page being committed): requested
        // unless an in-flight page may cover it.
        bool covered = false;
        for (const int r : std::as_const(pg.inflight)) {
            covered = covered || r <= pg.cursor;
        }
        for (auto it = pg.ready.cbegin(); it != pg.ready.cend() && it.key() <= pg.cursor; ++it) {
            covered = true;
        }
        if (options.assetLimit > 0 && pg.cursor >= pg.limitEnd && !pg.committing && pg.inflight.isEmpty()) {
            // Skipped records left the limit unmet at its rank: allow the rest.
            pg.limitEnd = pg.cursor + qMax(1, options.assetLimit - assetsThisRun);
        }
        if (!covered && !atStop && pg.cursor < pg.limitEnd) {
            dispatch(pg.cursor);
            pg.dispatchRank = qMax(pg.dispatchRank, pg.cursor + client->pageSize());
        }
        // Read-ahead within the known count.
        while (int(pg.inflight.size()) < parallelPages() && pg.knownEnd >= 0) {
            const int r = qMax(pg.dispatchRank, pg.cursor);
            if (r >= pg.knownEnd || r >= pg.limitEnd || (pg.stopAt >= 0 && r >= pg.stopAt)) {
                break;
            }
            pg.dispatchRank = r + client->pageSize();
            if (pg.inflight.contains(r) || pg.ready.contains(r) || (r == pg.cursor && covered)) {
                continue;
            }
            dispatch(r);
        }
    }

    void dispatch(int rank)
    {
        z.pg.inflight.insert(rank);
        const quint64 e = epoch;
        const quint64 editSeq = library->localEditSequence();
        const AssetList list = z.phases.at(z.progress.phase);
        client->queryAssets(z.zone.id, list, rank, icloud::QueryDirection::Ascending, ctx(), guard<icloud::AssetPage>([this, e, rank, editSeq](const PhotosResult<icloud::AssetPage> &r) {
            if (e != epoch) {
                return; // a read-ahead answer for a phase that ended or was abandoned
            }
            z.pg.inflight.remove(rank);
            if (!r.ok()) {
                ++epoch;
                zoneFailed(r.error);
                return;
            }
            current.stats.merge(r.value.stats);
            ++current.assetPages;
            z.pg.ready.insert(rank, {r.value, editSeq});
            pump();
        }));
    }

    void commitPage(const icloud::AssetPage &pg, quint64 editSeq)
    {
        ZoneRun::Pager &pager = z.pg;
        pager.committing = true;
        store::IndexProgress next = z.progress;
        const bool end = pg.assetRecords == 0 || (pager.stopAt >= 0 && pg.nextRank() >= pager.stopAt);
        if (end) {
            pager.ended = true;
            pager.endedPhase = next.phase;
            pager.endedTopUp = next.direction == kTopUp;
            ++next.phase;
            next.nextRank = 0;
            next.direction = kAscending;
        } else {
            next.nextRank = pg.nextRank();
            pager.cursor = next.nextRank;
        }
        next.indexed += int(pg.photos.size());
        QStringList names;
        for (const auto &p : pg.photos) {
            names.append(p.assetRecordName);
        }
        const Mapper::PhotoBatch batch = Mapper::split(pg.photos);
        const QString zone = z.zone.id.zoneName;
        const int count = int(pg.photos.size());
        const QHash<QString, qint64> modified = modifiedTimes(pg.photos);
        const quint64 e = epoch;
        onStore<Mapper::ApplyResult>(
            [batch, names, next, zone, editSeq, modified](store::Library &lib) {
                Mapper::ApplyResult res;
                res.ok = lib.writeTransaction([&]() {
                    res = Mapper::applyPhotos(lib, batch);
                    return res.ok && (!next.reindex || lib.markSeen(zone, names)) && lib.setIndexProgress(zone, next)
                        && detail::replayLocalEdits(lib, zone, editSeq, modified);
                });
                return res;
            },
            [this, next, count, e](const Mapper::ApplyResult &res) {
                if (e != epoch) {
                    return;
                }
                if (!res.ok) {
                    ++epoch;
                    zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store a page of assets"_s));
                    return;
                }
                z.pg.committing = false;
                z.progress = next;
                z.assetsTouched = z.assetsTouched || res.written > 0;
                assetsThisRun += count;
                current.assetsWritten += res.written;
                if (count > 0 && current.firstPageMs < 0) {
                    current.firstPageMs = runTimer.elapsed();
                }
                setProgress(indexed + count, qMax(total, indexed + count));
                const QString zoneName = z.zone.id.zoneName;
                pump(); // continue first: a slot may stop() the run
                if (count > 0) {
                    Q_EMIT q->assetsChanged(zoneName);
                }
            });
    }

    void phaseEnded()
    {
        const bool wasTopUp = z.pg.endedTopUp;
        const int phase = z.pg.endedPhase;
        ++epoch;
        // Items added while the first phase was paged took the lowest ranks. The
        // change feed from the baseline token brings them anyway; without a token
        // re-read the top: as many ranks as the count grew, plus a margin.
        if (phase == 0 && !wasTopUp && z.progress.baseline.isEmpty() && z.progress.topRank >= 0) {
            const int before = z.progress.topRank;
            client->countAssets(z.zone.id, {AssetList::all().countId()}, ctx(), guard<icloud::CountResult>([this, before](const PhotosResult<icloud::CountResult> &r) {
                if (!r.ok() && isFatal(r.error)) {
                    zoneFailed(r.error);
                    return;
                }
                const int now = r.ok() ? int(r.value.value(AssetList::all().countId(), -1)) : -1;
                if (now <= before) {
                    startPhase();
                    return;
                }
                qCInfo(lcSync) << z.zone.id.zoneName << now - before << "item(s) added while indexing: re-reading the newest";
                store::IndexProgress topUp = z.progress;
                topUp.phase = 0;
                topUp.direction = kTopUp;
                topUp.nextRank = 0;
                topUp.topRank = now - before + kResumeOverlap;
                const QString zone = z.zone.id.zoneName;
                onStore<bool>(
                    [zone, topUp](store::Library &lib) {
                        return lib.setIndexProgress(zone, topUp);
                    },
                    [this, topUp](bool ok) {
                        if (!ok) {
                            zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store the index progress"_s));
                            return;
                        }
                        z.progress = topUp;
                        startPhase();
                    });
            }));
            return;
        }
        startPhase();
    }

    void indexComplete()
    {
        if (!running) {
            return; // stopped from a slot
        }
        const QString zone = z.zone.id.zoneName;
        const store::IndexProgress p = z.progress;
        onStore<int>(
            [zone, p](store::Library &lib) {
                int removed = 0;
                const bool ok = lib.writeTransaction([&]() {
                    if (p.reindex) {
                        const QStringList stale = lib.unseenAssetRecordNames(zone);
                        if (!stale.isEmpty()) {
                            removed = lib.deleteAssets(zone, stale);
                            if (removed < 0) {
                                return false;
                            }
                        }
                        if (!lib.clearSeen(zone)) {
                            return false;
                        }
                    }
                    return lib.setZoneSyncState(zone, p.baseline, QDateTime::currentDateTimeUtc()) && lib.clearIndexProgress(zone);
                });
                return ok ? removed : -1;
            },
            [this, p](int removed) {
                if (removed < 0) {
                    zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot finish the index"_s));
                    return;
                }
                current.assetsRemoved += removed;
                z.assetsTouched = z.assetsTouched || removed > 0;
                const QString zoneName = z.zone.id.zoneName;
                current.fullIndexZones.append(z.zone.id.zoneName);
                z.fullIndexed = true;
                z.indexing = false;
                z.token = p.baseline;
                setState(State::Updating);
                if (z.token.isEmpty()) {
                    albumsPhase(); // no token offered: nothing to replay
                } else {
                    fetchChanges();
                }
                if (removed > 0) {
                    Q_EMIT q->assetsChanged(zoneName);
                }
            });
    }

    // --- changes ----------------------------------------------------------

    void fetchChanges()
    {
        if (!running) {
            return; // stopped from a slot
        }
        const quint64 editSeq = library->localEditSequence();
        client->fetchChanges(z.zone.id, z.token, ctx(), guard<icloud::ZoneChanges>([this, editSeq](const PhotosResult<icloud::ZoneChanges> &r) {
            if (!r.ok()) {
                if (r.error.kind == PhotosError::Kind::SyncTokenExpired && !z.fullIndexed) {
                    qCInfo(lcSync) << z.zone.id.zoneName << "change token rejected; re-indexing";
                    beginFullIndex(true);
                    return;
                }
                zoneFailed(r.error);
                return;
            }
            const icloud::ZoneChanges changes = r.value;
            current.stats.merge(changes.stats);
            ++current.changePages;
            const QList<store::Asset> pending = z.pendingMasters;
            onStore<ChangeResult>(
                [changes, pending, editSeq](store::Library &lib) {
                    return applyChanges(lib, changes, pending, editSeq);
                },
                [this, changes](const ChangeResult &res) {
                    if (!res.ok) {
                        zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store a page of changes"_s));
                        return;
                    }
                    z.token = changes.syncToken;
                    z.assetsTouched = z.assetsTouched || res.assetsTouched;
                    z.shareChanged = z.shareChanged || changes.stats.otherRecordTypes.contains(u"cloudkit.share"_s);
                    z.pendingMasters = res.unmatched;
                    z.unresolved += res.unresolved;
                    current.assetsWritten += res.written;
                    current.assetsRemoved += res.removed;
                    current.albumsWritten += res.albumsWritten;
                    current.albumsRemoved += res.albumsRemoved;
                    current.membersWritten += res.members;
                    const QString zoneName = z.zone.id.zoneName;
                    if (changes.moreComing) {
                        fetchChanges();
                    } else {
                        albumsPhase();
                    }
                    if (res.assetsTouched) {
                        Q_EMIT q->assetsChanged(zoneName);
                    }
                    if (res.albumsTouched) {
                        Q_EMIT q->albumsChanged(zoneName);
                    }
                });
        }));
    }

    // --- albums -----------------------------------------------------------

    void albumsPhase()
    {
        if (!running) {
            return; // stopped from a slot
        }
        if (inSharedAlbum()) {
            sharedAlbumPhase();
            return;
        }
        const bool wanted = options.albums && (z.fullIndexed || options.refreshAlbums || z.partial);
        if (!wanted) {
            zoneDone();
            return;
        }
        setState(State::Updating);
        const quint64 editSeq = library->localEditSequence();
        client->listAlbums(z.zone.id, ctx(), guard<QList<icloud::AlbumRecord>>([this, editSeq](const PhotosResult<QList<icloud::AlbumRecord>> &r) {
            if (!r.ok()) {
                zoneFailed(r.error);
                return;
            }
            QList<store::Album> albums;
            QSet<QString> keep;
            for (const auto &a : r.value) {
                if (const auto album = Mapper::toAlbum(a)) {
                    albums.append(*album);
                    keep.insert(a.recordName);
                    if (!a.isFolder()) {
                        z.albums.append(a);
                    }
                }
            }
            const QString zone = z.zone.id.zoneName;
            struct Result {
                bool ok = false;
                int removed = 0;
            };
            const QHash<QString, qint64> modified = modifiedTimes({}, r.value);
            onStore<Result>(
                [albums, keep, zone, editSeq, modified](store::Library &lib) {
                    Result res;
                    res.ok = lib.writeTransaction([&]() {
                        if (!albums.isEmpty() && !lib.upsertAlbums(albums)) {
                            return false;
                        }
                        QStringList stale;
                        for (const auto &a : lib.albums(zone)) {
                            if ((a.kind == store::AlbumKind::Album || a.kind == store::AlbumKind::Folder) && !keep.contains(a.recordName)) {
                                stale.append(a.recordName);
                            }
                        }
                        if (!stale.isEmpty()) {
                            res.removed = lib.deleteAlbums(zone, stale);
                        }
                        return res.removed >= 0 && detail::replayLocalEdits(lib, zone, editSeq, modified);
                    });
                    return res;
                },
                [this, n = int(albums.size())](const Result &res) {
                    if (!res.ok) {
                        zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store the albums"_s));
                        return;
                    }
                    current.albumsWritten += n;
                    current.albumsRemoved += res.removed;
                    const QString zoneName = z.zone.id.zoneName;
                    countAlbums(0);
                    Q_EMIT q->albumsChanged(zoneName);
                });
        }));
    }

    // --- shared album zones ---------------------------------------------------
    //
    // A shared album zone has no album records (querying them answers 400:
    // pyicloud tests/test_photos_shared_album_add.py:213-221). The zone becomes
    // one local album (Mapper::sharedAlbum) whose members are all its assets,
    // named after the zone's share record.

    void sharedAlbumPhase()
    {
        const QString zone = z.zone.id.zoneName;
        struct Existing {
            std::optional<store::Album> album;
        };
        onStore<Existing>(
            [zone](store::Library &lib) {
                return Existing{lib.album(zone, Mapper::sharedAlbumRecordName())};
            },
            [this](const Existing &e) {
                const bool needTitle = !e.album || z.fullIndexed || z.shareChanged || options.refreshAlbums;
                const QString known = e.album ? e.album->name : QString();
                if (!needTitle) {
                    storeSharedAlbum(known, false);
                    return;
                }
                client->fetchZoneShare(z.zone.id, ctx(), guard<icloud::ZoneShare>([this, known](const PhotosResult<icloud::ZoneShare> &r) {
                    if (!r.ok()) {
                        if (r.error.kind == PhotosError::Kind::SessionExpired || r.error.kind == PhotosError::Kind::Cancelled) {
                            fatal(r.error);
                            return;
                        }
                        qCInfo(lcSync) << z.zone.id.zoneName << "shared album title unavailable:" << r.error.toString();
                    } else if (r.value.title.isEmpty()) {
                        qCInfo(lcSync) << z.zone.id.zoneName << "the share record has no title";
                    }
                    QString title = r.ok() && !r.value.title.isEmpty() ? r.value.title : known;
                    if (title.isEmpty()) {
                        title = u"Shared Album"_s;
                    }
                    storeSharedAlbum(title, title != known);
                }));
            });
    }

    void storeSharedAlbum(const QString &title, bool renamed)
    {
        if (!running) {
            return; // stopped from a slot
        }
        const QString zone = z.zone.id.zoneName;
        const bool members = z.fullIndexed || z.assetsTouched || renamed || z.partial;
        struct Result {
            bool ok = false;
            bool changed = false;
            int members = 0;
        };
        onStore<Result>(
            [zone, title, members](store::Library &lib) {
                Result res;
                res.ok = lib.writeTransaction([&]() {
                    const bool exists = lib.album(zone, Mapper::sharedAlbumRecordName()).has_value();
                    if (exists && !members) {
                        return true;
                    }
                    if (!lib.upsertAlbums({Mapper::sharedAlbum(zone, title)})) {
                        return false;
                    }
                    const auto m = lib.setAlbumMembers(zone, Mapper::sharedAlbumRecordName(), Mapper::sharedAlbumMembers(lib.assetRecordNames(zone)));
                    res.members = m.written;
                    res.changed = true;
                    return m.ok;
                });
                return res;
            },
            [this](const Result &res) {
                if (!res.ok) {
                    zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store the shared album"_s));
                    return;
                }
                const QString zoneName = z.zone.id.zoneName;
                if (res.changed) {
                    ++current.albumsWritten;
                    current.membersWritten += res.members;
                }
                zoneDone();
                if (res.changed) {
                    Q_EMIT q->albumsChanged(zoneName);
                }
            });
    }

    /// Member counts of the albums (batches of kCountBatch ids): albums counted
    /// empty need no query, and paging stops at the count instead of at an empty page.
    void countAlbums(int from)
    {
        if (!running) {
            return;
        }
        if (from >= z.albums.size()) {
            z.albumIndex = 0;
            z.albumsActive = 0;
            ++epoch;
            pumpAlbums();
            return;
        }
        QStringList ids;
        for (int i = from; i < z.albums.size() && ids.size() < kCountBatch; ++i) {
            ids.append(AssetList::album(z.albums.at(i).recordName).countId());
        }
        const int nextFrom = from + int(ids.size());
        client->countAssets(z.zone.id, ids, ctx(), guard<icloud::CountResult>([this, nextFrom, from](const PhotosResult<icloud::CountResult> &r) {
            if (!r.ok()) {
                if (isFatal(r.error)) {
                    zoneFailed(r.error);
                    return;
                }
                qCInfo(lcSync) << "album counts unavailable:" << r.error.toString();
            } else {
                for (int i = from; i < nextFrom; ++i) {
                    const QString name = z.albums.at(i).recordName;
                    const auto it = r.value.constFind(AssetList::album(name).countId());
                    if (it != r.value.cend()) {
                        z.albumCounts.insert(name, *it);
                    }
                }
            }
            countAlbums(nextFrom);
        }));
    }

    int parallelAlbums() const
    {
        return qMax(1, options.parallelAlbums);
    }

    /// Read up to parallelAlbums() albums at once; each album's pages are sequential.
    void pumpAlbums()
    {
        if (!running) {
            return; // stopped from a slot
        }
        while (z.albumsActive < parallelAlbums() && z.albumIndex < z.albums.size()) {
            auto job = std::make_shared<AlbumJob>();
            job->album = z.albums.at(z.albumIndex++);
            job->count = z.albumCounts.value(job->album.recordName, -1);
            job->editSeq = library->localEditSequence();
            ++z.albumsActive;
            if (job->count == 0) {
                ++current.albumsSkippedEmpty;
                storeAlbumMembers(job); // counted empty: clear its members without a query
            } else {
                albumPage(job);
            }
        }
        if (z.albumsActive == 0 && z.albumIndex >= z.albums.size()) {
            ++epoch;
            zoneDone();
        }
    }

    void albumPage(const std::shared_ptr<AlbumJob> &job)
    {
        const quint64 e = epoch;
        client->queryAssets(z.zone.id, AssetList::album(job->album.recordName), job->rank, ctx(), guard<icloud::AssetPage>([this, e, job](const PhotosResult<icloud::AssetPage> &r) {
            if (e != epoch) {
                return;
            }
            if (!r.ok()) {
                ++epoch;
                zoneFailed(r.error);
                return;
            }
            current.stats.merge(r.value.stats);
            ++current.albumPages;
            job->photos += r.value.photos;
            job->relations += r.value.relations;
            const bool reachedCount = job->count > 0 && r.value.nextRank() >= job->count;
            if (!r.value.isLast() && !reachedCount) {
                job->rank = r.value.nextRank();
                albumPage(job);
                return;
            }
            storeAlbumMembers(job);
        }));
    }

    void storeAlbumMembers(const std::shared_ptr<AlbumJob> &job)
    {
        const QString zone = z.zone.id.zoneName;
        const QString album = job->album.recordName;
        QList<store::AlbumMember> members;
        if (!job->relations.isEmpty()) {
            // Relation records carry the album's own order (unconfirmed that the query returns them).
            QList<icloud::RelationRecord> rels = job->relations;
            std::stable_sort(rels.begin(), rels.end(), [](const auto &a, const auto &b) {
                return a.position < b.position;
            });
            QSet<QString> seen;
            for (const auto &rel : rels) {
                if (rel.containerId == album && !rel.deleted && !seen.contains(rel.itemId)) {
                    seen.insert(rel.itemId);
                    members.append(Mapper::toMember(rel));
                }
            }
        } else {
            // Only the assets came back: keep the query's order (rank order: newest first).
            QSet<QString> seen;
            qint64 pos = 0;
            for (const auto &p : std::as_const(job->photos)) {
                if (seen.contains(p.assetRecordName)) {
                    continue;
                }
                seen.insert(p.assetRecordName);
                store::AlbumMember m;
                m.assetRecordName = p.assetRecordName;
                m.position = pos++;
                m.relationRecordName = Mapper::relationName(p.assetRecordName, album);
                members.append(m);
            }
        }
        const Mapper::PhotoBatch batch = Mapper::split(job->photos);
        const quint64 editSeq = job->editSeq;
        const QHash<QString, qint64> modified = modifiedTimes(job->photos);
        struct Result {
            bool ok = false;
            int written = 0;
            int members = 0;
            QList<PendingMember> unresolved;
        };
        const quint64 e = epoch;
        onStore<Result>(
            [zone, album, members, batch, editSeq, modified](store::Library &lib) {
                Result res;
                res.ok = lib.writeTransaction([&]() {
                    const auto applied = Mapper::applyPhotos(lib, batch);
                    if (!applied.ok) {
                        return false;
                    }
                    res.written = applied.written;
                    const auto m = lib.setAlbumMembers(zone, album, members);
                    res.members = m.written;
                    for (const auto &u : m.unresolved) {
                        res.unresolved.append({album, u});
                    }
                    return m.ok && detail::replayLocalEdits(lib, zone, editSeq, modified);
                });
                return res;
            },
            [this, e](const Result &res) {
                if (e != epoch) {
                    return;
                }
                if (!res.ok) {
                    ++epoch;
                    zoneFailed(PhotosError::make(PhotosError::Kind::Protocol, u"cannot store album members"_s));
                    return;
                }
                current.assetsWritten += res.written;
                current.membersWritten += res.members;
                z.unresolved += res.unresolved;
                const QString zoneName = z.zone.id.zoneName;
                --z.albumsActive;
                pumpAlbums(); // continue first: a slot may stop() the run
                if (res.written > 0) {
                    Q_EMIT q->assetsChanged(zoneName);
                }
                Q_EMIT q->albumsChanged(zoneName);
            });
    }

    // --- zone end ---------------------------------------------------------

    void zoneDone()
    {
        if (!running) {
            return; // stopped from a slot
        }
        if (z.unresolved.isEmpty() && z.pendingMasters.isEmpty()) {
            ++zoneIndex;
            nextZone();
            return;
        }
        // Last chance for members and master changes that arrived before their asset.
        const QString zone = z.zone.id.zoneName;
        const QList<PendingMember> unresolved = z.unresolved;
        const QList<store::Asset> masters = z.pendingMasters;
        struct Result {
            int members = 0;
            int unresolved = 0;
            int unmatched = 0;
            int written = 0;
        };
        onStore<Result>(
            [zone, unresolved, masters](store::Library &lib) {
                Result res;
                lib.writeTransaction([&]() {
                    if (!masters.isEmpty()) {
                        const auto applied = Mapper::applyPhotos(lib, {}, masters);
                        res.written = applied.written;
                        res.unmatched = int(applied.unmatchedMasters.size());
                    }
                    QHash<QString, QList<store::AlbumMember>> byAlbum;
                    for (const auto &u : unresolved) {
                        byAlbum[u.album].append(u.member);
                    }
                    for (auto it = byAlbum.cbegin(); it != byAlbum.cend(); ++it) {
                        const auto r = lib.addAlbumMembers(zone, it.key(), it.value());
                        res.members += r.written;
                        res.unresolved += r.ok ? int(r.unresolved.size()) : int(it.value().size());
                    }
                    return true;
                });
                return res;
            },
            [this](const Result &res) {
                current.membersWritten += res.members;
                current.assetsWritten += res.written;
                current.unresolvedMembers += res.unresolved;
                current.unmatchedMasters += res.unmatched;
                const QString zoneName = z.zone.id.zoneName;
                ++zoneIndex;
                nextZone();
                if (res.members > 0) {
                    Q_EMIT q->albumsChanged(zoneName);
                }
                if (res.written > 0) {
                    Q_EMIT q->assetsChanged(zoneName);
                }
            });
    }

    // --- legacy shared streams ---------------------------------------------
    //
    // Shared albums of the old "shared streams" service (an account can have
    // them and no SharedCollection zone at all). Each becomes a pseudo-zone
    // "SharedStream-<guid>" holding one local SharedAlbum with all its items.
    // webgetassets answers CloudKit-shaped CPLAsset/CPLMaster records with
    // download URLs (seen on a real account), so the store, thumbnails and
    // downloads work as for any zone; MediaFetcher refreshes expired URLs
    // through PhotosClient::lookup, which re-reads the stream. The album's
    // ctag is kept as the zone's sync token: an unchanged ctag skips the read.

    bool wantsStream(const QString &zoneName) const
    {
        return options.zones.isEmpty() || options.zones.contains(zoneName);
    }

    void streamsPhase()
    {
        if (!running) {
            return; // stopped from a slot
        }
        bool any = options.zones.isEmpty();
        for (const QString &zn : std::as_const(options.zones)) {
            any = any || zn.startsWith(icloud::PhotosClient::sharedStreamZonePrefix());
        }
        if (!options.includeSharedStreams || !any || !client->sharedStreamsUrl().isValid()) {
            finishRun();
            return;
        }
        client->listSharedStreams(ctx(), guard<icloud::SharedStreamList>([this](const PhotosResult<icloud::SharedStreamList> &r) {
            if (!r.ok()) {
                if (r.error.kind == PhotosError::Kind::SessionExpired || r.error.kind == PhotosError::Kind::Cancelled) {
                    fatal(r.error);
                    return;
                }
                // Like a shared album zone: never fails the run; the albums from the last sync stay.
                qCInfo(lcSync) << "shared streams unavailable:" << r.error.toString();
                current.skippedZones.append(icloud::PhotosClient::sharedStreamZonePrefix() + u"*: "_s + r.error.toString());
                finishRun();
                return;
            }
            streams.clear();
            QSet<QString> listed;
            for (const auto &a : r.value.albums) {
                const QString zone = icloud::PhotosClient::sharedStreamZonePrefix() + a.guid;
                listed.insert(zone);
                if (wantsStream(zone)) {
                    streams.append(a);
                }
            }
            const bool prune = options.zones.isEmpty();
            struct Loaded {
                QHash<QString, QString> tokens;
                QSet<QString> albums;
                int removed = -1;
            };
            onStore<Loaded>(
                [listed, prune](store::Library &lib) {
                    Loaded l;
                    l.removed = 0;
                    const bool ok = lib.writeTransaction([&]() {
                        for (const store::Zone &zone : lib.zones()) {
                            if (!zone.name.startsWith(icloud::PhotosClient::sharedStreamZonePrefix())) {
                                continue;
                            }
                            if (prune && !listed.contains(zone.name)) {
                                if (!lib.deleteZone(zone.name)) {
                                    return false;
                                }
                                ++l.removed;
                                continue;
                            }
                            l.tokens.insert(zone.name, zone.syncToken);
                            if (lib.album(zone.name, Mapper::sharedAlbumRecordName())) {
                                l.albums.insert(zone.name);
                            }
                        }
                        return true;
                    });
                    if (!ok) {
                        l.removed = -1;
                    }
                    return l;
                },
                [this](const Loaded &l) {
                    if (l.removed < 0) {
                        qCWarning(lcSync) << "cannot read or prune the stored shared streams";
                        finishRun();
                        return;
                    }
                    streamTokens = l.tokens;
                    streamAlbums = l.albums;
                    current.albumsRemoved += l.removed;
                    streamIndex = 0;
                    nextStream();
                    if (l.removed > 0) {
                        Q_EMIT q->albumsChanged(QString());
                        Q_EMIT q->assetsChanged(QString());
                    }
                });
        }));
    }

    QString streamZone() const
    {
        return icloud::PhotosClient::sharedStreamZonePrefix() + streams.at(streamIndex).guid;
    }

    void nextStream()
    {
        if (!running) {
            return; // stopped from a slot
        }
        if (streamIndex >= streams.size()) {
            finishRun();
            return;
        }
        const QString zone = streamZone();
        const icloud::SharedStreamAlbum &a = streams.at(streamIndex);
        current.zones.append(zone);
        if (!options.refreshAlbums && streamAlbums.contains(zone) && !a.ctag.isEmpty() && streamTokens.value(zone) == a.ctag) {
            ++streamIndex; // unchanged since the last sync
            nextStream();
            return;
        }
        streamPhotos.clear();
        streamOffset = 0;
        streamPage();
    }

    void streamPage()
    {
        constexpr int kPage = 100;
        int want = kPage;
        if (options.assetLimit > 0) {
            want = qMin(kPage, options.assetLimit - streamOffset);
        }
        if (want <= 0) {
            storeStream(true);
            return;
        }
        const quint64 e = epoch;
        client->querySharedStreamAssets(streams.at(streamIndex), streamOffset, want, ctx(), guard<icloud::AssetPage>([this, e, want](const PhotosResult<icloud::AssetPage> &r) {
            if (e != epoch) {
                return;
            }
            if (!r.ok()) {
                if (r.error.kind == PhotosError::Kind::SessionExpired || r.error.kind == PhotosError::Kind::Cancelled) {
                    fatal(r.error);
                    return;
                }
                qCInfo(lcSync) << "shared stream skipped:" << r.error.toString();
                current.skippedZones.append(streamZone() + u": "_s + r.error.toString());
                ++streamIndex;
                nextStream();
                return;
            }
            current.stats.merge(r.value.stats);
            streamPhotos += r.value.photos;
            streamOffset += r.value.assetRecords;
            if (r.value.assetRecords >= want && r.value.assetRecords > 0) {
                streamPage();
                return;
            }
            storeStream(false);
        }));
    }

    void storeStream(bool partial)
    {
        const QString zone = streamZone();
        const icloud::SharedStreamAlbum album = streams.at(streamIndex);
        QList<icloud::PhotoRecord> photos;
        QStringList order;
        QSet<QString> seen;
        for (const auto &p : std::as_const(streamPhotos)) {
            if (p.hasAsset && !seen.contains(p.assetRecordName)) {
                seen.insert(p.assetRecordName);
                order.append(p.assetRecordName);
                photos.append(p);
            }
        }
        if (partial) {
            current.partial = true;
        }
        const Mapper::PhotoBatch batch = Mapper::split(photos);
        struct Result {
            bool ok = false;
            int written = 0;
            int removed = 0;
            int members = 0;
        };
        const QString title = album.name.isEmpty() ? u"Shared Album"_s : album.name;
        onStore<Result>(
            [zone, album, batch, order, partial, title](store::Library &lib) {
                Result res;
                res.ok = lib.writeTransaction([&]() {
                    store::Zone z;
                    z.name = zone;
                    z.kind = store::ZoneKind::SharedStream;
                    z.owner = album.ownerDsid;
                    if (!lib.upsertZone(z)) {
                        return false;
                    }
                    const auto applied = Mapper::applyPhotos(lib, batch);
                    if (!applied.ok) {
                        return false;
                    }
                    res.written = applied.written;
                    if (!partial) {
                        const QSet<QString> keep(order.cbegin(), order.cend());
                        QStringList stale;
                        for (const QString &name : lib.assetRecordNames(zone)) {
                            if (!keep.contains(name)) {
                                stale.append(name);
                            }
                        }
                        if (!stale.isEmpty()) {
                            res.removed = lib.deleteAssets(zone, stale);
                            if (res.removed < 0) {
                                return false;
                            }
                        }
                    }
                    if (!lib.upsertAlbums({Mapper::sharedAlbum(zone, title)})) {
                        return false;
                    }
                    const auto m = lib.setAlbumMembers(zone, Mapper::sharedAlbumRecordName(), Mapper::sharedAlbumMembers(partial ? lib.assetRecordNames(zone) : order));
                    res.members = m.written;
                    // The ctag marks it current; a partial read stores none, so the next run reads it again.
                    return m.ok && lib.setZoneSyncState(zone, partial ? QString() : album.ctag, QDateTime::currentDateTimeUtc());
                });
                return res;
            },
            [this, zone](const Result &res) {
                if (!res.ok) {
                    qCWarning(lcSync) << "cannot store a shared stream";
                    current.skippedZones.append(zone + u": cannot store it"_s);
                } else {
                    current.assetsWritten += res.written;
                    current.assetsRemoved += res.removed;
                    ++current.albumsWritten;
                    current.membersWritten += res.members;
                }
                ++streamIndex;
                nextStream(); // continue first: a slot may stop() the run
                if (res.ok) {
                    Q_EMIT q->assetsChanged(zone);
                    Q_EMIT q->albumsChanged(zone);
                }
            });
    }

    static bool isFatal(const PhotosError &e)
    {
        return e.kind == PhotosError::Kind::SessionExpired || e.kind == PhotosError::Kind::Network || e.kind == PhotosError::Kind::Cancelled;
    }

    void zoneFailed(const PhotosError &e)
    {
        ++epoch; // drop the zone's read-ahead and album answers
        const QString name = z.zone.id.zoneName;
        if (inSharedAlbum() && e.kind != PhotosError::Kind::SessionExpired && e.kind != PhotosError::Kind::Cancelled) {
            // A shared album never fails or stops the run: skip it until the next one.
            qCInfo(lcSync) << name << "shared album skipped:" << e.toString();
            current.skippedZones.append(name + u": "_s + e.toString());
            ++zoneIndex;
            nextZone();
            return;
        }
        if (isFatal(e)) {
            fatal(e);
            return;
        }
        qCWarning(lcSync) << name << e.toString();
        runOk = false;
        current.skippedZones.append(name + u": "_s + e.toString());
        setError(e, name + u": "_s + e.message);
        ++zoneIndex;
        nextZone();
    }

    void endRun()
    {
        running = false;
        ++generation;
        ++epoch;
        // Deleting the context drops this run's queued requests unsent.
        runContext.reset();
        current.elapsedMs = runTimer.elapsed();
        report = current;
    }

    void fatal(const PhotosError &e)
    {
        endRun();
        switch (e.kind) {
        case PhotosError::Kind::SessionExpired:
            setError(e, u"The iCloud session expired. Sign in again."_s);
            setState(State::Error);
            pollTimer.stop();
            break;
        case PhotosError::Kind::Network:
            setError(e, u"Offline: "_s + e.message);
            setState(State::Offline);
            if (options.offlineRetryMs > 0) {
                retryTimer.start(options.offlineRetryMs);
            }
            break;
        default:
            setError(e, e.message.isEmpty() ? e.toString() : e.message);
            setState(State::Error);
            schedulePoll();
            break;
        }
        Q_EMIT q->finished(false);
    }

    void finishRun()
    {
        endRun();
        if (runOk) {
            setError({}, {});
        }
        setState(runOk ? State::Idle : State::Error);
        schedulePoll();
        Q_EMIT q->finished(runOk);
    }

    void schedulePoll()
    {
        if (polling && options.pollIntervalMs > 0) {
            pollTimer.start(options.pollIntervalMs);
        }
    }
};

SyncEngine::SyncEngine(icloud::PhotosClient *client, std::shared_ptr<store::Library> library, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    d->client = client;
    d->library = std::move(library);
    d->pollTimer.setSingleShot(true);
    d->retryTimer.setSingleShot(true);
    connect(&d->pollTimer, &QTimer::timeout, this, [this]() {
        d->beginRun();
    });
    connect(&d->retryTimer, &QTimer::timeout, this, [this]() {
        d->beginRun();
    });
}

SyncEngine::~SyncEngine()
{
    ++d->generation;
    d->runContext.reset();
}

void SyncEngine::setOptions(const Options &options)
{
    d->options = options;
}

SyncEngine::Options SyncEngine::options() const
{
    return d->options;
}

SyncEngine::State SyncEngine::state() const
{
    return d->state;
}

bool SyncEngine::isRunning() const
{
    return d->running;
}

int SyncEngine::indexed() const
{
    return d->indexed;
}

int SyncEngine::total() const
{
    return d->total;
}

QString SyncEngine::lastError() const
{
    return d->lastError;
}

PhotosError SyncEngine::lastPhotosError() const
{
    return d->lastPhotosError;
}

SyncEngine::Report SyncEngine::lastReport() const
{
    return d->report;
}


void SyncEngine::start()
{
    d->polling = true;
    d->beginRun();
}

void SyncEngine::stop()
{
    d->polling = false;
    d->pollTimer.stop();
    d->retryTimer.stop();
    if (d->running) {
        d->endRun();
    }
    d->setState(State::Idle);
}

void SyncEngine::syncNow()
{
    d->beginRun();
}

} // namespace sync
