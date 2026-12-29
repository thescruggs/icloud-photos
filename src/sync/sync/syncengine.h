// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photoserror.h>
#include <icloud/photostypes.h>

#include <QObject>
#include <QStringList>

#include <memory>

namespace icloud
{
class PhotosClient;
}
namespace store
{
class Library;
}

namespace sync
{

/**
 * Keeps a store::Library in step with the iCloud photo library.
 *
 * Threading: create and use the engine on the thread that owns the
 * PhotosClient (normally the GUI thread). Network requests are asynchronous;
 * every store write runs on a worker QThread the engine owns and joins in its
 * destructor, so no slot ever blocks on SQLite. Results come back to the
 * engine's thread before the next request is made.
 *
 * Per zone (PrimarySync, SharedSync-… and the SharedCollection-… zones of
 * CloudKit shared albums, see Options::includeSharedAlbumZones):
 * - First run: check the server index, count, then page the whole library
 *   (all, hidden, recently deleted), committing each page together with the
 *   resume point in one transaction. Every list is paged ascending from rank
 *   0, which on the real service is the NEWEST item, so the photos the grid
 *   shows first arrive first. With the count known, up to
 *   Options::parallelPages pages are fetched ahead at once; pages are still
 *   committed strictly in rank order (a short page gets its gap re-requested),
 *   so the stored resume point is contiguous. An interrupted index resumes
 *   where it stopped, re-reading a few ranks. Items added while paging take
 *   the lowest ranks: the change feed from the token taken before paging
 *   brings them; without a token the first phase is topped up (ranks 0 to the
 *   count's growth plus a margin). When done, the zone's change token is
 *   stored and the changes since then are applied.
 * - Later runs: apply /changes/zone pages, storing the token with each page.
 *   A rejected token starts a re-index that also removes assets the server
 *   no longer has.
 * - Albums: after a full index (or when Options::refreshAlbums is set) all
 *   albums and folders are listed, their member counts read in batches, and
 *   each album's membership replaced (Options::parallelAlbums at once; albums
 *   counted empty are not queried);
 *   between full passes album changes come through the change feed. Assets
 *   are always written before memberships; memberships whose asset is not
 *   stored yet are retried at the end of the run.
 *
 * - Shared albums (SharedCollection-… zones) are synced after the libraries:
 *   only the All Photos list is paged, then changes/zone keeps them current
 *   like any zone. Each becomes one local album of kind SharedAlbum
 *   (Mapper::sharedAlbum) holding every asset of the zone, named after the
 *   zone's share record (PhotosClient::fetchZoneShare, read again after a full
 *   index or when the change feed carries the share record). A failing shared
 *   album is skipped (Report::skippedZones) and never fails the run or sets
 *   lastError; only an expired session stops it. A shared album no longer in
 *   the zone lists (left or deleted) is removed with its assets, but only when
 *   both databases answered.
 *
 * - Legacy shared streams (Options::includeSharedStreams) are read last: one
 *   "SharedStream-<guid>" pseudo-zone with one local SharedAlbum each, re-read
 *   when the album's ctag changed; streams no longer listed are removed. A
 *   failing stream never fails the run.
 *
 * The engine never writes to iCloud. Edits confirmed by sync::Mutator while a
 * request was in flight are replayed after storing its answer
 * (store::Library::localEditsSince), so an answer fetched before an edit never
 * overwrites it.
 */
class SyncEngine : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(int indexed READ indexed NOTIFY progressChanged)
    Q_PROPERTY(int total READ total NOTIFY progressChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)

public:
    enum class State {
        Idle, ///< nothing running (also after stop())
        CheckingLibrary, ///< discovering zones, checking the server index
        Indexing, ///< paging the whole library (first run or re-index)
        Updating, ///< applying changes, refreshing albums
        Offline, ///< the network failed; a retry is scheduled
        Error, ///< the last run failed (see lastError); the session may have expired
    };
    Q_ENUM(State)

