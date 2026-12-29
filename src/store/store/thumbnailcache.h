// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/database.h>
#include <store/types.h>

#include <QByteArray>
#include <QHash>
#include <QMutex>

#include <atomic>
#include <memory>
#include <optional>

namespace store
{

/// Identity of a cached rendition. The checksum is part of the key, so an
/// edited photo (new checksum) gets a new entry and the old one ages out.
struct ThumbnailKey {
    QString zone;
    QString recordName;
    ResourceKind kind = ResourceKind::Thumbnail;
    QString checksum;

    /// Stable hex SHA-1 of the fields; names the file.
    QString hash() const;

    /// The key of a rendition found by Library::displayResource().
    static ThumbnailKey of(const ResourceRef &ref)
    {
        return {ref.zone, ref.recordName, ref.resource.kind, ref.resource.checksum};
    }
};

/**
 * On-disk cache of thumbnails (or any small renditions).
 *
 * Files live in <dir>/<h0h1>/<h2h3>/<hash>.jpg, written atomically with
 * QSaveFile. A sidecar SQLite index (<dir>/index.sqlite) tracks size and
 * last use; a trigger-maintained total lets put() enforce the size cap
 * without stat()ing files. Startup reads nothing but the index header.
 * Files deleted behind the cache's back are noticed on lookup and dropped
 * from the index; if the index itself is lost or corrupt, the cache
 * directory is emptied and starts over.
 *
 * Thread-safe: call from any thread (see Database for the connection rule).
 * Lookups record use in memory and flush it to the index in batches, on
 * put(), and on flush()/destruction.
 */
class ThumbnailCache
{
    struct PrivateTag {
    };

public:
    static constexpr qint64 DefaultCapacity = qint64(2) * 1024 * 1024 * 1024;

    /// Empty dir = defaultDirectory().
    static std::shared_ptr<ThumbnailCache> open(const QString &dir = {}, qint64 capacity = DefaultCapacity, QString *error = nullptr);
    /// QStandardPaths::CacheLocation + "/thumbnails"
    static QString defaultDirectory();
    static Schema schema();

    ThumbnailCache(PrivateTag, const QString &dir, qint64 capacity, std::shared_ptr<Database> db);
    ~ThumbnailCache();
    ThumbnailCache(const ThumbnailCache &) = delete;
    ThumbnailCache &operator=(const ThumbnailCache &) = delete;

    QString directory() const;

    /// The data of an entry, or nullopt. Marks the entry as used.
    std::optional<QByteArray> get(const ThumbnailKey &key);
    /// Path of an existing entry's file (e.g. for a QML Image), or empty. Marks it as used.
    QString lookup(const ThumbnailKey &key);
    /// Store data atomically, then evict least recently used entries until
    /// the total is within capacity. Data larger than capacity is refused.
    bool put(const ThumbnailKey &key, const QByteArray &data);
    bool remove(const ThumbnailKey &key);
    /// Remove every entry of an asset (all kinds and checksums). Returns entries removed or -1.
    int removeAsset(const QString &zone, const QString &recordName);
    bool clear();

    qint64 capacity() const;
    /// Change the cap; evicts immediately if needed.
    bool setCapacity(qint64 capacity);
    /// Bytes tracked by the index.
    qint64 totalSize() const;
    int entryCount() const;
    /// Write pending use records to the index.
    bool flush();

    /// Where the file of a key lives (whether or not it exists).
    QString filePath(const ThumbnailKey &key) const;

private:
    QString pathForHash(const QString &hash) const;
    bool flushLocked(); // m_mutex held, inside or outside a transaction
    bool evictLocked(qint64 capacity); // m_mutex held, inside a transaction
    bool dropEntry(const QString &hash);
    qint64 nextSequence();

    QString m_dir;
    std::atomic<qint64> m_capacity;
    std::shared_ptr<Database> m_db;
    std::atomic<qint64> m_sequence{0};
    QMutex m_mutex; // serialises index writes and guards m_pending
    QHash<QString, qint64> m_pending; // hash -> sequence of last use, not yet in the index
};

} // namespace store
