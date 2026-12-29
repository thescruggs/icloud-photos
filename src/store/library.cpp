// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/library.h>

#include "sql_p.h"

#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTimeZone>

#include <limits>

using namespace Qt::StringLiterals;

namespace store
{
using detail::fromMs;
using detail::lcStore;
using detail::textOrNull;
using detail::toMs;

namespace
{

// Assets without a date sort after every dated asset (date descending).
constexpr qint64 NoDate = std::numeric_limits<qint64>::min();

const QStringList &schemaV1()
{
    static const QStringList statements{
        uR"(CREATE TABLE meta (
            key TEXT PRIMARY KEY,
            value TEXT
        ) WITHOUT ROWID)"_s,

        uR"(CREATE TABLE zone (
            id INTEGER PRIMARY KEY,
            name TEXT NOT NULL UNIQUE,
            kind INTEGER NOT NULL DEFAULT 0,
            owner TEXT,
            sync_token TEXT,
            last_sync INTEGER
        ))"_s,

        uR"(CREATE TABLE asset (
            id INTEGER PRIMARY KEY,
            zone_id INTEGER NOT NULL REFERENCES zone(id) ON DELETE CASCADE,
            record_name TEXT NOT NULL,
            change_tag TEXT,
            master_record_name TEXT,
            master_change_tag TEXT,
            filename TEXT,
            item_type TEXT,
            media_kind INTEGER NOT NULL DEFAULT 0,
            flags INTEGER NOT NULL DEFAULT 0,
            width INTEGER NOT NULL DEFAULT 0,
            height INTEGER NOT NULL DEFAULT 0,
            file_size INTEGER NOT NULL DEFAULT 0,
            file_checksum TEXT,
            asset_date INTEGER NOT NULL,
            month_key INTEGER NOT NULL DEFAULT 0,
            added_date INTEGER,
            trashed_date INTEGER,
            duration_ms INTEGER NOT NULL DEFAULT 0,
            favorite INTEGER NOT NULL DEFAULT 0,
            hidden INTEGER NOT NULL DEFAULT 0,
            deleted INTEGER NOT NULL DEFAULT 0,
            adjusted INTEGER NOT NULL DEFAULT 0,
            caption TEXT,
            latitude REAL,
            longitude REAL,
            altitude REAL,
            local_state INTEGER NOT NULL DEFAULT 0,
            local_path TEXT,
            local_checksum TEXT,
            local_at INTEGER,
            UNIQUE (zone_id, record_name)
        ))"_s,

        u"CREATE INDEX asset_master ON asset(zone_id, master_record_name)"_s,
        // Covering indexes for the grid views. Order is (asset_date, id); SQLite
        // walks them backwards for "DESC, DESC". The trailing columns let
        // filters, counts and sections run on the index alone.
        u"CREATE INDEX asset_live ON asset(asset_date, id, hidden, zone_id, media_kind, flags, favorite, month_key) WHERE deleted = 0"_s,
        u"CREATE INDEX asset_kind ON asset(media_kind, asset_date, id, hidden, zone_id, month_key) WHERE deleted = 0"_s,
        u"CREATE INDEX asset_fav ON asset(asset_date, id, hidden, zone_id, month_key) WHERE favorite = 1 AND deleted = 0"_s,
        u"CREATE INDEX asset_trash ON asset(asset_date, id, zone_id, month_key) WHERE deleted = 1"_s,
        u"CREATE INDEX asset_local ON asset(local_state) WHERE local_state <> 0"_s,

        uR"(CREATE TABLE resource (
            asset_id INTEGER NOT NULL REFERENCES asset(id) ON DELETE CASCADE,
            kind INTEGER NOT NULL,
            file_type TEXT,
            width INTEGER NOT NULL DEFAULT 0,
            height INTEGER NOT NULL DEFAULT 0,
            size INTEGER NOT NULL DEFAULT 0,
            checksum TEXT,
            url TEXT,
            url_fetched_at INTEGER,
            PRIMARY KEY (asset_id, kind)
        ) WITHOUT ROWID)"_s,

        uR"(CREATE TABLE album (
            id INTEGER PRIMARY KEY,
            zone_id INTEGER NOT NULL REFERENCES zone(id) ON DELETE CASCADE,
            record_name TEXT NOT NULL,
            change_tag TEXT,
            name TEXT NOT NULL DEFAULT '',
            parent_record_name TEXT,
            kind INTEGER NOT NULL DEFAULT 0,
            smart_kind INTEGER NOT NULL DEFAULT 0,
            position INTEGER NOT NULL DEFAULT 0,
            UNIQUE (zone_id, record_name)
        ))"_s,
        u"CREATE INDEX album_parent ON album(zone_id, parent_record_name)"_s,

        uR"(CREATE TABLE album_asset (
            album_id INTEGER NOT NULL REFERENCES album(id) ON DELETE CASCADE,
            asset_id INTEGER NOT NULL REFERENCES asset(id) ON DELETE CASCADE,
            position INTEGER NOT NULL DEFAULT 0,
            relation_record_name TEXT,
            PRIMARY KEY (album_id, asset_id)
        ) WITHOUT ROWID)"_s,
        u"CREATE INDEX album_asset_asset ON album_asset(asset_id)"_s,
        u"CREATE INDEX album_asset_order ON album_asset(album_id, position, asset_id)"_s,
    };
    return statements;
}

const QStringList &schemaV2()
{
    static const QStringList statements{
        u"ALTER TABLE zone ADD COLUMN scope INTEGER NOT NULL DEFAULT 0"_s,
        uR"(CREATE TABLE sync_progress (
            zone_id INTEGER PRIMARY KEY REFERENCES zone(id) ON DELETE CASCADE,
            phase INTEGER NOT NULL,
            next_rank INTEGER NOT NULL,
            baseline TEXT,
            indexed INTEGER NOT NULL,
            reindex INTEGER NOT NULL
        ))"_s,
        uR"(CREATE TABLE sync_seen (
            zone_id INTEGER NOT NULL REFERENCES zone(id) ON DELETE CASCADE,
            record_name TEXT NOT NULL,
            PRIMARY KEY (zone_id, record_name)
        ) WITHOUT ROWID)"_s,
    };
    return statements;
}

const QStringList &schemaV3()
{
    // v3: direction of the first index (newest first) and where its ascending top-up starts.
    static const QStringList statements{
        u"ALTER TABLE sync_progress ADD COLUMN direction INTEGER NOT NULL DEFAULT 0"_s,
        u"ALTER TABLE sync_progress ADD COLUMN top_rank INTEGER NOT NULL DEFAULT -1"_s,
    };
    return statements;
}