    struct Options {
        /// Stop a full index after this many assets per run (0 = no limit). The
        /// index stays resumable; the change token is not stored until it completes.
        int assetLimit = 0;
        /// List albums and memberships after a full index.
        bool albums = true;
        /// List albums even when no full index ran in this run.
        bool refreshAlbums = false;
        /// Only apply changes for zones that already have a token (or a resume point); never start a full index.
        bool incrementalOnly = false;
        /// Restrict to these zone names (empty = every supported zone).
        QStringList zones;
        /// SharedCollection-… zones (CloudKit shared albums). The queries are those of
        /// pyicloud 2026.12.5; unconfirmed against a live account.
        bool includeSharedAlbumZones = true;
        bool hiddenAndDeleted = true; ///< also index Hidden and Recently Deleted
        /// Legacy shared streams (the "sharedstreams" webservice): one SharedStream-<guid>
        /// pseudo-zone and local shared album each, read after every zone.
        bool includeSharedStreams = true;
        /// Asset pages of a phase fetched ahead at once (their ranks are known from
        /// the count). Pages are still committed in rank order. PhotosClient's own
        /// maxConcurrent() caps what is really in flight.
        int parallelPages = 3;
        /// Albums whose members are read at once after a full index.
        int parallelAlbums = 3;
        int pollIntervalMs = 5 * 60 * 1000; ///< after start(): run again this often (0 = never)
        int offlineRetryMs = 30 * 1000; ///< after a network failure
        int indexingRetries = 3; ///< server index still building: re-check this often…
        int indexingRetryDelayMs = 4000; ///< …this far apart
    };

    struct Report {
        QStringList zones; ///< zones synced
        QStringList skippedZones; ///< "name: reason"
        QStringList fullIndexZones; ///< zones that were (re-)indexed this run
        bool partial = false; ///< assetLimit stopped an index
        int assetsWritten = 0;
        int assetsRemoved = 0; ///< tombstones and re-index cleanup
        int albumsWritten = 0;
        int albumsRemoved = 0;
        int membersWritten = 0;
        int unresolvedMembers = 0; ///< memberships still without their asset at the end
        int unmatchedMasters = 0; ///< master-only changes still without their asset at the end
        int changePages = 0;
        int assetPages = 0; ///< asset list pages fetched (phases of a full index)
        int albumPages = 0; ///< album membership pages fetched
        int albumsSkippedEmpty = 0; ///< albums counted empty: no membership query
        qint64 firstPageMs = -1; ///< run start to the first stored page of assets (-1: none)
        icloud::CountResult counts; ///< per zone: "zone/countId" -> server count
        icloud::ParseStats stats;
        qint64 elapsedMs = 0;
    };

    SyncEngine(icloud::PhotosClient *client, std::shared_ptr<store::Library> library, QObject *parent = nullptr);
    ~SyncEngine() override;

    void setOptions(const Options &options);
    Options options() const;

    State state() const;
    bool isRunning() const;
    int indexed() const;
    int total() const;
    QString lastError() const;
    icloud::PhotosError lastPhotosError() const;
    Report lastReport() const;

public Q_SLOTS:
    /// Run now, then every Options::pollIntervalMs.
    void start();
    /// Drop the running run (in-flight answers are ignored, queued requests
    /// are never sent), stop polling, return to Idle. Committed pages stay.
    void stop();
    /// Run now (no-op while running). Does not start polling.
    void syncNow();

Q_SIGNALS:
    void stateChanged(sync::SyncEngine::State state);
    void progressChanged(int indexed, int total);
    void lastErrorChanged(const QString &error);
    /// Assets of a zone were written or removed.
    void assetsChanged(const QString &zone);
    /// Albums or memberships of a zone changed.
    void albumsChanged(const QString &zone);
    /// A run ended (not emitted after stop()).
    void finished(bool ok);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace sync
