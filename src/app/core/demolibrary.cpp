// SPDX-License-Identifier: GPL-3.0-or-later
#include "demolibrary.h"

#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QBuffer>
#include <QColor>
#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QRadialGradient>
#include <QRandomGenerator>
#include <QThreadPool>
#include <QTimeZone>

#include <algorithm>
#include <atomic>
#include <cstdio>

using namespace Qt::StringLiterals;
using namespace store;

namespace
{
const QString kSharedStreamZone = u"SharedStream-demo-cousins"_s;

QByteArray makeThumbnail(quint32 seed, int width, int height)
{
    QRandomGenerator rng(seed);
    QImage image(width, height, QImage::Format_RGB32);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    const int hue = int(rng.bounded(360));
    const QColor a = QColor::fromHsv(hue, 90 + int(rng.bounded(120)), 120 + int(rng.bounded(120)));
    const QColor b = QColor::fromHsv((hue + 40 + int(rng.bounded(80))) % 360, 60 + int(rng.bounded(150)), 60 + int(rng.bounded(150)));
    QLinearGradient sky(0, 0, rng.bounded(width), height);
    sky.setColorAt(0, a);
    sky.setColorAt(1, b);
    p.fillRect(image.rect(), sky);
    // A few soft blobs so the grid does not look like flat swatches.
    for (int i = 0; i < 3; ++i) {
        const QPointF c(rng.bounded(width), rng.bounded(height));
        const qreal r = (0.2 + rng.generateDouble() * 0.4) * std::max(width, height);
        QColor blob = QColor::fromHsv((hue + 180 + int(rng.bounded(60))) % 360, 80 + int(rng.bounded(100)), 150 + int(rng.bounded(100)));
        QRadialGradient g(c, r);
        blob.setAlphaF(0.55f);
        g.setColorAt(0, blob);
        blob.setAlphaF(0.0f);
        g.setColorAt(1, blob);
        p.fillRect(image.rect(), g);
    }
    // A horizon line.
    const int horizon = height / 2 + int(rng.bounded(height / 3)) - height / 6;
    QColor ground = b.darker(150 + int(rng.bounded(80)));
    ground.setAlphaF(0.8f);
    p.fillRect(QRect(0, horizon, width, height - horizon), ground);
    p.end();
    QByteArray bytes;
    QBuffer buf(&bytes);
    buf.open(QIODevice::WriteOnly);
    image.save(&buf, "JPEG", 80);
    return bytes;
}

Asset makeAsset(QRandomGenerator &rng, int i, const QString &zone, qint64 endMs, qint64 spanMs)
{
    Asset a;
    a.zone = zone;
    a.recordName = u"demo-asset-%1"_s.arg(i);
    a.changeTag = u"ct%1"_s.arg(i);
    a.masterRecordName = u"demo-master-%1"_s.arg(i);
    a.masterChangeTag = u"mct%1"_s.arg(i);
    const int k = int(rng.bounded(100));
    a.mediaKind = k < 10 ? MediaKind::Video : (k < 25 ? MediaKind::LivePhoto : MediaKind::Photo);
    a.filename = a.mediaKind == MediaKind::Video ? u"IMG_%1.MOV"_s.arg(i, 5, 10, QLatin1Char('0')) : u"IMG_%1.HEIC"_s.arg(i, 5, 10, QLatin1Char('0'));
    a.itemType = a.mediaKind == MediaKind::Video ? u"com.apple.quicktime-movie"_s : u"public.heic"_s;
    if (a.mediaKind == MediaKind::Video) {
        a.durationMs = 2000 + qint64(rng.bounded(30000)) * (rng.bounded(10) == 0 ? 20 : 1);
    }
    if (a.mediaKind == MediaKind::Photo && rng.bounded(100) < 6) {
        a.flags |= AssetFlag::Screenshot;
    }
    const int shape = int(rng.bounded(10));
    if (a.flags.testFlag(AssetFlag::Screenshot)) {
        a.width = 1179;
        a.height = 2556;
    } else if (shape < 6) {
        a.width = 4032;
        a.height = 3024;
    } else if (shape < 9) {
        a.width = 3024;
        a.height = 4032;
    } else {
        a.width = 4032;
        a.height = 2268;
    }
    a.fileSize = 1000000 + rng.bounded(4000000);
    a.fileChecksum = u"sum%1"_s.arg(i);
    // Denser towards the present: square the uniform draw.
    const double u = rng.generateDouble();
    const qint64 back = qint64(u * u * double(spanMs));
    a.assetDate = QDateTime::fromMSecsSinceEpoch(endMs - back, QTimeZone::UTC);
    a.addedDate = a.assetDate;
    a.favorite = rng.bounded(100) < 8;
    a.deleted = rng.bounded(1000) < 5;
    if (a.deleted) {
        a.trashedDate = QDateTime::fromMSecsSinceEpoch(endMs, QTimeZone::UTC);
    }
    Resource thumb;
    thumb.kind = ResourceKind::Thumbnail;
    thumb.fileType = u"public.jpeg"_s;
    thumb.width = a.width >= a.height ? 360 : 270;
    thumb.height = a.width >= a.height ? 270 : 360;
    thumb.checksum = u"thumb%1"_s.arg(i);
    a.resources.append(thumb);
    Resource orig;
    orig.kind = ResourceKind::Original;
    orig.fileType = a.itemType;
    orig.width = a.width;
    orig.height = a.height;
    orig.size = a.fileSize;
    orig.checksum = a.fileChecksum;
    a.resources.append(orig);
    return a;
}
} // namespace

