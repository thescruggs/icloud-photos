// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nimbus Photos contributors

#include "accountcontroller.h"
#include "accountstorage.h"
#include "appcontroller.h"
#include "demolibrary.h"
#include "qmltypes.h"
#include "secretstore.h"
#include "syncstatus.h"
#include "thumbnailprovider.h"

#include <icloud/photosuploader.h>
#include <store/library.h>
#include <store/thumbnailcache.h>
#include <sync/downloader.h>

#ifdef NIMBUS_FAKE_ICLOUD
#include "devscript.h"
#include "fakeicloud.h"
#endif

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <KAboutData>
#include <KIO/JobTracker>

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <KJobTrackerInterface>
#include <KCrash>
#include <KDBusService>
#include <KIconTheme>
#include <KLocalizedQmlContext>
#include <KLocalizedString>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>

using namespace Qt::Literals::StringLiterals;

namespace
{
/// Developer previews: a transport that never reaches the network.
class OfflineTransport : public icloud::Transport
{
public:
    using icloud::Transport::Transport;
    void send(const icloud::HttpRequest &, Callback callback) override
    {
        QTimer::singleShot(0, this, [callback]() {
            icloud::HttpResponse r;
            r.networkError = true;
            r.errorString = u"network disabled in demo mode"_s;
            callback(r);
        });
    }
};

/// --fake-icloud: "wallet" entries in a JSON file inside the fake directory
/// (holds only fake sessions; the real wallet is never touched).
class FileSecretStore : public SecretStore
{
public:
    explicit FileSecretStore(const QString &path)
        : m_path(path)
    {
        QFile f(m_path);
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
            for (auto it = o.begin(); it != o.end(); ++it) {
                m_entries.insert(it.key(), QByteArray::fromBase64(it.value().toString().toLatin1()));
            }
        }
    }
    bool contains(const QString &key) const
    {
        return m_entries.contains(key);
    }
    void read(const QString &key, ReadCallback callback) override
    {
        const bool found = m_entries.contains(key);
        const QByteArray data = m_entries.value(key);
        QTimer::singleShot(0, this, [callback, found, data]() {
            callback(found, data, {});
        });
    }
    void write(const QString &key, const QByteArray &data, WriteCallback callback = {}) override
    {
        m_entries.insert(key, data);
        save(callback);
    }
    void remove(const QString &key, WriteCallback callback = {}) override
    {
        m_entries.remove(key);
        save(callback);
    }

private:
    void save(const WriteCallback &callback)
    {
        QJsonObject o;
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            o.insert(it.key(), QString::fromLatin1(it.value().toBase64()));
        }
        QSaveFile f(m_path);
        const bool ok = f.open(QIODevice::WriteOnly) && f.write(QJsonDocument(o).toJson()) >= 0 && f.commit();
        if (callback) {
            QTimer::singleShot(0, this, [callback, ok]() {
                callback(ok, ok ? QString() : u"cannot write the fake wallet"_s);
            });
        }
    }

    QString m_path;
    QHash<QString, QByteArray> m_entries;
};

/// Frame timing for --demo-scroll-test: intervals between frameSwapped().
struct FrameStats {
    QElapsedTimer clock;
    QList<qint64> intervalsUs;
    qint64 last = -1;

    void frame()
    {
        const qint64 now = clock.nsecsElapsed() / 1000;
        if (last >= 0) {
            intervalsUs.append(now - last);
        }
        last = now;
    }
    void report() const
    {
        if (intervalsUs.isEmpty()) {
            std::fprintf(stderr, "scroll test: no frames\n");
            return;
        }
        QList<qint64> sorted = intervalsUs;
        std::sort(sorted.begin(), sorted.end());
        qint64 sum = 0;
        int over20 = 0;
        int over33 = 0;
        for (qint64 v : sorted) {
            sum += v;
            over20 += v > 20000 ? 1 : 0;
            over33 += v > 33000 ? 1 : 0;
        }
        auto pct = [&](double p) {
            return double(sorted.at(std::min<qsizetype>(sorted.size() - 1, qsizetype(p * double(sorted.size()))))) / 1000.0;
        };
        std::fprintf(stderr,
                     "scroll test: %lld frames, mean %.2f ms (%.1f fps), median %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms, >20ms: %d, >33ms: %d\n",
                     static_cast<long long>(sorted.size()),
                     double(sum) / double(sorted.size()) / 1000.0,
                     1e6 / (double(sum) / double(sorted.size())),
                     pct(0.5),
                     pct(0.95),
                     pct(0.99),
                     double(sorted.constLast()) / 1000.0,
                     over20,
                     over33);
    }
};
} // namespace