/// v2: carry over the tables the sync engine used to create itself, then drop them.
bool migrateV2(QSqlDatabase &conn)
{
    QSqlQuery q(conn);
    auto exists = [&](const QString &table) {
        q.prepare(u"SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?"_s);
        q.bindValue(0, table);
        return q.exec() && q.next();
    };
    if (exists(u"nimbus_sync_progress"_s)) {
        q.finish();
        if (!q.exec(uR"(INSERT OR REPLACE INTO sync_progress(zone_id, phase, next_rank, baseline, indexed, reindex)
                SELECT z.id, p.phase, p.next_rank, p.baseline, p.indexed, p.reindex FROM nimbus_sync_progress p JOIN zone z ON z.name = p.zone)"_s)
            || !q.exec(u"DROP TABLE nimbus_sync_progress"_s)) {
            qCWarning(lcStore) << "migrating sync progress:" << q.lastError().text();
            return false;
        }
    }
    if (exists(u"nimbus_sync_seen"_s)) {
        q.finish();
        if (!q.exec(uR"(INSERT OR IGNORE INTO sync_seen(zone_id, record_name)
                SELECT z.id, s.record_name FROM nimbus_sync_seen s JOIN zone z ON z.name = s.zone)"_s)
            || !q.exec(u"DROP TABLE nimbus_sync_seen"_s)) {
            qCWarning(lcStore) << "migrating sync seen set:" << q.lastError().text();
            return false;
        }
    }
    // Shared Library zones joined from someone else live in the shared database;
    // the next zone discovery corrects the guess either way.
    return true;
}

const QString kAssetColumns = uR"(a.id, z.name, a.record_name, a.change_tag, a.master_record_name, a.master_change_tag,
    a.filename, a.item_type, a.media_kind, a.flags, a.width, a.height, a.file_size, a.file_checksum,
    a.asset_date, a.added_date, a.trashed_date, a.duration_ms, a.favorite, a.hidden, a.deleted, a.adjusted,
    a.caption, a.latitude, a.longitude, a.altitude, a.local_state, a.local_path, a.local_checksum, a.local_at)"_s;

Asset readAsset(const QSqlQuery &q)
{
    Asset a;
    int i = 0;
    a.id = q.value(i++).toLongLong();
    a.zone = q.value(i++).toString();
    a.recordName = q.value(i++).toString();
    a.changeTag = q.value(i++).toString();
    a.masterRecordName = q.value(i++).toString();
    a.masterChangeTag = q.value(i++).toString();
    a.filename = q.value(i++).toString();
    a.itemType = q.value(i++).toString();
    a.mediaKind = MediaKind(q.value(i++).toInt());
    a.flags = AssetFlags(q.value(i++).toInt());
    a.width = q.value(i++).toInt();
    a.height = q.value(i++).toInt();
    a.fileSize = q.value(i++).toLongLong();
    a.fileChecksum = q.value(i++).toString();
    const qint64 date = q.value(i++).toLongLong();
    a.assetDate = date == NoDate ? QDateTime() : QDateTime::fromMSecsSinceEpoch(date, QTimeZone::UTC);
    a.addedDate = fromMs(q.value(i++));
    a.trashedDate = fromMs(q.value(i++));
    a.durationMs = q.value(i++).toLongLong();
    a.favorite = q.value(i++).toBool();
    a.hidden = q.value(i++).toBool();
    a.deleted = q.value(i++).toBool();
    a.adjusted = q.value(i++).toBool();
    a.caption = q.value(i++).toString();
    const QVariant lat = q.value(i++);
    const QVariant lon = q.value(i++);
    const QVariant alt = q.value(i++);
    if (!lat.isNull() && !lon.isNull()) {
        Location loc;
        loc.latitude = lat.toDouble();
        loc.longitude = lon.toDouble();
        if (!alt.isNull()) {
            loc.altitude = alt.toDouble();
        }
        a.location = loc;
    }
    a.local.state = DownloadState(q.value(i++).toInt());
    a.local.path = q.value(i++).toString();
    a.local.checksum = q.value(i++).toString();
    a.local.downloadedAt = fromMs(q.value(i++));
    return a;
}

QString idList(const QList<qint64> &ids)
{
    QStringList parts;
    parts.reserve(ids.size());
    for (qint64 id : ids) {
        parts.append(QString::number(id));
    }
    return parts.join(u',');
}

QString assetOwnedKinds()
{
    QStringList kinds;
    for (int k = 0; k <= int(LastResourceKind); ++k) {
        if (resourceOwner(ResourceKind(k)) == RecordPart::AssetOnly) {
            kinds.append(QString::number(k));
        }
    }
    return kinds.join(u',');
}

} // namespace

// ---------------------------------------------------------------------------

Schema Library::schema()
{
    Schema s;
    s.name = u"library"_s;
    s.migrations.append(Migration{1, schemaV1(), {}});
    s.migrations.append(Migration{2, schemaV2(), migrateV2});
    s.migrations.append(Migration{3, schemaV3(), {}});
    return s;
}

QString Library::defaultPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + u"/library.sqlite"_s;
}

std::shared_ptr<Library> Library::open(const QString &path, QString *error)
{
    const QString p = path.isEmpty() ? defaultPath() : path;
    auto db = Database::open(p, schema(), error);
    if (!db) {
        return nullptr;
    }
    auto lib = std::make_shared<Library>(PrivateTag{}, std::move(db));
    if (!lib->recomputeMonthKeysIfTimeZoneChanged()) {
        if (error) {
            *error = u"cannot update month keys"_s;
        }
        return nullptr;
    }
    return lib;
}

Library::Library(PrivateTag, std::shared_ptr<Database> db)
    : m_db(std::move(db))
{
}

std::shared_ptr<Database> Library::database() const
{
    return m_db;
}

bool Library::recomputeMonthKeysIfTimeZoneChanged()
{
    const QString tz = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    QSqlDatabase conn = m_db->connection();
    QSqlQuery q(conn);
    if (!q.exec(u"SELECT value FROM meta WHERE key = 'local_tz'"_s)) {
        m_db->reportError(q.lastError(), "read local_tz");
        return false;
    }
    const bool known = q.next();
    if (known && q.value(0).toString() == tz) {
        return true;
    }
    q.finish();

    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    if (known) {
        qCInfo(lcStore) << "time zone changed to" << tz << ", recomputing month sections";
        QList<std::pair<qint64, qint64>> rows;
        if (!q.exec(u"SELECT id, asset_date FROM asset"_s)) {
            m_db->reportError(q.lastError(), "read asset dates");
            return false;
        }
        while (q.next()) {
            rows.append({q.value(0).toLongLong(), q.value(1).toLongLong()});
        }
        QSqlQuery up(conn);
        up.prepare(u"UPDATE asset SET month_key = ? WHERE id = ?"_s);
        for (const auto &[id, date] : std::as_const(rows)) {
            up.bindValue(0, date == NoDate ? 0 : localMonthKey(QDateTime::fromMSecsSinceEpoch(date, QTimeZone::UTC)));
            up.bindValue(1, id);
            if (!up.exec()) {
                m_db->reportError(up.lastError(), "update month key");
                return false;
            }
        }
    }
    q.prepare(u"INSERT INTO meta(key, value) VALUES ('local_tz', ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value"_s);
    q.bindValue(0, tz);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "write local_tz");
        return false;
    }
    return tx.commit();
}

