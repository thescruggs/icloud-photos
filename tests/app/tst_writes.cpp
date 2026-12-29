// SPDX-License-Identifier: GPL-3.0-or-later
// The write actions of the app (App.writes) against the scripted iCloud of
// src/app/dev: real AppController, WriteController, Mutator, Uploader,
// PhotoModel, AlbumsModel and Library. Favorites, album edits, membership,
// uploads, refusals (the safety switch, unsupported items, no upload
// service) and the outcomes the user is told about.
#include "accountcontroller.h"
#include "accountstorage.h"
#include "albumsmodel.h"
#include "appcontroller.h"
#include "appsettings.h"
#include "fakeicloud.h"
#include "photomodel.h"
#include "secretstore.h"
#include "uploadqueue.h"
#include "viewercontroller.h"
#include "writecontroller.h"

#include "fakeapple.h"
#include "fakephotos.h"

#include <icloud/photosclient.h>
#include <icloud/photosuploader.h>
#include <store/library.h>
#include <sync/downloader.h>
#include <sync/mutator.h>
#include <sync/syncengine.h>
#include <sync/uploader.h>

#include <KSharedConfig>

#include <QImage>
#include <QJsonDocument>
#include <QPainter>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace Qt::StringLiterals;
using UState = UploadQueue::State;

namespace
{

class RecordingUploadNotifier : public UploadNotifier
{
public:
    explicit RecordingUploadNotifier(QList<UploadSummary> *calls)
        : m_calls(calls)
    {
    }
    void notifyFinished(const UploadSummary &summary) override
    {
        m_calls->append(summary);
    }

private:
    QList<UploadSummary> *m_calls;
};

struct AppRun {
    std::unique_ptr<AppController> app;
    AccountController *account = nullptr;
    int finishedRuns = 0;
    QList<UploadSummary> uploadNotes;
    QStringList messages; ///< App.writes.message texts
    QList<bool> messageErrors;
};

const QString kSharedZone = u"SharedSync-6F2D1C55-FAKE"_s;

} // namespace

