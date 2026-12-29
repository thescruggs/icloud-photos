// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/database.h>

#include "sql_p.h"

#include <QAtomicInteger>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>

using namespace Qt::StringLiterals;

namespace store
{
namespace detail
{
Q_LOGGING_CATEGORY(lcStore, "nimbus.store", QtInfoMsg)
}
using detail::lcStore;

namespace
{
QAtomicInteger<quint64> s_instanceCounter;

QString markerPath(const QString &path)
{
    return path + u".corrupt"_s;
}

bool execSql(QSqlDatabase &db, const QString &sql, QSqlError *error = nullptr)
{
    QSqlQuery q(db);
    if (!q.exec(sql)) {
        if (error) {
            *error = q.lastError();
        }
        return false;
    }
    return true;
}
} // namespace

int Schema::latestVersion() const
{
    return migrations.isEmpty() ? 0 : migrations.constLast().version;
}

Database::Database(PrivateTag, const QString &path, const Schema &schema, const Options &options)
    : m_path(path)
    , m_schema(schema)
    , m_options(options)
    , m_instanceId(QString::number(s_instanceCounter.fetchAndAddRelaxed(1)))
{
}

Database::~Database()
{
    QHash<QThread *, ThreadConnection> connections;
    {
        QMutexLocker lock(&m_mutex);
        connections.swap(m_connections);
    }
    for (const ThreadConnection &c : std::as_const(connections)) {
        for (const QMetaObject::Connection &hook : c.hooks) {
            QObject::disconnect(hook);
        }
        QSqlDatabase::removeDatabase(c.name);
    }
    if (!m_anchor.isEmpty()) {
        QSqlDatabase::removeDatabase(m_anchor);
    }
}

std::shared_ptr<Database> Database::open(const QString &path, const Schema &schema, QString *error)
{
    return open(path, schema, Options{}, error);
}

std::shared_ptr<Database> Database::open(const QString &path, const Schema &schema, const Options &options, QString *error)
{
    const bool memory = path == u":memory:"_s;
    bool recovered = false;
    if (!memory && QFile::exists(markerPath(path))) {
        qCWarning(lcStore) << "database" << path << "was marked corrupt, recreating it";
        moveAside(path);
        QFile::remove(markerPath(path));
        recovered = true;
    }

    auto db = std::make_shared<Database>(PrivateTag{}, path, schema, options);
    QString err;
    bool corrupt = false;
    if (!db->initialize(&err, &corrupt)) {
        if (!corrupt || memory) {
            if (error) {
                *error = err;
            }
            return nullptr;
        }
        qCWarning(lcStore) << "database" << path << "is unusable (" << err << "), moving it aside and recreating it";
        db.reset(); // closes every connection to the file
        moveAside(path);
        db = std::make_shared<Database>(PrivateTag{}, path, schema, options);
        corrupt = false;
        if (!db->initialize(&err, &corrupt)) {
            if (error) {
                *error = err;
            }
            return nullptr;
        }
        recovered = true;
    }
    if (recovered) {
        db->m_status = OpenStatus::Recovered;
    }
    return db;
}

bool Database::initialize(QString *error, bool *corrupt)
{
    const bool memory = isMemory();
    bool existed = false;
    if (!memory) {
        const QFileInfo fi(m_path);
        existed = fi.exists() && fi.size() > 0;
        if (!QDir().mkpath(fi.absolutePath())) {
            *error = u"cannot create directory %1"_s.arg(fi.absolutePath());
            return false;
        }
    } else {
        // An in-memory shared-cache database lives as long as one connection is open.
        QString err;
        m_anchor = openConnection(&err);
        if (m_anchor.isEmpty()) {
            *error = err;
            return false;
        }
    }

    QSqlDatabase conn = connection();
    if (!conn.isOpen()) {
        *error = u"cannot open %1: %2"_s.arg(m_path, conn.lastError().text());
        *corrupt = existed;
        return false;
    }

    QSqlQuery q(conn);
    // Reading the schema is what detects a file that is not a database.
    if (!q.exec(u"SELECT count(*) FROM sqlite_schema"_s) || !q.next()) {
        *error = q.lastError().text();
        *corrupt = existed;
        return false;
    }
    if (!q.exec(u"PRAGMA user_version"_s) || !q.next()) {
        *error = q.lastError().text();
        *corrupt = existed;
        return false;
    }
    m_version = q.value(0).toInt();
    q.finish();

    if (m_options.quickCheck && existed && !quickCheck()) {
        *error = u"quick_check failed"_s;
        *corrupt = true;
        return false;
    }

    const int latest = m_schema.latestVersion();
    if (m_version > latest) {
        *error = u"schema version %1 is newer than this build knows (%2)"_s.arg(m_version).arg(latest);
        *corrupt = true;
        return false;
    }

    if (!memory) {
        if (!q.exec(u"PRAGMA journal_mode = WAL"_s) || !q.next() || q.value(0).toString().compare(u"wal"_s, Qt::CaseInsensitive) != 0) {
            *error = u"cannot enable WAL: %1"_s.arg(q.lastError().text());
            *corrupt = existed;
            return false;
        }
        q.finish();
    }

    for (const Migration &m : std::as_const(m_schema.migrations)) {
        if (m.version <= m_version) {
            continue;
        }
        Transaction tx(*this);
        if (!tx.isActive()) {
            *error = u"cannot begin migration %1"_s.arg(m.version);
            *corrupt = existed;
            return false;
        }
        QSqlError sqlError;
        for (const QString &statement : m.statements) {
            if (!execSql(conn, statement, &sqlError)) {
                *error = u"migration %1 of %2 failed: %3 in: %4"_s.arg(m.version).arg(m_schema.name, sqlError.text(), statement);
                *corrupt = existed;
                return false;
            }
        }
        if (m.function && !m.function(conn)) {
            *error = u"migration %1 of %2 failed"_s.arg(m.version).arg(m_schema.name);
            *corrupt = existed;
            return false;
        }
        if (!execSql(conn, u"PRAGMA user_version = %1"_s.arg(m.version), &sqlError) || !tx.commit()) {
            *error = u"cannot commit migration %1: %2"_s.arg(m.version).arg(sqlError.text());
            *corrupt = existed;
            return false;
        }
        qCDebug(lcStore) << m_schema.name << "migrated to version" << m.version;
        m_version = m.version;
    }

    m_status = existed ? OpenStatus::Opened : OpenStatus::Created;
    return true;
}

QString Database::openConnection(QString *error) const
{
    static QAtomicInteger<quint64> s_connCounter;
    const QString name = u"nimbus-%1-%2-%3"_s.arg(m_schema.name, m_instanceId).arg(s_connCounter.fetchAndAddRelaxed(1));
    QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, name);
    QString options = u"QSQLITE_BUSY_TIMEOUT=%1"_s.arg(m_options.busyTimeoutMs);
    if (isMemory()) {
        db.setDatabaseName(u"file:nimbus-mem-%1-%2?mode=memory&cache=shared"_s.arg(m_schema.name, m_instanceId));
        options += u";QSQLITE_OPEN_URI"_s;
    } else {
        db.setDatabaseName(m_path);
    }
    db.setConnectOptions(options);
    if (!db.open()) {
        *error = db.lastError().text();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(name);
        return {};
    }
    static const QStringList pragmas{
        u"PRAGMA foreign_keys = ON"_s,
        u"PRAGMA synchronous = NORMAL"_s,
        u"PRAGMA temp_store = MEMORY"_s,
        u"PRAGMA cache_size = -16384"_s,
    };
    for (const QString &p : pragmas) {
        QSqlError err;
        if (!execSql(db, p, &err)) {
            *error = err.text();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(name);
            return {};
        }
    }
    return name;
}

