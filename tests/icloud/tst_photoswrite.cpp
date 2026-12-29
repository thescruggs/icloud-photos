// SPDX-License-Identifier: GPL-3.0-or-later
// Write requests (records/modify) and uploads (photosupload) against the
// scripted fake. Expected request shapes are transcribed from pyicloud's
// browser captures (tests/fixtures/photos_browser_mutations/*.json and
// photos_shared_library_unfavorite_request.json, tag 2026.12.5), with the
// placeholders those fixtures use.
#include <icloud/photosclient.h>
#include <icloud/photosuploader.h>
#include <icloud/photoswrite.h>
#include <icloud/session.h>

#include "fakephotos.h"

#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace icloud;
using namespace fake;

namespace
{

template<typename T>
PhotosResult<T> await(const std::function<void(PhotosClient::Callback<T>)> &start, int timeoutMs = 5000)
{
    bool done = false;
    PhotosResult<T> result;
    start([&](const PhotosResult<T> &r) {
        result = r;
        done = true;
    });
    QElapsedTimer t;
    t.start();
    while (!done && t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QTest::qWait(1);
    }
    if (!done) {
        result.error = PhotosError::make(PhotosError::Kind::Protocol, u"test timeout"_s);
    }
    return result;
}

QJsonObject json(const char *text)
{
    return QJsonDocument::fromJson(QByteArray(text)).object();
}

ZoneId fixtureZone()
{
    ZoneId z = ZoneId::primary();
    z.ownerRecordName = u"OWNER_RECORD_NAME_001"_s;
    return z;
}

PhotoSpec photo(int i)
{
    PhotoSpec s;
    s.asset = u"A-%1"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.filename = u"IMG_%1.HEIC"_s.arg(i, 4, 10, QLatin1Char('0'));
    s.assetDateMs = 1500000000000 + qint64(i) * 60000;
    s.addedDateMs = s.assetDateMs + 1000;
    return s;
}

QByteArray jpegBytes(int n = 2048)
{
    QByteArray b("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00", 20);
    while (b.size() < n) {
        b.append(char(b.size() % 251));
    }
    b.append("\xFF\xD9", 2);
    return b;
}

QString writeFile(const QTemporaryDir &dir, const QString &name, const QByteArray &bytes)
{
    const QString path = dir.filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(bytes);
    }
    return path;
}

} // namespace

class TestPhotosWrite : public QObject
{
    Q_OBJECT

    std::unique_ptr<SignedInSession> env;
    std::unique_ptr<PhotosClient> client;

    QList<HttpRequest> modifies() const
    {
        return env->server.matching(u"/records/modify"_s);
    }

private Q_SLOTS:
    void init()
    {
        env = std::make_unique<SignedInSession>();
        QVERIFY(env->start());
        client = std::make_unique<PhotosClient>(env->session.get());
        PhotosClient::RetryPolicy policy;
        policy.baseDelayMs = 5;
        policy.maxDelayMs = 50;
        policy.maxNetworkRetries = 2;
        client->setRetryPolicy(policy);
    }

    void cleanup()
    {
        QVERIFY2(env->server.failures.isEmpty(), qPrintable(env->server.failures.join(u'\n')));
        client.reset();
        env.reset();
    }

    // --- request bodies vs the browser captures --------------------------------