namespace
{
/// Download batches show in Plasma's job tracker (notifications applet).
/// Without one (another desktop, a headless session) KIO would open a
/// separate progress window, which steals focus; the in-app Downloads page
/// is enough there.
void registerWithPlasma(KJob *job)
{
    static const bool hasServer = [] {
        QDBusConnectionInterface *bus = QDBusConnection::sessionBus().interface();
        return bus && bus->isServiceRegistered(u"org.kde.JobViewServer"_s).value();
    }();
    if (hasServer) {
        KIO::getJobTracker()->registerJob(job);
    }
}
} // namespace

int main(int argc, char *argv[])
{
    // Qt's FFmpeg backend dumps every opened video's container metadata to
    // stderr through this category: that includes the signed iCloud URL and
    // the GPS position embedded in the file. Keep it out of the journal.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.multimedia.ffmpeg.mediadataholder=false"));

    // Must run before QApplication so the Breeze icon theme is used everywhere.
    KIconTheme::initTheme();

    // QApplication (not QGuiApplication) is required by the qqc2-desktop-style.
    QApplication app(argc, argv);

    KLocalizedString::setApplicationDomain("nimbusphotos");

    KAboutData about(u"nimbusphotos"_s,
                     i18nc("@title", "Nimbus Photos"),
                     QStringLiteral(NIMBUSPHOTOS_VERSION_STRING),
                     i18n("View and download your iCloud Photos"),
                     KAboutLicense::GPL_V3,
                     i18n("© 2026 Nimbus Photos contributors"));
    about.setOrganizationDomain("thescruggs.org");
    about.setDesktopFileName(u"org.thescruggs.nimbusphotos"_s);
    KAboutData::setApplicationData(about);
    QGuiApplication::setWindowIcon(QIcon::fromTheme(u"folder-cloud"_s));

    QCommandLineParser parser;
    const QCommandLineOption demoOption(u"demo-library"_s, i18n("Developer: show a generated throwaway library of <count> items instead of your account."), u"count"_s);
    auto hidden = [](QCommandLineOption o) {
        o.setFlags(QCommandLineOption::HiddenFromHelp);
        return o;
    };
    const QCommandLineOption demoThumbsOption = hidden(QCommandLineOption(u"demo-thumbnails"_s, u"Thumbnails to generate."_s, u"count"_s));
    const QCommandLineOption demoPageOption = hidden(QCommandLineOption(u"demo-page"_s, u"signin|twofactor|restoring|error"_s, u"page"_s));
    const QCommandLineOption demoSyncOption = hidden(QCommandLineOption(u"demo-sync"_s, u"Simulate sync progress."_s));
    const QCommandLineOption screenshotOption = hidden(QCommandLineOption(u"screenshot"_s, u"Grab the window to a file."_s, u"file"_s));
    const QCommandLineOption screenshotDelayOption = hidden(QCommandLineOption(u"screenshot-delay"_s, u"Milliseconds."_s, u"ms"_s, u"3000"_s));
    const QCommandLineOption scrollTestOption = hidden(QCommandLineOption(u"demo-scroll-test"_s, u"Scripted scroll with frame timing."_s));
    const QCommandLineOption scrollSpeedOption = hidden(QCommandLineOption(u"demo-scroll-speed"_s, u"Pixels per second."_s, u"px"_s, u"3000"_s));
    const QCommandLineOption sizeOption = hidden(QCommandLineOption(u"window-size"_s, u"WxH in pixels."_s, u"size"_s));
    const QCommandLineOption narrowOption = hidden(QCommandLineOption(u"demo-select"_s, u"Preselect a few items."_s));
    const QCommandLineOption demoViewOption = hidden(QCommandLineOption(u"demo-view"_s, u"Start in this view (see AppController::showView)."_s, u"key"_s));
    const QCommandLineOption demoDrawerOption = hidden(QCommandLineOption(u"demo-open-drawer"_s, u"Open the sidebar and expand the first folder."_s));
    const QCommandLineOption demoInsertsOption = hidden(QCommandLineOption(u"demo-live-inserts"_s, u"Add new items every 2 s and refresh."_s));
    const QCommandLineOption fakeOption = hidden(QCommandLineOption(u"fake-icloud"_s, u"Scripted iCloud with a generated library of <count> items."_s, u"count"_s));
    const QCommandLineOption fakeDirOption = hidden(QCommandLineOption(u"fake-dir"_s, u"Keep the fake account's data here (default: a temporary directory)."_s, u"dir"_s));
    const QCommandLineOption fakeOfflineOption = hidden(QCommandLineOption(u"fake-offline"_s, u"The fake iCloud is unreachable."_s));
    const QCommandLineOption fakeLatencyOption = hidden(QCommandLineOption(u"fake-latency"_s, u"Milliseconds per fake iCloud answer."_s, u"ms"_s, u"150"_s));
    const QCommandLineOption fakeSharedOption = hidden(QCommandLineOption(u"fake-shared"_s, u"Items in a fake Shared Library."_s, u"count"_s, u"0"_s));
    const QCommandLineOption fakeSharedAlbumsOption =
        hidden(QCommandLineOption(u"fake-shared-albums"_s, u"Fake CloudKit shared albums (18 items each)."_s, u"count"_s, u"0"_s));
    const QCommandLineOption fakeSharedDownOption = hidden(QCommandLineOption(u"fake-shared-unavailable"_s, u"The fake shared database answers 503."_s));
    const QCommandLineOption fakeRateOption = hidden(QCommandLineOption(u"fake-download-rate"_s, u"Throttle the fake CDN to KiB per second."_s, u"kib"_s, u"0"_s));
    const QCommandLineOption fakeExpireOption =
        hidden(QCommandLineOption(u"fake-expire-urls"_s, u"Expire every download URL handed out so far after this many milliseconds."_s, u"ms"_s));
    const QCommandLineOption devScriptOption = hidden(QCommandLineOption(u"dev-script"_s, u"Drive the window with a script (see src/app/dev/devscript.h)."_s, u"file"_s));
    parser.addOption(demoOption);
    parser.addOption(demoThumbsOption);
    parser.addOption(demoPageOption);
    parser.addOption(demoSyncOption);
    parser.addOption(screenshotOption);
    parser.addOption(screenshotDelayOption);
    parser.addOption(scrollTestOption);
    parser.addOption(sizeOption);
    parser.addOption(scrollSpeedOption);
    parser.addOption(demoViewOption);
    parser.addOption(demoDrawerOption);
    parser.addOption(demoInsertsOption);
    parser.addOption(narrowOption);
    parser.addOption(fakeOption);
    parser.addOption(fakeDirOption);
    parser.addOption(fakeOfflineOption);
    parser.addOption(fakeLatencyOption);
    parser.addOption(fakeSharedOption);
    parser.addOption(fakeSharedAlbumsOption);
    parser.addOption(fakeSharedDownOption);
    parser.addOption(fakeRateOption);
    parser.addOption(fakeExpireOption);
    parser.addOption(devScriptOption);
    about.setupCommandLine(&parser);
    parser.process(app);
    about.processCommandLine(&parser);

    KCrash::initialize();

    // Use the Plasma desktop style unless the user explicitly picked another.
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE")) {
        QQuickStyle::setStyle(u"org.kde.desktop"_s);
    }

    const bool demo = parser.isSet(demoOption);
    const bool fakeICloud = parser.isSet(fakeOption);
