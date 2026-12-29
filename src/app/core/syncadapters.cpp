// SPDX-License-Identifier: GPL-3.0-or-later
#include "syncadapters.h"

#include <sync/mediafetcher.h>
#include <sync/syncengine.h>

#include <store/library.h>

#include <QLoggingCategory>

using namespace Qt::StringLiterals;

// ---- FetcherThumbnailSource ---------------------------------------------------

FetcherThumbnailSource::FetcherThumbnailSource(sync::MediaFetcher *fetcher, QObject *parent)
    : ThumbnailSource(parent)
    , m_fetcher(fetcher)
{
    if (!m_fetcher) {
        return;
    }
    m_fetcher->setMaxPendingThumbnails(kMaxPending);
    connect(m_fetcher, &sync::MediaFetcher::thumbnailReady, this, [this](qint64 id, store::ResourceKind kind, const QString &path) {
        if (m_outstanding.contains({id, int(kind)})) {
            onAnswered(id, kind);
            Q_EMIT ready(id, kind, path);
        }
        refill();
    });
    connect(m_fetcher, &sync::MediaFetcher::thumbnailFailed, this, [this](qint64 id, store::ResourceKind kind, const QString &reason) {
        if (m_outstanding.contains({id, int(kind)})) {
            onAnswered(id, kind);
            Q_EMIT failed(id, kind, reason);
        }
        refill();
    });
    connect(m_fetcher, &sync::MediaFetcher::thumbnailDropped, this, &FetcherThumbnailSource::onDropped);
}

FetcherThumbnailSource::~FetcherThumbnailSource()
{
    if (m_fetcher) {
        m_fetcher->cancelAllThumbnails();
    }
}

void FetcherThumbnailSource::request(qint64 assetId, store::ResourceKind kind)
{
    if (!m_fetcher) {
        Q_EMIT failed(assetId, kind, u"no fetcher"_s);
        return;
    }
    const Key key{assetId, int(kind)};
    m_outstanding.insert(key);
    m_overflow.erase(std::remove(m_overflow.begin(), m_overflow.end(), key), m_overflow.end());
    m_fetcher->requestThumbnail(assetId, kind);
}

void FetcherThumbnailSource::cancel(qint64 assetId, store::ResourceKind kind)
{
    const Key key{assetId, int(kind)};
    m_outstanding.remove(key);
    m_overflow.erase(std::remove(m_overflow.begin(), m_overflow.end(), key), m_overflow.end());
    if (m_fetcher) {
        m_fetcher->cancel(assetId, kind);
    }
    refill();
}

int FetcherThumbnailSource::overflowCount() const
{
    return int(m_overflow.size());
}

void FetcherThumbnailSource::onAnswered(qint64 assetId, store::ResourceKind kind)
{
    m_outstanding.remove({assetId, int(kind)});
}

void FetcherThumbnailSource::onDropped(qint64 assetId, store::ResourceKind kind)
{
    const Key key{assetId, int(kind)};
    if (!m_outstanding.contains(key)) {
        return;
    }
    // Oldest requests are dropped first; resend them after everything newer.
    m_overflow.push_back(key);
}

void FetcherThumbnailSource::refill()
{
    if (!m_fetcher) {
        return;
    }
    // Leave room so resending cannot push out what is newer.
    while (!m_overflow.empty() && m_fetcher->pendingThumbnails() < kMaxPending / 2) {
        const Key key = m_overflow.front();
        m_overflow.pop_front();
        if (m_outstanding.contains(key)) {
            m_fetcher->requestThumbnail(key.first, store::ResourceKind(key.second));
        }
    }
}

// ---- EngineSyncStatus -----------------------------------------------------------

EngineSyncStatus::EngineSyncStatus(QObject *parent)
    : SyncStatus(parent)
{
}