QString DemoLibrary::privateZone()
{
    return u"PrimarySync"_s;
}

QString DemoLibrary::sharedLibraryZone()
{
    return u"SharedSync-DEMO0000"_s;
}

bool DemoLibrary::create(const QString &directory, const Options &o, DemoLibrary *out, QString *error)
{
    QDir dir(directory);
    if (!dir.exists() || !dir.isEmpty()) {
        *error = u"demo directory must exist and be empty: "_s + directory;
        return false;
    }
    const QString libPath = dir.filePath(u"demo-library.sqlite"_s);
    const QString realDir = QFileInfo(Library::defaultPath()).absolutePath();
    if (QFileInfo(libPath).absoluteFilePath() == QFileInfo(Library::defaultPath()).absoluteFilePath()
        || QFileInfo(directory).absoluteFilePath().startsWith(realDir + u'/')
        || QFileInfo(directory).absoluteFilePath().startsWith(QFileInfo(ThumbnailCache::defaultDirectory()).absoluteFilePath())) {
        *error = u"refusing to use the real library path for the demo"_s;
        return false;
    }
    QElapsedTimer timer;
    timer.start();
    out->directory = directory;
    out->library = Library::open(libPath, error);
    if (!out->library) {
        return false;
    }
    out->cache = ThumbnailCache::open(dir.filePath(u"thumbnails"_s), ThumbnailCache::DefaultCapacity, error);
    if (!out->cache) {
        return false;
    }
    Library &lib = *out->library;
    lib.upsertZone({0, privateZone(), ZoneKind::Private, {}, {}, {}, store::ZoneScope::Private});
    lib.upsertZone({0, sharedLibraryZone(), ZoneKind::SharedLibrary, {}, {}, {}, store::ZoneScope::Private});
    lib.upsertZone({0, kSharedStreamZone, ZoneKind::SharedStream, {}, {}, {}, store::ZoneScope::Private});

    QRandomGenerator rng(o.seed);
    const qint64 endMs = QDateTime(QDate(2026, 12, 24), QTime(15, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    const qint64 spanMs = qint64(12) * 365 * 24 * 3600 * 1000;
    QList<Asset> all;
    all.reserve(o.assets);
    for (int i = 0; i < o.assets; ++i) {
        const QString zone = rng.bounded(100) < 5 ? sharedLibraryZone() : privateZone();
        all.append(makeAsset(rng, i, zone, endMs, spanMs));
    }
    for (qsizetype i = 0; i < all.size(); i += 5000) {
        if (!lib.upsertAssets(all.mid(i, 5000)).ok) {
            *error = u"demo insert failed"_s;
            return false;
        }
    }
    if (o.verbose) {
        std::fprintf(stderr, "demo: %lld assets inserted in %lld ms\n", static_cast<long long>(all.size()), static_cast<long long>(timer.elapsed()));
    }

    // Shared album assets live in their own pseudo-zone.
    QList<Asset> streamAssets;
    for (int i = 0; i < std::min(60, std::max(1, o.assets / 50)); ++i) {
        Asset a = makeAsset(rng, 1000000 + i, kSharedStreamZone, endMs, spanMs / 6);
        a.deleted = false;
        streamAssets.append(a);
    }
    lib.upsertAssets(streamAssets);

    // Albums and folders.
    auto album = [](const QString &record, const QString &name, AlbumKind kind, const QString &parent, qint64 position, const QString &zone) {
        Album a;
        a.zone = zone;
        a.recordName = record;
        a.changeTag = u"act"_s;
        a.name = name;
        a.kind = kind;
        a.parentRecordName = parent;
        a.position = position;
        return a;
    };
    const QString z = privateZone();
    lib.upsertAlbums({
        album(u"demo-folder-travel"_s, u"Travel"_s, AlbumKind::Folder, {}, 1, z),
        album(u"demo-album-japan"_s, u"Japan 2024"_s, AlbumKind::Album, u"demo-folder-travel"_s, 1, z),
        album(u"demo-album-iceland"_s, u"Iceland 2019"_s, AlbumKind::Album, u"demo-folder-travel"_s, 2, z),
        album(u"demo-folder-roadtrips"_s, u"Road Trips"_s, AlbumKind::Folder, u"demo-folder-travel"_s, 3, z),
        album(u"demo-album-route66"_s, u"Route 66"_s, AlbumKind::Album, u"demo-folder-roadtrips"_s, 1, z),
        album(u"demo-album-family"_s, u"Family"_s, AlbumKind::Album, {}, 2, z),
        album(u"demo-album-pets"_s, u"Pets"_s, AlbumKind::Album, {}, 3, z),
        album(u"demo-album-empty"_s, u"Empty Album"_s, AlbumKind::Album, {}, 4, z),
        album(u"demo-shared-cousins"_s, u"Cousins"_s, AlbumKind::SharedAlbum, {}, 1, kSharedStreamZone),
    });
    auto members = [&](int every, int offset, int max) {
        QList<AlbumMember> list;
        for (int i = offset; i < all.size() && list.size() < max; i += every) {
            if (all[i].zone != z) {
                continue;
            }
            AlbumMember m;
            m.assetRecordName = all[i].recordName;
            m.position = list.size();
            m.relationRecordName = u"rel-%1-%2"_s.arg(every).arg(i);
            list.append(m);
        }
        return list;
    };
    lib.setAlbumMembers(z, u"demo-album-japan"_s, members(37, 3, 400));
    lib.setAlbumMembers(z, u"demo-album-iceland"_s, members(53, 5, 250));
    lib.setAlbumMembers(z, u"demo-album-route66"_s, members(71, 7, 120));
    lib.setAlbumMembers(z, u"demo-album-family"_s, members(11, 1, 3000));
    lib.setAlbumMembers(z, u"demo-album-pets"_s, members(29, 2, 600));
    QList<AlbumMember> cousins;
    for (const Asset &a : std::as_const(streamAssets)) {
        cousins.append({a.recordName, cousins.size(), u"rel-"_s + a.recordName, {}});
    }
    lib.setAlbumMembers(kSharedStreamZone, u"demo-shared-cousins"_s, cousins);

    // Thumbnails for the newest assets (what the grid shows first), the shared album, and a few album members.
    QList<const Asset *> order;
    order.reserve(all.size());
    for (const Asset &a : std::as_const(all)) {
        order.append(&a);
    }
    std::sort(order.begin(), order.end(), [](const Asset *x, const Asset *y) {
        return x->assetDate > y->assetDate;
    });
    QList<const Asset *> wanted = order.mid(0, std::min<qsizetype>(o.thumbnails, order.size()));
    for (const Asset &a : std::as_const(streamAssets)) {
        wanted.append(&a);
    }
    std::atomic<int> done{0};
    auto cache = out->cache;
    QThreadPool pool;
    constexpr qsizetype kChunk = 64;
    for (qsizetype start = 0; start < wanted.size(); start += kChunk) {
        const QList<const Asset *> chunk = wanted.mid(start, kChunk);
        pool.start([chunk, cache, &done]() {
            for (const Asset *a : chunk) {
                const Resource *t = a->resource(ResourceKind::Thumbnail);
                const quint32 seed = quint32(qHash(a->recordName));
                cache->put({a->zone, a->recordName, ResourceKind::Thumbnail, t->checksum}, makeThumbnail(seed, t->width, t->height));
                ++done;
            }
        });
    }
    pool.waitForDone();
    cache->flush();
    if (o.verbose) {
        std::fprintf(stderr, "demo: %d thumbnails, ready in %lld ms at %s\n", done.load(), static_cast<long long>(timer.elapsed()), qPrintable(directory));
    }
    return true;
}

void DemoLibrary::addRecentAssets(Library &library, int round, int count)
{
    QRandomGenerator rng(quint32(round) * 7919u);
    const qint64 now = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
    QList<Asset> list;
    for (int i = 0; i < count; ++i) {
        Asset a = makeAsset(rng, 2000000 + round * 1000 + i, privateZone(), now, 3600 * 1000);
        a.deleted = false;
        list.append(a);
    }
    library.upsertAssets(list);
    if (round % 3 == 0) {
        QStringList gone;
        for (int i = 0; i < 5; ++i) {
            gone << u"demo-asset-%1"_s.arg(round * 5 + i);
        }
        library.deleteAssets(privateZone(), gone);
    }
}