bool Library::writeTransaction(const std::function<bool()> &fn)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    if (!fn()) {
        tx.rollback();
        forgetZones();
        return false;
    }
    if (!tx.commit()) {
        forgetZones();
        return false;
    }
    return true;
}

// --- Zones -------------------------------------------------------------------

qint64 Library::zoneIdFor(const QString &name, bool create) const
{
    {
        QMutexLocker lock(&m_zoneMutex);
        const auto it = m_zoneIds.constFind(name);
        if (it != m_zoneIds.constEnd()) {
            return it.value();
        }
    }
    QSqlDatabase conn = m_db->connection();
    QSqlQuery q(conn);
    if (create) {
        q.prepare(u"INSERT INTO zone(name, kind) VALUES (?, ?) ON CONFLICT(name) DO NOTHING"_s);
        q.bindValue(0, name);
        q.bindValue(1, int(Zone::kindForName(name)));
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "create zone");
            return 0;
        }
    }
    q.prepare(u"SELECT id FROM zone WHERE name = ?"_s);
    q.bindValue(0, name);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "find zone");
        return 0;
    }
    if (!q.next()) {
        return 0;
    }
    const qint64 id = q.value(0).toLongLong();
    QMutexLocker lock(&m_zoneMutex);
    m_zoneIds.insert(name, id);
    return id;
}

void Library::forgetZones() const
{
    QMutexLocker lock(&m_zoneMutex);
    m_zoneIds.clear();
}

bool Library::upsertZone(const Zone &zone)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(uR"(INSERT INTO zone(name, kind, owner, scope) VALUES (?, ?, ?, ?)
        ON CONFLICT(name) DO UPDATE SET kind = excluded.kind, owner = excluded.owner, scope = excluded.scope)"_s);
    q.bindValue(0, zone.name);
    q.bindValue(1, int(zone.kind));
    q.bindValue(2, textOrNull(zone.owner));
    q.bindValue(3, int(zone.scope));
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "upsert zone");
        return false;
    }
    return tx.commit();
}

std::optional<Zone> Library::zone(const QString &name) const
{
    QSqlQuery q(m_db->connection());
    q.prepare(u"SELECT id, name, kind, owner, sync_token, last_sync, scope FROM zone WHERE name = ?"_s);
    q.bindValue(0, name);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read zone");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    Zone z;
    z.id = q.value(0).toLongLong();
    z.name = q.value(1).toString();
    z.kind = ZoneKind(q.value(2).toInt());
    z.owner = q.value(3).toString();
    z.syncToken = q.value(4).toString();
    z.lastSync = fromMs(q.value(5));
    z.scope = q.value(6).toInt() == int(ZoneScope::Shared) ? ZoneScope::Shared : ZoneScope::Private;
    return z;
}

QList<Zone> Library::zones() const
{
    QList<Zone> result;
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"SELECT name FROM zone ORDER BY id"_s)) {
        m_db->reportError(q.lastError(), "list zones");
        return result;
    }
    QStringList names;
    while (q.next()) {
        names.append(q.value(0).toString());
    }
    for (const QString &n : std::as_const(names)) {
        if (auto z = zone(n)) {
            result.append(*z);
        }
    }
    return result;
}

bool Library::setZoneSyncState(const QString &name, const QString &syncToken, const QDateTime &lastSync)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    const qint64 zid = zoneIdFor(name, true);
    if (zid == 0) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"UPDATE zone SET sync_token = ?, last_sync = ? WHERE id = ?"_s);
    q.bindValue(0, textOrNull(syncToken));
    q.bindValue(1, toMs(lastSync));
    q.bindValue(2, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "set sync token");
        return false;
    }
    return tx.commit();
}

bool Library::deleteZone(const QString &name)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM zone WHERE name = ?"_s);
    q.bindValue(0, name);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "delete zone");
        return false;
    }
    forgetZones();
    return tx.commit();
}

// --- Assets ------------------------------------------------------------------

