// SPDX-License-Identifier: GPL-3.0-or-later
// The viewer, download queue, streaming and settings of the app against the
// scripted iCloud of src/app/dev: real AppController, PhotosClient,
// SyncEngine, MediaFetcher, Library and ThumbnailCache; real media bodies
// (JPEG medium renditions, HEIC originals, HEVC/H.264 videos) from FakeMedia.
// Only the local stream server is contacted (127.0.0.1); nothing else.
#include "accountcontroller.h"
#include "accountstorage.h"
#include "albumsmodel.h"
#include "appcontroller.h"
#include "appsettings.h"
#include "downloadmanager.h"
#include "fakeicloud.h"
#include "fakemedia.h"
#include "photomodel.h"
#include "secretstore.h"
#include "streamresolver.h"
#include "thumbnailprovider.h"
#include "viewercontroller.h"

#include "fakephotos.h"

#include <icloud/photosclient.h>
#include <store/library.h>
#include <store/thumbnailcache.h>
#include <sync/downloader.h>
#include <sync/mediafetcher.h>
#include <sync/syncengine.h>

#include <KConfigGroup>
#include <KJob>
#include <KSharedConfig>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QQuickTextureFactory>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrlQuery>

using namespace Qt::StringLiterals;
using State = DownloadManager::State;

namespace
{

/// Records completion notifications instead of showing them.
class RecordingNotifier : public DownloadNotifier
{
public:
    explicit RecordingNotifier(QList<DownloadSummary> *calls)
        : m_calls(calls)
    {
    }
    void notifyFinished(const DownloadSummary &summary) override
    {
        m_calls->append(summary);
    }

private:
    QList<DownloadSummary> *m_calls;
};

struct AppRun {
    std::unique_ptr<AppController> app;
    AccountController *account = nullptr;
    int finishedRuns = 0;
    QList<DownloadSummary> notifications;
    QList<QPointer<KJob>> jobs;
};

QImage imageOf(QQuickImageResponse *response)
{
    std::unique_ptr<QQuickTextureFactory> f(response->textureFactory());
    return f ? f->image() : QImage();
}

bool isRed(QRgb c)
{
    return qRed(c) > 180 && qGreen(c) < 80 && qBlue(c) < 80;
}

} // namespace