#ifdef NIMBUS_FAKE_ICLOUD
    std::unique_ptr<fakecloud::Environment> fakeEnv;
#endif
    std::unique_ptr<QTemporaryDir> demoDir;
    std::unique_ptr<KDBusService> service;
    AppController::Setup setup;

    if (demo) {
        // Belt and braces: the demo opens explicit temporary paths only, and a
        // different application name moves every default data/cache location
        // (Library::defaultPath(), ThumbnailCache::defaultDirectory()) away
        // from the real ones. (QStandardPaths test mode would also hide the
        // user's colour scheme from Kirigami.)
        QCoreApplication::setApplicationName(u"nimbusphotos-demo"_s);
        bool ok = false;
        const int count = parser.value(demoOption).toInt(&ok);
        if (!ok || count < 0 || count > 2000000) {
            std::fprintf(stderr, "--demo-library needs a count between 0 and 2000000\n");
            return 2;
        }
        demoDir = std::make_unique<QTemporaryDir>(QDir::tempPath() + u"/nimbusphotos-demo-XXXXXX"_s);
        if (!demoDir->isValid()) {
            std::fprintf(stderr, "cannot create a temporary directory\n");
            return 1;
        }
        DemoLibrary::Options options;
        options.assets = count;
        options.thumbnails = parser.isSet(demoThumbsOption) ? parser.value(demoThumbsOption).toInt() : 3000;
        options.verbose = true;
        DemoLibrary lib;
        QString error;
        if (!DemoLibrary::create(demoDir->path(), options, &lib, &error)) {
            std::fprintf(stderr, "demo library: %s\n", qPrintable(error));
            return 1;
        }
        setup.library = lib.library;
        setup.cache = lib.cache;
        setup.demo = true;
        setup.config = KSharedConfig::openConfig(demoDir->filePath(u"nimbusphotosrc"_s), KConfig::SimpleConfig);
        if (parser.isSet(demoSyncOption)) {
            setup.sync = new DemoSyncStatus(count);
        }
        if (parser.isSet(demoPageOption)) {
            const QString page = parser.value(demoPageOption);
            auto *secrets = new InMemorySecretStore;
            auto *account = new AccountController(secrets, new OfflineTransport);
            secrets->setParent(account);
            using S = AccountController::Status;
            if (page == "twofactor"_L1) {
                account->setPreview(S::AwaitingCode,
                                    {QVariantMap{{u"id"_s, 1}, {u"number"_s, u"(•••) •••-••80"_s}}, QVariantMap{{u"id"_s, 2}, {u"number"_s, u"(•••) •••-••22"_s}}});
            } else if (page == "restoring"_L1) {
                account->setPreview(S::Restoring);
            } else {
                account->setPreview(S::SignedOut);
                if (page == "error"_L1) {
                    const auto bad = icloud::AuthError::make(icloud::AuthError::Kind::BadCredentials, u"preview"_s, 401, u"-20101"_s);
                    account->previewSignInError(bad);
                    account->previewSignInError(bad);
                }
            }
            setup.account = account;
        }
    } else if (fakeICloud) {
#ifdef NIMBUS_FAKE_ICLOUD
        // Developer mode: everything (wallet, library, cache, downloads) lives
        // in the fake directory, and every request goes to the scripted iCloud.
        QCoreApplication::setApplicationName(u"nimbusphotos-fake"_s);
        bool ok = false;
        const int count = parser.value(fakeOption).toInt(&ok);
        if (!ok || count < 0 || count > 200000) {
            std::fprintf(stderr, "--fake-icloud needs a count between 0 and 200000\n");
            return 2;
        }
        QString dir = parser.value(fakeDirOption);
        if (dir.isEmpty()) {
            demoDir = std::make_unique<QTemporaryDir>(QDir::tempPath() + u"/nimbusphotos-fake-XXXXXX"_s);
            if (!demoDir->isValid()) {
                std::fprintf(stderr, "cannot create a temporary directory\n");
                return 1;
            }
            dir = demoDir->path();
        } else if (!QDir().mkpath(dir)) {
            std::fprintf(stderr, "cannot create %s\n", qPrintable(dir));
            return 1;
        }
        dir = QDir(dir).absolutePath();
        fakeEnv = std::make_unique<fakecloud::Environment>();
        fakecloud::LibrarySpec spec;
        spec.assets = count;
        spec.sharedLibraryAssets = parser.value(fakeSharedOption).toInt();
        spec.sharedAlbums = parser.value(fakeSharedAlbumsOption).toInt();
        spec.sharedUnavailable = parser.isSet(fakeSharedDownOption);
        fakeEnv->populate(spec);
        fakeEnv->setLatency(parser.value(fakeLatencyOption).toInt());
        fakeEnv->setDownloadDelay(40);
        fakeEnv->setDownloadRate(parser.value(fakeRateOption).toLongLong() * 1024);
        fakeEnv->setOffline(parser.isSet(fakeOfflineOption));
        auto *secrets = new FileSecretStore(dir + u"/fake-wallet.json"_s);
        const QString walletKey = QString::fromLatin1(AccountController::kWalletKey);
        if (!secrets->contains(walletKey)) {
            // Start from a saved (restorable) session, like a returning user.
            secrets->write(walletKey, QJsonDocument(fakeEnv->savedSession().toJson()).toJson(QJsonDocument::Compact));
        }
        auto *account = new AccountController(secrets, fakeEnv->createTransport());
        account->setOfflineRetryDelay(5000);
        secrets->setParent(account);
        setup.account = account;
        setup.storage = std::make_shared<AccountStorage>(dir + u"/data"_s, dir + u"/cache"_s);
        fakecloud::Environment *env = fakeEnv.get();
        setup.downloaderFactory = [env]() {
            return env->createDownloader();
        };
        setup.uploadTransportFactory = [env]() {
            return env->createUploadTransport();
        };
        env->setUploadStepDelay(150);
        setup.downloadDirectory = dir + u"/Pictures"_s;
        setup.config = KSharedConfig::openConfig(dir + u"/nimbusphotosrc"_s, KConfig::SimpleConfig);
        setup.streamUrlMapper = [env](const QUrl &url) {
            return env->streamUrl(url);
        };
        setup.jobRegistrar = registerWithPlasma;
        // The "downloadFinished" notification event is described by the
        // notifyrc, which is not installed in a developer build: offer it
        // from the fake directory.
        {
            const QString notifyDir = dir + u"/share/knotifications6"_s;
            QDir().mkpath(notifyDir);
            QFile::remove(notifyDir + u"/nimbusphotos.notifyrc"_s);
            QFile::copy(QStringLiteral(NIMBUS_NOTIFYRC_PATH), notifyDir + u"/nimbusphotos.notifyrc"_s);
            const QByteArray dirs = qgetenv("XDG_DATA_DIRS");
            QByteArray value = (dir + u"/share"_s).toLocal8Bit();
            value += dirs.isEmpty() ? QByteArray(":/usr/local/share:/usr/share") : QByteArray(':' + dirs);
            qputenv("XDG_DATA_DIRS", value);
        }
        if (parser.isSet(fakeExpireOption)) {
            QTimer::singleShot(parser.value(fakeExpireOption).toInt(), env, [env]() {
                std::fprintf(stderr, "fake iCloud: download URLs expired\n");
                env->expireUrls();
            });
        }
        std::fprintf(stderr, "fake iCloud: %d items, data in %s\n", count, qPrintable(dir));
#else
        std::fprintf(stderr, "this build has no --fake-icloud (configure with -DNIMBUS_FAKE_ICLOUD=ON)\n");
        return 2;
#endif
    } else {
        service = std::make_unique<KDBusService>(KDBusService::Unique);
        setup.storage = AccountStorage::standard();
        auto *secrets = new KeychainSecretStore(QString::fromLatin1(AccountController::kWalletService));
        auto *account = new AccountController(secrets);
        secrets->setParent(account);
        setup.account = account;
        setup.jobRegistrar = registerWithPlasma;
    }

    // Declared before the engine: the image provider and QML use it until the engine is gone.
    AppController controller(setup);
    AppForeign::instance = &controller;
    if (demo && parser.isSet(narrowOption)) {
        QTimer::singleShot(1500, &controller, [&controller]() {
            controller.photos()->select(1);
            controller.photos()->select(3, Qt::ControlModifier);
            controller.photos()->select(4, Qt::ControlModifier);
        });
    }

    QQmlApplicationEngine engine;
    KLocalization::setupLocalizedContext(&engine);
    engine.addImageProvider(u"nimbus"_s, new ThumbnailImageProvider(controller.thumbnailBroker()));

    QObject::connect(
        &engine,
        &QQmlApplicationEngine::objectCreationFailed,
        &app,
        [] {
            QCoreApplication::exit(-1);
        },
        Qt::QueuedConnection);

    QSize requestedSize;
    if (parser.isSet(sizeOption)) {
        const QStringList wh = parser.value(sizeOption).split(u'x');
        const QSize size = wh.size() == 2 ? QSize(wh[0].toInt(), wh[1].toInt()) : QSize();
        if (size.isValid() && !size.isEmpty()) {
            requestedSize = size;
            engine.setInitialProperties({{u"width"_s, size.width()}, {u"height"_s, size.height()}});
        } else {
            std::fprintf(stderr, "--window-size needs WIDTHxHEIGHT, e.g. 1280x800\n");
            return 2;
        }
    }

    engine.loadFromModule("org.thescruggs.nimbusphotos", "Main");

    if (engine.rootObjects().isEmpty()) {
        return -1;
    }
    auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
    if (window && requestedSize.isValid()) {
        // The initial properties only seed the QML bindings; a window
        // manager may still apply a size it remembered. Ask again once the
        // window is mapped, and once more after the first frame (Wayland
        // configures the size after the surface is shown).
        window->resize(requestedSize);
        QObject::connect(
            window,
            &QQuickWindow::frameSwapped,
            window,
            [window, requestedSize]() {
                if (window->size() != requestedSize) {
                    window->resize(requestedSize);
                }
            },
            Qt::SingleShotConnection);
    }

    if (controller.account()) {
        controller.account()->start();
    }

    if (demo && parser.isSet(demoViewOption)) {
        controller.showView(parser.value(demoViewOption));
    }
    if (demo && window && parser.isSet(demoDrawerOption)) {
        QTimer::singleShot(800, window, [window, &controller]() {
            controller.albums()->toggleExpanded(0);
            if (auto *drawer = window->property("globalDrawer").value<QObject *>()) {
                QMetaObject::invokeMethod(drawer, "open");
            }
        });
    }
    QTimer insertTimer;
    if (demo && parser.isSet(demoInsertsOption)) {
        // Exercises refresh() under a live grid: new items at the top, now and then a deletion.
        insertTimer.setInterval(2000);
        QObject::connect(&insertTimer, &QTimer::timeout, &controller, [&controller]() {
            static int round = 0;
            ++round;
            DemoLibrary::addRecentAssets(*controller.library(), round, 20);
            controller.scheduleRefresh();
        });
        insertTimer.start();
    }