Library::UpsertResult Library::upsertAssets(const QList<Asset> &assets, RecordPart part)
{
    UpsertResult result;
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return result;
    }
    QSqlDatabase conn = m_db->connection();

    static const QString insertSql = uR"(INSERT INTO asset(zone_id, record_name, change_tag, master_record_name, master_change_tag,
            filename, item_type, media_kind, flags, width, height, file_size, file_checksum,
            asset_date, month_key, added_date, trashed_date, duration_ms, favorite, hidden, deleted, adjusted,
            caption, latitude, longitude, altitude)
        VALUES (?,?,?,?,?, ?,?,?,?,?,?,?,?, ?,?,?,?,?,?,?,?,?, ?,?,?,?)
        ON CONFLICT(zone_id, record_name) DO UPDATE SET )"_s;
    static const QString assetSet = uR"(change_tag = excluded.change_tag,
            master_record_name = coalesce(excluded.master_record_name, master_record_name),
            flags = excluded.flags, asset_date = excluded.asset_date, month_key = excluded.month_key,
            added_date = excluded.added_date, trashed_date = excluded.trashed_date, duration_ms = excluded.duration_ms,
            favorite = excluded.favorite, hidden = excluded.hidden, deleted = excluded.deleted, adjusted = excluded.adjusted,
            caption = excluded.caption, latitude = excluded.latitude, longitude = excluded.longitude, altitude = excluded.altitude)"_s;
    static const QString masterSet = uR"(master_change_tag = excluded.master_change_tag, filename = excluded.filename,
            item_type = excluded.item_type, media_kind = excluded.media_kind, width = excluded.width, height = excluded.height,
            file_size = excluded.file_size, file_checksum = excluded.file_checksum)"_s;

    QSqlQuery write(conn);
    bool prepared = false;
    switch (part) {
    case RecordPart::AssetAndMaster:
        prepared = write.prepare(insertSql + assetSet + u", "_s + masterSet + u" RETURNING id"_s);
        break;
    case RecordPart::AssetOnly:
        prepared = write.prepare(insertSql + assetSet + u" RETURNING id"_s);
        break;
    case RecordPart::MasterOnly:
        prepared = write.prepare(uR"(UPDATE asset SET master_change_tag = ?, filename = ?, item_type = ?, media_kind = ?,
                width = ?, height = ?, file_size = ?, file_checksum = ?
            WHERE zone_id = ? AND master_record_name = ? RETURNING id)"_s);
        break;
    }
    QSqlQuery deleteResources(conn);
    QString deleteSql = u"DELETE FROM resource WHERE asset_id = ?"_s;
    if (part == RecordPart::AssetOnly) {
        deleteSql += u" AND kind IN (%1)"_s.arg(assetOwnedKinds());
    } else if (part == RecordPart::MasterOnly) {
        deleteSql += u" AND kind NOT IN (%1)"_s.arg(assetOwnedKinds());
    }
    QSqlQuery insertResource(conn);
    if (!prepared || !deleteResources.prepare(deleteSql)
        || !insertResource.prepare(uR"(INSERT OR REPLACE INTO resource(asset_id, kind, file_type, width, height, size, checksum, url, url_fetched_at)
            VALUES (?,?,?,?,?,?,?,?,?))"_s)) {
        m_db->reportError(write.lastError().isValid() ? write.lastError() : insertResource.lastError(), "prepare upsert");
        return result;
    }

    QList<qint64> ids;
    for (const Asset &a : assets) {
        const qint64 zid = zoneIdFor(a.zone, true);
        if (zid == 0) {
            forgetZones();
            return result;
        }
        if (part == RecordPart::MasterOnly) {
            int i = 0;
            write.bindValue(i++, textOrNull(a.masterChangeTag));
            write.bindValue(i++, textOrNull(a.filename));
            write.bindValue(i++, textOrNull(a.itemType));
            write.bindValue(i++, int(a.mediaKind));
            write.bindValue(i++, a.width);
            write.bindValue(i++, a.height);
            write.bindValue(i++, a.fileSize);
            write.bindValue(i++, textOrNull(a.fileChecksum));
            write.bindValue(i++, zid);
            write.bindValue(i++, a.masterRecordName);
        } else {
            int i = 0;
            write.bindValue(i++, zid);
            write.bindValue(i++, a.recordName);
            write.bindValue(i++, textOrNull(a.changeTag));
            write.bindValue(i++, textOrNull(a.masterRecordName));
            write.bindValue(i++, textOrNull(a.masterChangeTag));
            write.bindValue(i++, textOrNull(a.filename));
            write.bindValue(i++, textOrNull(a.itemType));
            write.bindValue(i++, int(a.mediaKind));
            write.bindValue(i++, int(a.flags.toInt()));
            write.bindValue(i++, a.width);
            write.bindValue(i++, a.height);
            write.bindValue(i++, a.fileSize);
            write.bindValue(i++, textOrNull(a.fileChecksum));
            write.bindValue(i++, a.assetDate.isValid() ? a.assetDate.toMSecsSinceEpoch() : NoDate);
            write.bindValue(i++, localMonthKey(a.assetDate));
            write.bindValue(i++, toMs(a.addedDate));
            write.bindValue(i++, toMs(a.trashedDate));
            write.bindValue(i++, a.durationMs);
            write.bindValue(i++, int(a.favorite));
            write.bindValue(i++, int(a.hidden));
            write.bindValue(i++, int(a.deleted));
            write.bindValue(i++, int(a.adjusted));
            write.bindValue(i++, textOrNull(a.caption));
            const QVariant nullReal(QMetaType::fromType<double>());
            write.bindValue(i++, a.location ? QVariant(a.location->latitude) : nullReal);
            write.bindValue(i++, a.location ? QVariant(a.location->longitude) : nullReal);
            write.bindValue(i++, a.location && a.location->altitude ? QVariant(*a.location->altitude) : nullReal);
        }
        if (!write.exec()) {
            m_db->reportError(write.lastError(), "upsert asset");
            forgetZones();
            return result;
        }
        ids.clear();
        while (write.next()) {
            ids.append(write.value(0).toLongLong());
        }
        write.finish();
        if (ids.isEmpty()) {
            if (part == RecordPart::MasterOnly) {
                result.unmatched.append(a.masterRecordName);
            }
            continue;
        }
        for (qint64 id : std::as_const(ids)) {
            deleteResources.bindValue(0, id);
            if (!deleteResources.exec()) {
                m_db->reportError(deleteResources.lastError(), "delete resources");
                forgetZones();
                return result;
            }
            for (const Resource &r : a.resources) {
                if (part != RecordPart::AssetAndMaster && resourceOwner(r.kind) != part) {
                    continue;
                }
                int i = 0;
                insertResource.bindValue(i++, id);
                insertResource.bindValue(i++, int(r.kind));
                insertResource.bindValue(i++, textOrNull(r.fileType));
                insertResource.bindValue(i++, r.width);
                insertResource.bindValue(i++, r.height);
                insertResource.bindValue(i++, r.size);
                insertResource.bindValue(i++, textOrNull(r.checksum));
                insertResource.bindValue(i++, r.url.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(r.url.toString(QUrl::FullyEncoded)));
                insertResource.bindValue(i++, toMs(r.urlFetchedAt));
                if (!insertResource.exec()) {
                    m_db->reportError(insertResource.lastError(), "insert resource");
                    forgetZones();
                    return result;
                }
            }
            ++result.written;
        }
    }
    if (!tx.commit()) {
        forgetZones();
        result.written = 0;
        return result;
    }
    result.ok = true;
    return result;
}

int Library::deleteAssets(const QString &zone, const QStringList &recordNames)
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return 0;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM asset WHERE zone_id = ? AND record_name = ?"_s);
    int deleted = 0;
    for (const QString &name : recordNames) {
        q.bindValue(0, zid);
        q.bindValue(1, name);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "delete asset");
            return -1;
        }
        deleted += q.numRowsAffected();
    }
    return tx.commit() ? deleted : -1;
}

int Library::deleteAssetsByMaster(const QString &zone, const QStringList &masterRecordNames)
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return 0;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM asset WHERE zone_id = ? AND master_record_name = ?"_s);
    int deleted = 0;
    for (const QString &name : masterRecordNames) {
        q.bindValue(0, zid);
        q.bindValue(1, name);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "delete asset by master");
            return -1;
        }
        deleted += q.numRowsAffected();
    }
    return tx.commit() ? deleted : -1;
}

QList<Asset> Library::loadAssets(const QString &where, const QList<qint64> &ids) const
{
    QList<Asset> result;
    QSqlDatabase conn = m_db->connection();
    QSqlQuery q(conn);
    q.setForwardOnly(true);
    QString sql = u"SELECT "_s + kAssetColumns + u" FROM asset a JOIN zone z ON z.id = a.zone_id WHERE "_s;
    sql += ids.isEmpty() ? where : u"a.id IN (%1)"_s.arg(idList(ids));
    if (!q.exec(sql)) {
        m_db->reportError(q.lastError(), "load assets");
        return result;
    }
    QHash<qint64, qsizetype> index;
    while (q.next()) {
        Asset a = readAsset(q);
        index.insert(a.id, result.size());
        result.append(std::move(a));
    }
    if (result.isEmpty()) {
        return result;
    }
    QList<qint64> loaded;
    loaded.reserve(result.size());
    for (const Asset &a : std::as_const(result)) {
        loaded.append(a.id);
    }
    if (!q.exec(u"SELECT asset_id, kind, file_type, width, height, size, checksum, url, url_fetched_at FROM resource WHERE asset_id IN (%1) ORDER BY asset_id, kind"_s
                    .arg(idList(loaded)))) {
        m_db->reportError(q.lastError(), "load resources");
        return {};
    }
    while (q.next()) {
        const auto it = index.constFind(q.value(0).toLongLong());
        if (it == index.constEnd()) {
            continue;
        }
        Resource r;
        r.kind = ResourceKind(q.value(1).toInt());
        r.fileType = q.value(2).toString();
        r.width = q.value(3).toInt();
        r.height = q.value(4).toInt();
        r.size = q.value(5).toLongLong();
        r.checksum = q.value(6).toString();
        const QString url = q.value(7).toString();
        if (!url.isEmpty()) {
            r.url = QUrl(url, QUrl::StrictMode);
        }
        r.urlFetchedAt = fromMs(q.value(8));
        result[it.value()].resources.append(r);
    }
    if (!ids.isEmpty()) {
        // Return in the order asked for.
        QList<Asset> ordered;
        ordered.reserve(result.size());
        for (qint64 id : ids) {
            const auto it = index.constFind(id);
            if (it != index.constEnd()) {
                ordered.append(std::move(result[it.value()]));
            }
        }
        return ordered;
    }
    return result;
}