class TestViewerDownloads : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::unique_ptr<fakecloud::Environment> env;
    std::shared_ptr<AccountStorage> storage;
    QHash<QString, QByteArray> wallet;
    fakecloud::LibrarySpec spec;

    QString pictures() const
    {
        return dir->filePath(u"Pictures"_s);
    }

    KSharedConfigPtr config() const
    {
        return KSharedConfig::openConfig(dir->filePath(u"nimbusphotosrc"_s), KConfig::SimpleConfig);
    }

    std::unique_ptr<AppRun> startApp(bool verifyLocalFiles = true)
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
        setup.downloadDirectory = pictures();
        setup.config = config();
        AppRun *r = run.get();
        setup.notifierFactory = [r]() {
            return std::make_unique<RecordingNotifier>(&r->notifications);
        };
        setup.jobRegistrar = [r](KJob *job) {
            r->jobs.append(job);
        };
        setup.streamUrlMapper = [e](const QUrl &url) {
            return e->streamUrl(url);
        };
        setup.verifyLocalFiles = verifyLocalFiles;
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
        run->app = std::make_unique<AppController>(setup);
        return run;
    }

    /// Signed in, indexed, the model filled.
    void startAndSync(AppRun &run)
    {
        run.account->start();
        QTRY_VERIFY_WITH_TIMEOUT(run.finishedRuns >= 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(run.app->photos()->count() > 0, 5000);
    }

    qint64 idOf(AppRun &run, int index) const
    {
        return run.app->library()->assetId(u"PrimarySync"_s, fakecloud::Environment::photo(index, spec).asset);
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

    /// The asset id of a model row once its page is loaded.
    qint64 idAtRow(PhotoModel *model, int row)
    {
        for (int i = 0; i < 40 && model->assetIdAt(row) <= 0; ++i) {
            model->data(model->index(row), PhotoModel::AssetIdRole);
            QTest::qWait(50);
        }
        return model->assetIdAt(row);
    }

    /// First index (in the spec) of a visible item of a kind.
    int firstIndexOf(fake::PhotoSpec::Kind kind, int from = 0) const
    {
        for (int i = from; i < spec.assets; ++i) {
            const fake::PhotoSpec s = fakecloud::Environment::photo(i, spec);
            if (s.kind == kind && !s.hidden && !s.deleted && !s.edited) {
                return i;
            }
        }
        return -1;
    }

    QImage medium(AppController &app, qint64 id, QString *error = nullptr)
    {
        ThumbnailImageProvider provider(app.thumbnailBroker());
        std::unique_ptr<QQuickImageResponse> response(provider.requestImageResponse(u"%1/1"_s.arg(id), QSize()));
        QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
        if (!finished.wait(10000)) {
            return {};
        }
        if (error) {
            *error = response->errorString();
        }
        return imageOf(response.get());
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        env = std::make_unique<fakecloud::Environment>();
        spec = fakecloud::LibrarySpec();
        spec.assets = 40;
        spec.sharedLibraryAssets = 0;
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

    void settingsRoundTrip()
    {
        const QString def = dir->filePath(u"Default"_s);
        {
            AppSettings s(config(), def);
            QCOMPARE(s.downloadFolder(), def);
            QCOMPARE(s.cacheLimitMiB(), 2048);
            QCOMPARE(s.cacheLimitBytes(), 2048LL * 1024 * 1024);
            QCOMPARE(s.gridZoom(), 2);
            QCOMPARE(s.preferSmallVideo(), false);
            QCOMPARE(s.syncIntervalMinutes(), 5);

            QSignalSpy folder(&s, &AppSettings::downloadFolderChanged);
            s.setDownloadFolder(QUrl::fromLocalFile(dir->filePath(u"Elsewhere"_s)).toString()); // a URL from the folder dialog
            QCOMPARE(s.downloadFolder(), dir->filePath(u"Elsewhere"_s));
            QCOMPARE(folder.count(), 1);
            s.setDownloadFolder(dir->filePath(u"Elsewhere"_s)); // unchanged: no signal
            QCOMPARE(folder.count(), 1);
            s.setCacheLimitMiB(10); // clamped
            QCOMPARE(s.cacheLimitMiB(), 64);
            s.setCacheLimitMiB(512);
            s.setGridZoom(9); // clamped
            QCOMPARE(s.gridZoom(), 5);
            s.setPreferSmallVideo(true);
            s.setSyncIntervalMinutes(30);
        }
        {
            AppSettings s(config(), def); // read back from disk
            QCOMPARE(s.downloadFolder(), dir->filePath(u"Elsewhere"_s));
            QCOMPARE(s.cacheLimitMiB(), 512);
            QCOMPARE(s.gridZoom(), 5);
            QCOMPARE(s.preferSmallVideo(), true);
            QCOMPARE(s.syncIntervalMinutes(), 30);
            s.setDownloadFolder(def); // the default is not stored
            s.resetToDefaults();
        }
        const KConfigGroup group(config(), u"General"_s);
        QVERIFY(!group.hasKey("DownloadFolder"));
        AppSettings s(config(), def);
        QCOMPARE(s.cacheLimitMiB(), 2048);
        QCOMPARE(s.syncIntervalMinutes(), 5);
    }

    void settingsApplyLive()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        // Applied when the pipeline started.
        QCOMPARE(app.mediaFetcher()->downloadDirectory(), pictures());
        QCOMPARE(app.syncEngine()->options().pollIntervalMs, 5 * 60 * 1000);
        QTRY_COMPARE(app.thumbnailCache()->capacity(), 2048LL * 1024 * 1024);

        const QString other = dir->filePath(u"Other"_s);
        app.settings()->setDownloadFolder(other);
        QCOMPARE(app.mediaFetcher()->downloadDirectory(), other);
        app.settings()->setSyncIntervalMinutes(15);
        QCOMPARE(app.syncEngine()->options().pollIntervalMs, 15 * 60 * 1000);
        app.settings()->setCacheLimitMiB(256);
        QTRY_COMPARE(app.thumbnailCache()->capacity(), 256LL * 1024 * 1024);

        // A download goes to the new folder.
        QSignalSpy done(app.downloads(), &DownloadManager::downloadFinished);
        app.downloads()->download({idOf(*run, 0)});
        QVERIFY(done.wait(10000));
        QVERIFY2(done.first().at(1).toString().startsWith(other), qPrintable(done.first().at(1).toString()));

        // Cache usage and clearing.
        QVERIFY(!medium(app, idOf(*run, 1)).isNull());
        QSignalSpy usage(&app, &AppController::cacheUsageChanged);
        app.refreshCacheUsage();
        QVERIFY(usage.wait(3000));
        QVERIFY(app.cacheEntries() > 0);
        QSignalSpy cleared(&app, &AppController::cacheCleared);
        app.clearCache();
        QVERIFY(cleared.wait(3000));
        QTRY_COMPARE(app.cacheEntries(), 0);
        QCOMPARE(app.thumbnailCache()->entryCount(), 0);
    }

    void viewerNavigationAndPreload()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        ViewerController *viewer = app.viewer();
        PhotoModel *model = app.photos();
        QList<qint64> prefetched;
        viewer->setPrefetcher([&prefetched](qint64 id) {
            prefetched.append(id);
        });

        const qint64 id5 = idAtRow(model, 5);
        const qint64 id4 = idAtRow(model, 4);
        const qint64 id6 = idAtRow(model, 6);
        const qint64 id7 = idAtRow(model, 7);
        QVERIFY(id5 > 0 && id4 > 0 && id6 > 0 && id7 > 0);

        QSignalSpy active(viewer, &ViewerController::activeChanged);
        app.activate(id5, 5);
        QVERIFY(viewer->isActive());
        QCOMPARE(active.count(), 1);
        QCOMPARE(viewer->currentIndex(), 5);
        QCOMPARE(viewer->assetId(), id5);
        QCOMPARE(viewer->count(), model->count());
        QTRY_VERIFY(viewer->detailsLoaded());
        QCOMPARE(viewer->details().value(u"fileName"_s).toString(), app.library()->asset(id5)->filename);
        QVERIFY(prefetched.contains(id4));
        QVERIFY(prefetched.contains(id6));

        prefetched.clear();
        QVERIFY(viewer->next());
        QCOMPARE(viewer->currentIndex(), 6);
        QCOMPARE(viewer->assetId(), id6);
        QTRY_VERIFY(prefetched.contains(id7));
        QVERIFY(viewer->previous());
        QVERIFY(viewer->previous());
        QCOMPARE(viewer->assetId(), id4);

        // A wrong hint is corrected by looking the asset up.
        app.activate(id7, 0);
        QTRY_COMPARE(viewer->currentIndex(), 7);
        QCOMPARE(viewer->assetId(), id7);

        // Bounds.
        viewer->setCurrentIndex(0);
        QVERIFY(!viewer->previous());
        QCOMPARE(viewer->currentIndex(), 0);
        viewer->setCurrentIndex(viewer->count() - 1);
        QVERIFY(!viewer->next());

        // Back to the grid at the item shown.
        viewer->setCurrentIndex(3);
        QSignalSpy closed(viewer, &ViewerController::closed);
        viewer->close();
        QVERIFY(!viewer->isActive());
        QCOMPARE(closed.count(), 1);
        QCOMPARE(closed.first().at(0).toInt(), 3);

        // Changing the view closes it.
        app.activate(id5, 5);
        QVERIFY(viewer->isActive());
        app.showView(u"favorites"_s);
        QTRY_VERIFY(!viewer->isActive());
    }

    void defaultPrefetchFetchesMedium()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        PhotoModel *model = app.photos();
        const qint64 id1 = idAtRow(model, 1);
        const qint64 id2 = idAtRow(model, 2);
        app.activate(id1, 1);
        // The neighbour's medium rendition lands in the cache without the UI asking.
        const auto ref = app.library()->displayResource(id2, store::ResourceKind::Medium);
        QVERIFY(ref.has_value());
        const store::ThumbnailKey key = store::ThumbnailKey::of(*ref);
        QTRY_VERIFY_WITH_TIMEOUT(!app.thumbnailCache()->lookup(key).isEmpty(), 10000);
        app.viewer()->close();
    }

    void mediumRendition()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);

        // Upright photo, and one stored rotated with an EXIF orientation (FakeMedia: number % 4 == 1).
        for (int index : {0, 1}) {
            const qint64 id = idOf(*run, index);
            QVERIFY(id > 0);
            const QImage image = medium(app, id);
            QVERIFY2(!image.isNull(), qPrintable(u"index %1"_s.arg(index)));
            QVERIFY2(std::max(image.width(), image.height()) >= 1536, qPrintable(u"%1x%2"_s.arg(image.width()).arg(image.height())));
            QCOMPARE(image.height() > image.width(), !fakecloud::FakeMedia::mediumIsLandscape(fakecloud::FakeMedia::assetNumber(fakecloud::Environment::photo(index, spec).masterName())));
            // The red mark is top-left once the orientation is applied.
            QVERIFY2(isRed(image.pixel(10, 10)), qPrintable(u"index %1: %2"_s.arg(index).arg(image.pixel(10, 10), 0, 16)));
            QVERIFY(!isRed(image.pixel(image.width() - 10, image.height() - 10)));
        }

        // Offline and not cached: the request fails (the viewer keeps showing the thumbnail).
        env->setOffline(true);
        QString error;
        const QImage none = medium(app, idOf(*run, 2), &error);
        QVERIFY(none.isNull() || none.width() <= 1);
        // Already cached: still served offline.
        QVERIFY(!medium(app, idOf(*run, 0)).isNull());
        env->setOffline(false);
    }

    void downloadQueue()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        DownloadManager *downloads = app.downloads();
        PhotoModel *model = app.photos();
        const int liveIndex = firstIndexOf(fake::PhotoSpec::Live);
        QVERIFY(liveIndex >= 0);
        const QList<qint64> ids{idOf(*run, 0), idOf(*run, 1), idOf(*run, 2), idOf(*run, liveIndex)};
        for (qint64 id : ids) {
            QVERIFY(id > 0);
        }

        env->setDownloadRate(3 * 1024 * 1024);
        QList<double> progress;
        QObject guard; // disconnects when the test function returns
        connect(downloads, &DownloadManager::statsChanged, &guard, [&]() {
            progress.append(downloads->progress());
        });
        QSignalSpy finishedSpy(downloads, &DownloadManager::downloadFinished);
        downloads->download(ids);
        QCOMPARE(downloads->count(), 4);
        QCOMPARE(downloads->activeCount(), 4);
        QCOMPARE(run->jobs.size(), 1); // one KJob for the batch
        QPointer<KJob> job = run->jobs.first();
        QTRY_COMPARE(downloads->stateOf(ids[0]), int(State::Downloading));
        QCOMPARE(downloads->stateOf(ids[3]), int(State::Queued)); // at most two at once

        // Cancel one that is running.
        QTRY_VERIFY(downloads->progressOf(ids[1]) > 0);
        downloads->cancel(ids[1]);
        QCOMPARE(downloads->stateOf(ids[1]), int(State::Cancelled));

        QTRY_COMPARE_WITH_TIMEOUT(downloads->activeCount(), 0, 30000);
        QCOMPARE(downloads->finishedCount(), 3);
        QCOMPARE(downloads->failedCount(), 0);
        QCOMPARE(finishedSpy.count(), 3);
        // Progress rose through the batch.
        QVERIFY(progress.size() > 3);
        bool sawPartial = false;
        for (double p : std::as_const(progress)) {
            sawPartial = sawPartial || (p > 0.05 && p < 0.95);
        }
        QVERIFY(sawPartial);
        // One notification for the whole batch; the cancelled item is not counted.
        QTRY_COMPARE(run->notifications.size(), 1);
        QCOMPARE(run->notifications.first().finished, 3);
        QCOMPARE(run->notifications.first().failed, 0);
        QVERIFY(run->notifications.first().folder.startsWith(pictures()));
        QCOMPARE(run->notifications.first().paths.size(), 3);
        QTRY_VERIFY(!job); // the batch job ended

        // The Live Photo's video is saved next to its still.
        const QModelIndex liveRow = downloads->index(3);
        const QString still = downloads->data(liveRow, DownloadManager::PathRole).toString();
        const QString paired = downloads->data(liveRow, DownloadManager::PairedPathRole).toString();
        QVERIFY(QFileInfo::exists(still));
        QVERIFY2(QFileInfo::exists(paired), qPrintable(paired));
        QCOMPARE(QFileInfo(paired).absolutePath(), QFileInfo(still).absolutePath());
        QCOMPARE(QFileInfo(paired).completeBaseName(), QFileInfo(still).completeBaseName());
        QCOMPARE(ViewerController::pairedVideoFor(still), paired);
        // The original is the real HEIC body (padded to its declared size).
        QFile f(still);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.size(), app.library()->asset(ids[3])->fileSize);
        QCOMPARE(f.read(12).mid(4, 4), QByteArray("ftyp"));

        // The grid knows the files are local.
        const int row0 = rowOf(model, ids[0]);
        QVERIFY(row0 >= 0);
        QTRY_VERIFY(model->data(model->index(row0), PhotoModel::DownloadedRole).toBool());
        QCOMPARE(model->localPathAt(row0), downloads->data(downloads->index(0), DownloadManager::PathRole).toString());

        // Retry the cancelled one: a new batch, a second notification.
        downloads->retry(ids[1]);
        QCOMPARE(run->jobs.size(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(downloads->stateOf(ids[1]), int(State::Finished), 15000);
        QTRY_COMPARE(run->notifications.size(), 2);
        QCOMPARE(run->notifications.at(1).finished, 1);

        // Failures carry a reason and can be retried.
        env->setDownloadRate(0);
        env->setOffline(true);
        const qint64 failing = idOf(*run, 6);
        downloads->download({failing});
        QTRY_COMPARE_WITH_TIMEOUT(downloads->stateOf(failing), int(State::Failed), 15000);
        QVERIFY(!downloads->errorOf(failing).isEmpty());
        QCOMPARE(downloads->failedCount(), 1);
        QTRY_COMPARE(run->notifications.size(), 3);
        QCOMPARE(run->notifications.at(2).failed, 1);
        env->setOffline(false);
        downloads->retryFailed();
        QTRY_COMPARE_WITH_TIMEOUT(downloads->stateOf(failing), int(State::Finished), 15000);
        QCOMPARE(downloads->failedCount(), 0);

        downloads->clearInactive();
        QCOMPARE(downloads->count(), 0);
    }

    void sharedAlbumViewerAndDownload()
    {
        env = std::make_unique<fakecloud::Environment>();
        spec.sharedAlbums = 1;
        spec.sharedAlbumAssets = 6;
        env->populate(spec);
        wallet.insert(QString::fromLatin1(AccountController::kWalletKey), QJsonDocument(env->savedSession().toJson()).toJson(QJsonDocument::Compact));
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        QTRY_COMPARE(app.sharedAlbums()->rowCount(), 1);
        const qint64 albumId = app.sharedAlbums()->data(app.sharedAlbums()->index(0), AlbumsModel::AlbumIdRole).toLongLong();
        const QString zone = app.library()->album(albumId)->zone;
        // The personal timeline does not show shared album items.
        for (int row = 0; row < app.photos()->count(); row += 7) {
            const qint64 id = idAtRow(app.photos(), row);
            QVERIFY(id > 0);
            QCOMPARE(app.library()->asset(id)->zone, u"PrimarySync"_s);
        }
        app.showView(u"album:%1"_s.arg(albumId));
        QTRY_COMPARE(app.photos()->count(), 6);
        QList<qint64> ids;
        for (int row = 0; row < 6 && ids.size() < 2; ++row) {
            const qint64 id = idAtRow(app.photos(), row);
            const auto asset = app.library()->asset(id);
            QVERIFY(asset);
            QCOMPARE(asset->zone, zone);
            if (asset->mediaKind == store::MediaKind::Photo) {
                ids << id;
            }
        }
        QCOMPARE(ids.size(), 2);

        // The viewer says what the item is and what a download saves.
        app.activate(ids.first(), -1);
        QTRY_COMPARE(app.viewer()->assetId(), ids.first());
        QTRY_VERIFY(app.viewer()->detailsLoaded());
        const QVariantMap details = app.viewer()->details();
        QVERIFY(details.value(u"shared"_s).toBool());
        QVERIFY(details.value(u"sharedAlbum"_s).toBool());
        QCOMPARE(details.value(u"sharedAlbumName"_s).toString(), u"Cousins' Wedding"_s);
        QCOMPARE(details.value(u"copyKind"_s).toString(), u"reduced"_s);

        // The thumbnail and the download still work after the stored URLs expired.
        env->expireUrls();
        DownloadManager *downloads = app.downloads();
        QSignalSpy finished(downloads, &DownloadManager::downloadFinished);
        downloads->download(ids);
        QTRY_COMPARE_WITH_TIMEOUT(downloads->activeCount(), 0, 20000);
        QCOMPARE(downloads->failedCount(), 0);
        QCOMPARE(downloads->finishedCount(), 2);
        const QString folder = pictures() + u"/Shared Albums/Cousins' Wedding"_s;
        QStringList files = QDir(folder).entryList(QDir::Files);
        files.sort();
        QCOMPARE(files.size(), 2);
        for (const QString &f : std::as_const(files)) {
            QVERIFY2(f.endsWith(u".JPG"_s), qPrintable(f));
            QImage image(folder + u'/' + f);
            QVERIFY2(!image.isNull(), qPrintable(f)); // a real JPEG: the album's copy
        }
        for (const qint64 id : std::as_const(ids)) {
            const auto asset = app.library()->asset(id);
            QCOMPARE(asset->local.state, store::DownloadState::Downloaded);
            QVERIFY(asset->local.path.startsWith(folder + u'/'));
        }
        // Nothing of it went into the year/month folders.
        QVERIFY(!QDir(pictures()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).filter(QRegularExpression(u"^\\d{4}$"_s)).size());
    }

    void cancelAllAndKillJob()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        DownloadManager *downloads = app.downloads();
        env->setDownloadRate(256 * 1024);
        const QList<qint64> ids{idOf(*run, 0), idOf(*run, 1), idOf(*run, 2)};
        downloads->download(ids);
        QTRY_COMPARE(downloads->stateOf(ids[0]), int(State::Downloading));
        downloads->cancelAll();
        QCOMPARE(downloads->activeCount(), 0);
        for (qint64 id : ids) {
            QCOMPARE(downloads->stateOf(id), int(State::Cancelled));
        }
        QTest::qWait(200);
        QCOMPARE(run->notifications.size(), 0); // only cancellations: nothing to tell

        // Killing the batch job (Plasma's "cancel") cancels everything too.
        downloads->download({idOf(*run, 3), idOf(*run, 4)});
        QCOMPARE(run->jobs.size(), 2);
        QVERIFY(run->jobs.last());
        run->jobs.last()->kill(KJob::EmitResult);
        QTRY_COMPARE(downloads->activeCount(), 0);
        QCOMPARE(downloads->stateOf(idOf(*run, 3)), int(State::Cancelled));
        env->setDownloadRate(0);
    }

    void localFilesVerified()
    {
        qint64 id = 0;
        QString path;
        {
            auto run = startApp();
            startAndSync(*run);
            id = idOf(*run, 0);
            QSignalSpy done(run->app->downloads(), &DownloadManager::downloadFinished);
            run->app->downloads()->download({id});
            QVERIFY(done.wait(10000));
            path = done.first().at(1).toString();
            QVERIFY(QFileInfo::exists(path));
            QCOMPARE(run->app->library()->asset(id)->local.state, store::DownloadState::Downloaded);
        }
        // The file goes away while the app is not running.
        QVERIFY(QFile::remove(path));
        auto run = startApp();
        QSignalSpy verified(run->app.get(), &AppController::localFilesVerified);
        run->account->start();
        QVERIFY(verified.wait(10000));
        QCOMPARE(verified.first().at(0).toInt(), 1);
        QCOMPARE(run->app->library()->asset(id)->local.state, store::DownloadState::Missing);
        QTRY_VERIFY_WITH_TIMEOUT(run->app->photos()->count() > 0, 10000);
        const int row = rowOf(run->app->photos(), id);
        QVERIFY(row >= 0);
        QTRY_VERIFY(!run->app->photos()->data(run->app->photos()->index(row), PhotoModel::DownloadedRole).toBool());
        // The viewer says the file is gone and offers to download it again.
        run->app->activate(id, row);
        QTRY_VERIFY(run->app->viewer()->detailsLoaded());
        QCOMPARE(run->app->viewer()->details().value(u"downloadState"_s).toInt(), int(store::DownloadState::Missing));
        QVERIFY(run->app->viewer()->localPath().isEmpty());
    }

    void videoStreamAndRefresh()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        ViewerController *viewer = app.viewer();
        const int videoIndex = firstIndexOf(fake::PhotoSpec::Video);
        QVERIFY(videoIndex >= 0);
        const qint64 id = idOf(*run, videoIndex);
        app.activate(id, -1);
        QTRY_COMPARE(viewer->assetId(), id);
        QTRY_COMPARE(viewer->mediaKind(), int(store::MediaKind::Video));
        QVERIFY(viewer->videoSource().isEmpty()); // nothing streams until asked

        QSignalSpy video(viewer, &ViewerController::videoChanged);
        viewer->loadVideo();
        QTRY_VERIFY(!viewer->videoSource().isEmpty());
        QCOMPARE(viewer->videoVariant(), u"medium"_s);
        const QUrl first = viewer->videoSource();
        QCOMPARE(first.host(), u"127.0.0.1"_s); // through the local stream server

        QNetworkAccessManager nam;
        auto fetch = [&nam](const QUrl &url, QByteArray *body) {
            QNetworkRequest req(url);
            req.setRawHeader("Range", "bytes=0-1023");
            std::unique_ptr<QNetworkReply> reply(nam.get(req));
            QSignalSpy done(reply.get(), &QNetworkReply::finished);
            done.wait(10000);
            if (body) {
                *body = reply->readAll();
            }
            return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        };
        QByteArray body;
        QCOMPARE(fetch(first, &body), 206);
        QCOMPARE(body.size(), 1024);
        QCOMPARE(body.mid(4, 4), QByteArray("ftyp"));

        // The URL expires; the player reports the error; a fresh URL follows.
        const int refreshes = app.mediaFetcher()->urlRefreshCount();
        env->expireUrls();
        QCOMPARE(fetch(first, nullptr), 410);
        viewer->playbackFailed(u"HTTP 410"_s);
        QTRY_VERIFY(viewer->videoSource() != first && !viewer->videoSource().isEmpty());
        QVERIFY(viewer->videoError().isEmpty());
        QVERIFY(app.mediaFetcher()->urlRefreshCount() > refreshes);
        QCOMPARE(fetch(viewer->videoSource(), nullptr), 206);

        // A second failure in a row is shown, not retried forever.
        viewer->playbackFailed(u"decoder error"_s);
        QTRY_VERIFY(!viewer->videoError().isEmpty());

        // Less data: the small rendition.
        app.settings()->setPreferSmallVideo(true);
        viewer->next();
        viewer->previous();
        QTRY_COMPARE(viewer->assetId(), id);
        viewer->loadVideo();
        QTRY_VERIFY(!viewer->videoSource().isEmpty());
        QCOMPARE(viewer->videoVariant(), u"small"_s);
    }

    void livePhotoAndLocalVideo()
    {
        auto run = startApp();
        AppController &app = *run->app;
        startAndSync(*run);
        ViewerController *viewer = app.viewer();
        const int liveIndex = firstIndexOf(fake::PhotoSpec::Live);
        const qint64 id = idOf(*run, liveIndex);
        app.activate(id, -1);
        QTRY_COMPARE(viewer->assetId(), id);
        QTRY_COMPARE(viewer->mediaKind(), int(store::MediaKind::LivePhoto));
        viewer->loadVideo();
        QTRY_VERIFY(!viewer->videoSource().isEmpty());
        QCOMPARE(viewer->videoVariant(), u"live"_s);
        QVERIFY(viewer->videoSource().toString().contains(u"Clive-"_s));

        // Downloaded: the viewer uses the local still and video.
        QSignalSpy done(app.downloads(), &DownloadManager::downloadFinished);
        app.downloads()->download({id});
        QVERIFY(done.wait(15000));
        QTRY_COMPARE(viewer->downloadState(), int(State::Finished));
        QTRY_VERIFY(!viewer->localPath().isEmpty());
        QCOMPARE(viewer->localVideoPath(), done.first().at(2).toString());
        // A player in use is not interrupted; the next visit plays the local file.
        viewer->next();
        viewer->previous();
        QTRY_COMPARE(viewer->assetId(), id);
        QTRY_VERIFY(!viewer->localVideoPath().isEmpty());
        viewer->loadVideo();
        QTRY_VERIFY(viewer->videoSource().isLocalFile());
        QCOMPARE(viewer->videoVariant(), u"local"_s);
        viewer->reloadDetails();
        QTRY_COMPARE(viewer->details().value(u"downloadState"_s).toInt(), int(store::DownloadState::Downloaded));
    }

    void expiryHeuristic()
    {
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        QVERIFY(sync::MediaFetcher::urlLooksExpired(QUrl(u"https://cdn.example/x?e=%1"_s.arg(now - 5))));
        QVERIFY(sync::MediaFetcher::urlLooksExpired(QUrl(u"https://cdn.example/x?e=%1"_s.arg(now + 30))));
        QVERIFY(!sync::MediaFetcher::urlLooksExpired(QUrl(u"https://cdn.example/x?e=%1"_s.arg(now + 3600))));
        QVERIFY(!sync::MediaFetcher::urlLooksExpired(QUrl(u"https://cdn.example/x?e=%1"_s.arg((now + 3600) * 1000)))); // milliseconds
        QVERIFY(!sync::MediaFetcher::urlLooksExpired(QUrl(u"https://cdn.example/x"_s))); // unknown: trust it
    }
};

QTEST_MAIN(TestViewerDownloads)
#include "tst_viewerdownloads.moc"