#ifdef NIMBUS_FAKE_ICLOUD
    if (window && parser.isSet(devScriptOption)) {
        QString error;
        const QStringList lines = fakecloud::DevScript::load(parser.value(devScriptOption), &error);
        if (lines.isEmpty()) {
            std::fprintf(stderr, "cannot read the script: %s\n", qPrintable(error));
            return 2;
        }
        auto *script = new fakecloud::DevScript(window, &engine, lines, &app);
        script->start();
    }
#endif

    if (window && parser.isSet(screenshotOption)) {
        const QString file = parser.value(screenshotOption);
        QTimer::singleShot(parser.value(screenshotDelayOption).toInt(), window, [window, file]() {
            const QImage image = window->grabWindow();
            std::fprintf(stderr, "screenshot: window %dx%d, image %dx%d\n", window->width(), window->height(), image.width(), image.height());
            if (!image.save(file)) {
                std::fprintf(stderr, "could not save %s\n", qPrintable(file));
            }
            QCoreApplication::quit();
        });
    }

    FrameStats stats;
    if (window && parser.isSet(scrollTestOption)) {
        window->setProperty("scrollSpeed", parser.value(scrollSpeedOption).toDouble());
        window->setProperty("scrollTest", true);
        stats.clock.start();
        // The QML side sets scrollRunning while its scripted flick runs, then quits.
        QObject::connect(window, &QQuickWindow::frameSwapped, window, [&stats, window]() {
            if (window->property("scrollRunning").toBool()) {
                stats.frame();
            } else {
                stats.last = -1;
            }
        });
    }

    const int rc = app.exec();
    // Close the viewer while the QML that reacts to it is still alive.
    controller.viewer()->close();
    if (parser.isSet(scrollTestOption)) {
        stats.report();
    }
    return rc;
}