std::optional<Asset> Library::asset(qint64 id) const
{
    const QList<Asset> list = loadAssets({}, {id});
    if (list.isEmpty()) {
        return std::nullopt;
    }
    return list.constFirst();
}

std::optional<Asset> Library::asset(const QString &zone, const QString &recordName) const
{
    const qint64 id = assetId(zone, recordName);
    return id == 0 ? std::nullopt : asset(id);
}

qint64 Library::assetId(const QString &zone, const QString &recordName) const
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return 0;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"SELECT id FROM asset WHERE zone_id = ? AND record_name = ?"_s);
    q.bindValue(0, zid);
    q.bindValue(1, recordName);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "find asset");
        return 0;
    }
    return q.next() ? q.value(0).toLongLong() : 0;
}

QStringList Library::assetRecordNames(const QString &zone) const
{
    QStringList names;
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return names;
    }
    QSqlQuery q(m_db->connection());
    q.setForwardOnly(true);
    q.prepare(u"SELECT record_name FROM asset WHERE zone_id = ?"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "list asset record names");
        return {};
    }
    while (q.next()) {
        names.append(q.value(0).toString());
    }
    return names;
}

bool Library::hasAssets(const QString &zone) const
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"SELECT 1 FROM asset WHERE zone_id = ? LIMIT 1"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "check zone assets");
        return false;
    }
    return q.next();
}

std::optional<ResourceRef> Library::displayResource(qint64 assetId, ResourceKind kind) const
{
    const ResourceKind edited = editedDisplayKind(kind);
    QSqlQuery q(m_db->connection());
    q.setForwardOnly(true);
    // The edited kind sorts first when both exist.
    q.prepare(uR"(SELECT z.name, z.scope, z.owner, a.record_name, a.master_record_name,
            r.kind, r.file_type, r.width, r.height, r.size, r.checksum, r.url, r.url_fetched_at
        FROM asset a JOIN zone z ON z.id = a.zone_id JOIN resource r ON r.asset_id = a.id
        WHERE a.id = ? AND r.kind IN (?, ?)
        ORDER BY r.kind = ? DESC LIMIT 1)"_s);
    q.bindValue(0, assetId);
    q.bindValue(1, int(kind));
    q.bindValue(2, int(edited));
    q.bindValue(3, int(edited));
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "find display resource");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    ResourceRef ref;
    ref.assetId = assetId;
    ref.zone = q.value(0).toString();
    ref.scope = q.value(1).toInt() == int(ZoneScope::Shared) ? ZoneScope::Shared : ZoneScope::Private;
    ref.zoneOwner = q.value(2).toString();
    ref.recordName = q.value(3).toString();
    ref.masterRecordName = q.value(4).toString();
    Resource &r = ref.resource;
    r.kind = ResourceKind(q.value(5).toInt());
    r.fileType = q.value(6).toString();
    r.width = q.value(7).toInt();
    r.height = q.value(8).toInt();
    r.size = q.value(9).toLongLong();
    r.checksum = q.value(10).toString();
    const QString url = q.value(11).toString();
    if (!url.isEmpty()) {
        r.url = QUrl(url, QUrl::StrictMode);
    }
    r.urlFetchedAt = fromMs(q.value(12));
    return ref;
}

// --- Meta and index bookkeeping ---------------------------------------------

std::optional<QString> Library::meta(const QString &key) const
{
    QSqlQuery q(m_db->connection());
    q.prepare(u"SELECT value FROM meta WHERE key = ?"_s);
    q.bindValue(0, key);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read meta");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    return q.value(0).toString();
}

bool Library::setMeta(const QString &key, const QString &value)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"INSERT INTO meta(key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value"_s);
    q.bindValue(0, key);
    q.bindValue(1, value);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "write meta");
        return false;
    }
    return tx.commit();
}

bool Library::removeMeta(const QString &key)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM meta WHERE key = ?"_s);
    q.bindValue(0, key);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "remove meta");
        return false;
    }
    return tx.commit();
}

std::optional<IndexProgress> Library::indexProgress(const QString &zone) const
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return std::nullopt;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"SELECT phase, next_rank, baseline, indexed, reindex, direction, top_rank FROM sync_progress WHERE zone_id = ?"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read index progress");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    IndexProgress p;
    p.phase = q.value(0).toInt();
    p.nextRank = q.value(1).toInt();
    p.baseline = q.value(2).toString();
    p.indexed = q.value(3).toInt();
    p.reindex = q.value(4).toBool();
    p.direction = q.value(5).toInt();
    p.topRank = q.value(6).toInt();
    return p;
}

bool Library::setIndexProgress(const QString &zone, const IndexProgress &p)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    const qint64 zid = zoneIdFor(zone, true);
    if (zid == 0) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"INSERT OR REPLACE INTO sync_progress(zone_id, phase, next_rank, baseline, indexed, reindex, direction, top_rank) VALUES (?, ?, ?, ?, ?, ?, ?, ?)"_s);
    q.bindValue(0, zid);
    q.bindValue(1, p.phase);
    q.bindValue(2, p.nextRank);
    q.bindValue(3, textOrNull(p.baseline));
    q.bindValue(4, p.indexed);
    q.bindValue(5, p.reindex ? 1 : 0);
    q.bindValue(6, p.direction);
    q.bindValue(7, p.topRank);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "write index progress");
        return false;
    }
    return tx.commit();
}

bool Library::clearIndexProgress(const QString &zone)
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return true;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM sync_progress WHERE zone_id = ?"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "clear index progress");
        return false;
    }
    return tx.commit();
}

bool Library::markSeen(const QString &zone, const QStringList &recordNames)
{
    if (recordNames.isEmpty()) {
        return true;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    const qint64 zid = zoneIdFor(zone, true);
    if (zid == 0) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"INSERT OR IGNORE INTO sync_seen(zone_id, record_name) VALUES (?, ?)"_s);
    for (const QString &name : recordNames) {
        q.bindValue(0, zid);
        q.bindValue(1, name);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "mark seen");
            return false;
        }
    }
    return tx.commit();
}

