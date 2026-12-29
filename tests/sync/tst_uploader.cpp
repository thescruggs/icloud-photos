// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mutator.h>
#include <sync/syncengine.h>
#include <sync/uploader.h>

#include <icloud/photosclient.h>
#include <icloud/session.h>
#include <store/library.h>

#include "fakephotos.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace fake;
using sync::Uploader;
using Kind = icloud::PhotosError::Kind;

namespace
{

QByteArray jpegBytes(int n, char salt)
{
    QByteArray b("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00", 20);
    while (b.size() < n) {
        b.append(char((b.size() + salt) % 251));
    }
    b.append("\xFF\xD9", 2);
    return b;
}

} // namespace

class TestUploader : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<icloud::PhotosClient> client;
    std::shared_ptr<store::Library> lib;
    std::unique_ptr<sync::SyncEngine> engine;
    std::unique_ptr<sync::Mutator> mutator;
    FakeUploadTransport *transport = nullptr;
    std::unique_ptr<Uploader> uploader;

    QString file(const QString &name, int size = 4096, char salt = 0)
    {
        const QString path = dir->filePath(name);
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(name.endsWith(u".txt"_s) ? QByteArray("just text") : jpegBytes(size, salt));
        }
        return path;
    }

    QList<Uploader::FileResult> run(const QStringList &paths, qint64 albumId = 0, std::function<void(quint64)> during = {})
    {
        QSignalSpy finished(uploader.get(), &Uploader::finished);
        const quint64 id = uploader->upload(paths, albumId);
        if (during) {
            during(id);
        }
        if (finished.isEmpty() && !finished.wait(15000)) {
            qWarning() << "upload did not finish";
            return {};
        }
        if (finished.first().at(0).toULongLong() != id) {
            qWarning() << "wrong batch";
        }
        return finished.first().at(1).value<QList<Uploader::FileResult>>();
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<icloud::PhotosClient>(env->session.get());
        lib = store::Library::open(dir->filePath(u"library.sqlite"_s));
        QVERIFY(lib);
        env->server.addAlbum(albumRecord(u"AL"_s, u"Album"_s));
        engine = std::make_unique<sync::SyncEngine>(client.get(), lib);
        sync::SyncEngine::Options opts;
        opts.pollIntervalMs = 0;
        engine->setOptions(opts);
        QSignalSpy done(engine.get(), &sync::SyncEngine::finished);
        engine->syncNow();
        QVERIFY(done.wait(10000));
        mutator = std::make_unique<sync::Mutator>(client.get(), lib);
        auto t = std::make_unique<FakeUploadTransport>(&env->server);
        transport = t.get();
        uploader = std::make_unique<Uploader>(client.get(), lib, mutator.get(), std::move(t));
        uploader->setPollInterval(5);
        uploader->setIndexTimeout(2000);
    }

    void cleanup()
    {
        uploader.reset();
        mutator.reset();
        engine.reset();
        client.reset();
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        lib.reset();
        env.reset();
        dir.reset();
    }

    void capability()
    {
        const auto c = uploader->capability();
        QVERIFY(c.available);
        QVERIFY(c.maxFileSize > 0);
        QVERIFY(!c.intoSharedLibrary);
        QVERIFY(c.intoAlbum);

        SignedInSession other;
        other.apple.offerPhotosUpload = false;
        QVERIFY(other.start());
        icloud::PhotosClient otherClient(other.session.get());
        Uploader none(&otherClient, lib);
        QVERIFY(!none.capability().available);
        QVERIFY(!none.capability().reason.isEmpty());
    }

    void uploadsFilesWithProgressIntoTheStore()
    {
        const QStringList paths{file(u"one.jpg"_s, 3000, 1), file(u"two.jpg"_s, 5000, 2)};
        QSignalSpy progress(uploader.get(), &Uploader::progress);
        QSignalSpy perFile(uploader.get(), &Uploader::fileFinished);
        QSignalSpy assets(uploader.get(), &Uploader::assetsChanged);
        QSignalSpy busy(uploader.get(), &Uploader::busyChanged);
        const auto results = run(paths);
        QCOMPARE(results.size(), 2);
        for (const auto &r : results) {
            QVERIFY2(r.ok, qPrintable(r.message));
            QVERIFY(!r.duplicate);
            QVERIFY(r.assetId > 0);
            const auto a = lib->asset(r.assetId);
            QVERIFY(a);
            QCOMPARE(a->recordName, r.assetRecordName);
        }
        QCOMPARE(lib->asset(results.at(0).assetId)->filename, u"one.jpg"_s);
        QCOMPARE(perFile.size(), 2);
        QCOMPARE(assets.size(), 2);
        QVERIFY(progress.size() >= 6);
        // Overall bytes grow to the batch total.
        const auto last = progress.last();
        QCOMPARE(last.at(1).toInt(), 1);
        QCOMPARE(last.at(2).toInt(), 2);
        QCOMPARE(last.at(5).toLongLong(), last.at(6).toLongLong());
        QCOMPARE(busy.size(), 2);
        // The records were looked up until queryable (the fake hides them once).
        QVERIFY(env->server.matching(u"/records/lookup"_s).size() >= 4);
        // The next incremental run does not duplicate them.
        QSignalSpy done(engine.get(), &sync::SyncEngine::finished);
        engine->syncNow();
        QVERIFY(done.wait(10000));
        QCOMPARE(lib->count(store::View::timeline()), 2);
    }

    void uploadIntoAlbum()
    {
        const qint64 al = lib->album(u"PrimarySync"_s, u"AL"_s)->id;
        QSignalSpy albums(uploader.get(), &Uploader::albumsChanged);
        const auto results = run({file(u"a.jpg"_s)}, al);
        QCOMPARE(results.size(), 1);
        QVERIFY2(results.first().ok, qPrintable(results.first().message));
        QVERIFY(results.first().addedToAlbum);
        QVERIFY(env->server.hasRelation(results.first().assetRecordName, u"AL"_s));
        QCOMPARE(lib->albumMembers(u"PrimarySync"_s, u"AL"_s).size(), 1);
    }

    void duplicateIsReported()
    {
        const QString path = file(u"same.jpg"_s);
        const auto first = run({path});
        QVERIFY(first.first().ok);
        const auto second = run({path});
        QCOMPARE(second.size(), 1);
        QVERIFY(second.first().ok);
        QVERIFY(second.first().duplicate);
        QCOMPARE(second.first().assetRecordName, first.first().assetRecordName);
        QCOMPARE(second.first().assetId, first.first().assetId);
        QCOMPARE(env->server.uploadCounter, 1);
    }

    void rejectionAndPreCheck()
    {
        env->server.putAssetStatus = 503;
        const auto results = run({file(u"notes.txt"_s), file(u"x.jpg"_s)});
        QCOMPARE(results.size(), 2);
        QVERIFY(!results.at(0).ok);
        QCOMPARE(results.at(0).error.kind, Kind::InvalidInput);
        QVERIFY(!results.at(1).ok);
        QCOMPARE(results.at(1).error.kind, Kind::Rejected);
        QVERIFY(!results.at(1).message.isEmpty());
        QCOMPARE(env->server.matching(u"/photosupload/createUploadUrl"_s).size(), 1); // the text file never left
        QCOMPARE(lib->count(store::View::timeline()), 0);
    }

    void cancelStopsTheBatch()
    {
        transport->hold = true;
        const auto results = run({file(u"a.jpg"_s), file(u"b.jpg"_s, 4096, 3)}, 0, [&](quint64 id) {
            QTRY_VERIFY(!transport->held.isEmpty());
            uploader->cancel(id);
        });
        QCOMPARE(results.size(), 2);
        for (const auto &r : results) {
            QVERIFY(!r.ok);
            QCOMPARE(r.error.kind, Kind::Cancelled);
        }
        transport->release();
        QTest::qWait(20);
        QVERIFY(env->server.matching(u"/photosupload/putAsset"_s).isEmpty());
        QCOMPARE(transport->urls.size(), 1); // the second file was never sent
    }

    void slowIndexingLeavesItToTheNextSync()
    {
        env->server.uploadIndexDelayLookups = 1000;
        uploader->setIndexTimeout(40);
        const auto results = run({file(u"slow.jpg"_s)});
        QVERIFY(results.first().ok);
        QCOMPARE(results.first().assetId, 0);
        QVERIFY(results.first().message.contains(u"next sync"_s));
        // The change feed brings it in.
        QSignalSpy done(engine.get(), &sync::SyncEngine::finished);
        engine->syncNow();
        QVERIFY(done.wait(10000));
        QVERIFY(lib->assetId(u"PrimarySync"_s, results.first().assetRecordName) > 0);
    }
};

QTEST_GUILESS_MAIN(TestUploader)
#include "tst_uploader.moc"