QSqlDatabase Database::connection() const
{
    QThread *thread = QThread::currentThread();
    {
        QMutexLocker lock(&m_mutex);
        const auto it = m_connections.constFind(thread);
        if (it != m_connections.constEnd()) {
            return QSqlDatabase::database(it->name, false);
        }
    }

    QString err;
    const QString name = openConnection(&err);
    if (name.isEmpty()) {
        qCWarning(lcStore) << "cannot open" << m_path << ":" << err;
        return {};
    }

    ThreadConnection tc;
    tc.name = name;
    const std::weak_ptr<const Database> weak = weak_from_this();
    if (!weak.expired()) {
        auto drop = [weak, thread] {
            if (auto self = weak.lock()) {
                self->dropConnection(thread);
            }
        };
        // finished is emitted from the finishing thread itself, so the
        // connection is closed on its own thread.
        tc.hooks.append(QObject::connect(thread, &QThread::finished, thread, drop, Qt::DirectConnection));
        // Adopted (non-QThread) threads never emit finished, but are destroyed.
        tc.hooks.append(QObject::connect(thread, &QObject::destroyed, drop));
    }
    {
        QMutexLocker lock(&m_mutex);
        m_connections.insert(thread, tc);
    }
    return QSqlDatabase::database(name, false);
}

void Database::dropConnection(QThread *thread) const
{
    ThreadConnection tc;
    {
        QMutexLocker lock(&m_mutex);
        const auto it = m_connections.find(thread);
        if (it == m_connections.end()) {
            return;
        }
        tc = it.value();
        m_connections.erase(it);
    }
    for (const QMetaObject::Connection &hook : std::as_const(tc.hooks)) {
        QObject::disconnect(hook);
    }
    QSqlDatabase::removeDatabase(tc.name);
}

