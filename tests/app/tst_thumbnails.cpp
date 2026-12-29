// SPDX-License-Identifier: GPL-3.0-or-later
#include "photomodel.h"
#include "thumbnailprovider.h"
#include "thumbnailsource.h"

#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QImageWriter>
#include <QPainter>
#include <QProcess>
#include <QQuickTextureFactory>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
QByteArray jpeg(int w, int h, QColor color = Qt::red)
{
    QImage image(w, h, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buf(&bytes);
    buf.open(QIODevice::WriteOnly);
    image.save(&buf, "JPEG", 85);
    return bytes;
}

/// Records calls; answers only when told to.
class ManualSource : public ThumbnailSource
{
public:
    QList<QPair<qint64, int>> requests;
    QList<QPair<qint64, int>> cancels;
    void request(qint64 assetId, ResourceKind kind) override
    {
        requests.append({assetId, int(kind)});
    }
    void cancel(qint64 assetId, ResourceKind kind) override
    {
        cancels.append({assetId, int(kind)});
    }
};

QImage imageOf(QQuickImageResponse *response)
{
    std::unique_ptr<QQuickTextureFactory> f(response->textureFactory());
    return f ? f->image() : QImage();
}
} // namespace

class TestThumbnails : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cacheSourceServesCachedFilesOnly()
    {
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"lib.sqlite"_s));
        auto cache = ThumbnailCache::open(dir.filePath(u"thumbs"_s));
        QVERIFY(lib && cache);
        QList<Asset> assets;
        for (int i = 0; i < 2; ++i) {
            Asset a;
            a.zone = u"PrimarySync"_s;
            a.recordName = u"r%1"_s.arg(i);
            a.masterRecordName = u"m%1"_s.arg(i);
            a.assetDate = QDateTime(QDate(2025, 1, 1 + i), QTime(1, 0), QTimeZone::UTC);
            Resource t;
            t.kind = ResourceKind::Thumbnail;
            t.checksum = u"c%1"_s.arg(i);
            a.resources.append(t);
            assets.append(a);
        }
        QVERIFY(lib->upsertAssets(assets).ok);
        QVERIFY(cache->put({u"PrimarySync"_s, u"r0"_s, ResourceKind::Thumbnail, u"c0"_s}, jpeg(64, 48)));
        const qint64 id0 = lib->assetId(u"PrimarySync"_s, u"r0"_s);
        const qint64 id1 = lib->assetId(u"PrimarySync"_s, u"r1"_s);

        CacheThumbnailSource source(lib, cache);
        QSignalSpy ready(&source, &ThumbnailSource::ready);
        QSignalSpy failed(&source, &ThumbnailSource::failed);
        source.request(id0, ResourceKind::Thumbnail);
        source.request(id1, ResourceKind::Thumbnail);
        source.request(id0, ResourceKind::Medium);
        QTRY_COMPARE(ready.size() + failed.size(), 3);
        QCOMPARE(ready.size(), 1);
        QCOMPARE(ready.at(0).at(0).toLongLong(), id0);
        QVERIFY(QFile::exists(ready.at(0).at(2).toString()));
        QCOMPARE(failed.size(), 2);
    }

    void providerDecodesAtRequestedSize()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"t.jpg"_s);
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(jpeg(360, 270));
        f.close();

        ManualSource source;
        ThumbnailBroker broker(&source);
        ThumbnailImageProvider provider(&broker);

        // Two requests for the same asset ask the source once.
        std::unique_ptr<QQuickImageResponse> a(provider.requestImageResponse(u"42/0"_s, QSize(64, 64)));
        std::unique_ptr<QQuickImageResponse> b(provider.requestImageResponse(u"42/0"_s, QSize()));
        QSignalSpy doneA(a.get(), &QQuickImageResponse::finished);
        QSignalSpy doneB(b.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(broker.pendingCount(), 2);
        QCOMPARE(source.requests.size(), 1);
        QCOMPARE(source.requests.at(0), qMakePair(qint64(42), 0));

        Q_EMIT source.ready(42, ResourceKind::Thumbnail, path);
        QTRY_COMPARE(broker.pendingCount(), 0);
        // The broker holds the file open: removing it now does not break the load.
        QFile::remove(path);
        QTRY_COMPARE(doneA.size(), 1);
        QTRY_COMPARE(doneB.size(), 1);
        QCOMPARE(a->errorString(), QString());
        const QImage small = imageOf(a.get());
        // Covers 64x64 (crop semantics), never more than needed: 360x270 -> 86x64.
        QCOMPARE(small.height(), 64);
        QVERIFY(small.width() >= 64 && small.width() <= 90);
        QCOMPARE(imageOf(b.get()).size(), QSize(360, 270));
    }

    void failureAndCancel()
    {
        ManualSource source;
        ThumbnailBroker broker(&source);
        ThumbnailImageProvider provider(&broker);

        std::unique_ptr<QQuickImageResponse> missing(provider.requestImageResponse(u"7/0"_s, QSize(32, 32)));
        QSignalSpy doneMissing(missing.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(source.requests.size(), 1);
        Q_EMIT source.failed(7, ResourceKind::Thumbnail, u"not cached"_s);
        QTRY_COMPARE(doneMissing.size(), 1);
        // Not an error for QML (no log spam): a 1x1 "unavailable" image.
        QCOMPARE(missing->errorString(), QString());
        QCOMPARE(imageOf(missing.get()).size(), QSize(1, 1));

        // Cancelling the only request for an asset cancels it at the source.
        std::unique_ptr<QQuickImageResponse> gone(provider.requestImageResponse(u"8/0"_s, QSize(32, 32)));
        QSignalSpy doneGone(gone.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(source.requests.size(), 2);
        gone->cancel();
        QCOMPARE(doneGone.size(), 1);
        QTRY_COMPARE(source.cancels.size(), 1);
        QCOMPARE(source.cancels.at(0), qMakePair(qint64(8), 0));
        QCOMPARE(broker.pendingCount(), 0);
        // A late answer is harmless.
        Q_EMIT source.failed(8, ResourceKind::Thumbnail, u"late"_s);
        QTest::qWait(20);
        QCOMPARE(doneGone.size(), 1);

        // Malformed ids fail without asking anyone.
        std::unique_ptr<QQuickImageResponse> bad(provider.requestImageResponse(u"nonsense"_s, QSize()));
        QSignalSpy doneBad(bad.get(), &QQuickImageResponse::finished);
        QVERIFY(doneBad.wait(2000));
        QVERIFY(!bad->errorString().isEmpty());
        QCOMPARE(source.requests.size(), 2);

        // A response destroyed while its decode is pending must not crash.
        {
            std::unique_ptr<QQuickImageResponse> early(provider.requestImageResponse(u"9/0"_s, QSize(16, 16)));
            QTRY_COMPARE(source.requests.size(), 3);
        }
        Q_EMIT source.failed(9, ResourceKind::Thumbnail, u"after destruction"_s);
        QTest::qWait(20);
    }

    void failedThumbnailsComeBack()
    {
        // A thumbnail that failed once (QML caches the empty image by URL)
        // gets a new URL from the model when a retry may help.
        QTemporaryDir dir;
        auto lib = Library::open(dir.filePath(u"lib.sqlite"_s));
        QVERIFY(lib);
        Asset a;
        a.zone = u"PrimarySync"_s;
        a.recordName = u"r1"_s;
        a.masterRecordName = u"m1"_s;
        a.assetDate = QDateTime(QDate(2025, 1, 1), QTime(1, 0), QTimeZone::UTC);
        Resource t;
        t.kind = ResourceKind::Thumbnail;
        t.checksum = u"c1"_s;
        a.resources = {t};
        QVERIFY(lib->upsertAssets({a}).ok);
        const qint64 id = lib->assetId(a.zone, a.recordName);

        PhotoModel model;
        model.setLibrary(lib);
        model.setView(View::timeline());
        QTRY_COMPARE(model.count(), 1);
        model.data(model.index(0), PhotoModel::AssetIdRole);
        QTRY_VERIFY(model.data(model.index(0), PhotoModel::LoadedRole).toBool());
        const QString before = model.data(model.index(0), PhotoModel::ThumbnailRole).toString();

        ManualSource source;
        ThumbnailBroker broker(&source);
        connect(&broker, &ThumbnailBroker::thumbnailsInvalidated, &model, &PhotoModel::invalidateThumbnails);
        ThumbnailImageProvider provider(&broker);
        // The model's URL carries a revision part; the provider accepts it.
        std::unique_ptr<QQuickImageResponse> r(provider.requestImageResponse(before.mid(15), QSize(32, 32)));
        QSignalSpy done(r.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(source.requests.size(), 1);
        QCOMPARE(source.requests.at(0), qMakePair(id, 0));
        Q_EMIT source.failed(id, ResourceKind::Thumbnail, u"offline"_s);
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(broker.failedCount(), 1);

        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy invalidated(&broker, &ThumbnailBroker::thumbnailsInvalidated);
        broker.retryFailed();
        QCOMPARE(invalidated.size(), 1);
        QCOMPARE(invalidated.first().first().value<QList<qint64>>(), QList<qint64>{id});
        QCOMPARE(broker.failedCount(), 0);
        QCOMPARE(changed.size(), 1);
        const QString after = model.data(model.index(0), PhotoModel::ThumbnailRole).toString();
        QVERIFY(after != before);
        QVERIFY(after.startsWith(u"image://nimbus/%1/0/"_s.arg(id)));
        broker.retryFailed(); // nothing failed: no signal
        QCOMPARE(invalidated.size(), 1);

        // An edit (new checksum of the shown rendition) also changes the URL.
        Resource edited;
        edited.kind = ResourceKind::EditedThumbnail;
        edited.checksum = u"e1"_s;
        a.resources = {edited};
        a.adjusted = true;
        QVERIFY(lib->upsertAssets({a}, RecordPart::AssetOnly).ok);
        QSignalSpy refreshed(&model, &PhotoModel::refreshed);
        model.refresh();
        QVERIFY(refreshed.wait(3000));
        model.data(model.index(0), PhotoModel::AssetIdRole);
        QTRY_VERIFY(model.data(model.index(0), PhotoModel::LoadedRole).toBool());
        QTRY_VERIFY(model.data(model.index(0), PhotoModel::ThumbnailRole).toString() != after);
    }

    void heicDecodes()
    {
        const auto formats = QImageReader::supportedImageFormats();
        qInfo() << "image formats:" << formats;
        if (!formats.contains("heic") && !formats.contains("heif")) {
            QFAIL("no HEIC/HEIF image plugin (kimageformats + libheif)");
        }
        QTemporaryDir dir;
        const QString heic = dir.filePath(u"t.heic"_s);
        QImage source(400, 300, QImage::Format_RGB32);
        source.fill(QColor(30, 120, 200));
        {
            QPainter p(&source);
            p.fillRect(0, 0, 200, 150, QColor(220, 40, 40));
        }
        bool written = false;
        if (QImageWriter::supportedImageFormats().contains("heif")) {
            QImageWriter writer(heic, "heif");
            written = writer.write(source);
        }
        if (!written) {
            const QString enc = QStandardPaths::findExecutable(u"heif-enc"_s);
            if (enc.isEmpty()) {
                QSKIP("cannot produce a HEIC sample (no heif writer, no heif-enc)");
            }
            const QString png = dir.filePath(u"t.png"_s);
            QVERIFY(source.save(png));
            QCOMPARE(QProcess::execute(enc, {png, u"-o"_s, heic}), 0);
        }
        QFile f(heic);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QString error;
        const QImage decoded = ThumbnailBroker::decode(f.readAll(), QSize(100, 100), &error);
        QVERIFY2(!decoded.isNull(), qPrintable(error));
        QCOMPARE(decoded.height(), 100);
        QVERIFY(decoded.width() >= 133 && decoded.width() <= 134);
        // Top-left quadrant is red, the rest blue (lossy, so roughly).
        const QColor tl = decoded.pixelColor(10, 10);
        const QColor br = decoded.pixelColor(decoded.width() - 10, 90);
        QVERIFY2(tl.red() > 150 && tl.blue() < 100, qPrintable(tl.name()));
        QVERIFY2(br.blue() > 150 && br.red() < 100, qPrintable(br.name()));
    }
};

QTEST_MAIN(TestThumbnails)
#include "tst_thumbnails.moc"