class TestWrites : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<fakecloud::Environment> env;
    std::shared_ptr<AccountStorage> storage;
    QHash<QString, QByteArray> wallet;
    fakecloud::LibrarySpec spec;

    KSharedConfigPtr config() const
    {
        return KSharedConfig::openConfig(dir->filePath(u"nimbusphotosrc"_s), KConfig::SimpleConfig);
    }

    std::unique_ptr<AppRun> startApp()
    {
        auto run = std::make_unique<AppRun>();
        auto *secrets = new InMemorySecretStore;
        secrets->entries = wallet;
        auto *account = new AccountController(secrets, env->createTransport());
        secrets->setParent(account);
        account->setOfflineRetryDelay(0);
        account->session()->setPersistDelay(10);
        run->account = account;
        AppController::Setup setup;
        setup.account = account;
        setup.storage = storage;
        fakecloud::Environment *e = env.get();
        setup.downloaderFactory = [e]() {
            return e->createDownloader();
        };
        setup.uploadTransportFactory = [e]() {
            return e->createUploadTransport();
        };
        setup.downloadDirectory = dir->filePath(u"Pictures"_s);
        setup.config = config();
        setup.verifyLocalFiles = false;
        AppRun *r = run.get();
        setup.uploadNotifierFactory = [r]() {
            return std::make_unique<RecordingUploadNotifier>(&r->uploadNotes);
        };
        setup.configurePipeline = [r](icloud::PhotosClient *client, sync::SyncEngine *engine, sync::MediaFetcher *) {
            icloud::PhotosClient::RetryPolicy policy;
            policy.baseDelayMs = 5;
            policy.maxDelayMs = 50;
            policy.maxNetworkRetries = 1;
            client->setRetryPolicy(policy);
            sync::SyncEngine::Options o = engine->options();
            o.offlineRetryMs = 0;
            o.indexingRetryDelayMs = 10;
            engine->setOptions(o);
            QObject::connect(engine, &sync::SyncEngine::finished, engine, [r](bool ok) {
                r->finishedRuns += ok ? 1 : 0;
            });
        };
        setup.configureWrites = [](sync::Mutator *, sync::Uploader *uploader) {
            uploader->setPollInterval(10);
            uploader->setIndexTimeout(3000);
        };
        run->app = std::make_unique<AppController>(setup);
        QObject::connect(run->app->writes(), &WriteController::message, run->app.get(), [r](const QString &text, bool error) {
            r->messages << text;
            r->messageErrors << error;
        });
        return run;
    }

    void startAndSync(AppRun &run, bool allow = true)
    {
        run.app->settings()->setAllowLibraryChanges(allow);
        run.account->start();
        QTRY_VERIFY_WITH_TIMEOUT(run.finishedRuns >= 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(run.app->photos()->count() > 0, 5000);
    }

    qint64 idOf(AppRun &run, int index, const QString &zone = u"PrimarySync"_s) const
    {
        return run.app->library()->assetId(zone, fakecloud::Environment::photo(index, spec).asset);
    }

    QString recordOf(int index) const
    {
        return fakecloud::Environment::photo(index, spec).asset;
    }

    /// First visible, non-favorite item of the personal library.
    int plainIndex(int from = 0) const
    {
        for (int i = from; i < spec.assets; ++i) {
            const fake::PhotoSpec s = fakecloud::Environment::photo(i, spec);
            if (!s.hidden && !s.deleted && !s.favorite) {
                return i;
            }
        }
        return -1;
    }

    int rowOf(PhotoModel *model, qint64 assetId)
    {
        QSignalSpy found(model, &PhotoModel::indexFound);
        model->locate(assetId);
        if (!found.wait(3000)) {
            return -2;
        }
        return found.first().at(1).toInt();
    }

    bool modelFavorite(PhotoModel *model, qint64 assetId)
    {
        const int row = rowOf(model, assetId);
        if (row < 0) {
            return false;
        }
        for (int i = 0; i < 40 && model->assetIdAt(row) <= 0; ++i) {
            QTest::qWait(50);
        }
        return model->data(model->index(row), PhotoModel::FavoriteRole).toBool();
    }

    int rowOfAlbum(AlbumsModel *albums, const QString &name)
    {
        for (int i = 0; i < albums->rowCount(); ++i) {
            if (albums->data(albums->index(i), AlbumsModel::NameRole).toString() == name) {
                return i;
            }
        }
        return -1;
    }

    qint64 albumIdOf(AlbumsModel *albums, const QString &name)
    {
        const int row = rowOfAlbum(albums, name);
        return row < 0 ? 0 : albums->data(albums->index(row), AlbumsModel::AlbumIdRole).toLongLong();
    }

    QString writeImage(const QString &name, QColor color)
    {
        QImage image(64, 48, QImage::Format_RGB32);
        image.fill(color);
        QPainter p(&image);
        p.drawText(4, 20, name);
        p.end();
        const QString path = dir->filePath(name);
        return image.save(path, "JPEG") ? path : QString();
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<fakecloud::Environment>();
        spec = fakecloud::LibrarySpec();
        spec.assets = 40;
        spec.sharedLibraryAssets = 6;
        env->populate(spec);
        storage = std::make_shared<AccountStorage>(dir->filePath(u"data"_s), dir->filePath(u"cache"_s));
        wallet.clear();
        wallet.insert(QString::fromLatin1(AccountController::kWalletKey), QJsonDocument(env->savedSession().toJson()).toJson(QJsonDocument::Compact));
    }

    void cleanup()
    {
        QVERIFY2(env->failures().isEmpty(), qPrintable(env->failures().join(u'\n')));
        env.reset();
        storage.reset();
        dir.reset();
    }

    void favoriteRoundTrip()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        WriteController *writes = app.writes();
        QVERIFY(writes->isEnabled());
        const int index = plainIndex();
        const qint64 id = idOf(*run, index);
        QVERIFY(id > 0);
        QVERIFY(!modelFavorite(app.photos(), id));

        // The viewer shows the same item.
        app.activate(id, -1);
        QTRY_COMPARE(app.viewer()->assetId(), id);
        QTRY_VERIFY(app.viewer()->detailsLoaded());
        QVERIFY(!app.viewer()->isFavorite());

        QSignalSpy busy(writes, &WriteController::busyChanged);
        QSignalSpy confirmed(writes, &WriteController::favoriteChanged);
        QVERIFY(writes->setFavorite(id, true));
        // Busy while the server call runs; the flag does not flip before it answers.
        QTRY_VERIFY(writes->isAssetBusy(id));
        QVERIFY(!modelFavorite(app.photos(), id));
        QVERIFY(!app.viewer()->isFavorite());
        QVERIFY(confirmed.wait(5000));
        QCOMPARE(confirmed.first().at(0).toLongLong(), id);
        QVERIFY(confirmed.first().at(1).toBool());
        QTRY_VERIFY(!writes->isAssetBusy(id));
        QVERIFY(busy.count() >= 2);
        // Server, store, model and viewer agree.
        QVERIFY(env->server().isFavorite(recordOf(index)));
        QVERIFY(app.library()->asset(id)->favorite);
        QVERIFY(modelFavorite(app.photos(), id));
        QVERIFY(app.viewer()->isFavorite());
        QVERIFY(app.viewer()->details().value(u"favorite"_s).toBool());
        // The Favorites view has it once the refresh ran.
        app.viewer()->close();
        app.showView(u"favorites"_s);
        QTRY_VERIFY(rowOf(app.photos(), id) >= 0);
        QVERIFY(run->messages.isEmpty()); // a single favorite says nothing on success

        // And back.
        app.showView(u"library"_s);
        confirmed.clear();
        QVERIFY(writes->setFavorite(id, false));
        QVERIFY(confirmed.wait(5000));
        QVERIFY(!env->server().isFavorite(recordOf(index)));
        QVERIFY(!app.library()->asset(id)->favorite);
        QTRY_VERIFY(!modelFavorite(app.photos(), id));
    }

    void favoriteServerFailure()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        const int index = plainIndex();
        const qint64 id = idOf(*run, index);
        const QString record = recordOf(index);
        env->server().modifyFault = [record](const QJsonObject &op) -> std::optional<QJsonObject> {
            const QString name = op.value("record"_L1).toObject().value("recordName"_L1).toString();
            if (name == record) {
                return fake::PhotosServer::recordError(name, u"BAD_REQUEST"_s, u"refused by the test"_s);
            }
            return std::nullopt;
        };
        QSignalSpy confirmed(app.writes(), &WriteController::favoriteChanged);
        QVERIFY(app.writes()->setFavorite(id, true));
        QTRY_VERIFY_WITH_TIMEOUT(!run->messages.isEmpty(), 5000);
        QVERIFY(run->messageErrors.constFirst());
        QVERIFY2(run->messages.constFirst().startsWith(u"The favorite could not be changed."_s), qPrintable(run->messages.constFirst()));
        QTRY_VERIFY(!app.writes()->isAssetBusy(id));
        QCOMPARE(confirmed.count(), 0);
        QVERIFY(!env->server().isFavorite(record));
        QVERIFY(!app.library()->asset(id)->favorite);
        QVERIFY(!modelFavorite(app.photos(), id));
    }

    void albumCreateRenameDelete()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        AlbumsModel *albums = app.albums();
        const int before = albums->rowCount();
        const int assetsBefore = app.photos()->count();

        QSignalSpy created(app.writes(), &WriteController::albumCreated);
        QVERIFY(app.writes()->createAlbum(u"  Weekend   Trip "_s));
        QVERIFY(created.wait(5000));
        const qint64 albumId = created.first().at(0).toLongLong();
        QVERIFY(albumId > 0);
        QCOMPARE(created.first().at(1).toString(), u"Weekend Trip"_s);
        QTRY_COMPARE(albums->rowCount(), before + 1);
        QCOMPARE(albumIdOf(albums, u"Weekend Trip"_s), albumId);
        QTRY_VERIFY(run->messages.contains(u"Created the album “Weekend Trip”."_s));
        // It shows up in the "add to album" choices.
        bool listed = false;
        for (const QVariant &v : albums->photoAlbums()) {
            listed = listed || v.toMap().value(u"albumId"_s).toLongLong() == albumId;
        }
        QVERIFY(listed);

        // Renamed while it is shown: the title follows.
        app.showView(u"album:%1"_s.arg(albumId));
        QCOMPARE(app.currentTitle(), u"Weekend Trip"_s);
        QSignalSpy renamed(app.writes(), &WriteController::albumRenamed);
        QVERIFY(app.writes()->renameAlbum(albumId, u"Beach"_s));
        QVERIFY(renamed.wait(5000));
        QTRY_VERIFY(rowOfAlbum(albums, u"Beach"_s) >= 0);
        QCOMPARE(rowOfAlbum(albums, u"Weekend Trip"_s), -1);
        QTRY_COMPARE(app.currentTitle(), u"Beach"_s);

        // An empty name is refused before anything is sent.
        const int bodies = int(env->server().modifyBodies.size());
        QVERIFY(!app.writes()->renameAlbum(albumId, u"   "_s));
        QCOMPARE(int(env->server().modifyBodies.size()), bodies);

        QSignalSpy deleted(app.writes(), &WriteController::albumDeleted);
        QVERIFY(app.writes()->deleteAlbum(albumId));
        QVERIFY(deleted.wait(5000));
        QTRY_COMPARE(albums->rowCount(), before);
        QTRY_VERIFY(run->messages.constLast().contains(u"Its photos are still in your library."_s));
        // Deleted while it is shown: back to the library.
        QTRY_COMPARE(app.currentView(), u"library"_s);
        QTRY_COMPARE(app.photos()->count(), assetsBefore);
    }

    void folderIsNotDeletable()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        qint64 folderId = 0;
        for (const store::Album &a : app.library()->albums()) {
            if (a.kind == store::AlbumKind::Folder) {
                folderId = a.id;
            }
        }
        QVERIFY(folderId > 0);
        QVERIFY(!app.writes()->reasonForAlbum(WriteController::DeleteAlbum, folderId).isEmpty());
        QVERIFY(app.writes()->reasonForAlbum(WriteController::RenameAlbum, folderId).isEmpty());
        const int bodies = int(env->server().modifyBodies.size());
        QVERIFY(!app.writes()->deleteAlbum(folderId));
        QCOMPARE(int(env->server().modifyBodies.size()), bodies);
        QVERIFY(run->messageErrors.constLast());
    }

    void addAndRemoveWithPartialFailure()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        QSignalSpy created(app.writes(), &WriteController::albumCreated);
        QVERIFY(app.writes()->createAlbum(u"Picks"_s));
        QVERIFY(created.wait(5000));
        const qint64 albumId = created.first().at(0).toLongLong();
        const QString albumRecord = app.library()->album(albumId)->recordName;

        const int a = plainIndex(0);
        const int b = plainIndex(a + 1);
        const int c = plainIndex(b + 1);
        const QString failing = recordOf(b);
        env->server().modifyFault = [failing](const QJsonObject &op) -> std::optional<QJsonObject> {
            const QJsonObject record = op.value("record"_L1).toObject();
            const QString name = record.value("recordName"_L1).toString();
            if (record.value("recordType"_L1).toString() == "CPLContainerRelation"_L1 && name.startsWith(failing)) {
                return fake::PhotosServer::recordError(name, u"BAD_REQUEST"_s, u"refused by the test"_s);
            }
            return std::nullopt;
        };
        // Through the selection, as the UI does.
        app.showView(u"library"_s);
        const QList<qint64> ids{idOf(*run, a), idOf(*run, b), idOf(*run, c)};
        QVariantList list;
        for (const qint64 id : ids) {
            list << id;
        }
        run->messages.clear();
        run->messageErrors.clear();
        QVERIFY(app.writes()->addToAlbum(albumId, list));
        QTRY_VERIFY_WITH_TIMEOUT(!run->messages.isEmpty(), 5000);
        QVERIFY2(run->messages.constFirst().startsWith(u"Added 2 items to “Picks”; 1 could not be added."_s), qPrintable(run->messages.constFirst()));
        QVERIFY(run->messageErrors.constFirst());
        QVERIFY(env->server().hasRelation(recordOf(a), albumRecord));
        QVERIFY(!env->server().hasRelation(recordOf(b), albumRecord));
        QVERIFY(env->server().hasRelation(recordOf(c), albumRecord));
        app.showView(u"album:%1"_s.arg(albumId));
        QTRY_COMPARE(app.photos()->count(), 2);
        QTRY_COMPARE(app.albums()->album(albumId)->itemCount, 2);

        // Remove one of them (the selection in the album view).
        env->server().modifyFault = {};
        run->messages.clear();
        run->messageErrors.clear();
        QVERIFY(!app.writes()->reasonForAlbum(WriteController::RemoveFromAlbum, albumId).size());
        QVERIFY(app.writes()->removeFromAlbum(albumId, {ids.at(0)}));
        QTRY_VERIFY_WITH_TIMEOUT(!run->messages.isEmpty(), 5000);
        QCOMPARE(run->messages.constFirst(), u"Removed 1 item from “Picks”."_s);
        QVERIFY(!env->server().hasRelation(recordOf(a), albumRecord));
        QTRY_COMPARE(app.photos()->count(), 1);
        // The photo stays in the library.
        QVERIFY(app.library()->asset(ids.at(0)).has_value());

        // The details panel lists the album of the remaining one.
        app.activate(ids.at(2), -1);
        QTRY_VERIFY(app.viewer()->detailsLoaded());
        QCOMPARE(app.viewer()->details().value(u"albums"_s).toStringList(), QStringList{u"Picks"_s});
    }

    void newAlbumWithItems()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        const qint64 id = idOf(*run, plainIndex());
        QVERIFY(app.writes()->createAlbum(u"Fresh"_s, {id}));
        QTRY_VERIFY_WITH_TIMEOUT(run->messages.contains(u"Added 1 item to “Fresh”."_s), 5000);
        const qint64 albumId = albumIdOf(app.albums(), u"Fresh"_s);
        QVERIFY(albumId > 0);
        QTRY_COMPARE(app.albums()->album(albumId)->itemCount, 1);
    }

    void favoriteSelection()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        PhotoModel *photos = app.photos();
        // Select three loaded rows that are not favorites yet.
        QList<int> rows;
        for (int row = 0; row < photos->count() && rows.size() < 3; ++row) {
            for (int i = 0; i < 40 && photos->assetIdAt(row) <= 0; ++i) {
                QTest::qWait(50);
            }
            if (!photos->isFavoriteAt(row) && photos->zoneAt(row) == u"PrimarySync"_s) {
                rows << row;
            }
        }
        QCOMPARE(rows.size(), 3);
        photos->clearSelection();
        for (const int row : rows) {
            photos->select(row, Qt::ControlModifier);
        }
        QCOMPARE(photos->selectedCount(), 3);
        QVERIFY(!app.writes()->selectionAllFavorite());
        QVERIFY(app.writes()->setFavoriteForSelection(true));
        QTRY_VERIFY_WITH_TIMEOUT(run->messages.contains(u"Added 3 items to Favorites."_s), 5000);
        QVERIFY(app.writes()->selectionAllFavorite());
        for (const int row : rows) {
            QVERIFY(photos->isFavoriteAt(row));
        }
    }

    void sharedLibraryIsRefusedUpFront()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        WriteController *w = app.writes();
        QTRY_VERIFY(app.library()->zone(kSharedZone).has_value());
        // The reasons come from Mutator::unsupportedReason.
        const QString fav = w->reasonForZone(WriteController::Favorite, kSharedZone);
        QVERIFY2(fav.startsWith(u"Not supported for Shared Library items"_s), qPrintable(fav));
        QVERIFY(!w->reasonForZone(WriteController::AddToAlbum, kSharedZone).isEmpty());
        QVERIFY(w->reasonForZone(WriteController::Favorite, u"PrimarySync"_s).isEmpty());
        // Refused before anything is sent.
        const QStringList sharedRecords = app.library()->assetRecordNames(kSharedZone);
        QVERIFY(!sharedRecords.isEmpty());
        const qint64 sharedId = app.library()->assetId(kSharedZone, sharedRecords.constFirst());
        QVERIFY(sharedId > 0);
        const int bodies = int(env->server().modifyBodies.size());
        QVERIFY(!w->setFavorite(sharedId, true));
        QCOMPARE(run->messages.constLast(), fav);
        QCOMPARE(int(env->server().modifyBodies.size()), bodies);
        // A Shared Library item cannot go into a personal album.
        QSignalSpy created(w, &WriteController::albumCreated);
        QVERIFY(w->createAlbum(u"Mine"_s));
        QVERIFY(created.wait(5000));
        const qint64 albumId = created.first().at(0).toLongLong();
        QTRY_VERIFY(app.albums()->album(albumId).has_value());
        QVERIFY(!w->reasonForAddingTo(albumId, kSharedZone).isEmpty());
        QVERIFY(w->reasonForAddingTo(albumId, u"PrimarySync"_s).isEmpty());
        // A shared album is not ours to change.
        for (const store::Album &a : app.library()->albums()) {
            if (a.kind == store::AlbumKind::SharedAlbum) {
                QVERIFY(!w->reasonForAlbum(WriteController::RenameAlbum, a.id).isEmpty());
            }
        }
    }

    void sharedAlbumIsReadOnly()
    {
        env = std::make_unique<fakecloud::Environment>();
        spec.sharedAlbums = 1;
        spec.sharedAlbumAssets = 6;
        env->populate(spec);
        wallet.insert(QString::fromLatin1(AccountController::kWalletKey), QJsonDocument(env->savedSession().toJson()).toJson(QJsonDocument::Compact));
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        WriteController *w = app.writes();
        // The sidebar's Shared section lists it, with its title and item count.
        QTRY_COMPARE(app.sharedAlbums()->rowCount(), 1);
        const QModelIndex row = app.sharedAlbums()->index(0);
        QCOMPARE(app.sharedAlbums()->data(row, AlbumsModel::NameRole).toString(), u"Cousins' Wedding"_s);
        const qint64 albumId = app.sharedAlbums()->data(row, AlbumsModel::AlbumIdRole).toLongLong();
        QTRY_COMPARE(app.sharedAlbums()->data(app.sharedAlbums()->index(0), AlbumsModel::ItemCountRole).toInt(), 6);
        QVERIFY(app.hasShared());
        // Not one of the personal albums.
        QCOMPARE(rowOfAlbum(app.albums(), u"Cousins' Wedding"_s), -1);

        const auto album = app.library()->album(albumId);
        QVERIFY(album);
        const QString zone = album->zone;
        QVERIFY(zone.startsWith(u"SharedCollection-"_s));
        const QString fav = w->reasonForZone(WriteController::Favorite, zone);
        QVERIFY2(fav.startsWith(u"Shared albums are read-only here"_s), qPrintable(fav));
        QVERIFY(w->reasonForZone(WriteController::AddToAlbum, zone).startsWith(u"Shared albums are read-only here"_s));
        for (int op : {int(WriteController::RenameAlbum), int(WriteController::DeleteAlbum)}) {
            const QString reason = w->reasonForAlbum(op, albumId);
            QVERIFY2(reason.startsWith(u"Shared albums are read-only here"_s), qPrintable(reason));
        }
        QVERIFY(!w->reasonForAddingTo(albumId).isEmpty());
        QVERIFY(!w->reasonForAddingTo(albumId, u"PrimarySync"_s).isEmpty());

        // Refused before anything is sent: favorite, rename, delete, add, remove, upload.
        const QStringList records = app.library()->assetRecordNames(zone);
        QCOMPARE(records.size(), 6);
        const qint64 sharedId = app.library()->assetId(zone, records.constFirst());
        const int bodies = int(env->server().modifyBodies.size());
        QVERIFY(!w->setFavorite(sharedId, true));
        QCOMPARE(run->messages.constLast(), fav);
        QVERIFY(!w->renameAlbum(albumId, u"Mine now"_s));
        QVERIFY(!w->deleteAlbum(albumId));
        QVERIFY(!w->addToAlbum(albumId, {idOf(*run, plainIndex())}));
        QVERIFY(!w->removeFromAlbum(albumId, {sharedId}));
        const QString image = writeImage(u"up.jpg"_s, Qt::red);
        QVERIFY(!w->upload({image}, albumId));
        QCOMPARE(int(env->server().modifyBodies.size()), bodies);
        QVERIFY(env->server().uploadRequests.isEmpty());
        QCOMPARE(app.library()->album(albumId)->name, u"Cousins' Wedding"_s);

        // A shared album item cannot go into a personal album either.
        QSignalSpy created(w, &WriteController::albumCreated);
        QVERIFY(w->createAlbum(u"Mine"_s));
        QVERIFY(created.wait(5000));
        const qint64 mine = created.first().at(0).toLongLong();
        QTRY_VERIFY(app.albums()->album(mine).has_value());
        QVERIFY(w->reasonForAddingTo(mine, zone).startsWith(u"Shared albums are read-only here"_s));
        QVERIFY(!w->addToAlbum(mine, {sharedId}));

        // With the safety switch off the read-only reason still comes first.
        app.settings()->setAllowLibraryChanges(false);
        QVERIFY(w->reasonForZone(WriteController::Favorite, zone).startsWith(u"Shared albums are read-only here"_s));
        QVERIFY(w->reasonForAlbum(WriteController::RenameAlbum, albumId).startsWith(u"Shared albums are read-only here"_s));
    }

    void safetySwitchBlocksEveryWrite()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run, false);
        WriteController *w = app.writes();
        QVERIFY(!w->isAllowed());
        QVERIFY(w->isOnline());
        QVERIFY(!w->isEnabled());
        QVERIFY(!w->disabledReason().isEmpty());
        const qint64 id = idOf(*run, plainIndex());
        qint64 albumId = 0;
        for (const store::Album &a : app.library()->albums()) {
            if (a.kind == store::AlbumKind::Album && a.zone == u"PrimarySync"_s) {
                albumId = a.id;
            }
        }
        QVERIFY(albumId > 0);
        const QString file = writeImage(u"blocked.jpg"_s, Qt::red);
        app.photos()->select(0, 0);

        QVERIFY(!w->setFavorite(id, true));
        QVERIFY(!w->setFavoriteForSelection(true));
        QVERIFY(!w->createAlbum(u"No"_s));
        QVERIFY(!w->renameAlbum(albumId, u"No"_s));
        QVERIFY(!w->deleteAlbum(albumId));
        QVERIFY(!w->addToAlbum(albumId, {id}));
        QVERIFY(!w->removeFromAlbum(albumId, {id}));
        QVERIFY(!w->upload({file}));
        QCOMPARE(run->messages.size(), 8);
        for (const QString &m : std::as_const(run->messages)) {
            QCOMPARE(m, w->disabledReason());
        }
        // The reasons the UI shows say the same.
        QCOMPARE(w->reasonForZone(WriteController::Favorite, u"PrimarySync"_s), w->disabledReason());
        QCOMPARE(w->reasonForSelection(WriteController::AddToAlbum), w->disabledReason());
        QCOMPARE(w->reasonForAlbum(WriteController::DeleteAlbum, albumId), w->disabledReason());
        QCOMPARE(w->uploadReason(), w->disabledReason());
        QTest::qWait(300);
        QVERIFY(env->server().modifyBodies.isEmpty());
        QVERIFY(env->server().uploadRequests.isEmpty());
        QCOMPARE(w->uploads()->count(), 0);
        QVERIFY(!app.library()->asset(id)->favorite);

        // Turning it on enables them, live.
        QSignalSpy state(w, &WriteController::stateChanged);
        app.settings()->setAllowLibraryChanges(true);
        QVERIFY(state.count() >= 1);
        QVERIFY(w->isEnabled());
        QVERIFY(w->disabledReason().isEmpty());
        // Viewing and downloading never depended on it (other tests); off again blocks again.
        app.settings()->setAllowLibraryChanges(false);
        QVERIFY(!w->setFavorite(id, true));
    }

    void uploadHappyPathAndDuplicate()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        WriteController *w = app.writes();
        QVERIFY2(w->uploadReason().isEmpty(), qPrintable(w->uploadReason()));
        UploadQueue *q = w->uploads();
        const QString first = writeImage(u"first.jpg"_s, Qt::darkGreen);
        const QString second = writeImage(u"second.jpg"_s, Qt::darkBlue);
        const int before = app.photos()->count();

        QSignalSpy run1(q, &UploadQueue::runFinished);
        QVERIFY(w->upload({QUrl::fromLocalFile(first)}));
        QVERIFY(run1.wait(10000));
        QCOMPARE(q->stateAt(0), int(UState::Finished));
        QCOMPARE(run->uploadNotes.size(), 1);
        QCOMPARE(run->uploadNotes.constLast().uploaded, 1);
        QCOMPARE(run->uploadNotes.constLast().duplicates, 0);
        QCOMPARE(run->uploadNotes.constLast().firstFileName, u"first.jpg"_s);
        // The new asset is in the store and the grid.
        const qint64 newId = q->data(q->index(0), UploadQueue::AssetIdRole).toLongLong();
        QVERIFY(newId > 0);
        QTRY_COMPARE(app.photos()->count(), before + 1);

        // The same file again plus a new one: one duplicate, one added; one notification.
        QSignalSpy run2(q, &UploadQueue::runFinished);
        QVERIFY(w->upload({first, second}));
        QVERIFY(run2.wait(10000));
        QCOMPARE(q->count(), 3);
        QCOMPARE(q->stateAt(1), int(UState::Duplicate));
        QCOMPARE(q->stateAt(2), int(UState::Finished));
        QCOMPARE(q->duplicateCount(), 1);
        QCOMPARE(run->uploadNotes.size(), 2);
        QCOMPARE(run->uploadNotes.constLast().uploaded, 1);
        QCOMPARE(run->uploadNotes.constLast().duplicates, 1);
        QCOMPARE(run->uploadNotes.constLast().failed, 0);
        QTRY_COMPARE(app.photos()->count(), before + 2);

        // A file that is not a photo is refused before anything is sent and gets a row with the reason.
        const QString text = dir->filePath(u"notes.txt"_s);
        QFile f(text);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("hello");
        f.close();
        const int requests = int(env->server().uploadRequests.size());
        QVERIFY(!w->upload({text}));
        QCOMPARE(q->stateAt(3), int(UState::Failed));
        QVERIFY(q->data(q->index(3), UploadQueue::MessageRole).toString().startsWith(u"not a photo or video"_s));
        QCOMPARE(int(env->server().uploadRequests.size()), requests);
        QVERIFY(run->messages.constLast().contains(u"cannot be uploaded"_s));

        q->clearInactive();
        QCOMPARE(q->count(), 0);
    }

    void uploadIntoAlbum()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        QSignalSpy created(app.writes(), &WriteController::albumCreated);
        QVERIFY(app.writes()->createAlbum(u"Uploads"_s));
        QVERIFY(created.wait(5000));
        const qint64 albumId = created.first().at(0).toLongLong();
        QTRY_VERIFY(app.albums()->album(albumId).has_value());
        QSignalSpy done(app.writes()->uploads(), &UploadQueue::runFinished);
        QVERIFY(app.writes()->upload({writeImage(u"album.jpg"_s, Qt::yellow)}, albumId));
        QVERIFY(done.wait(10000));
        QCOMPARE(app.writes()->uploads()->stateAt(0), int(UState::Finished));
        QVERIFY(app.writes()->uploads()->data(app.writes()->uploads()->index(0), UploadQueue::AddedToAlbumRole).toBool());
        QTRY_COMPARE(app.albums()->album(albumId)->itemCount, 1);
    }

    void uploadCancel()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        UploadQueue *q = app.writes()->uploads();
        env->uploadTransport().hold = true; // the bytes never finish until released
        const QString a = writeImage(u"held.jpg"_s, Qt::cyan);
        const QString b = writeImage(u"queued.jpg"_s, Qt::magenta);
        QVERIFY(app.writes()->upload({a, b}));
        QCOMPARE(q->count(), 2);
        QTRY_COMPARE(q->stateAt(0), int(UState::Uploading));
        QCOMPARE(q->stateAt(1), int(UState::Queued));
        QTRY_VERIFY(!env->uploadTransport().held.isEmpty());
        // Cancel the queued one first, then the running one (its registration was not sent).
        QSignalSpy finished(q, &UploadQueue::runFinished);
        q->cancel(1);
        q->cancel(0);
        env->uploadTransport().release();
        QTRY_COMPARE(q->stateAt(0), int(UState::Cancelled));
        QTRY_COMPARE(q->stateAt(1), int(UState::Cancelled));
        QCOMPARE(q->activeCount(), 0);
        QTest::qWait(200);
        QCOMPARE(finished.count(), 0); // all cancelled: no notification
        QVERIFY(run->uploadNotes.isEmpty());
        // Try Again sends it after all.
        env->uploadTransport().hold = false;
        q->retry(0);
        QVERIFY(finished.wait(10000));
        QCOMPARE(run->uploadNotes.size(), 1);
        QCOMPARE(run->uploadNotes.constLast().uploaded, 1);
    }

    void uploadUnavailable()
    {
        env->apple().offerPhotosUpload = false;
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        WriteController *w = app.writes();
        QVERIFY(w->isEnabled()); // other writes work
        const QString reason = w->uploadReason();
        QVERIFY2(reason.startsWith(u"Uploading is not available"_s), qPrintable(reason));
        QVERIFY(!w->upload({writeImage(u"x.jpg"_s, Qt::gray)}));
        QCOMPARE(run->messages.constLast(), reason);
        QCOMPARE(w->uploads()->count(), 0);
        QVERIFY(env->server().uploadRequests.isEmpty());
    }

    void offlineHasNoWriters()
    {
        auto run = startApp();
        AppController &app = *run->app;
        run->app->settings()->setAllowLibraryChanges(true);
        // Before sign-in there is no pipeline: writes are refused with the reason.
        QVERIFY(!app.writes()->isOnline());
        QVERIFY(!app.writes()->disabledReason().isEmpty());
        QVERIFY(!app.writes()->setFavorite(1, true));
        QVERIFY(app.mutator() == nullptr);
        startAndSync(*run);
        QVERIFY(app.mutator() != nullptr);
        QVERIFY(app.uploader() != nullptr);
        QVERIFY(app.writes()->isOnline());
    }
};

QTEST_MAIN(TestWrites)
#include "tst_writes.moc"
