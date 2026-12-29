// SPDX-License-Identifier: GPL-3.0-or-later
#include "testdata.h"

#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QAtomicInt>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

using namespace store;
using namespace Qt::StringLiterals;

class ThreadingTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    // A worker writes batches in transactions while the main thread and a
    // second reader thread page through the timeline. Readers must never see
    // an error or a half-written batch.
    void readWhileWrite()
    {
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"lib.sqlite"_s));
        QVERIFY(lib);
        constexpr int Batches = 30;
        constexpr int BatchSize = 1000;

        QAtomicInt writerDone = 0;
        QAtomicInt writerOk = 1;
        QThread *writer = QThread::create([&] {
            for (int b = 0; b < Batches; ++b) {
                testdata::Options o;
                o.count = BatchSize;
                o.seed = quint32(b + 1);
                o.prefix = u"b%1"_s.arg(b);
                o.hiddenPercent = 0;
                o.deletedPercent = 0;
                if (!lib->upsertAssets(testdata::makeAssets(o)).ok) {
                    writerOk = 0;
                }
            }
            writerDone = 1;
        });

        QAtomicInt otherReads = 0;
        QAtomicInt otherErrors = 0;
        QThread *reader = QThread::create([&] {
            const View v = View::timeline();
            while (!writerDone.loadAcquire()) {
                const int n = lib->count(v);
                if (n < 0 || n % BatchSize != 0) {
                    otherErrors.ref();
                }
                if (n > 0 && lib->page(v, n / 2, 100).isEmpty()) {
                    otherErrors.ref();
                }
                otherReads.ref();
            }
        });

        writer->start();
        reader->start();
        const View v = View::timeline();
        int reads = 0;
        int last = 0;
        while (!writerDone.loadAcquire()) {
            const int n = lib->count(v);
            QVERIFY2(n >= 0, "count failed during write");
            QCOMPARE(n % BatchSize, 0); // batches are atomic
            QVERIFY(n >= last); // never goes back
            last = n;
            const QList<MonthSection> sections = lib->sections(v);
            int total = 0;
            for (const MonthSection &s : sections) {
                total += s.count;
            }
            QVERIFY(total >= n); // same or a later snapshot
            ++reads;
        }
        QVERIFY(writer->wait(60000));
        QVERIFY(reader->wait(60000));
        QVERIFY(writerOk.loadAcquire());
        QCOMPARE(otherErrors.loadAcquire(), 0);
        qInfo("main thread reads: %d, reader thread reads: %d", reads, otherReads.loadAcquire());
        QVERIFY(reads > 0);
        QCOMPARE(lib->count(v), Batches * BatchSize);
        delete writer;
        delete reader;
        QCOMPARE(lib->database()->connectionCount(), 1); // worker connections closed
    }

    void thumbnailCacheFromManyThreads()
    {
        QTemporaryDir dir;
        auto cache = ThumbnailCache::open(dir.path(), 64 * 1024);
        QVERIFY(cache);
        QList<QThread *> threads;
        QAtomicInt failures = 0;
        for (int t = 0; t < 4; ++t) {
            threads.append(QThread::create([&, t] {
                for (int i = 0; i < 300; ++i) {
                    const ThumbnailKey k{u"PrimarySync"_s, u"t%1-%2"_s.arg(t).arg(i), ResourceKind::Thumbnail, u"c"_s};
                    if (!cache->put(k, QByteArray(500, char('a' + t)))) {
                        failures.ref();
                    }
                    cache->get(k);
                    cache->get(ThumbnailKey{u"PrimarySync"_s, u"t%1-%2"_s.arg((t + 1) % 4).arg(i), ResourceKind::Thumbnail, u"c"_s});
                }
            }));
        }
        for (QThread *t : threads) {
            t->start();
        }
        for (QThread *t : threads) {
            QVERIFY(t->wait(60000));
            delete t;
        }
        QCOMPARE(failures.loadAcquire(), 0);
        QVERIFY(cache->totalSize() <= 64 * 1024);
        QVERIFY(cache->totalSize() > 0);
    }
};

QTEST_GUILESS_MAIN(ThreadingTest)
#include "tst_threading.moc"
