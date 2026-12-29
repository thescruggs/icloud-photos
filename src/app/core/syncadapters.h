// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "syncstatus.h"
#include "thumbnailsource.h"

#include <QDateTime>
#include <QPointer>
#include <QSet>

#include <deque>
#include <functional>
#include <memory>

namespace sync
{
class MediaFetcher;
class SyncEngine;
}
namespace store
{
class Library;
}

/**
 * ThumbnailSource over sync::MediaFetcher (cache first, then the CDN).
 *
 * The fetcher drops the oldest queued request when its queue is full and
 * answers it with thumbnailDropped() only. The adapter keeps such requests
 * (unless the view cancels them) and hands them to the fetcher again once
 * its queue has room, so every request() still gets exactly one ready() or
 * failed() and no grid cell waits forever.
 */
class FetcherThumbnailSource : public ThumbnailSource
{
    Q_OBJECT
public:
    static constexpr int kMaxPending = 300;

    explicit FetcherThumbnailSource(sync::MediaFetcher *fetcher, QObject *parent = nullptr);
    ~FetcherThumbnailSource() override;

    void request(qint64 assetId, store::ResourceKind kind) override;
    void cancel(qint64 assetId, store::ResourceKind kind) override;

    /// Requests waiting here for room in the fetcher's queue (tests).
    int overflowCount() const;

private:
    using Key = QPair<qint64, int>;
    void onAnswered(qint64 assetId, store::ResourceKind kind);
    void onDropped(qint64 assetId, store::ResourceKind kind);
    void refill();

    QPointer<sync::MediaFetcher> m_fetcher;
    QSet<Key> m_outstanding; ///< asked and not answered or cancelled
    std::deque<Key> m_overflow; ///< dropped by the fetcher, still wanted; front = next to resend
};

/**
 * SyncStatus over sync::SyncEngine, plus what the account knows when no
 * engine runs: "offline" (the saved session could not be checked, the local
 * library is shown) and "connecting" (the saved session is being checked).
 */
class EngineSyncStatus : public SyncStatus
{
    Q_OBJECT
public:
    explicit EngineSyncStatus(QObject *parent = nullptr);

    /// The engine to follow (not owned; may be null).
    void setEngine(sync::SyncEngine *engine);
    sync::SyncEngine *engine() const;
    /// Read the last sync time from this library (GUI thread; one small query).
    void setLibrary(const std::shared_ptr<store::Library> &library);
    void setOffline(bool offline);
    void setConnecting(bool connecting);
    /// What syncNow() does without an engine while offline (re-check the session).
    void setRetryHandler(std::function<void()> retry);

    State state() const override;
    int indexed() const override;
    int total() const override;
    QString lastError() const override;
    QDateTime lastSync() const override;
    bool isAvailable() const override;
    bool isPreparing() const override;
    void syncNow() override;

private:
    void readLastSync();

    QPointer<sync::SyncEngine> m_engine;
    std::shared_ptr<store::Library> m_library;
    QDateTime m_lastSync;
    bool m_offline = false;
    bool m_connecting = false;
    std::function<void()> m_retry;
};