bool Library::clearSeen(const QString &zone)
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return true;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM sync_seen WHERE zone_id = ?"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "clear seen");
        return false;
    }
    return tx.commit();
}

QStringList Library::unseenAssetRecordNames(const QString &zone) const
{
    QStringList names;
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return names;
    }
    QSqlQuery q(m_db->connection());
    q.setForwardOnly(true);
    q.prepare(uR"(SELECT a.record_name FROM asset a WHERE a.zone_id = ?
        AND NOT EXISTS (SELECT 1 FROM sync_seen s WHERE s.zone_id = a.zone_id AND s.record_name = a.record_name))"_s);
    q.bindValue(0, zid);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "list unseen assets");
        return {};
    }
    while (q.next()) {
        names.append(q.value(0).toString());
    }
    return names;
}

bool Library::setFavorite(qint64 assetId, bool favorite, const QString &newChangeTag)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"UPDATE asset SET favorite = ?, change_tag = coalesce(?, change_tag) WHERE id = ?"_s);
    q.bindValue(0, int(favorite));
    q.bindValue(1, textOrNull(newChangeTag));
    q.bindValue(2, assetId);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "set favorite");
        return false;
    }
    return q.numRowsAffected() == 1 && tx.commit();
}

bool Library::setLocalFile(qint64 assetId, const LocalFile &local)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"UPDATE asset SET local_state = ?, local_path = ?, local_checksum = ?, local_at = ? WHERE id = ?"_s);
    q.bindValue(0, int(local.state));
    q.bindValue(1, textOrNull(local.path));
    q.bindValue(2, textOrNull(local.checksum));
    q.bindValue(3, toMs(local.downloadedAt));
    q.bindValue(4, assetId);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "set local file");
        return false;
    }
    return q.numRowsAffected() == 1 && tx.commit();
}

bool Library::setResourceUrl(qint64 assetId, ResourceKind kind, const QUrl &url, const QDateTime &fetchedAt)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"UPDATE resource SET url = ?, url_fetched_at = ? WHERE asset_id = ? AND kind = ?"_s);
    q.bindValue(0, url.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(url.toString(QUrl::FullyEncoded)));
    q.bindValue(1, toMs(fetchedAt));
    q.bindValue(2, assetId);
    q.bindValue(3, int(kind));
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "set resource url");
        return false;
    }
    return q.numRowsAffected() == 1 && tx.commit();
}

int Library::verifyLocalFiles()
{
    QList<std::pair<qint64, DownloadState>> changes;
    {
        QSqlQuery q(m_db->connection());
        if (!q.exec(u"SELECT id, local_state, local_path FROM asset WHERE local_state <> 0"_s)) {
            m_db->reportError(q.lastError(), "list local files");
            return -1;
        }
        while (q.next()) {
            const auto state = DownloadState(q.value(1).toInt());
            const QString path = q.value(2).toString();
            const bool exists = !path.isEmpty() && QFileInfo::exists(path);
            if (state == DownloadState::Downloaded && !exists) {
                changes.append({q.value(0).toLongLong(), DownloadState::Missing});
            } else if (state == DownloadState::Missing && exists) {
                changes.append({q.value(0).toLongLong(), DownloadState::Downloaded});
            }
        }
    }
    if (changes.isEmpty()) {
        return 0;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery up(m_db->connection());
    up.prepare(u"UPDATE asset SET local_state = ? WHERE id = ?"_s);
    for (const auto &[id, state] : std::as_const(changes)) {
        up.bindValue(0, int(state));
        up.bindValue(1, id);
        if (!up.exec()) {
            m_db->reportError(up.lastError(), "update local state");
            return -1;
        }
    }
    return tx.commit() ? int(changes.size()) : -1;
}

// --- Albums ------------------------------------------------------------------

bool Library::upsertAlbums(const QList<Album> &albums)
{
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return false;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(uR"(INSERT INTO album(zone_id, record_name, change_tag, name, parent_record_name, kind, smart_kind, position)
        VALUES (?,?,?,?,?,?,?,?)
        ON CONFLICT(zone_id, record_name) DO UPDATE SET change_tag = excluded.change_tag, name = excluded.name,
            parent_record_name = excluded.parent_record_name, kind = excluded.kind, smart_kind = excluded.smart_kind,
            position = excluded.position)"_s);
    for (const Album &al : albums) {
        const qint64 zid = zoneIdFor(al.zone, true);
        if (zid == 0) {
            forgetZones();
            return false;
        }
        int i = 0;
        q.bindValue(i++, zid);
        q.bindValue(i++, al.recordName);
        q.bindValue(i++, textOrNull(al.changeTag));
        q.bindValue(i++, al.name);
        q.bindValue(i++, textOrNull(al.parentRecordName));
        q.bindValue(i++, int(al.kind));
        q.bindValue(i++, int(al.smart));
        q.bindValue(i++, al.position);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "upsert album");
            forgetZones();
            return false;
        }
    }
    if (!tx.commit()) {
        forgetZones();
        return false;
    }
    return true;
}

int Library::deleteAlbums(const QString &zone, const QStringList &recordNames)
{
    const qint64 zid = zoneIdFor(zone, false);
    if (zid == 0) {
        return 0;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM album WHERE zone_id = ? AND record_name = ?"_s);
    int deleted = 0;
    for (const QString &name : recordNames) {
        q.bindValue(0, zid);
        q.bindValue(1, name);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "delete album");
            return -1;
        }
        deleted += q.numRowsAffected();
    }
    return tx.commit() ? deleted : -1;
}

namespace
{
const QString kAlbumSelect = uR"(SELECT al.id, z.name, al.record_name, al.change_tag, al.name, al.parent_record_name,
        al.kind, al.smart_kind, al.position,
        (SELECT count(*) FROM album_asset aa JOIN asset a ON a.id = aa.asset_id
         WHERE aa.album_id = al.id AND a.deleted = 0 AND a.hidden = 0)
    FROM album al JOIN zone z ON z.id = al.zone_id )"_s;

Album readAlbum(const QSqlQuery &q)
{
    Album al;
    int i = 0;
    al.id = q.value(i++).toLongLong();
    al.zone = q.value(i++).toString();
    al.recordName = q.value(i++).toString();
    al.changeTag = q.value(i++).toString();
    al.name = q.value(i++).toString();
    al.parentRecordName = q.value(i++).toString();
    al.kind = AlbumKind(q.value(i++).toInt());
    al.smart = SmartAlbum(q.value(i++).toInt());
    al.position = q.value(i++).toLongLong();
    al.itemCount = q.value(i++).toInt();
    return al;
}
} // namespace