void EngineSyncStatus::setEngine(sync::SyncEngine *engine)
{
    if (m_engine == engine) {
        return;
    }
    if (m_engine) {
        disconnect(m_engine, nullptr, this, nullptr);
    }
    m_engine = engine;
    if (m_engine) {
        connect(m_engine, &sync::SyncEngine::stateChanged, this, &SyncStatus::changed);
        connect(m_engine, &sync::SyncEngine::progressChanged, this, &SyncStatus::changed);
        connect(m_engine, &sync::SyncEngine::lastErrorChanged, this, &SyncStatus::changed);
        connect(m_engine, &sync::SyncEngine::assetsChanged, this, &SyncStatus::libraryChanged);
        connect(m_engine, &sync::SyncEngine::albumsChanged, this, &SyncStatus::albumsChanged);
        connect(m_engine, &sync::SyncEngine::finished, this, [this](bool ok) {
            if (ok) {
                m_lastSync = QDateTime::currentDateTimeUtc();
            }
            Q_EMIT changed();
        });
        // Zone discovery can add zones and smart albums before any asset arrives.
        connect(m_engine, &sync::SyncEngine::stateChanged, this, [this](sync::SyncEngine::State s) {
            if (s == sync::SyncEngine::State::Updating || s == sync::SyncEngine::State::Indexing) {
                Q_EMIT albumsChanged();
            }
        });
    }
    Q_EMIT changed();
}

sync::SyncEngine *EngineSyncStatus::engine() const
{
    return m_engine;
}

void EngineSyncStatus::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
    readLastSync();
    Q_EMIT changed();
}

void EngineSyncStatus::readLastSync()
{
    m_lastSync = {};
    if (!m_library) {
        return;
    }
    for (const store::Zone &z : m_library->zones()) {
        if (z.lastSync.isValid() && (!m_lastSync.isValid() || z.lastSync > m_lastSync)) {
            m_lastSync = z.lastSync;
        }
    }
}

void EngineSyncStatus::setOffline(bool offline)
{
    if (m_offline != offline) {
        m_offline = offline;
        Q_EMIT changed();
    }
}

void EngineSyncStatus::setConnecting(bool connecting)
{
    if (m_connecting != connecting) {
        m_connecting = connecting;
        Q_EMIT changed();
    }
}

void EngineSyncStatus::setRetryHandler(std::function<void()> retry)
{
    m_retry = std::move(retry);
}

SyncStatus::State EngineSyncStatus::state() const
{
    if (!m_engine) {
        if (m_offline) {
            return State::Offline;
        }
        return m_connecting ? State::Syncing : State::Idle;
    }
    switch (m_engine->state()) {
    case sync::SyncEngine::State::Idle:
        return State::Idle;
    case sync::SyncEngine::State::CheckingLibrary:
    case sync::SyncEngine::State::Indexing:
    case sync::SyncEngine::State::Updating:
        return State::Syncing;
    case sync::SyncEngine::State::Offline:
        return State::Offline;
    case sync::SyncEngine::State::Error:
        return isPreparing() ? State::Idle : State::Error;
    }
    return State::Idle;
}

int EngineSyncStatus::indexed() const
{
    return m_engine ? m_engine->indexed() : 0;
}

int EngineSyncStatus::total() const
{
    const int t = m_engine ? m_engine->total() : 0;
    return t > 0 ? t : -1;
}

QString EngineSyncStatus::lastError() const
{
    return m_engine ? m_engine->lastError() : QString();
}

QDateTime EngineSyncStatus::lastSync() const
{
    return m_lastSync;
}

bool EngineSyncStatus::isAvailable() const
{
    return m_engine || (m_offline && m_retry);
}

bool EngineSyncStatus::isPreparing() const
{
    return m_engine && m_engine->state() == sync::SyncEngine::State::Error
        && m_engine->lastPhotosError().kind == icloud::PhotosError::Kind::IndexingNotFinished;
}

void EngineSyncStatus::syncNow()
{
    if (m_engine) {
        m_engine->syncNow();
    } else if (m_offline && m_retry) {
        m_retry();
    }
}
