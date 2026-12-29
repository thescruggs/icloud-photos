// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/thumbnailcache.h>

#include "sql_p.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>

using namespace Qt::StringLiterals;

namespace store
{
using detail::lcStore;

namespace
{
bool isShardName(const QString &name)
{
    if (name.size() != 2) {
        return false;
    }
    for (QChar c : name) {
        if (!((c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f'))) {
            return false;
        }
    }
    return true;
}

void removeShards(const QString &dir)
{
    QDir d(dir);
    const QStringList subdirs = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &s : subdirs) {
        if (isShardName(s)) {
            QDir(d.filePath(s)).removeRecursively();
        }
    }
}
} // namespace

QString ThumbnailKey::hash() const
{
    QByteArray material = zone.toUtf8();
    material += '\x1f';
    material += recordName.toUtf8();
    material += '\x1f';
    material += QByteArray::number(int(kind));
    material += '\x1f';
    material += checksum.toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(material, QCryptographicHash::Sha1).toHex());
}

Schema ThumbnailCache::schema()
{
    Schema s;
    s.name = u"thumbs"_s;
    s.migrations.append(Migration{1,
                                  {
                                      uR"(CREATE TABLE entry (
                key TEXT PRIMARY KEY,
                size INTEGER NOT NULL,
                last_access INTEGER NOT NULL,
                zone TEXT NOT NULL DEFAULT '',
                record_name TEXT NOT NULL DEFAULT ''
            ) WITHOUT ROWID)"_s,
                                      u"CREATE INDEX entry_lru ON entry(last_access)"_s,
                                      u"CREATE INDEX entry_asset ON entry(zone, record_name)"_s,
                                      u"CREATE TABLE stats (id INTEGER PRIMARY KEY CHECK (id = 1), total_size INTEGER NOT NULL, entries INTEGER NOT NULL)"_s,
                                      u"INSERT INTO stats VALUES (1, 0, 0)"_s,
                                      uR"(CREATE TRIGGER entry_insert AFTER INSERT ON entry BEGIN
                UPDATE stats SET total_size = total_size + NEW.size, entries = entries + 1;
            END)"_s,
                                      uR"(CREATE TRIGGER entry_delete AFTER DELETE ON entry BEGIN
                UPDATE stats SET total_size = total_size - OLD.size, entries = entries - 1;
            END)"_s,
                                      uR"(CREATE TRIGGER entry_resize AFTER UPDATE OF size ON entry BEGIN
                UPDATE stats SET total_size = total_size - OLD.size + NEW.size;
            END)"_s,
                                  },
                                  {}});
    return s;
}

QString ThumbnailCache::defaultDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + u"/thumbnails"_s;
}

std::shared_ptr<ThumbnailCache> ThumbnailCache::open(const QString &dir, qint64 capacity, QString *error)
{
    const QString d = QDir::cleanPath(dir.isEmpty() ? defaultDirectory() : dir);
    if (!QDir().mkpath(d)) {
        if (error) {
            *error = u"cannot create %1"_s.arg(d);
        }
        return nullptr;
    }
    auto db = Database::open(d + u"/index.sqlite"_s, schema(), error);
    if (!db) {
        return nullptr;
    }
    if (db->openStatus() != Database::OpenStatus::Opened) {
        // A new index knows nothing about files already on disk: start empty.
        removeShards(d);
    }
    auto cache = std::make_shared<ThumbnailCache>(PrivateTag{}, d, capacity, db);
    QSqlQuery q(db->connection());
    if (!q.exec(u"SELECT coalesce(max(last_access), 0) FROM entry"_s) || !q.next()) {
        db->reportError(q.lastError(), "read cache sequence");
        if (error) {
            *error = q.lastError().text();
        }
        return nullptr;
    }
    cache->m_sequence = q.value(0).toLongLong();
    return cache;
}

ThumbnailCache::ThumbnailCache(PrivateTag, const QString &dir, qint64 capacity, std::shared_ptr<Database> db)
    : m_dir(dir)
    , m_capacity(capacity)
    , m_db(std::move(db))
{
}

ThumbnailCache::~ThumbnailCache()
{
    flush();
}

QString ThumbnailCache::directory() const
{
    return m_dir;
}

QString ThumbnailCache::pathForHash(const QString &hash) const
{
    return m_dir + u'/' + QStringView(hash).left(2) + u'/' + QStringView(hash).mid(2, 2) + u'/' + hash + u".jpg"_s;
}

QString ThumbnailCache::filePath(const ThumbnailKey &key) const
{
    return pathForHash(key.hash());
}

qint64 ThumbnailCache::nextSequence()
{
    return ++m_sequence;
}

std::optional<QByteArray> ThumbnailCache::get(const ThumbnailKey &key)
{
    const QString hash = key.hash();
    QFile f(pathForHash(hash));
    if (!f.open(QIODevice::ReadOnly)) {
        dropEntry(hash);
        return std::nullopt;
    }
    QByteArray data = f.readAll();
    {
        QMutexLocker lock(&m_mutex);
        m_pending.insert(hash, nextSequence());
        if (m_pending.size() >= 256) {
            flushLocked();
        }
    }
    return data;
}

QString ThumbnailCache::lookup(const ThumbnailKey &key)
{
    const QString hash = key.hash();
    const QString path = pathForHash(hash);
    if (!QFileInfo::exists(path)) {
        dropEntry(hash);
        return {};
    }
    QMutexLocker lock(&m_mutex);
    m_pending.insert(hash, nextSequence());
    if (m_pending.size() >= 256) {
        flushLocked();
    }
    return path;
}

