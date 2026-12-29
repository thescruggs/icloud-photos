// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QMutex>
#include <QString>
#include <QStringList>

#include <memory>

namespace store
{
class Library;
class ThumbnailCache;
}

/**
 * Where each Apple account's local data lives: one library and one thumbnail
 * cache per account, so another account can never see them.
 *
 *   <dataRoot>/accounts/<key>/library.sqlite
 *   <cacheRoot>/accounts/<key>/thumbnails/
 *
 * The key is HMAC-SHA256(dsid) under a random per-installation salt
 * (<dataRoot>/accounts/.salt), truncated to 32 hex digits: stable for an
 * account on this machine, and neither the Apple ID nor the dsid can be read
 * back from a directory name. Downloaded originals are never stored here.
 *
 * Thread-safe. remove() and removeLegacy() touch the disk: run them on a
 * worker thread.
 */
class AccountStorage
{
public:
    AccountStorage(const QString &dataRoot, const QString &cacheRoot);

    /// QStandardPaths AppDataLocation / CacheLocation of the running application.
    static std::shared_ptr<AccountStorage> standard();

    QString dataRoot() const;
    QString cacheRoot() const;

    /// The directory key of an account; empty for an empty dsid or when the salt cannot be created.
    QString keyFor(const QString &dsid) const;

    QString libraryPath(const QString &key) const;
    QString thumbnailDirectory(const QString &key) const;

    struct Opened {
        std::shared_ptr<store::Library> library;
        std::shared_ptr<store::ThumbnailCache> cache;
        QString error;
    };
    /// Open (creating if needed) the account's library and cache.
    Opened open(const QString &key) const;

    /// Keys that have a directory under either root.
    QStringList keys() const;
    /// Delete the account's library and thumbnail cache. Returns false if anything was left behind.
    bool remove(const QString &key) const;
    /// Delete the single library and cache of builds before per-account storage, if present.
    void removeLegacy() const;

private:
    QByteArray salt() const;

    QString m_dataRoot;
    QString m_cacheRoot;
    mutable QMutex m_mutex;
    mutable QByteArray m_salt;
};
