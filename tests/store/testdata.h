// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic generated datasets for the store tests.
#pragma once

#include <store/types.h>

#include <QRandomGenerator>
#include <QTimeZone>

namespace testdata
{

struct Options {
    QString zone = QStringLiteral("PrimarySync");
    int count = 1000;
    quint32 seed = 1;
    int distinctTimes = 0; ///< > 0: draw dates from this many instants (forces ties)
    int hiddenPercent = 5;
    int deletedPercent = 5;
    int favoritePercent = 10;
    int undatedPerMille = 0;
    int resourcesPerAsset = 6;
    QString prefix = QStringLiteral("A");
};

inline QList<store::Asset> makeAssets(const Options &o)
{
    using namespace store;
    QRandomGenerator rng(o.seed);
    // Dates spread over ~4 years ending 2026-06-30.
    const qint64 end = QDateTime(QDate(2026, 6, 30), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    const qint64 span = qint64(4) * 365 * 24 * 3600 * 1000;
    QList<qint64> pool;
    for (int i = 0; i < o.distinctTimes; ++i) {
        pool.append(end - qint64(rng.bounded(span / 1000)) * 1000);
    }
    QList<Asset> list;
    list.reserve(o.count);
    for (int i = 0; i < o.count; ++i) {
        Asset a;
        a.zone = o.zone;
        a.recordName = QStringLiteral("%1-asset-%2").arg(o.prefix).arg(i);
        a.changeTag = QStringLiteral("ct%1").arg(i);
        a.masterRecordName = QStringLiteral("%1-master-%2").arg(o.prefix).arg(i);
        a.masterChangeTag = QStringLiteral("mct%1").arg(i);
        a.filename = QStringLiteral("IMG_%1.HEIC").arg(i, 4, 10, QLatin1Char('0'));
        a.itemType = QStringLiteral("public.heic");
        const int k = int(rng.bounded(100));
        a.mediaKind = k < 10 ? MediaKind::Video : (k < 30 ? MediaKind::LivePhoto : MediaKind::Photo);
        if (a.mediaKind == MediaKind::Video) {
            a.filename = QStringLiteral("IMG_%1.MOV").arg(i, 4, 10, QLatin1Char('0'));
            a.itemType = QStringLiteral("com.apple.quicktime-movie");
            a.durationMs = 1000 + rng.bounded(60000);
        }
        if (rng.bounded(100) < 5) {
            a.flags |= AssetFlag::Screenshot;
        }
        if (rng.bounded(100) < 2) {
            a.flags |= AssetFlag::Panorama;
        }
        a.width = 4032;
        a.height = 3024;
        a.fileSize = 1000000 + rng.bounded(4000000);
        a.fileChecksum = QStringLiteral("sum%1").arg(i);
        if (o.undatedPerMille > 0 && int(rng.bounded(1000)) < o.undatedPerMille) {
            a.assetDate = QDateTime();
        } else {
            const qint64 ms = pool.isEmpty() ? end - qint64(rng.bounded(span / 1000)) * 1000 : pool.at(int(rng.bounded(qsizetype(pool.size()))));
            a.assetDate = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC);
        }
        a.addedDate = QDateTime::fromMSecsSinceEpoch(end, QTimeZone::UTC);
        a.favorite = int(rng.bounded(100)) < o.favoritePercent;
        a.hidden = int(rng.bounded(100)) < o.hiddenPercent;
        a.deleted = int(rng.bounded(100)) < o.deletedPercent;
        if (a.deleted) {
            a.trashedDate = a.addedDate;
        }
        if (rng.bounded(100) < 30) {
            a.location = Location{37.0 + rng.generateDouble(), -122.0 - rng.generateDouble(), std::nullopt};
        }
        static const ResourceKind kinds[] = {ResourceKind::Thumbnail,
                                             ResourceKind::Medium,
                                             ResourceKind::Original,
                                             ResourceKind::VideoSmall,
                                             ResourceKind::VideoMedium,
                                             ResourceKind::LiveVideo};
        for (int r = 0; r < o.resourcesPerAsset && r < 6; ++r) {
            Resource res;
            res.kind = kinds[r];
            res.fileType = r == 2 ? a.itemType : QStringLiteral("public.jpeg");
            res.width = 400 << r;
            res.height = 300 << r;
            res.size = 10000 * (r + 1);
            res.checksum = QStringLiteral("rs%1-%2").arg(i).arg(r);
            res.url = QUrl(QStringLiteral("https://cvws.icloud-content.com/B/%1/%2?o=abc").arg(a.recordName).arg(r));
            res.urlFetchedAt = a.addedDate;
            a.resources.append(res);
        }
        list.append(a);
    }
    return list;
}

} // namespace testdata