    void createAlbumMatchesCapture()
    {
        // album_create_request.json
        const QJsonObject expected = json(R"({"atomic": true, "operations": [{"operationType": "create", "record": {"fields": {
            "albumNameEnc": {"value": "QUxCVU1fTkFNRV9FTkNfMDAx"}, "albumType": {"value": 0}, "isDeleted": {"value": 0},
            "isExpunged": {"value": 0}, "position": {"value": 1051646}, "sortAscending": {"value": 1}, "sortType": {"value": 1}},
            "recordType": "CPLAlbum"}}], "zoneID": {"zoneName": "PrimarySync", "ownerRecordName": "OWNER_RECORD_NAME_001", "zoneType": "REGULAR_CUSTOM_ZONE"}})");
        QCOMPARE(PhotosWrite::createAlbumRequest(fixtureZone(), u"ALBUM_NAME_ENC_001"_s, 1051646), expected);
    }

    void renameAlbumMatchesCapture()
    {
        // album_rename_request.json
        const QJsonObject expected = json(R"({"atomic": true, "operations": [{"operationType": "update", "record": {
            "recordName": "ALBUM_RECORD_ID_001", "recordChangeTag": "RECORD_CHANGE_TAG_227", "recordType": "CPLAlbum",
            "fields": {"albumNameEnc": {"value": "QUxCVU1fTkFNRV9FTkNfMDI4"}, "userModificationDate": {"value": 1775666024305}}}}],
            "zoneID": {"zoneName": "PrimarySync", "ownerRecordName": "OWNER_RECORD_NAME_001", "zoneType": "REGULAR_CUSTOM_ZONE"}})");
        QCOMPARE(PhotosWrite::renameAlbumRequest(fixtureZone(), u"ALBUM_RECORD_ID_001"_s, u"RECORD_CHANGE_TAG_227"_s, u"ALBUM_NAME_ENC_028"_s, 1775666024305),
                 expected);
    }

    void deleteAlbumMatchesCapture()
    {
        // album_delete_request.json
        const QJsonObject expected = json(R"({"atomic": true, "operations": [{"operationType": "update", "record": {
            "recordName": "ALBUM_RECORD_ID_001", "recordChangeTag": "RECORD_CHANGE_TAG_289", "recordType": "CPLAlbum",
            "fields": {"isDeleted": {"value": 1}}}}],
            "zoneID": {"zoneName": "PrimarySync", "ownerRecordName": "OWNER_RECORD_NAME_001", "zoneType": "REGULAR_CUSTOM_ZONE"}})");
        QCOMPARE(PhotosWrite::deleteAlbumRequest(fixtureZone(), u"ALBUM_RECORD_ID_001"_s, u"RECORD_CHANGE_TAG_289"_s), expected);
    }

    void addAndRemoveMatchCapture()
    {
        // album_add_photo_request.json
        const QJsonObject add = json(R"({"atomic": true, "operations": [{"operationType": "create", "record": {"fields": {
            "itemId": {"value": "ASSET_RECORD_ID_031"}, "position": {"value": 1024}, "containerId": {"value": "ALBUM_RECORD_ID_001"}},
            "recordType": "CPLContainerRelation", "recordName": "ASSET_RECORD_ID_031-IN-ALBUM_RECORD_ID_001"}}],
            "zoneID": {"zoneName": "PrimarySync", "ownerRecordName": "OWNER_RECORD_NAME_001", "zoneType": "REGULAR_CUSTOM_ZONE"}})");
        QCOMPARE(PhotosWrite::addToAlbumRequest(fixtureZone(), u"ALBUM_RECORD_ID_001"_s, {u"ASSET_RECORD_ID_031"_s}), add);
        // album_remove_photo_request.json
        const QJsonObject remove = json(R"({"atomic": true, "operations": [{"operationType": "forceDelete", "record": {
            "recordName": "ASSET_RECORD_ID_031-IN-ALBUM_RECORD_ID_001"}}],
            "zoneID": {"zoneName": "PrimarySync", "ownerRecordName": "OWNER_RECORD_NAME_001", "zoneType": "REGULAR_CUSTOM_ZONE"}})");
        QCOMPARE(PhotosWrite::removeRelationsRequest(fixtureZone(), {u"ASSET_RECORD_ID_031-IN-ALBUM_RECORD_ID_001"_s}), remove);
        // Several assets: one operation each (inferred: the capture has one).
        const QJsonObject two = PhotosWrite::addToAlbumRequest(fixtureZone(), u"AL"_s, {u"X"_s, u"Y"_s});
        QCOMPARE(two.value("operations"_L1).toArray().size(), 2);
    }

    void favoriteMatchesCapture()
    {
        // photos_shared_library_unfavorite_request.json (a SharedSync zone of the private database)
        ZoneId z;
        z.zoneName = u"SharedSync-ZONE-001"_s;
        z.ownerRecordName = u"OWNER_RECORD_NAME_001"_s;
        const QJsonObject body = PhotosWrite::favoriteRequest(z, u"ASSET_RECORD_ID_001"_s, u"TAG_1"_s, false);
        const QJsonObject op = body.value("operations"_L1).toArray().first().toObject();
        QCOMPARE(op.value("operationType"_L1).toString(), u"update"_s);
        const QJsonObject rec = op.value("record"_L1).toObject();
        QCOMPARE(rec.value("recordType"_L1).toString(), u"CPLAsset"_s);
        QCOMPARE(rec.value("recordChangeTag"_L1).toString(), u"TAG_1"_s);
        QCOMPARE(rec.value("fields"_L1).toObject(), json(R"({"isFavorite": {"value": 0}})"));
        QCOMPARE(body.value("atomic"_L1).toBool(), true);
    }

    void responsesAreMapped()
    {
        // album_create_response.json (trimmed)
        ModifyResult r = PhotosWrite::parseModifyResponse(json(R"({"records": [{"recordName": "ALBUM_RECORD_ID_001", "recordType": "CPLAlbum",
            "fields": {"sortAscending": {"value": 1, "type": "INT64"}, "albumType": {"value": 0, "type": "INT64"},
            "albumNameEnc": {"value": "QUxCVU0=", "type": "ENCRYPTED_BYTES"}, "position": {"value": 1051646, "type": "INT64"}},
            "recordChangeTag": "RECORD_CHANGE_TAG_227", "modified": {"timestamp": 1775665915539}, "deleted": false}], "syncToken": "SYNC_TOKEN_003"})"),
                                                         u"PrimarySync"_s);
        QVERIFY(r.allOk());
        QCOMPARE(r.outcomes.size(), 1);
        QCOMPARE(r.outcomes.first().changeTag, u"RECORD_CHANGE_TAG_227"_s);
        QCOMPARE(r.outcomes.first().modifiedMs, 1775665915539);
        QCOMPARE(r.albums.size(), 1);
        QCOMPARE(r.syncToken, u"SYNC_TOKEN_003"_s);
        QVERIFY(!PhotosWrite::errorFor(r).isError());

        // album_remove_photo_response.json: a tombstone
        r = PhotosWrite::parseModifyResponse(json(R"({"records": [{"recordName": "R-IN-A", "deleted": true}]})"), u"PrimarySync"_s);
        QVERIFY(r.allOk());
        QVERIFY(r.outcomes.first().deleted);

        // Stale tag in an atomic batch: CONFLICT + ATOMIC_ERROR -> Conflict.
        r = PhotosWrite::parseModifyResponse(json(R"({"records": [
            {"recordName": "A", "serverErrorCode": "CONFLICT", "reason": "x"},
            {"recordName": "B", "serverErrorCode": "ATOMIC_ERROR", "reason": "y"}]})"),
                                             u"PrimarySync"_s);
        QCOMPARE(PhotosWrite::errorFor(r).kind, PhotosError::Kind::Conflict);
        QCOMPARE(r.failedRecords(), (QStringList{u"A"_s, u"B"_s}));

        // Some saved, some refused: PartialFailure.
        r = PhotosWrite::parseModifyResponse(json(R"({"records": [
            {"recordName": "A", "recordType": "CPLContainerRelation", "recordChangeTag": "t1", "fields": {}},
            {"recordName": "B", "serverErrorCode": "NOT_FOUND", "reason": "y"}]})"),
                                             u"PrimarySync"_s);
        QCOMPARE(PhotosWrite::errorFor(r).kind, PhotosError::Kind::PartialFailure);
        QCOMPARE(r.okRecords(), QStringList{u"A"_s});

        r = PhotosWrite::parseModifyResponse(json(R"({"records": [{"recordName": "B", "serverErrorCode": "NOT_FOUND"}]})"), u"PrimarySync"_s);
        QCOMPARE(PhotosWrite::errorFor(r).kind, PhotosError::Kind::NotFound);
        r = PhotosWrite::parseModifyResponse(json(R"({"records": [{"recordName": "B", "serverErrorCode": "BAD_REQUEST"}]})"), u"PrimarySync"_s);
        QCOMPARE(PhotosWrite::errorFor(r).kind, PhotosError::Kind::Rejected);
    }

    void sharedLibraryPolicy()
    {
        ZoneId primary = ZoneId::primary();
        ZoneId sharedPrivate;
        sharedPrivate.zoneName = u"SharedSync-ABC"_s;
        ZoneId sharedDb = sharedPrivate;
        sharedDb.database = PhotosDatabase::Shared;
        for (auto op : {WriteOp::Favorite, WriteOp::CreateAlbum, WriteOp::RenameAlbum, WriteOp::DeleteAlbum, WriteOp::AddToAlbum, WriteOp::RemoveFromAlbum,
                        WriteOp::Upload}) {
            QVERIFY(PhotosWrite::unsupportedReason(op, primary).isEmpty());
            QVERIFY(!PhotosWrite::unsupportedReason(op, sharedDb).isEmpty());
            QVERIFY(PhotosWrite::unsupportedReason(op, sharedDb).contains(u"not supported for Shared Library items"_s));
        }
        // Favorite is the one write captured for a Shared Library zone (private database).
        QVERIFY(PhotosWrite::unsupportedReason(WriteOp::Favorite, sharedPrivate).isEmpty());
        QVERIFY(!PhotosWrite::unsupportedReason(WriteOp::CreateAlbum, sharedPrivate).isEmpty());
        QVERIFY(!PhotosWrite::unsupportedReason(WriteOp::Upload, sharedPrivate).isEmpty());
    }

    void albumNames()
    {
        QVERIFY(PhotosWrite::isValidAlbumName(u"Trip 2026 ✈"_s));
        QVERIFY(!PhotosWrite::isValidAlbumName(u"  "_s));
        QVERIFY(!PhotosWrite::isValidAlbumName(u"a\nb"_s));
        QCOMPARE(PhotosWrite::encodeAlbumName(u"é"_s), QString::fromLatin1(QByteArray("\xC3\xA9").toBase64()));
        QCOMPARE(PhotosWrite::relationName(u"A1"_s, u"AL"_s), u"A1-IN-AL"_s);
    }

    // --- PhotosClient writes against the fake ------------------------------------

    void favoriteRoundTrip()
    {
        env->server.addPhoto(photo(1));
        const QString tag = env->server.assetTag(u"A-0001"_s);
        auto r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"A-0001"_s, tag, true, this, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QVERIFY(env->server.isFavorite(u"A-0001"_s));
        const RecordOutcome *o = r.value.outcome(u"A-0001"_s);
        QVERIFY(o && o->ok);
        QCOMPARE(o->changeTag, env->server.assetTag(u"A-0001"_s));
        QVERIFY(o->modifiedMs > 0);
        QCOMPARE(r.value.photos.size(), 1);
        QVERIFY(r.value.photos.first().favorite);
        const auto reqs = modifies();
        QCOMPARE(reqs.size(), 1);
        QVERIFY(reqs.first().url.path().contains(u"/database/1/com.apple.photos.cloud/production/private/records/modify"_s));
        QCOMPARE(reqs.first().method, QByteArray("POST"));
    }

    void staleTagIsConflict()
    {
        env->server.addPhoto(photo(1));
        const QString tag = env->server.assetTag(u"A-0001"_s);
        env->server.deviceSetsFavorite(u"A-0001"_s, true); // another device: new tag
        auto r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"A-0001"_s, tag, false, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::Conflict);
        QCOMPARE(r.value.outcomes.size(), 1);
        QCOMPARE(r.value.outcomes.first().serverErrorCode, u"CONFLICT"_s);
        QVERIFY(env->server.isFavorite(u"A-0001"_s)); // unchanged
        QCOMPARE(modifies().size(), 1); // never resent by the client
    }

    void atomicBatchAppliesNothing()
    {
        env->server.addAlbum(albumRecord(u"AL"_s, u"Album"_s));
        env->server.addPhoto(photo(1));
        env->server.addPhoto(photo(2));
        env->server.addRelation(u"A-0002"_s, u"AL"_s, 1);
        auto r = await<ModifyResult>([&](auto cb) {
            client->addToAlbum(ZoneId::primary(), u"AL"_s, {u"A-0001"_s, u"A-0002"_s}, this, cb);
        });
        QVERIFY(r.error.isError());
        QCOMPARE(r.value.outcome(u"A-0001-IN-AL"_s)->serverErrorCode, u"ATOMIC_ERROR"_s);
        QCOMPARE(r.value.outcome(u"A-0002-IN-AL"_s)->serverErrorCode, u"CONFLICT"_s);
        QVERIFY(!env->server.hasRelation(u"A-0001"_s, u"AL"_s));
    }

    void partialFailureIsReported()
    {
        env->server.scripted.push_back({u"/records/modify"_s, jsonResponse(200, json(R"({"records": [
            {"recordName": "A-0001-IN-AL", "recordType": "CPLContainerRelation", "recordChangeTag": "t9",
             "fields": {"itemId": {"value": "A-0001"}, "containerId": {"value": "AL"}, "position": {"value": 1024}}},
            {"recordName": "A-0002-IN-AL", "serverErrorCode": "NOT_FOUND", "reason": "gone"}]})"))});
        auto r = await<ModifyResult>([&](auto cb) {
            client->addToAlbum(ZoneId::primary(), u"AL"_s, {u"A-0001"_s, u"A-0002"_s}, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::PartialFailure);
        QCOMPARE(r.value.okRecords(), QStringList{u"A-0001-IN-AL"_s});
        QCOMPARE(r.value.relations.size(), 1);
    }

    void albumLifecycle()
    {
        env->server.addPhoto(photo(1));
        auto created = await<ModifyResult>([&](auto cb) {
            client->createAlbum(ZoneId::primary(), u"Holiday"_s, this, cb);
        });
        QVERIFY2(created.ok(), qPrintable(created.error.toString()));
        const QString album = created.value.outcomes.first().recordName;
        QCOMPARE(album, u"ALBUM-NEW-1"_s);
        QCOMPARE(created.value.albums.size(), 1);
        QCOMPARE(created.value.albums.first().name, u"Holiday"_s);

        auto renamed = await<ModifyResult>([&](auto cb) {
            client->renameAlbum(ZoneId::primary(), album, created.value.outcomes.first().changeTag, u"Holiday 2026"_s, this, cb);
        });
        QVERIFY2(renamed.ok(), qPrintable(renamed.error.toString()));
        QCOMPARE(renamed.value.albums.first().name, u"Holiday 2026"_s);

        auto added = await<ModifyResult>([&](auto cb) {
            client->addToAlbum(ZoneId::primary(), album, {u"A-0001"_s}, this, cb);
        });
        QVERIFY(added.ok());
        QVERIFY(env->server.hasRelation(u"A-0001"_s, album));
        auto removed = await<ModifyResult>([&](auto cb) {
            client->removeFromAlbum(ZoneId::primary(), {u"A-0001-IN-"_s + album}, this, cb);
        });
        QVERIFY(removed.ok());
        QVERIFY(removed.value.outcomes.first().deleted);
        QVERIFY(!env->server.hasRelation(u"A-0001"_s, album));

        // The old tag no longer works.
        auto stale = await<ModifyResult>([&](auto cb) {
            client->deleteAlbum(ZoneId::primary(), album, created.value.outcomes.first().changeTag, this, cb);
        });
        QCOMPARE(stale.error.kind, PhotosError::Kind::Conflict);
        auto deleted = await<ModifyResult>([&](auto cb) {
            client->deleteAlbum(ZoneId::primary(), album, renamed.value.outcomes.first().changeTag, this, cb);
        });
        QVERIFY2(deleted.ok(), qPrintable(deleted.error.toString()));
        QVERIFY(env->server.albumJson(album)->value("fields"_L1).toObject().value("isDeleted"_L1).toObject().value("value"_L1).toInt() == 1);
        // A lookup sees the album as deleted.
        auto look = await<LookupResult>([&](auto cb) {
            client->lookupRecords(ZoneId::primary(), {album}, this, cb);
        });
        QVERIFY(look.ok());
        QCOMPARE(look.value.albums.size(), 1);
        QVERIFY(look.value.albums.first().deleted);
    }

    void writesAreNotRetriedWhenTheOutcomeIsUnknown()
    {
        env->server.addPhoto(photo(1));
        env->server.scripted.push_back({u"/records/modify"_s, emptyResponse(503)});
        auto r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"A-0001"_s, env->server.assetTag(u"A-0001"_s), true, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::OutcomeUnknown);
        QCOMPARE(modifies().size(), 1);

        HttpResponse netErr;
        netErr.networkError = true;
        netErr.errorString = u"timeout"_s;
        env->server.scripted.push_back({u"/records/modify"_s, netErr});
        r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"A-0001"_s, env->server.assetTag(u"A-0001"_s), true, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::OutcomeUnknown);
        QCOMPARE(modifies().size(), 2);
        QVERIFY(!env->server.isFavorite(u"A-0001"_s));
    }

    void throttledWritesAreRetried()
    {
        env->server.addPhoto(photo(1));
        env->server.scripted.push_back({u"/records/modify"_s, emptyResponse(429)});
        auto r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"A-0001"_s, env->server.assetTag(u"A-0001"_s), true, this, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(modifies().size(), 2);
    }

    void refusedWritesSendNothing()
    {
        ZoneId shared;
        shared.zoneName = u"SharedSync-ABC"_s;
        shared.database = PhotosDatabase::Shared;
        auto r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(shared, u"X"_s, u"t"_s, true, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::Unsupported);
        QVERIFY(r.error.message.contains(u"not supported for Shared Library items"_s));
        ZoneId sharedPrivate;
        sharedPrivate.zoneName = u"SharedSync-ABC"_s;
        r = await<ModifyResult>([&](auto cb) {
            client->createAlbum(sharedPrivate, u"X"_s, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::Unsupported);
        r = await<ModifyResult>([&](auto cb) {
            client->setFavorite(ZoneId::primary(), u"X"_s, QString(), true, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::InvalidInput); // no change tag
        r = await<ModifyResult>([&](auto cb) {
            client->createAlbum(ZoneId::primary(), u" "_s, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::InvalidInput);
        QStringList many;
        for (int i = 0; i <= PhotosClient::maxBatch(); ++i) {
            many << u"A%1"_s.arg(i);
        }
        r = await<ModifyResult>([&](auto cb) {
            client->addToAlbum(ZoneId::primary(), u"AL"_s, many, this, cb);
        });
        QCOMPARE(r.error.kind, PhotosError::Kind::InvalidInput);
        QVERIFY(modifies().isEmpty());
    }

    // --- uploads ---------------------------------------------------------------------

    void uploadHappyPath()
    {
        QTemporaryDir dir;
        const QByteArray bytes = jpegBytes();
        const QString path = writeFile(dir, u"beach.jpg"_s, bytes);
        auto *transport = new FakeUploadTransport(&env->server);
        PhotosUploader up(env->session.get(), std::unique_ptr<UploadTransport>(transport));
        QVERIFY(up.isAvailable());
        QVERIFY(up.checkFile(path).isEmpty());
        QList<qint64> progress;
        bool done = false;
        UploadResult result;
        up.upload(
            path,
            ZoneId::primary(),
            this,
            [&](const UploadResult &r) {
                result = r;
                done = true;
            },
            [&](qint64 sent, qint64) {
                progress << sent;
            });
        QTRY_VERIFY(done);
        QVERIFY2(!result.error.isError(), qPrintable(result.error.toString()));
        QVERIFY(!result.duplicate);
        QCOMPARE(result.registration.assetRecordName, u"UP-1"_s);
        QCOMPARE(result.registration.masterRecordName, u"UPM-1"_s);
        QCOMPARE(result.registration.status, 200);
        QVERIFY(progress.size() >= 3);
        QCOMPARE(progress.last(), qint64(bytes.size()));
        QCOMPARE(transport->urls.size(), 1);
        QCOMPARE(transport->urls.first().scheme(), u"https"_s);
        // Wire: createUploadUrl then putAsset, JSON, on the photosupload host.
        const auto &reqs = env->server.uploadRequests;
        QCOMPARE(reqs.size(), 2);
        QCOMPARE(reqs.at(0).url.path(), u"/photosupload/createUploadUrl"_s);
        QCOMPARE(reqs.at(1).url.path(), u"/photosupload/putAsset"_s);
        const QJsonObject create = QJsonDocument::fromJson(reqs.at(0).body).object();
        QCOMPARE(create.value("zoneName"_L1).toString(), u"PrimarySync"_s);
        QCOMPARE(create.value("assets"_L1).toObject().size(), 1);
        QCOMPARE(qint64(create.value("assets"_L1).toObject().begin().value().toDouble()), qint64(bytes.size()));
        const QJsonObject put = QJsonDocument::fromJson(reqs.at(1).body).object();
        const QJsonObject file = put.value("files"_L1).toArray().first().toObject();
        QCOMPARE(file.value("fileName"_L1).toString(), u"beach.jpg"_s);
        QCOMPARE(file.value("singleFileUploadRequest"_L1).toObject().value("receipt"_L1).toString().left(8), u"receipt-"_s);
        // The new photo exists on the server.
        QCOMPARE(env->server.zones[u"PrimarySync"_s].photos.last().asset, u"UP-1"_s);
    }

    void uploadDuplicate()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, u"a.jpg"_s, jpegBytes());
        PhotosUploader up(env->session.get(), std::make_unique<FakeUploadTransport>(&env->server));
        for (int round = 0; round < 2; ++round) {
            bool done = false;
            UploadResult result;
            up.upload(path, ZoneId::primary(), this, [&](const UploadResult &r) {
                result = r;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!result.error.isError());
            QCOMPARE(result.duplicate, round == 1);
            QCOMPARE(result.registration.assetRecordName, u"UP-1"_s); // the existing asset
        }
        QCOMPARE(env->server.uploadCounter, 1);
    }

    void uploadRejected()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, u"a.jpg"_s, jpegBytes());
        PhotosUploader up(env->session.get(), std::make_unique<FakeUploadTransport>(&env->server));
        env->server.putAssetStatus = 503; // put_asset_rejected_response.json
        bool done = false;
        UploadResult result;
        up.upload(path, ZoneId::primary(), this, [&](const UploadResult &r) {
            result = r;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(result.error.kind, PhotosError::Kind::Rejected);
        QVERIFY(result.registration.retryable);
        QCOMPARE(env->server.matching(u"/photosupload/putAsset"_s).size(), 1); // not resent
    }

    void uploadHostFailsBeforeRegistration()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, u"a.jpg"_s, jpegBytes());
        auto *transport = new FakeUploadTransport(&env->server);
        transport->failStatus = 500;
        PhotosUploader up(env->session.get(), std::unique_ptr<UploadTransport>(transport));
        bool done = false;
        UploadResult result;
        up.upload(path, ZoneId::primary(), this, [&](const UploadResult &r) {
            result = r;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(result.error.isError());
        QVERIFY(result.error.kind != PhotosError::Kind::OutcomeUnknown); // nothing registered
        QVERIFY(env->server.matching(u"/photosupload/putAsset"_s).isEmpty());
    }

    void uploadRegistrationWithoutAnswer()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, u"a.jpg"_s, jpegBytes());
        PhotosUploader up(env->session.get(), std::make_unique<FakeUploadTransport>(&env->server));
        env->server.scripted.push_back({u"/photosupload/putAsset"_s, emptyResponse(502)});
        bool done = false;
        UploadResult result;
        up.upload(path, ZoneId::primary(), this, [&](const UploadResult &r) {
            result = r;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(result.error.kind, PhotosError::Kind::OutcomeUnknown);
        QCOMPARE(env->server.uploadRequests.size(), 2); // never resent
    }

    void uploadCancel()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, u"a.jpg"_s, jpegBytes());
        auto *transport = new FakeUploadTransport(&env->server);
        transport->hold = true;
        PhotosUploader up(env->session.get(), std::unique_ptr<UploadTransport>(transport));
        bool done = false;
        UploadResult result;
        bool sending = false;
        const quint64 id = up.upload(
            path,
            ZoneId::primary(),
            this,
            [&](const UploadResult &r) {
                result = r;
                done = true;
            },
            [&](qint64, qint64) {
                sending = true;
            });
        QTRY_VERIFY(sending);
        QVERIFY(up.cancel(id));
        QTRY_VERIFY(done);
        QCOMPARE(result.error.kind, PhotosError::Kind::Cancelled);
        QVERIFY(transport->jobs.isEmpty() || !transport->jobs.first() || transport->jobs.first()->aborted);
        transport->release();
        QTest::qWait(20);
        QVERIFY(env->server.matching(u"/photosupload/putAsset"_s).isEmpty());
        QVERIFY(!up.cancel(id));
    }

    void uploadPreChecks()
    {
        QTemporaryDir dir;
        PhotosUploader up(env->session.get(), std::make_unique<FakeUploadTransport>(&env->server));
        QVERIFY(!up.checkFile(dir.filePath(u"missing.jpg"_s)).isEmpty());
        QVERIFY(!up.checkFile(writeFile(dir, u"empty.jpg"_s, {})).isEmpty());
        QVERIFY(!up.checkFile(writeFile(dir, u"notes.txt"_s, "hello world")).isEmpty());
        const QString big = writeFile(dir, u"big.jpg"_s, jpegBytes(5000));
        up.setMaxFileSize(1000);
        QVERIFY(!up.checkFile(big).isEmpty());
        bool done = false;
        UploadResult result;
        up.upload(big, ZoneId::primary(), this, [&](const UploadResult &r) {
            result = r;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(result.error.kind, PhotosError::Kind::InvalidInput);
        // Shared Library zones are refused before anything is sent.
        up.setMaxFileSize(1 << 20);
        ZoneId shared;
        shared.zoneName = u"SharedSync-ABC"_s;
        done = false;
        up.upload(big, shared, this, [&](const UploadResult &r) {
            result = r;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(result.error.kind, PhotosError::Kind::Unsupported);
        QVERIFY(env->server.uploadRequests.isEmpty());
    }

    void uploadUnavailableWithoutService()
    {
        SignedInSession other;
        other.apple.offerPhotosUpload = false;
        QVERIFY(other.start());
        PhotosUploader up(other.session.get(), std::make_unique<FakeUploadTransport>(&other.server));
        QVERIFY(!up.isAvailable());
    }

    void uploadStatusParses()
    {
        PhotosUploader up(env->session.get(), std::make_unique<FakeUploadTransport>(&env->server));
        auto r = await<QHash<QString, UploadJobStatus>>([&](auto cb) {
            up.uploadStatus({u"UPM-1#PrimarySync:UP-1"_s, u"bogus"_s}, this, cb);
        });
        QVERIFY2(r.ok(), qPrintable(r.error.toString()));
        QCOMPARE(r.value.value(u"UPM-1#PrimarySync:UP-1"_s).progress, 95);
        QCOMPARE(r.value.value(u"bogus"_s).errorCode, 404);
    }

    void putAssetEntryParsing()
    {
        // put_asset_duplicate_response.json
        PutAssetResult d = PhotosUploader::parsePutAssetEntry(json(R"({"cplMaster": "M1", "cplAsset": "A1",
            "response": {"status": 409, "errorMessage": "duplicate asset"}})"));
        QVERIFY(d.isDuplicate());
        QCOMPARE(d.assetRecordName, u"A1"_s);
        QVERIFY(d.uploadJobId.isEmpty());
        // timeZoneOffset follows JavaScript getTimezoneOffset (upload.py:81-104).
        const QDateTime t(QDate(2026, 7, 1), QTime(12, 0), QTimeZone(7200));
        QCOMPARE(PhotosUploader::webTimeZoneOffset(t), -120);
    }
};

QTEST_GUILESS_MAIN(TestPhotosWrite)
#include "tst_photoswrite.moc"
