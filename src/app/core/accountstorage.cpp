// SPDX-License-Identifier: GPL-3.0-or-later
#include "accountstorage.h"

#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcStorage, "nimbus.app.storage", QtInfoMsg)

namespace
{
constexpr int kSaltBytes = 32;
constexpr int kKeyHexDigits = 32;

bool isKey(const QString &name)
{
    if (name.size() != kKeyHexDigits) {
        return false;
    }
    for (const QChar c : name) {
        if (!((c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f'))) {
            return false;
        }
    }
    return true;
}
} // namespace

AccountStorage::AccountStorage(const QString &dataRoot, const QString &cacheRoot)
    : m_dataRoot(dataRoot)
    , m_cacheRoot(cacheRoot)
{
}

std::shared_ptr<AccountStorage> AccountStorage::standard()
{
    return std::make_shared<AccountStorage>(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation),
                                            QStandardPaths::writableLocation(QStandardPaths::CacheLocation));
}

QString AccountStorage::dataRoot() const
{
    return m_dataRoot;
}

QString AccountStorage::cacheRoot() const
{
    return m_cacheRoot;
}

QByteArray AccountStorage::salt() const
{
    QMutexLocker lock(&m_mutex);
    if (!m_salt.isEmpty()) {
        return m_salt;
    }
    const QString dir = m_dataRoot + u"/accounts"_s;
    const QString path = dir + u"/.salt"_s;
    QFile in(path);
    if (in.open(QIODevice::ReadOnly)) {
        const QByteArray data = in.readAll();
        if (data.size() == kSaltBytes) {
            m_salt = data;
            return m_salt;
        }
        qCWarning(lcStorage) << "account salt is unusable; creating a new one";
    }
    if (!QDir().mkpath(dir)) {
        qCWarning(lcStorage) << "cannot create" << dir;
        return {};
    }
    QByteArray fresh(kSaltBytes, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(fresh.data()), kSaltBytes / int(sizeof(quint32)));
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly) || out.write(fresh) != fresh.size() || !out.commit()) {
        qCWarning(lcStorage) << "cannot write the account salt";
        return {};
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    m_salt = fresh;
    return m_salt;
}

QString AccountStorage::keyFor(const QString &dsid) const
{
    if (dsid.isEmpty()) {
        return {};
    }
    const QByteArray s = salt();
    if (s.isEmpty()) {
        return {};
    }
    const QByteArray mac = QMessageAuthenticationCode::hash(QByteArray("nimbus-account:" + dsid.toUtf8()), s, QCryptographicHash::Sha256);
    return QString::fromLatin1(mac.toHex().left(kKeyHexDigits));
}

QString AccountStorage::libraryPath(const QString &key) const
{
    return m_dataRoot + u"/accounts/"_s + key + u"/library.sqlite"_s;
}

QString AccountStorage::thumbnailDirectory(const QString &key) const
{
    return m_cacheRoot + u"/accounts/"_s + key + u"/thumbnails"_s;
}

AccountStorage::Opened AccountStorage::open(const QString &key) const
{
    Opened out;
    if (!isKey(key)) {
        out.error = u"invalid account key"_s;
        return out;
    }
    const QString libPath = libraryPath(key);
    if (!QDir().mkpath(QFileInfo(libPath).absolutePath())) {
        out.error = u"cannot create the account directory"_s;
        return out;
    }
    QString error;
    out.library = store::Library::open(libPath, &error);
    if (!out.library) {
        out.error = u"cannot open the library: "_s + error;
        return out;
    }
    out.cache = store::ThumbnailCache::open(thumbnailDirectory(key), store::ThumbnailCache::DefaultCapacity, &error);
    if (!out.cache) {
        out.error = u"cannot open the thumbnail cache: "_s + error;
        out.library.reset();
    }
    return out;
}

QStringList AccountStorage::keys() const
{
    QStringList out;
    for (const QString &root : {m_dataRoot, m_cacheRoot}) {
        const QStringList dirs = QDir(root + u"/accounts"_s).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &d : dirs) {
            if (isKey(d) && !out.contains(d)) {
                out.append(d);
            }
        }
    }
    return out;
}

bool AccountStorage::remove(const QString &key) const
{
    if (!isKey(key)) {
        return false;
    }
    bool ok = true;
    for (const QString &root : {m_dataRoot, m_cacheRoot}) {
        QDir dir(root + u"/accounts/"_s + key);
        if (dir.exists() && !dir.removeRecursively()) {
            ok = false;
        }
    }
    if (ok) {
        qCInfo(lcStorage) << "removed the local data of an account";
    } else {
        qCWarning(lcStorage) << "removed the local data of an account, but some files were left behind";
    }
    return ok;
}

void AccountStorage::removeLegacy() const
{
    const QString lib = m_dataRoot + u"/library.sqlite"_s;
    bool any = false;
    for (const QString &suffix : {u""_s, u"-wal"_s, u"-shm"_s, u"-journal"_s}) {
        if (QFile::exists(lib + suffix)) {
            any = QFile::remove(lib + suffix) || any;
        }
    }
    QDir thumbs(m_cacheRoot + u"/thumbnails"_s);
    if (thumbs.exists()) {
        any = thumbs.removeRecursively() || any;
    }
    if (any) {
        qCInfo(lcStorage) << "removed the library and thumbnails of an older version (they were not per account)";
    }
}