QList<Album> Library::albums(const QString &zone) const
{
    QList<Album> result;
    QSqlQuery q(m_db->connection());
    QString sql = kAlbumSelect;
    if (!zone.isEmpty()) {
        sql += u"WHERE z.name = ? "_s;
    }
    sql += u"ORDER BY al.parent_record_name, al.position, al.name, al.id"_s;
    q.prepare(sql);
    if (!zone.isEmpty()) {
        q.bindValue(0, zone);
    }
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "list albums");
        return result;
    }
    while (q.next()) {
        result.append(readAlbum(q));
    }
    return result;
}

QList<Album> Library::albumsContaining(qint64 assetId) const
{
    QList<Album> result;
    QSqlQuery q(m_db->connection());
    // album_asset_asset index: one lookup for the asset, then the albums by key.
    q.prepare(kAlbumSelect + u"WHERE al.id IN (SELECT album_id FROM album_asset WHERE asset_id = ?) ORDER BY al.name, al.id"_s);
    q.bindValue(0, assetId);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "albums of an asset");
        return result;
    }
    while (q.next()) {
        result.append(readAlbum(q));
    }
    return result;
}

std::optional<Album> Library::album(qint64 id) const
{
    QSqlQuery q(m_db->connection());
    q.prepare(kAlbumSelect + u"WHERE al.id = ?"_s);
    q.bindValue(0, id);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read album");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    return readAlbum(q);
}

std::optional<Album> Library::album(const QString &zone, const QString &recordName) const
{
    QSqlQuery q(m_db->connection());
    q.prepare(kAlbumSelect + u"WHERE z.name = ? AND al.record_name = ?"_s);
    q.bindValue(0, zone);
    q.bindValue(1, recordName);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read album");
        return std::nullopt;
    }
    if (!q.next()) {
        return std::nullopt;
    }
    return readAlbum(q);
}

Library::MembershipResult Library::setAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members)
{
    return writeMembers(zone, albumRecordName, members, true);
}

Library::MembershipResult Library::addAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members)
{
    return writeMembers(zone, albumRecordName, members, false);
}

Library::MembershipResult Library::writeMembers(const QString &zone, const QString &albumRecordName, const QList<AlbumMember> &members, bool replace)
{
    MembershipResult result;
    const auto al = album(zone, albumRecordName);
    if (!al) {
        qCWarning(lcStore) << "album" << zone << albumRecordName << "not found";
        result.unresolved = members;
        return result;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return result;
    }
    QSqlDatabase conn = m_db->connection();
    QSqlQuery q(conn);
    if (replace) {
        q.prepare(u"DELETE FROM album_asset WHERE album_id = ?"_s);
        q.bindValue(0, al->id);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "clear album");
            return result;
        }
    }
    q.prepare(uR"(INSERT INTO album_asset(album_id, asset_id, position, relation_record_name)
        SELECT ?, a.id, ?, ? FROM asset a WHERE a.zone_id = ? AND a.record_name = ?
        ON CONFLICT(album_id, asset_id) DO UPDATE SET position = excluded.position,
            relation_record_name = excluded.relation_record_name)"_s);
    for (const AlbumMember &m : members) {
        const qint64 zid = zoneIdFor(m.zone.isEmpty() ? zone : m.zone, false);
        if (zid == 0) {
            result.unresolved.append(m);
            continue;
        }
        q.bindValue(0, al->id);
        q.bindValue(1, m.position);
        q.bindValue(2, textOrNull(m.relationRecordName));
        q.bindValue(3, zid);
        q.bindValue(4, m.assetRecordName);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "add album member");
            return result;
        }
        if (q.numRowsAffected() == 0) {
            result.unresolved.append(m);
        } else {
            ++result.written;
        }
    }
    result.ok = tx.commit();
    return result;
}

QList<AlbumMember> Library::albumMembers(const QString &zone, const QString &albumRecordName) const
{
    QList<AlbumMember> out;
    const auto al = album(zone, albumRecordName);
    if (!al) {
        return out;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(uR"(SELECT a.record_name, aa.position, aa.relation_record_name, z.name FROM album_asset aa
        JOIN asset a ON a.id = aa.asset_id JOIN zone z ON z.id = a.zone_id
        WHERE aa.album_id = ? ORDER BY aa.position, a.id)"_s);
    q.bindValue(0, al->id);
    if (!q.exec()) {
        m_db->reportError(q.lastError(), "read album members");
        return out;
    }
    while (q.next()) {
        AlbumMember m;
        m.assetRecordName = q.value(0).toString();
        m.position = q.value(1).toLongLong();
        m.relationRecordName = q.value(2).toString();
        m.zone = q.value(3).toString();
        out.append(m);
    }
    return out;
}

int Library::removeAlbumMembers(const QString &zone, const QString &albumRecordName, const QList<AssetKey> &assets)
{
    const auto al = album(zone, albumRecordName);
    if (!al) {
        return 0;
    }
    Transaction tx(*m_db);
    if (!tx.isActive()) {
        return -1;
    }
    QSqlQuery q(m_db->connection());
    q.prepare(u"DELETE FROM album_asset WHERE album_id = ? AND asset_id = (SELECT id FROM asset WHERE zone_id = ? AND record_name = ?)"_s);
    int removed = 0;
    for (const AssetKey &key : assets) {
        const qint64 zid = zoneIdFor(key.zone.isEmpty() ? zone : key.zone, false);
        if (zid == 0) {
            continue;
        }
        q.bindValue(0, al->id);
        q.bindValue(1, zid);
        q.bindValue(2, key.recordName);
        if (!q.exec()) {
            m_db->reportError(q.lastError(), "remove album member");
            return -1;
        }
        removed += q.numRowsAffected();
    }
    return tx.commit() ? removed : -1;
}

// --- Views -------------------------------------------------------------------

// Builds "FROM ... WHERE ...". Only integers are inlined (ids and enum
// values), so the text is safe, and the literal "deleted = 0" style terms
// let SQLite match the partial indexes.
QString Library::viewFrom(const View &view, bool *ok) const
{
    *ok = true;
    QString from = u"FROM asset a"_s;
    QStringList terms;
    const QString hidden = view.includeHidden ? QString() : u"a.hidden = 0"_s;
    switch (view.kind) {
    case View::Kind::Timeline:
        terms << u"a.deleted = 0"_s << hidden;
        break;
    case View::Kind::Album:
        from += u" JOIN album_asset aa ON aa.asset_id = a.id"_s;
        terms << u"aa.album_id = %1"_s.arg(view.albumId) << u"a.deleted = 0"_s << hidden;
        break;
    case View::Kind::Favorites:
        terms << u"a.favorite = 1"_s << u"a.deleted = 0"_s << hidden;
        break;
    case View::Kind::Media:
        terms << u"a.media_kind = %1"_s.arg(int(view.mediaKind)) << u"a.deleted = 0"_s << hidden;
        break;
    case View::Kind::Flagged:
        terms << u"(a.flags & %1) <> 0"_s.arg(int(view.flag)) << u"a.deleted = 0"_s << hidden;
        break;
    case View::Kind::RecentlyDeleted:
        terms << u"a.deleted = 1"_s;
        break;
    case View::Kind::Hidden:
        terms << u"a.deleted = 0"_s << u"a.hidden = 1"_s;
        break;
    }
    if (view.kind != View::Kind::Album && !view.zones.isEmpty()) {
        QList<qint64> ids;
        for (const QString &z : view.zones) {
            if (const qint64 id = zoneIdFor(z, false)) {
                ids.append(id);
            }
        }
        // Unary + keeps SQLite from using the (zone_id, record_name) index,
        // which would lose the date order and force a sort.
        terms << (ids.isEmpty() ? u"0"_s : u"+a.zone_id IN (%1)"_s.arg(idList(ids)));
    }
    terms.removeAll(QString());
    return from + u" WHERE "_s + terms.join(u" AND "_s);
}

QString Library::viewOrder(const View &view) const
{
    if (view.kind == View::Kind::Album && view.order == View::Order::Manual) {
        return u"aa.position, aa.asset_id"_s;
    }
    return u"a.asset_date DESC, a.id DESC"_s;
}

int Library::count(const View &view) const
{
    bool ok = false;
    const QString from = viewFrom(view, &ok);
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"SELECT count(*) "_s + from) || !q.next()) {
        m_db->reportError(q.lastError(), "count view");
        return -1;
    }
    return q.value(0).toInt();
}

