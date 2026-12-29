// SPDX-License-Identifier: GPL-3.0-or-later
#include "testdata.h"

#include <store/library.h>

#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QTest>

using namespace store;
using namespace Qt::StringLiterals;

class BulkTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    // 50k assets x 6 resources in one upsert call. The time bound catches a
    // gross slowdown; it cannot by itself catch a missing transaction, because
    // WAL autocommits with synchronous=NORMAL cost only ~6 us each (measured:
    // 35k autocommit inserts in ~220 ms). bulkUpsertIsAtomic() catches that.
    void bulkInsert50k()
    {
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"bulk.sqlite"_s));
        QVERIFY(lib);
        testdata::Options o;
        o.count = 50000;
        o.distinctTimes = 20000;
        const QList<Asset> assets = testdata::makeAssets(o);

        QElapsedTimer t;
        t.start();
        const auto r = lib->upsertAssets(assets);
        const qint64 insertMs = t.elapsed();
        QVERIFY(r.ok);
        QCOMPARE(r.written, 50000);
        qInfo("bulk insert of 50000 assets (300000 resources): %lld ms", insertMs);

        t.restart();
        QVERIFY(lib->upsertAssets(assets).ok);
        qInfo("bulk re-upsert of 50000 existing assets: %lld ms", t.elapsed());

        QVERIFY2(insertMs < 10000, "bulk upsert too slow: is it still one transaction?");
        QCOMPARE(lib->count(View::timeline()) + lib->count(View::hiddenAssets()) + lib->count(View::recentlyDeleted()), 50000);
    }

    // A failure in the middle of a 50k batch must leave nothing behind:
    // this is what proves the batch is one transaction.
    void bulkUpsertIsAtomic()
    {
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"atomic.sqlite"_s));
        QVERIFY(lib);
        testdata::Options o;
        o.count = 50000;
        QList<Asset> assets = testdata::makeAssets(o);
        assets[40000].recordName = QString(); // NULL violates NOT NULL
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"upsert asset failed.*"_s));
        const auto r = lib->upsertAssets(assets);
        QVERIFY(!r.ok);
        QCOMPARE(lib->count(View::timeline()) + lib->count(View::hiddenAssets()) + lib->count(View::recentlyDeleted()), 0);
        QVERIFY(lib->zones().isEmpty()); // the zone created on the way is rolled back too
    }

    // Opt-in: NIMBUS_STORE_BENCH=1. 200k assets inserted in sync-sized pages,
    // then the grid queries at the deep end of the timeline.
    void benchmark200k()
    {
        if (qEnvironmentVariableIntValue("NIMBUS_STORE_BENCH") == 0) {
            QSKIP("set NIMBUS_STORE_BENCH=1 to run the 200k benchmark");
        }
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"bench.sqlite"_s));
        QVERIFY(lib);
        testdata::Options o;
        o.count = 200000;
        o.distinctTimes = 150000;
        const QList<Asset> assets = testdata::makeAssets(o);

        QElapsedTimer t;
        t.start();
        for (qsizetype i = 0; i < assets.size(); i += 5000) {
            QVERIFY(lib->upsertAssets(assets.mid(i, 5000)).ok);
        }
        qInfo("insert 200000 assets in pages of 5000: %lld ms", t.elapsed());

        // Re-open so nothing is warm in this connection's page cache.
        const QString path = lib->database()->path();
        lib.reset();
        t.restart();
        lib = Library::open(path);
        QVERIFY(lib);
        qInfo("re-open: %lld ms", t.elapsed());

        const View timeline = View::timeline();
        auto timeIt = [&](const char *what, const std::function<void()> &fn) {
            QElapsedTimer e;
            e.start();
            fn();
            qInfo("%s: %.2f ms", what, double(e.nsecsElapsed()) / 1e6);
        };
        int n = 0;
        timeIt("count(timeline)", [&] {
            n = lib->count(timeline);
        });
        qInfo("timeline size: %d", n);
        QVERIFY(n > 150000);
        timeIt("sections(timeline)", [&] {
            QVERIFY(!lib->sections(timeline).isEmpty());
        });
        timeIt("pageIds(timeline, offset 0, 200)", [&] {
            QCOMPARE(lib->pageIds(timeline, 0, 200).size(), 200);
        });
        timeIt("page(timeline, offset 0, 200) with resources", [&] {
            QCOMPARE(lib->page(timeline, 0, 200).size(), 200);
        });
        timeIt("pageIds(timeline, deep offset, 200)", [&] {
            QCOMPARE(lib->pageIds(timeline, n - 200, 200).size(), 200);
        });
        QList<Asset> deep;
        timeIt("page(timeline, deep offset, 200) with resources", [&] {
            deep = lib->page(timeline, n - 200, 200);
        });
        QCOMPARE(deep.size(), 200);
        timeIt("indexOf(last asset)", [&] {
            QCOMPARE(lib->indexOf(timeline, deep.constLast().id), n - 1);
        });
        timeIt("count(videos)", [&] {
            lib->count(View::media(MediaKind::Video));
        });
        timeIt("page(videos, deep offset, 200)", [&] {
            const int v = lib->count(View::media(MediaKind::Video));
            QCOMPARE(lib->page(View::media(MediaKind::Video), v - 200, 200).size(), 200);
        });
        timeIt("count(favorites) + sections(favorites)", [&] {
            lib->count(View::favorites());
            lib->sections(View::favorites());
        });
    }
};

QTEST_GUILESS_MAIN(BulkTest)
#include "tst_bulk.moc"