bool ThumbnailCache::dropEntry(const QString &hash)
{
    QMutexLocker lock(&m_mutex);
    m_pending.remove(hash);
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM entry WHERE key = ?"_s);
    q.bindValue(0, hash);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "drop cache entry");
        return false;
    }
    if (q.numRowsAffected() > 0) {
        qCDebug(lcStore) << "thumbnail" << hash << "vanished from disk, dropped from index";
    }
    return true;
}

bool ThumbnailCache::flush()
{
    QMutexLocker lock(&m_mutex);
    return flushLocked();
}

bool ThumbnailCache::flushLocked()
{
    if (m_pending.isEmpty()) {
        return true;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    // Only entries still in the index are touched: a file the index does not
    // know (e.g. evicted meanwhile) is not resurrected.
    q.prepare(u"UPDATE entry SET last_access = max(last_access, ?) WHERE key = ?"_s);
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it) {
        q.bindValue(0, it.value());
        q.bindValue(1, it.key());
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "flush cache use");
            return false;
        }
    }
    if (!tx.commit()) {
        return false;
    }
    m_pending.clear();
    return true;
}

bool ThumbnailCache::evictLocked(qint64 capacity)
{
    QSqlDatabase conn = m_db->connection();
    QSqlQuery total(conn);
    QSqlQuery oldest(conn);
    QSqlQuery del(conn);
    del.prepare(u"DELETE FROM entry WHERE key = ?"_s);
    for (;;) {
        if (!total.exec(u"SELECT total_size FROM stats"_s) || !total.next()) {
            m_db->reportError(total.lastError(), "read cache total");
            return false;
        }
        const qint64 size = total.value(0).toLongLong();
        total.finish();
        if (size <= capacity) {
            return true;
        }
        if (!oldest.exec(u"SELECT key, size FROM entry ORDER BY last_access LIMIT 32"_s)) {
            m_db->reportError(oldest.lastError(), "find eviction candidates");
            return false;
        }
        QStringList victims;
        qint64 freed = 0;
        while (oldest.next() && size - freed > capacity) {
            victims.append(oldest.value(0).toString());
            freed += oldest.value(1).toLongLong();
        }
        oldest.finish();
        if (victims.isEmpty()) {
            return true; // inconsistent total; nothing left to evict
        }
        for (const QString &hash : std::as_const(victims)) {
            QFile::remove(pathForHash(hash));
            m_pending.remove(hash);
            del.bindValue(0, hash);
            if (!del.exec()) {
                m_db->reportError(del.lastError(), "evict cache entry");
                return false;
            }
        }
    }
}

bool ThumbnailCache::put(const ThumbnailKey &key, const QByteArray &data)
{
    const qint64 cap = m_capacity.load();
    if (data.size() > cap) {
        return false;
    }
    const QString hash = key.hash();
    const QString path = pathForHash(hash);
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        qCWarning(lcStore) << "cannot create cache directory for" << path;
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        qCWarning(lcStore) << "cannot write thumbnail" << path << file.errorString();
        return false;
    }

    QMutexLocker lock(&m_mutex);
    Transaction tx(*m_db);
    if (!tx.isActive() || !flushLocked()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(uR"(INSERT INTO entry(key, size, last_access, zone, record_name) VALUES (?, ?, ?, ?, ?)
        ON CONFLICT(key) DO UPDATE SET size = excluded.size, last_access = excluded.last_access)"_s);
    q.bindValue(0, hash);
    q.bindValue(1, qint64(data.size()));
    q.bindValue(2, nextSequence());
    q.bindValue(3, key.zone);
    q.bindValue(4, key.recordName);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "index thumbnail");
        return false;
    }
    if (!evictLocked(cap)) {
        return false;
    }
    return tx.commit();
}

bool ThumbnailCache::remove(const ThumbnailKey &key)
{
    const QString hash = key.hash();
    if (!dropEntry(hash)) {
        return false;
    }
    QFile::remove(pathForHash(hash));
    return true;
}

int ThumbnailCache::removeAsset(const QString &zone, const QString &recordName)
{
    QMutexLocker lock(&m_mutex);
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM entry WHERE zone = ? AND record_name = ? RETURNING key"_s);
    q.bindValue(0, zone);
    q.bindValue(1, recordName);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "remove asset thumbnails");
        return -1;
    }
    QStringList hashes;
    while (q.next()) {
        hashes.append(q.value(0).toString());
    }
    q.finish();
    if (!tx.commit()) {
        return -1;
    }
    for (const QString &hash : std::as_const(hashes)) {
        m_pending.remove(hash);
        QFile::remove(pathForHash(hash));
    }
    return int(hashes.size());
}

bool ThumbnailCache::clear()
{
    QMutexLocker lock(&m_mutex);
    m_pending.clear();
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"DELETE FROM entry"_s)) {
        m_db->reportError(q.lastError(), "clear cache");
        return false;
    }
    if (!tx.commit()) {
        return false;
    }
    removeShards(m_dir);
    return true;
}

qint64 ThumbnailCache::capacity() const
{
    return m_capacity.load();
}

bool ThumbnailCache::setCapacity(qint64 capacity)
{
    m_capacity = capacity;
    QMutexLocker lock(&m_mutex);
    Transaction tx(*m_db);
    if (!tx.isActive() || !flushLocked() || !evictLocked(capacity)) {
        return false;
    }
    return tx.commit();
}

qint64 ThumbnailCache::totalSize() const
{
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"SELECT total_size FROM stats"_s) || !q.next()) {
        m_db->reportError(q.lastError(), "read cache total");
        return -1;
    }
    return q.value(0).toLongLong();
}

int ThumbnailCache::entryCount() const
{
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"SELECT entries FROM stats"_s) || !q.next()) {
        m_db->reportError(q.lastError(), "read cache count");
        return -1;
    }
    return q.value(0).toInt();
}

} // namespace store
