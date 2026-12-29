// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/thumbnailcache.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
ThumbnailKey key(int i, const QString &checksum = u"c"_s)
{
    return {u"PrimarySync"_s, u"asset-%1"_s.arg(i), ResourceKind::Thumbnail, checksum};
}

QByteArray blob(int size, char fill)
{
    return QByteArray(size, fill);
}
} // namespace

class ThumbnailCacheTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void putGet()
    {
        QTemporaryDir dir;
        auto cache = ThumbnailCache::open(dir.path(), 1 << 20);
        QVERIFY(cache);
        QVERIFY(!cache->get(key(1)));
        QVERIFY(cache->put(key(1), "jpegdata"));
        QCOMPARE(cache->get(key(1)).value(), QByteArray("jpegdata"));
        QCOMPARE(cache->totalSize(), 8);
        QCOMPARE(cache->entryCount(), 1);

        // Sharded layout.
        const QString path = cache->lookup(key(1));
        const QString hash = key(1).hash();
        QCOMPARE(path, dir.path() + u'/' + hash.left(2) + u'/' + hash.mid(2, 2) + u'/' + hash + u".jpg"_s);
        QVERIFY(QFileInfo::exists(path));

        // A different checksum (edited photo) is a different entry.
        QVERIFY(!cache->get(key(1, u"edited"_s)));
        QVERIFY(cache->put(key(1, u"edited"_s), "edited!"));
        QCOMPARE(cache->entryCount(), 2);

        // Overwrite keeps one entry and fixes the total.
        QVERIFY(cache->put(key(1), "jpegdata-v2"));
        QCOMPARE(cache->entryCount(), 2);
        QCOMPARE(cache->totalSize(), 11 + 7);

        QCOMPARE(cache->removeAsset(u"PrimarySync"_s, u"asset-1"_s), 2);
        QCOMPARE(cache->entryCount(), 0);
        QVERIFY(!QFileInfo::exists(path));

        QVERIFY(cache->put(key(2), "x"));
        QVERIFY(cache->remove(key(2)));
        QVERIFY(!cache->get(key(2)));
        QCOMPARE(cache->totalSize(), 0);
    }

    void evictsLeastRecentlyUsed()
    {
        QTemporaryDir dir;
        auto cache = ThumbnailCache::open(dir.path(), 300);
        QVERIFY(cache);
        QVERIFY(cache->put(key(1), blob(100, 'a')));
        QVERIFY(cache->put(key(2), blob(100, 'b')));
        QVERIFY(cache->put(key(3), blob(100, 'c')));
        QVERIFY(cache->get(key(1))); // 1 is now more recent than 2 and 3
        QVERIFY(!cache->lookup(key(3)).isEmpty()); // 3 more recent than 2
        QVERIFY(cache->put(key(4), blob(100, 'd'))); // evicts 2
        QVERIFY(!cache->get(key(2)));
        QVERIFY(cache->get(key(1)));
        QVERIFY(cache->get(key(3)));
        QVERIFY(cache->get(key(4)));
        QCOMPARE(cache->totalSize(), 300);

        // Use order is now 1, 3, 4 (oldest first).
        QVERIFY(cache->get(key(4)));
        QVERIFY(cache->put(key(5), blob(150, 'e'))); // needs 150: evicts 1 (oldest) and 3
        QVERIFY(!cache->get(key(1)));
        QVERIFY(!cache->get(key(3)));
        QVERIFY(cache->get(key(4)));
        QVERIFY(cache->get(key(5)));
        QCOMPARE(cache->totalSize(), 250);
    }

    void enforcesCap()
    {
        QTemporaryDir dir;
        const qint64 cap = 10000;
        auto cache = ThumbnailCache::open(dir.path(), cap);
        QVERIFY(cache);
        QVERIFY(!cache->put(key(0), blob(int(cap) + 1, 'x'))); // larger than the cap: refused
        for (int i = 0; i < 500; ++i) {
            QVERIFY(cache->put(key(i), blob(100 + (i * 37) % 400, 'x')));
            QVERIFY(cache->totalSize() <= cap);
        }
        // The index total matches the files on disk.
        qint64 onDisk = 0;
        int files = 0;
        QDir root(dir.path());
        for (const QString &a : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QDir da(root.filePath(a));
            for (const QString &b : da.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                for (const QFileInfo &fi : QDir(da.filePath(b)).entryInfoList(QDir::Files)) {
                    onDisk += fi.size();
                    ++files;
                }
            }
        }
        QCOMPARE(onDisk, cache->totalSize());
        QCOMPARE(files, cache->entryCount());

        QVERIFY(cache->setCapacity(1000));
        QVERIFY(cache->totalSize() <= 1000);
        QVERIFY(cache->clear());
        QCOMPARE(cache->totalSize(), 0);
        QCOMPARE(ThumbnailCache::DefaultCapacity, qint64(2) * 1024 * 1024 * 1024);
    }

    void recoversWhenFilesVanish()
    {
        QTemporaryDir dir;
        {
            auto cache = ThumbnailCache::open(dir.path(), 1 << 20);
            for (int i = 0; i < 10; ++i) {
                QVERIFY(cache->put(key(i), blob(100, 'x')));
            }
            QCOMPARE(cache->totalSize(), 1000);
        }
        // Delete some files and a whole shard directory behind the cache's back.
        QVERIFY(QFile::remove(ThumbnailCache::open(dir.path())->filePath(key(3))));
        const QString shard = QFileInfo(ThumbnailCache::open(dir.path())->filePath(key(5))).absolutePath();
        QVERIFY(QDir(shard).removeRecursively());

        auto cache = ThumbnailCache::open(dir.path(), 1 << 20);
        QCOMPARE(cache->totalSize(), 1000); // nothing stat()ed at open
        QVERIFY(!cache->get(key(3)));
        QVERIFY(cache->lookup(key(5)).isEmpty());
        QCOMPARE(cache->entryCount(), 8);
        QCOMPARE(cache->totalSize(), 800);
        QVERIFY(cache->put(key(5), blob(50, 'y'))); // recreates the shard directory
        QCOMPARE(cache->get(key(5)).value(), blob(50, 'y'));

        // Losing the index empties the cache instead of leaving untracked files.
        cache.reset();
        QVERIFY(QFile::remove(dir.filePath(u"index.sqlite"_s)));
        QFile::remove(dir.filePath(u"index.sqlite-wal"_s));
        QFile::remove(dir.filePath(u"index.sqlite-shm"_s));
        cache = ThumbnailCache::open(dir.path(), 1 << 20);
        QCOMPARE(cache->entryCount(), 0);
        QVERIFY(!cache->get(key(1)));
        QVERIFY(!QFileInfo::exists(cache->filePath(key(1))));
    }

    void usePersistsAcrossReopen()
    {
        QTemporaryDir dir;
        {
            auto cache = ThumbnailCache::open(dir.path(), 300);
            QVERIFY(cache->put(key(1), blob(100, 'a')));
            QVERIFY(cache->put(key(2), blob(100, 'b')));
            QVERIFY(cache->put(key(3), blob(100, 'c')));
            QVERIFY(cache->get(key(1))); // pending use, flushed on destruction
        }
        auto cache = ThumbnailCache::open(dir.path(), 300);
        QVERIFY(cache->put(key(4), blob(100, 'd')));
        QVERIFY(!cache->get(key(2)));
        QVERIFY(cache->get(key(1)));
    }
};

QTEST_GUILESS_MAIN(ThumbnailCacheTest)
#include "tst_thumbnailcache.moc"
