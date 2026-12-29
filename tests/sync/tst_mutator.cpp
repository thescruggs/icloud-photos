// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/mutator.h>
#include <sync/syncengine.h>

#include <icloud/photosclient.h>
#include <icloud/session.h>
#include <store/library.h>

#include "fakephotos.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace fake;
using sync::Mutator;
using sync::SyncEngine;
using Kind = icloud::PhotosError::Kind;

namespace
{

PhotoSpec photo(int i)
{
    PhotoSpec s;
    s.asset = u"A-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.filename = u"IMG_%1.HEIC"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.assetDateMs = 1500000000000 + qint64(i) * 60000;
    s.addedDateMs = s.assetDateMs + 1000;
    return s;
}

} // namespace

class TestMutator : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<icloud::PhotosClient> client;
    std::shared_ptr<store::Library> lib;
    std::unique_ptr<SyncEngine> engine;
    std::unique_ptr<Mutator> mutator;

    bool sync()
    {
        QSignalSpy finished(engine.get(), &SyncEngine::finished);
        engine->syncNow();
        return finished.wait(15000) && finished.first().first().toBool();
    }

    Mutator::Result wait(quint64 id)
    {
        Mutator::Result out;
        bool done = false;
        auto c = connect(mutator.get(), &Mutator::finished, this, [&](const Mutator::Result &r) {
            if (r.id == id) {
                out = r;
                done = true;
            }
        });
        QElapsedTimer t;
        t.start();
        while (!done && t.elapsed() < 10000) {
            QTest::qWait(2);
        }
        disconnect(c);
        if (!done) {
            out.message = u"test timeout"_s;
        }
        return out;
    }

    qint64 assetId(int i) const
    {
        return lib->assetId(u"PrimarySync"_s, photo(i).asset);
    }

    int modifies() const
    {
        return int(env->server.matching(u"/records/modify"_s).size());
    }

    qint64 albumId(const QString &record) const
    {
        const auto a = lib->album(u"PrimarySync"_s, record);
        return a ? a->id : 0;
    }

    QStringList members(const QString &album) const
    {
        QStringList out;
        for (const auto &m : lib->albumMembers(u"PrimarySync"_s, album)) {
            out << m.assetRecordName;
        }
        out.sort();
        return out;
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<icloud::PhotosClient>(env->session.get());
        icloud::PhotosClient::RetryPolicy policy;
        policy.baseDelayMs = 5;
        policy.maxDelayMs = 50;
        policy.maxNetworkRetries = 1;
        client->setRetryPolicy(policy);
        lib = store::Library::open(dir->filePath(u"library.sqlite"_s));
        QVERIFY(lib);
        engine = std::make_unique<SyncEngine>(client.get(), lib);
        SyncEngine::Options opts;
        opts.pollIntervalMs = 0;
        opts.offlineRetryMs = 0;
        engine->setOptions(opts);
        mutator = std::make_unique<Mutator>(client.get(), lib);
        for (int i = 0; i < 6; ++i) {
            env->server.addPhoto(photo(i));
        }
        env->server.addAlbum(albumRecord(u"AL"_s, u"Album"_s));
        env->server.addAlbum(albumRecord(u"FOLDER"_s, u"Trips"_s, 3));
        env->server.addRelation(u"A-0000"_s, u"AL"_s, 1);
        QVERIFY(sync());
        QVERIFY(assetId(0) > 0);
        QVERIFY(albumId(u"AL"_s) > 0);
        env->server.requests.clear();
    }

    void cleanup()
    {
        mutator.reset();
        engine.reset();
        client.reset();
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        lib.reset();
        env.reset();
        dir.reset();
    }

    void favoriteIsAppliedOnlyAfterConfirmation()
    {
        const qint64 id = assetId(1);
        bool sawStoreDuringRequest = true;
        env->server.beforeModify = [&]() {
            sawStoreDuringRequest = lib->asset(id)->favorite; // must still be false: nothing optimistic
        };
        QSignalSpy changed(mutator.get(), &Mutator::assetsChanged);
        QSignalSpy busy(mutator.get(), &Mutator::assetBusyChanged);
        const quint64 op = mutator->setFavorite(id, true);
        QVERIFY(mutator->isAssetBusy(id));
        QVERIFY(mutator->isBusy());
        QVERIFY(!lib->asset(id)->favorite);
        const auto r = wait(op);
        QVERIFY2(r.ok, qPrintable(r.message));
        QVERIFY(!sawStoreDuringRequest);
        QCOMPARE(r.assetIds, QList<qint64>{id});
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(lib->asset(id)->changeTag, env->server.assetTag(photo(1).asset)); // the server's new tag
        QVERIFY(env->server.isFavorite(photo(1).asset));
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.first().first().toString(), u"PrimarySync"_s);
        QVERIFY(!mutator->isAssetBusy(id));
        QVERIFY(!mutator->isBusy());
        QCOMPARE(busy.size(), 2);
        QCOMPARE(modifies(), 1);
    }

    void conflictRefreshesAndRetriesOnce()
    {
        const qint64 id = assetId(1);
        // Another device toggles it twice: the stored tag is stale, the value unchanged.
        env->server.deviceSetsFavorite(photo(1).asset, true);
        env->server.deviceSetsFavorite(photo(1).asset, false);
        const auto r = wait(mutator->setFavorite(id, true));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(r.conflictRetries, 1);
        QCOMPARE(modifies(), 2);
        QCOMPARE(env->server.matching(u"/records/lookup"_s).size(), 1);
        QVERIFY(env->server.isFavorite(photo(1).asset));
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(lib->asset(id)->changeTag, env->server.assetTag(photo(1).asset));
    }

    void conflictWhenAlreadyAsAsked()
    {
        const qint64 id = assetId(1);
        env->server.deviceSetsFavorite(photo(1).asset, true);
        const auto r = wait(mutator->setFavorite(id, true));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(modifies(), 1); // nothing resent
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(lib->asset(id)->changeTag, env->server.assetTag(photo(1).asset));
    }

    void secondConflictFails()
    {
        const qint64 id = assetId(1);
        // Every write races another device that keeps changing the record.
        env->server.beforeModify = [&]() {
            env->server.deviceSetsFavorite(photo(1).asset, false);
        };
        const auto r = wait(mutator->setFavorite(id, true));
        QVERIFY(!r.ok);
        QCOMPARE(r.error.kind, Kind::Conflict);
        QVERIFY(r.message.contains(u"another device"_s));
        QCOMPARE(r.conflictRetries, 1);
        QCOMPARE(modifies(), 2);
        QVERIFY(!env->server.isFavorite(photo(1).asset));
        QVERIFY(!lib->asset(id)->favorite);
    }

    void lostAnswerIsResolvedByLookup()
    {
        const qint64 id = assetId(2);
        // The write is applied but its answer is lost.
        bool once = true;
        env->server.interceptor = [&](const HttpRequest &r) -> std::optional<HttpResponse> {
            if (once && r.url.path().endsWith("/records/modify"_L1)) {
                once = false;
                env->server.handleModify(QJsonDocument::fromJson(r.body).object(), u"PrimarySync"_s);
                return emptyResponse(503);
            }
            return std::nullopt;
        };
        auto r = wait(mutator->setFavorite(id, true));
        QVERIFY2(r.ok, qPrintable(r.message));
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(modifies(), 1);

        // Not applied and no answer: OutcomeUnknown, the store keeps the server's state.
        env->server.scripted.push_back({u"/records/modify"_s, emptyResponse(503)});
        r = wait(mutator->setFavorite(id, false));
        QVERIFY(!r.ok);
        QCOMPARE(r.error.kind, Kind::OutcomeUnknown);
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(modifies(), 2);
    }

    void operationsOnOneRecordAreSerialised()
    {
        const qint64 id = assetId(3);
        const quint64 a = mutator->setFavorite(id, true);
        const quint64 b = mutator->setFavorite(id, false);
        const quint64 c = mutator->setFavorite(id, true);
        const auto rc = wait(c);
        QVERIFY2(rc.ok, qPrintable(rc.message));
        QCOMPARE(rc.conflictRetries, 0); // each used the previous one's new tag
        QCOMPARE(modifies(), 3);
        QVERIFY(env->server.isFavorite(photo(3).asset));
        QVERIFY(lib->asset(id)->favorite);
        Q_UNUSED(a)
        Q_UNUSED(b)
        // Request order follows call order.
        const auto reqs = env->server.matching(u"/records/modify"_s);
        QList<int> values;
        for (const auto &req : reqs) {
            values << QJsonDocument::fromJson(req.body)
                          .object()
                          .value("operations"_L1)
                          .toArray()
                          .first()
                          .toObject()
                          .value("record"_L1)
                          .toObject()
                          .value("fields"_L1)
                          .toObject()
                          .value("isFavorite"_L1)
                          .toObject()
                          .value("value"_L1)
                          .toInt();
        }
        QCOMPARE(values, (QList<int>{1, 0, 1}));
    }

    void mutationRacingASyncRunKeepsTheNewerTag()
    {
        const qint64 id = assetId(4);
        // A device change the engine's change feed will deliver (older than our write).
        env->server.deviceSetsFavorite(photo(4).asset, false);
        QString confirmedTag;
        bool bypass = false;
        bool once = true;
        env->server.interceptor = [&](const HttpRequest &r) -> std::optional<HttpResponse> {
            if (bypass || !once || !r.url.path().endsWith("/changes/zone"_L1)) {
                return std::nullopt;
            }
            // The engine's fetch is answered with what the server holds now...
            bypass = true;
            const HttpResponse stale = env->server.handlePhotos(r);
            bypass = false;
            once = false;
            // ...while, before that answer arrives, the user's favorite is confirmed.
            const quint64 op = mutator->setFavorite(id, true);
            const auto res = wait(op);
            if (!res.ok) {
                qWarning() << "mutation failed" << res.message;
            }
            confirmedTag = lib->asset(id)->changeTag;
            return stale;
        };
        QVERIFY(sync());
        QVERIFY(!confirmedTag.isEmpty());
        // The stale page (favorite off, older tag) did not overwrite the confirmed write.
        QVERIFY(lib->asset(id)->favorite);
        QCOMPARE(lib->asset(id)->changeTag, confirmedTag);
        QCOMPARE(confirmedTag, env->server.assetTag(photo(4).asset));

        // A later change from another device does win.
        env->server.deviceSetsFavorite(photo(4).asset, false);
        QVERIFY(sync());
        QVERIFY(!lib->asset(id)->favorite);
        QCOMPARE(lib->asset(id)->changeTag, env->server.assetTag(photo(4).asset));
    }

    void albumCreateRenameDelete()
    {
        QSignalSpy albums(mutator.get(), &Mutator::albumsChanged);
        auto r = wait(mutator->createAlbum(u"Scratch"_s));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(r.albumRecordName, u"ALBUM-NEW-1"_s);
        QVERIFY(r.albumId > 0);
        auto stored = lib->album(r.albumId);
        QVERIFY(stored);
        QCOMPARE(stored->name, u"Scratch"_s);
        QCOMPARE(stored->changeTag, env->server.albumJson(u"ALBUM-NEW-1"_s)->value("recordChangeTag"_L1).toString());
        QCOMPARE(albums.size(), 1);
        const qint64 newId = r.albumId;

        QVERIFY(mutator->isAlbumBusy(newId) == false);
        const quint64 renameOp = mutator->renameAlbum(newId, u"Scratch 2"_s);
        QVERIFY(mutator->isAlbumBusy(newId));
        r = wait(renameOp);
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(lib->album(newId)->name, u"Scratch 2"_s);
        QCOMPARE(lib->album(newId)->changeTag, env->server.albumJson(u"ALBUM-NEW-1"_s)->value("recordChangeTag"_L1).toString());

        // A sync in between keeps it.
        QVERIFY(sync());
        QCOMPARE(lib->album(u"PrimarySync"_s, u"ALBUM-NEW-1"_s)->name, u"Scratch 2"_s);

        r = wait(mutator->deleteAlbum(lib->album(u"PrimarySync"_s, u"ALBUM-NEW-1"_s)->id));
        QVERIFY2(r.ok, qPrintable(r.message));
        QVERIFY(!lib->album(u"PrimarySync"_s, u"ALBUM-NEW-1"_s));
        QVERIFY(sync());
        QVERIFY(!lib->album(u"PrimarySync"_s, u"ALBUM-NEW-1"_s));
    }

    void renameConflictRetries()
    {
        const qint64 al = albumId(u"AL"_s);
        // Someone renamed it elsewhere: our tag is stale.
        QJsonObject other = *env->server.albumJson(u"AL"_s);
        other.insert(u"recordChangeTag"_s, u"elsewhere"_s);
        env->server.zone().albums[0] = other;
        const auto r = wait(mutator->renameAlbum(al, u"Mine"_s));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(r.conflictRetries, 1);
        QCOMPARE(lib->album(al)->name, u"Mine"_s);
    }

    void folderAndInvalidRefused()
    {
        auto r = wait(mutator->deleteAlbum(albumId(u"FOLDER"_s)));
        QCOMPARE(r.error.kind, Kind::Unsupported);
        r = wait(mutator->renameAlbum(albumId(u"AL"_s), u"\n"_s));
        QCOMPARE(r.error.kind, Kind::InvalidInput);
        r = wait(mutator->setFavorite(999999, true));
        QCOMPARE(r.error.kind, Kind::NotFound);
        QCOMPARE(modifies(), 0);
    }

    void addToAlbumTreatsExistingAsAdded()
    {
        const qint64 al = albumId(u"AL"_s);
        // A-0000 is already a member: the atomic batch comes back CONFLICT + ATOMIC_ERROR.
        const auto r = wait(mutator->addToAlbum(al, {assetId(0), assetId(1), assetId(2)}));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(r.assetIds.size(), 3);
        QCOMPARE(members(u"AL"_s), (QStringList{u"A-0000"_s, u"A-0001"_s, u"A-0002"_s}));
        QVERIFY(env->server.hasRelation(u"A-0001"_s, u"AL"_s));
        QCOMPARE(modifies(), 2); // the batch, then the remainder once
        // The relation names are stored for a later remove.
        for (const auto &m : lib->albumMembers(u"PrimarySync"_s, u"AL"_s)) {
            QCOMPARE(m.relationRecordName, m.assetRecordName + u"-IN-AL"_s);
        }
    }

    void partialBatchFailure()
    {
        const qint64 al = albumId(u"AL"_s);
        env->server.modifyFault = [](const QJsonObject &op) -> std::optional<QJsonObject> {
            const QString name = op.value("record"_L1).toObject().value("recordName"_L1).toString();
            if (name == "A-0002-IN-AL"_L1) {
                return PhotosServer::recordError(name, u"BAD_REQUEST"_s, u"no"_s);
            }
            return std::nullopt;
        };
        QSignalSpy albums(mutator.get(), &Mutator::albumsChanged);
        const auto r = wait(mutator->addToAlbum(al, {assetId(1), assetId(2), assetId(3)}));
        QVERIFY(!r.ok);
        QCOMPARE(r.error.kind, Kind::PartialFailure);
        QCOMPARE(r.failedAssetIds, QList<qint64>{assetId(2)});
        QCOMPARE(r.assetIds, (QList<qint64>{assetId(1), assetId(3)}));
        QCOMPARE(members(u"AL"_s), (QStringList{u"A-0000"_s, u"A-0001"_s, u"A-0003"_s}));
        QCOMPARE(albums.size(), 1);
    }

    void removeFromAlbum()
    {
        const qint64 al = albumId(u"AL"_s);
        QVERIFY(wait(mutator->addToAlbum(al, {assetId(1)})).ok);
        env->server.forceDeleteMissingIsNotFound = true;
        env->server.zone().relations.removeIf([](const QJsonObject &rel) {
            return rel.value("recordName"_L1).toString() == "A-0001-IN-AL"_L1; // already removed elsewhere
        });
        {
            auto &z = env->server.zone();
            z.log.append({z.seq++, QJsonObject{{u"recordName"_s, u"A-0001-IN-AL"_s}, {u"deleted"_s, true}}});
        }
        const auto r = wait(mutator->removeFromAlbum(al, {assetId(0), assetId(1)}));
        QVERIFY2(r.ok, qPrintable(r.message));
        QCOMPARE(r.assetIds.size(), 2);
        QVERIFY(members(u"AL"_s).isEmpty());
        QVERIFY(!env->server.hasRelation(u"A-0000"_s, u"AL"_s));
        QVERIFY(sync());
        QVERIFY(members(u"AL"_s).isEmpty());
    }

    void sharedLibraryPolicy()
    {
        store::Zone shared;
        shared.name = u"SharedSync-1234"_s;
        shared.kind = store::ZoneKind::SharedLibrary;
        shared.scope = store::ZoneScope::Shared;
        QVERIFY(Mutator::unsupportedReason(Mutator::Operation::Favorite, shared).contains(u"not supported for Shared Library items"_s));
        QVERIFY(Mutator::unsupportedReason(Mutator::Operation::AddToAlbum, shared).contains(u"not supported for Shared Library items"_s));
        shared.scope = store::ZoneScope::Private; // one you own: favorites as captured
        QVERIFY(Mutator::unsupportedReason(Mutator::Operation::Favorite, shared).isEmpty());
        QVERIFY(!Mutator::unsupportedReason(Mutator::Operation::CreateAlbum, shared).isEmpty());
        QVERIFY(Mutator::unsupportedReason(Mutator::Operation::CreateAlbum, u"PrimarySync"_s).isEmpty());

        // Refused before sending: a Shared Library asset of the shared database.
        QVERIFY(lib->upsertZone(shared));
        shared.scope = store::ZoneScope::Shared;
        QVERIFY(lib->upsertZone(shared));
        store::Asset a;
        a.zone = shared.name;
        a.recordName = u"S-1"_s;
        a.masterRecordName = u"SM-1"_s;
        a.changeTag = u"t"_s;
        QVERIFY(lib->upsertAssets({a}).ok);
        const auto r = wait(mutator->setFavorite(lib->assetId(shared.name, u"S-1"_s), true));
        QCOMPARE(r.error.kind, Kind::Unsupported);
        QVERIFY(r.message.contains(u"not supported for Shared Library items"_s));
        // ...and into a personal album.
        const auto r2 = wait(mutator->addToAlbum(albumId(u"AL"_s), {lib->assetId(shared.name, u"S-1"_s)}));
        QCOMPARE(r2.error.kind, Kind::Unsupported);
        QCOMPARE(modifies(), 0);
    }
};

QTEST_GUILESS_MAIN(TestMutator)
#include "tst_mutator.moc"