int Database::connectionCount() const
{
    QMutexLocker lock(&m_mutex);
    return int(m_connections.size());
}

int Database::adjustDepth(int delta) const
{
    QMutexLocker lock(&m_mutex);
    const auto it = m_connections.find(QThread::currentThread());
    if (it == m_connections.end()) {
        return 0;
    }
    it->depth += delta;
    return it->depth;
}

QString Database::path() const
{
    return m_path;
}

bool Database::isMemory() const
{
    return m_path == u":memory:"_s;
}

Database::OpenStatus Database::openStatus() const
{
    return m_status;
}

int Database::schemaVersion() const
{
    return m_version;
}

void Database::markCorrupt() const
{
    if (isMemory()) {
        return;
    }
    QFile marker(markerPath(m_path));
    if (marker.open(QIODevice::WriteOnly)) {
        marker.write("corrupt\n");
    }
}

bool Database::isCorruptionError(const QSqlError &error)
{
    bool ok = false;
    const int code = error.nativeErrorCode().toInt(&ok) & 0xff;
    return ok && (code == 11 /* SQLITE_CORRUPT */ || code == 26 /* SQLITE_NOTADB */);
}

void Database::reportError(const QSqlError &error, const char *what) const
{
    qCWarning(lcStore) << what << "failed:" << error.text();
    if (isCorruptionError(error)) {
        qCWarning(lcStore) << m_path << "is corrupt; it will be recreated on next start";
        markCorrupt();
    }
}

bool Database::quickCheck() const
{
    QSqlDatabase conn = connection();
    QSqlQuery q(conn);
    if (!q.exec(u"PRAGMA quick_check"_s) || !q.next()) {
        return false;
    }
    return q.value(0).toString() == u"ok"_s;
}

bool Database::moveAside(const QString &path)
{
    const QFileInfo fi(path);
    // Keep only the most recent broken copy.
    QDir dir = fi.absoluteDir();
    const QStringList old = dir.entryList({fi.fileName() + u".corrupt-*"_s}, QDir::Files);
    for (const QString &f : old) {
        dir.remove(f);
    }
    const QString stamp = QDateTime::currentDateTimeUtc().toString(u"yyyyMMdd-HHmmss"_s);
    const QString target = path + u".corrupt-"_s + stamp;
    if (QFile::exists(path) && !QFile::rename(path, target)) {
        QFile::remove(path);
    }
    if (QFile::exists(path + u"-wal"_s) && !QFile::rename(path + u"-wal"_s, target + u"-wal"_s)) {
        QFile::remove(path + u"-wal"_s);
    }
    QFile::remove(path + u"-shm"_s);
    return !QFile::exists(path);
}

// --- Transaction -----------------------------------------------------------

Transaction::Transaction(const Database &db)
    : m_db(db)
    , m_conn(db.connection())
{
    if (!m_conn.isOpen()) {
        return;
    }
    const int depth = m_db.adjustDepth(0);
    QSqlQuery q(m_conn);
    const QString sql = depth == 0 ? u"BEGIN IMMEDIATE"_s : u"SAVEPOINT sp%1"_s.arg(depth);
    if (!q.exec(sql)) {
        m_db.reportError(q.lastError(), "begin transaction");
        return;
    }
    m_level = depth;
    m_db.adjustDepth(+1);
    m_active = true;
}

Transaction::~Transaction()
{
    rollback();
}

bool Transaction::commit()
{
    if (!m_active) {
        return false;
    }
    QSqlQuery q(m_conn);
    const QString sql = m_level == 0 ? u"COMMIT"_s : u"RELEASE sp%1"_s.arg(m_level);
    if (!q.exec(sql)) {
        m_db.reportError(q.lastError(), "commit");
        rollback();
        return false;
    }
    m_active = false;
    m_db.adjustDepth(-1);
    return true;
}

void Transaction::rollback()
{
    if (!m_active) {
        return;
    }
    QSqlQuery q(m_conn);
    if (m_level == 0) {
        if (!q.exec(u"ROLLBACK"_s)) {
            m_db.reportError(q.lastError(), "rollback");
        }
    } else {
        if (!q.exec(u"ROLLBACK TO sp%1"_s.arg(m_level)) || !q.exec(u"RELEASE sp%1"_s.arg(m_level))) {
            m_db.reportError(q.lastError(), "rollback to savepoint");
        }
    }
    m_active = false;
    m_db.adjustDepth(-1);
}

} // namespace store
