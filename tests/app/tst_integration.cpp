// SPDX-License-Identifier: GPL-3.0-or-later
// The whole app pipeline against the scripted iCloud of src/app/dev (built on
// tests/icloud): AccountController -> AppController -> PhotosClient,
// SyncEngine, MediaFetcher -> Library / ThumbnailCache -> PhotoModel and the
// thumbnail image provider. No network.
#include "accountcontroller.h"
#include "accountstorage.h"
#include "albumsmodel.h"
#include "appcontroller.h"
#include "fakeicloud.h"
#include "photomodel.h"
#include "secretstore.h"
#include "syncadapters.h"
#include "syncstatus.h"
#include "thumbnailprovider.h"

#include "fakephotos.h"

#include <icloud/photosclient.h>
#include <store/library.h>
#include <store/thumbnailcache.h>
#include <sync/downloader.h>
#include <sync/mediafetcher.h>
#include <sync/syncengine.h>

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QQuickTextureFactory>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace Qt::StringLiterals;
using Status = AccountController::Status;

namespace
{

QImage imageOf(QQuickImageResponse *response)
{
    std::unique_ptr<QQuickTextureFactory> f(response->textureFactory());
    return f ? f->image() : QImage();
}

/// Everything one app run needs; destroyed in the right order.
struct AppRun {
    std::unique_ptr<AppController> app;
    AccountController *account = nullptr;
    int finishedRuns = 0;
    int failedRuns = 0;
    int pipelines = 0;
};

} // namespace