QList<qint64> Library::pageIds(const View &view, int offset, int limit) const
{
    QList<qint64> ids;
    if (limit <= 0 || offset < 0) {
        return ids;
    }
    bool ok = false;
    const QString sql = u"SELECT a.id "_s + viewFrom(view, &ok) + u" ORDER BY "_s + viewOrder(view) + u" LIMIT %1 OFFSET %2"_s.arg(limit).arg(offset);
    QSqlQuery q(m_db->connection());
    q.setForwardOnly(true);
    if (!q.exec(sql)) {
        m_db->reportError(q.lastError(), "page view");
        return ids;
    }
    ids.reserve(limit);
    while (q.next()) {
        ids.append(q.value(0).toLongLong());
    }
    return ids;
}

QList<Asset> Library::page(const View &view, int offset, int limit) const
{
    const QList<qint64> ids = pageIds(view, offset, limit);
    if (ids.isEmpty()) {
        return {};
    }
    return loadAssets({}, ids);
}

QList<MonthSection> Library::sections(const View &view) const
{
    QList<MonthSection> result;
    if (view.kind == View::Kind::Album && view.order == View::Order::Manual) {
        return result;
    }
    bool ok = false;
    const QString sql = u"SELECT a.month_key, count(*) "_s + viewFrom(view, &ok) + u" GROUP BY a.month_key ORDER BY a.month_key DESC"_s;
    QSqlQuery q(m_db->connection());
    q.setForwardOnly(true);
    if (!q.exec(sql)) {
        m_db->reportError(q.lastError(), "view sections");
        return result;
    }
    int index = 0;
    while (q.next()) {
        const int key = q.value(0).toInt();
        MonthSection s;
        s.year = key / 100;
        s.month = key % 100;
        s.count = q.value(1).toInt();
        s.firstIndex = index;
        index += s.count;
        result.append(s);
    }
    return result;
}

int Library::indexOf(const View &view, qint64 assetId) const
{
    bool ok = false;
    const QString from = viewFrom(view, &ok);
    const bool manual = view.kind == View::Kind::Album && view.order == View::Order::Manual;
    const QString key = manual ? u"aa.position, aa.asset_id"_s : u"a.asset_date, a.id"_s;
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"SELECT %1 %2 AND a.id = %3"_s.arg(key, from).arg(assetId))) {
        m_db->reportError(q.lastError(), "index of asset");
        return -1;
    }
    if (!q.next()) {
        return -1;
    }
    const qint64 k0 = q.value(0).toLongLong();
    const qint64 k1 = q.value(1).toLongLong();
    q.finish();
    const QString cmp = manual ? u"<"_s : u">"_s;
    if (!q.exec(u"SELECT count(*) %1 AND (%2) %3 (%4, %5)"_s.arg(from, key, cmp).arg(k0).arg(k1)) || !q.next()) {
        m_db->reportError(q.lastError(), "index of asset");
        return -1;
    }
    return q.value(0).toInt();
}

QStringList Library::queryPlan(const View &view, ViewQuery query) const
{
    bool ok = false;
    const QString from = viewFrom(view, &ok);
    QString sql;
    switch (query) {
    case ViewQuery::Count:
        sql = u"SELECT count(*) "_s + from;
        break;
    case ViewQuery::Page:
        sql = u"SELECT a.id "_s + from + u" ORDER BY "_s + viewOrder(view) + u" LIMIT 100 OFFSET 100000"_s;
        break;
    case ViewQuery::Sections:
        sql = u"SELECT a.month_key, count(*) "_s + from + u" GROUP BY a.month_key ORDER BY a.month_key DESC"_s;
        break;
    case ViewQuery::IndexOf: {
        const bool manual = view.kind == View::Kind::Album && view.order == View::Order::Manual;
        sql = manual ? u"SELECT count(*) "_s + from + u" AND (aa.position, aa.asset_id) < (0, 0)"_s
                     : u"SELECT count(*) "_s + from + u" AND (a.asset_date, a.id) > (0, 0)"_s;
        break;
    }
    }
    QStringList plan;
    QSqlQuery q(m_db->connection());
    if (!q.exec(u"EXPLAIN QUERY PLAN "_s + sql)) {
        m_db->reportError(q.lastError(), "explain");
        return plan;
    }
    while (q.next()) {
        plan.append(q.value(3).toString());
    }
    return plan;
}

// --- Local edit journal ------------------------------------------------------

quint64 Library::localEditSequence() const
{
    QMutexLocker lock(&m_editMutex);
    return m_editSeq;
}

quint64 Library::noteLocalEdit(LocalEdit edit)
{
    QMutexLocker lock(&m_editMutex);
    edit.seq = ++m_editSeq;
    if (!edit.at.isValid()) {
        edit.at = QDateTime::currentDateTimeUtc();
    }
    m_edits.append(edit);
    // Keep an hour, and at most a few thousand: a request older than that is long answered.
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-3600);
    while (!m_edits.isEmpty() && (m_edits.size() > 5000 || m_edits.first().at < cutoff)) {
        m_edits.removeFirst();
    }
    return edit.seq;
}

QList<LocalEdit> Library::localEditsSince(quint64 seq, const QString &zone) const
{
    QMutexLocker lock(&m_editMutex);
    QList<LocalEdit> out;
    for (const LocalEdit &e : m_edits) {
        if (e.seq > seq && (zone.isEmpty() || e.zone == zone)) {
            out.append(e);
        }
    }
    return out;
}

} // namespace store
