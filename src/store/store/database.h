// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QMutex>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QThread;
class QSqlError;

namespace store
{

/// One schema migration: brings the file from version - 1 to version.
struct Migration {
    int version = 0;
    QStringList statements; ///< executed in order
    std::function<bool(QSqlDatabase &)> function; ///< optional, run after statements
};

/// A schema: migrations with strictly ascending versions starting at 1.
/// The version is stored in PRAGMA user_version.
struct Schema {
    QString name; ///< used in connection names and logs
    QList<Migration> migrations;

    int latestVersion() const;
};

/**
 * An SQLite file with per-thread connections.
 *
 * THREADING RULE: a Database (and the Library / ThumbnailCache built on it)
 * may be used from any number of threads at once. Every thread gets its own
 * SQLite connection, opened on first use and closed when that thread's
 * QThread finishes or is destroyed, or when the Database is destroyed.
 * QSqlDatabase handles returned by connection() belong to the calling thread:
 * never store one or hand it to another thread. Writers are serialised by
 * SQLite (BEGIN IMMEDIATE + busy timeout); readers see the last committed
 * state and never block writers (WAL). For best results write from a single
 * worker thread and read from any thread.
 *
 * Every write method takes the calling thread's Transaction; nested
 * Transactions on one thread become savepoints.
 *
 * ":memory:" opens a private shared-cache in-memory database: fine for
 * single-threaded use and tests. Shared cache uses table locks instead of
 * WAL, so concurrent reads during a write fail fast there; use a file for
 * multi-threaded use.
 */
class Database : public std::enable_shared_from_this<Database>
{
    struct PrivateTag {
    };

public:
    enum class OpenStatus {
        Opened, ///< existing file, possibly migrated
        Created, ///< new file
        Recovered, ///< the existing file was unusable and was moved aside; a new one was created
    };

    struct Options {
        int busyTimeoutMs = 5000;
        bool quickCheck = false; ///< run PRAGMA quick_check on open (reads the whole file)
    };

    /// Open or create the file at path (or ":memory:"), apply migrations.
    /// A file that is not a database, is corrupt, was marked corrupt, has a
    /// newer schema, or fails to migrate is moved aside to
    /// "<path>.corrupt-<timestamp>" and recreated: the store is a cache.
    /// Returns nullptr and sets error when even a fresh file cannot be opened.
    static std::shared_ptr<Database> open(const QString &path, const Schema &schema, const Options &options, QString *error = nullptr);
    static std::shared_ptr<Database> open(const QString &path, const Schema &schema, QString *error = nullptr);

    Database(PrivateTag, const QString &path, const Schema &schema, const Options &options);
    ~Database();
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    QString path() const;
    bool isMemory() const;
    OpenStatus openStatus() const;
    int schemaVersion() const;

    /// The calling thread's open connection (created on first use).
    /// Invalid (and an error logged) if the file cannot be opened.
    QSqlDatabase connection() const;

    /// Number of currently open per-thread connections (diagnostics/tests).
    int connectionCount() const;

    /// Remember that the file is corrupt; the next open() moves it aside.
    void markCorrupt() const;
    /// True for SQLITE_CORRUPT / SQLITE_NOTADB errors.
    static bool isCorruptionError(const QSqlError &error);
    /// Log a failed query; marks the file corrupt if the error says so.
    void reportError(const QSqlError &error, const char *what) const;

    /// PRAGMA quick_check on the calling thread's connection.
    bool quickCheck() const;

private:
    friend class Transaction;
    struct ThreadConnection {
        QString name;
        int depth = 0; // transaction nesting depth
        QList<QMetaObject::Connection> hooks; // thread finished/destroyed
    };

    bool initialize(QString *error, bool *corrupt);
    QString openConnection(QString *error) const;
    void dropConnection(QThread *thread) const;
    int adjustDepth(int delta) const; // calling thread's nesting depth, returns the new value
    static bool moveAside(const QString &path);

    QString m_path;
    Schema m_schema;
    Options m_options;
    QString m_instanceId;
    QString m_anchor; // keeps a :memory: database alive
    OpenStatus m_status = OpenStatus::Opened;
    int m_version = 0;
    mutable QMutex m_mutex;
    mutable QHash<QThread *, ThreadConnection> m_connections;
};

/**
 * A write transaction on the calling thread's connection. The outermost one
 * is BEGIN IMMEDIATE (takes the write lock up front, waiting up to the busy
 * timeout); nested ones are savepoints. Rolls back unless commit() succeeds.
 * Must be created and destroyed on the same thread, never stored.
 */
class Transaction
{
public:
    explicit Transaction(const Database &db);
    ~Transaction();
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;

    bool isActive() const
    {
        return m_active;
    }
    bool commit();
    void rollback();

private:
    const Database &m_db;
    QSqlDatabase m_conn;
    int m_level = 0;
    bool m_active = false;
};

} // namespace store