class TestIntegration : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<fakecloud::Environment> env;
    std::shared_ptr<AccountStorage> storage;
    InMemorySecretStore *secrets = nullptr; // owned by the run's account
    QHash<QString, QByteArray> wallet; // survives app runs
    fakecloud::LibrarySpec specA;

    QString walletKey() const
    {
        return QString::fromLatin1(AccountController::kWalletKey);
    }

    QString pictures() const
    {
        return dir->filePath(u"Pictures"_s);
    }

    std::unique_ptr<AppRun> startApp()
    {
        auto run = std::make_unique<AppRun>();
        secrets = new InMemorySecretStore;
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
        setup.downloadDirectory = pictures();
        AppRun *r = run.get();
        setup.configurePipeline = [r](icloud::PhotosClient *client, sync::SyncEngine *engine, sync::MediaFetcher *) {
            icloud::PhotosClient::RetryPolicy policy;
            policy.baseDelayMs = 5;
            policy.maxDelayMs = 50;
            policy.maxNetworkRetries = 1;
            client->setRetryPolicy(policy);
            sync::SyncEngine::Options o = engine->options();
            o.pollIntervalMs = 0;
            o.offlineRetryMs = 0;
            o.indexingRetryDelayMs = 10;
            engine->setOptions(o);
            ++r->pipelines;
            QObject::connect(engine, &sync::SyncEngine::finished, engine, [r](bool ok) {
                ++(ok ? r->finishedRuns : r->failedRuns);
            });
        };
        run->app = std::make_unique<AppController>(setup);
        return run;
    }

    void keepWallet()
    {
        if (secrets) {
            wallet = secrets->entries;
        }
    }

    int expectedVisible(const fakecloud::LibrarySpec &spec) const
    {
        int n = 0;
        for (int i = 0; i < spec.assets; ++i) {
            const fake::PhotoSpec s = fakecloud::Environment::photo(i, spec);
            n += (!s.hidden && !s.deleted) ? 1 : 0;
        }
        fakecloud::LibrarySpec shared = spec;
        shared.prefix = spec.prefix + u"S"_s;
        for (int i = 0; i < spec.sharedLibraryAssets; ++i) {
            const fake::PhotoSpec s = fakecloud::Environment::photo(i * 3 + 1, shared);
            n += (!s.hidden && !s.deleted) ? 1 : 0;
        }
        return n;
    }

    /// The model row of an asset (waits for the asynchronous lookup), -1 if absent.
    int rowOf(PhotoModel *model, qint64 assetId)
    {
        QSignalSpy found(model, &PhotoModel::indexFound);
        model->locate(assetId);
        if (!found.wait(3000)) {
            return -2;
        }
        return found.first().at(1).toInt();
    }

    /// The model data of a row once its page is loaded.
    QVariant rowData(PhotoModel *model, int row, int role)
    {
        const QModelIndex idx = model->index(row);
        if (!model->data(idx, PhotoModel::LoadedRole).toBool()) {
            QSignalSpy loaded(model, &PhotoModel::pageLoaded);
            model->data(idx, PhotoModel::AssetIdRole);
            for (int i = 0; i < 20 && !model->data(idx, PhotoModel::LoadedRole).toBool(); ++i) {
                loaded.wait(200);
            }
        }
        return model->data(idx, role);
    }

    /// Ask for a thumbnail the way a grid cell does; returns the image (null on timeout).
    QImage thumbnail(ThumbnailImageProvider &provider, const QString &url)
    {
        const QString id = url.mid(QStringLiteral("image://nimbus/").size());
        std::unique_ptr<QQuickImageResponse> response(provider.requestImageResponse(id, QSize(128, 128)));
        QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
        if (!finished.wait(5000)) {
            return {};
        }
        return imageOf(response.get());
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<fakecloud::Environment>();
        specA = fakecloud::LibrarySpec();
        specA.assets = 700;
        specA.sharedLibraryAssets = 40;
        env->populate(specA);
        storage = std::make_shared<AccountStorage>(dir->filePath(u"data"_s), dir->filePath(u"cache"_s));
        wallet.clear();
        wallet.insert(walletKey(), QJsonDocument(env->savedSession().toJson()).toJson(QJsonDocument::Compact));
    }

    void cleanup()
    {
        QVERIFY2(env->failures().isEmpty(), qPrintable(env->failures().join(u'\n')));
        env.reset();
        storage.reset();
        dir.reset();
    }

    void accountKeys()
    {
        const QString k1 = storage->keyFor(u"8181818181"_s);
        QCOMPARE(k1.size(), 32);
        QCOMPARE(storage->keyFor(u"8181818181"_s), k1); // stable
        QVERIFY(storage->keyFor(u"9292929292"_s) != k1);
        QVERIFY(storage->keyFor({}).isEmpty());
        // Salted per installation: another installation names the same account differently.
        AccountStorage other(dir->filePath(u"other-data"_s), dir->filePath(u"other-cache"_s));
        QVERIFY(other.keyFor(u"8181818181"_s) != k1);
        const QFileInfo salt(dir->filePath(u"data/accounts/.salt"_s));
        QVERIFY(salt.exists());
        QCOMPARE(salt.permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());
        // A fresh storage object reads the same salt.
        AccountStorage again(dir->filePath(u"data"_s), dir->filePath(u"cache"_s));
        QCOMPARE(again.keyFor(u"8181818181"_s), k1);
        QVERIFY(!again.open(u"../escape"_s).library);
    }

    void endToEnd()
    {
        auto run = startApp();
        AppController &app = *run->app;
        PhotoModel *model = app.photos();
        ThumbnailImageProvider provider(app.thumbnailBroker());

        // Restore the saved session -> zone discovery -> full index.
        run->account->start();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 1, 20000);
        QCOMPARE(run->failedRuns, 0);
        QCOMPARE(run->account->status(), Status::SignedIn);
        QVERIFY(app.isLibraryAvailable());
        QVERIFY(app.syncEngine());
        const QString keyA = app.accountKey();
        QVERIFY(!keyA.isEmpty());
        QVERIFY(!keyA.contains(env->dsid()));
        QVERIFY(QFileInfo::exists(storage->libraryPath(keyA)));
        std::shared_ptr<store::Library> lib = app.library();
        QCOMPARE(lib->zone(u"PrimarySync"_s)->scope, store::ZoneScope::Private);
        const auto shared = lib->zones().constLast();
        QCOMPARE(shared.kind, store::ZoneKind::SharedLibrary);
        QCOMPARE(shared.scope, store::ZoneScope::Shared);

        // The grid model shows the library (both zones, hidden and deleted excluded).
        const int visible = expectedVisible(specA);
        QTRY_COMPARE_WITH_TIMEOUT(model->count(), visible, 5000);
        QTRY_VERIFY(app.albums()->rowCount() > 0);

        // Thumbnails requested by the model arrive through the real MediaFetcher into the real ThumbnailCache.
        const int downloadsBefore = env->downloadCount();
        for (int row : {0, 1, 2, 50, visible - 1}) {
            const QString url = rowData(model, row, PhotoModel::ThumbnailRole).toString();
            QVERIFY2(url.startsWith(u"image://nimbus/"_s), qPrintable(url));
            const QImage image = thumbnail(provider, url);
            QVERIFY2(image.width() > 1 && image.height() > 1, qPrintable(url));
        }
        QCOMPARE(env->downloadCount(), downloadsBefore + 5);
        QVERIFY(app.thumbnailCache()->entryCount() >= 5);
        // Asked again: from the cache, no download.
        thumbnail(provider, rowData(model, 0, PhotoModel::ThumbnailRole).toString());
        QCOMPARE(env->downloadCount(), downloadsBefore + 5);

        // An edited photo shows its edited thumbnail.
        const qint64 editedId = lib->assetId(u"PrimarySync"_s, u"FA-000004"_s);
        QVERIFY(lib->asset(editedId)->adjusted);
        QCOMPARE(lib->displayResource(editedId)->resource.kind, store::ResourceKind::EditedThumbnail);

        // A flood of requests: more than the fetcher queues. Every one is answered.
        {
            const QList<qint64> ids = lib->pageIds(store::View::timeline(), 0, 420);
            QCOMPARE(ids.size(), 420);
            auto *source = new FetcherThumbnailSource(app.mediaFetcher());
            int answered = 0;
            connect(source, &ThumbnailSource::ready, this, [&answered]() {
                ++answered;
            });
            connect(source, &ThumbnailSource::failed, this, [&answered]() {
                ++answered;
            });
            app.mediaFetcher()->setMaxConcurrentThumbnails(2);
            for (const qint64 id : ids) {
                source->request(id, store::ResourceKind::Thumbnail);
            }
            QVERIFY(source->overflowCount() > 0); // the fetcher dropped some
            QTRY_COMPARE_WITH_TIMEOUT(answered, 420, 20000);
            QCOMPARE(source->overflowCount(), 0);
            delete source;
        }

        // Download an original: it must survive sign-out.
        QSignalSpy downloaded(app.mediaFetcher(), &sync::MediaFetcher::downloadFinished);
        app.mediaFetcher()->downloadOriginal(lib->assetId(u"PrimarySync"_s, u"FA-000001"_s));
        QVERIFY(downloaded.wait(5000));
        const QString original = downloaded.first().at(1).toString();
        QVERIFY(original.startsWith(pictures()));
        QVERIFY(QFileInfo::exists(original));

        // Incremental change: one added, one deleted, one favorited, one edited.
        const QString editedUrlBefore = rowData(model, rowOf(model, lib->assetId(u"PrimarySync"_s, u"FA-000030"_s)), PhotoModel::ThumbnailRole).toString();
        fake::PhotoSpec added = fakecloud::Environment::photo(0, specA);
        added.asset = u"FA-NEW"_s;
        added.master = u"M-FA-NEW"_s;
        added.assetDateMs += 3600 * 1000; // the newest item
        added.favorite = false;
        added.edited = false;
        env->server().addPhoto(added);
        env->server().removePhoto(u"FA-000010"_s);
        fake::PhotoSpec fav = fakecloud::Environment::photo(20, specA);
        QVERIFY(!fav.favorite);
        fav.favorite = true;
        env->server().updatePhoto(fav);
        fake::PhotoSpec edit = fakecloud::Environment::photo(30, specA);
        QVERIFY(!edit.edited);
        edit.edited = true;
        env->server().updatePhoto(edit);

        QSignalSpy refreshed(model, &PhotoModel::refreshed);
        app.sync()->syncNow();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(model->count(), visible, 5000); // +1 -1
        QVERIFY(refreshed.count() > 0 || refreshed.wait(3000));
        const qint64 addedId = lib->assetId(u"PrimarySync"_s, u"FA-NEW"_s);
        QVERIFY(addedId > 0);
        QCOMPARE(rowOf(model, addedId), 0); // newest first
        QCOMPARE(lib->assetId(u"PrimarySync"_s, u"FA-000010"_s), 0);
        const int favRow = rowOf(model, lib->assetId(u"PrimarySync"_s, u"FA-000020"_s));
        QVERIFY(favRow >= 0);
        QTRY_VERIFY(rowData(model, favRow, PhotoModel::FavoriteRole).toBool());
        const qint64 editId = lib->assetId(u"PrimarySync"_s, u"FA-000030"_s);
        QCOMPARE(lib->displayResource(editId)->resource.kind, store::ResourceKind::EditedThumbnail);
        const int editRow = rowOf(model, editId);
        QTRY_VERIFY(rowData(model, editRow, PhotoModel::ThumbnailRole).toString() != editedUrlBefore);
        const QImage editedImage = thumbnail(provider, rowData(model, editRow, PhotoModel::ThumbnailRole).toString());
        QVERIFY(editedImage.width() > 1);
        QVERIFY(!app.thumbnailCache()->lookup({u"PrimarySync"_s, u"FA-000030"_s, store::ResourceKind::EditedThumbnail, edit.checksum(u"editthumb"_s)}).isEmpty());

        // Sign out: the account's library and thumbnails go; the original stays.
        QSignalSpy removed(&app, &AppController::accountDataRemoved);
        run->account->signOut();
        QVERIFY(!app.isLibraryAvailable());
        QVERIFY(!app.syncEngine());
        QCOMPARE(model->count(), 0);
        QVERIFY(removed.wait(5000));
        QVERIFY(!QFileInfo::exists(QFileInfo(storage->libraryPath(keyA)).absolutePath()));
        QVERIFY(!QFileInfo::exists(storage->thumbnailDirectory(keyA)));
        QVERIFY(QFileInfo::exists(original));
        QVERIFY(storage->keys().isEmpty());
        lib.reset();

        // Sign in as somebody else: none of the first account's rows.
        env->setAccount(u"other@example.com"_s, u"9292929292"_s);
        fakecloud::LibrarySpec specB;
        specB.assets = 60;
        specB.prefix = u"OB"_s;
        specB.seed = 9;
        specB.albums = false;
        env->populate(specB);
        QTRY_COMPARE(run->account->status(), Status::SignedOut);
        run->account->signIn(env->appleId(), env->password());
        QTRY_COMPARE(run->account->status(), Status::AwaitingCode);
        run->account->submitCode(env->code());
        QTRY_COMPARE(run->account->status(), Status::SignedIn);
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 3, 10000);
        const QString keyB = app.accountKey();
        QVERIFY(!keyB.isEmpty() && keyB != keyA);
        QTRY_COMPARE_WITH_TIMEOUT(model->count(), expectedVisible(specB), 5000);
        const QList<store::Asset> rows = app.library()->page(store::View::timeline(), 0, 1000);
        QCOMPARE(rows.size(), expectedVisible(specB));
        for (const store::Asset &a : rows) {
            QVERIFY2(a.recordName.startsWith(u"OB-"_s), qPrintable(a.recordName));
        }
        QVERIFY(app.thumbnailCache()->entryCount() == 0);
        QCOMPARE(storage->keys(), QStringList{keyB});
    }

    void sharedAlbumsComeAndGo()
    {
        env = std::make_unique<fakecloud::Environment>();
        fakecloud::LibrarySpec spec;
        spec.assets = 60;
        spec.sharedAlbums = 2;
        spec.sharedAlbumAssets = 5;
        env->populate(spec);
        wallet.insert(walletKey(), QJsonDocument(env->savedSession().toJson()).toJson(QJsonDocument::Compact));
        auto run = startApp();
        AppController &app = *run->app;
        run->account->start();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 1, 20000);
        QTRY_COMPARE(app.sharedAlbums()->rowCount(), 2);
        QVERIFY(app.hasShared());
        QTRY_COMPARE(app.photos()->count(), expectedVisible(spec)); // the timeline leaves them out

        // The shared database stops answering: the main sync goes on, the albums stay.
        env->server().sharedDatabaseStatus = 503;
        app.syncEngine()->syncNow();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 2, 20000);
        QCOMPARE(run->failedRuns, 0);
        QCOMPARE(app.sharedAlbums()->rowCount(), 2);
        QVERIFY(app.syncEngine()->lastError().isEmpty());

        // Back, and one album was left: it goes from the sidebar and the library.
        env->server().sharedDatabaseStatus = 0;
        const QString gone = u"SharedCollection-5A1B01C3D-FAKE"_s;
        QVERIFY(env->server().zones.remove(gone) == 1);
        app.syncEngine()->syncNow();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 3, 20000);
        QTRY_COMPARE(app.sharedAlbums()->rowCount(), 1);
        QCOMPARE(app.sharedAlbums()->data(app.sharedAlbums()->index(0), AlbumsModel::NameRole).toString(), u"Cousins' Wedding"_s);
        QVERIFY(app.library()->assetRecordNames(gone).isEmpty());
        QCOMPARE(app.photos()->count(), expectedVisible(spec));
    }

    void offlineStartShowsTheLocalLibrary()
    {
        int visible = 0;
        QString url;
        {
            auto run = startApp();
            run->account->start();
            QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 1, 20000);
            visible = run->app->photos()->count();
            QTRY_COMPARE(run->app->photos()->count(), expectedVisible(specA));
            visible = run->app->photos()->count();
            ThumbnailImageProvider provider(run->app->thumbnailBroker());
            url = rowData(run->app->photos(), 3, PhotoModel::ThumbnailRole).toString();
            QVERIFY(thumbnail(provider, url).width() > 1);
            keepWallet();
        }
        // No network now.
        env->setOffline(true);
        const int downloads = env->downloadCount();
        auto run = startApp();
        AppController &app = *run->app;
        ThumbnailImageProvider provider(app.thumbnailBroker());
        run->account->start();
        // The library shows right away, while the session is checked...
        QTRY_VERIFY(app.isLibraryAvailable());
        QTRY_COMPARE(app.photos()->count(), visible);
        // ...and once that fails it says offline, not error.
        QTRY_COMPARE(run->account->status(), Status::Offline);
        QVERIFY(app.isLibraryAvailable());
        QCOMPARE(app.sync()->state(), SyncStatus::State::Offline);
        QVERIFY(app.sync()->isAvailable()); // "Try Again"
        QVERIFY(!app.syncEngine());
        // Cached thumbnails still load.
        QCOMPARE(rowData(app.photos(), 3, PhotoModel::ThumbnailRole).toString(), url);
        QVERIFY(thumbnail(provider, url).width() > 1);
        QCOMPARE(env->downloadCount(), downloads);

        // Back online: Try Again restores the session and the pipeline starts.
        env->setOffline(false);
        app.sync()->syncNow();
        QTRY_COMPARE(run->account->status(), Status::SignedIn);
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 1, 10000);
        QCOMPARE(app.sync()->state(), SyncStatus::State::Idle);
    }

    void sessionExpiryRestartsThePipeline()
    {
        auto run = startApp();
        AppController &app = *run->app;
        run->account->setReconnectInterval(0);
        run->account->start();
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 1, 20000);
        QCOMPARE(run->pipelines, 1);

        // The next photos request is refused (421): re-validated silently, then synced again.
        bool refuseOnce = true;
        env->server().interceptor = [&refuseOnce](const icloud::HttpRequest &) -> std::optional<icloud::HttpResponse> {
            if (std::exchange(refuseOnce, false)) {
                return jsonResponse(421, QJsonObject{{u"error"_s, u"Authentication required"_s}});
            }
            return std::nullopt;
        };
        app.sync()->syncNow();
        QTRY_VERIFY(run->failedRuns >= 1 || run->pipelines >= 2);
        QTRY_COMPARE(run->pipelines, 2); // torn down on expiry, rebuilt after re-authentication
        QTRY_COMPARE(run->account->status(), Status::SignedIn);
        QTRY_COMPARE_WITH_TIMEOUT(run->finishedRuns, 2, 10000);
        QVERIFY(app.isLibraryAvailable());
        env->server().interceptor = nullptr;
    }
};

QTEST_MAIN(TestIntegration)
#include "tst_integration.moc"
