// SPDX-License-Identifier: GPL-3.0-or-later
// A scripted stand-in for the iCloud Photos CloudKit container
// (p42-ckdatabasews.icloud.com/database/1/com.apple.photos.cloud/production/...).
// Record shapes follow the icloudpd cassettes (listing_photos.yml,
// listing_albums.yml) and the pyicloud photos fixtures: asset and master
// records with typed fields, ASSETID tokens with downloadURL, startRank paging,
// HyperionIndexCountLookup counts, changes/zone with tombstones.
#pragma once

#include "fakeapple.h"

#include <icloud/photosuploader.h>
#include <icloud/session.h>

#include <QJsonArray>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonObject>
#include <QMap>
#include <QPointer>
#include <QNetworkCookie>
#include <QSet>
#include <QSignalSpy>
#include <QTest>

#include <algorithm>
#include <cstring>
#include <deque>
#include <optional>

namespace fake
{

inline QJsonObject typed(const QJsonValue &value, const QString &type)
{
    return QJsonObject{{u"value"_s, value}, {u"type"_s, type}};
}

inline QJsonObject intField(qint64 v)
{
    return typed(double(v), u"INT64"_s);
}

inline QJsonObject timestamp(qint64 ms)
{
    return typed(double(ms), u"TIMESTAMP"_s);
}

inline QJsonObject str(const QString &v)
{
    return typed(v, u"STRING"_s);
}

inline QJsonObject enc(const QString &text)
{
    return typed(QString::fromLatin1(text.toUtf8().toBase64()), u"ENCRYPTED_BYTES"_s);
}

/// A CDN URL shaped like the real ones (cvws.icloud-content.com/B/<checksum>/${f}?...&e=<expiry>).
inline QString cdnUrl(const QString &checksum, qint64 expiresSecs = 4102444800)
{
    QString safe = checksum;
    safe.replace(u'+', u'-').replace(u'/', u'_');
    return u"https://cvws.icloud-content.com/B/"_s + safe + u"/${f}?o=AkE7VTGas3vhs1PY&v=1&x=3&e="_s + QString::number(expiresSecs)
        + u"&ckc=com.apple.photos.cloud&ckz=PrimarySync&s=dfGRo"_s;
}

inline void addResource(QJsonObject &fields, const QString &prefix, const QString &fileType, int w, int h, qint64 size, const QString &checksum,
                        qint64 expiresSecs = 4102444800)
{
    fields.insert(prefix + u"Res"_s,
                  typed(QJsonObject{{u"fileChecksum"_s, checksum},
                                    {u"size"_s, double(size)},
                                    {u"wrappingKey"_s, u"k+e8PCUMkDF5KRnurRqH4g=="_s},
                                    {u"referenceChecksum"_s, u"AeFBBYsTaK2qkoE8rGNy"_s},
                                    {u"downloadURL"_s, cdnUrl(checksum, expiresSecs)}},
                        u"ASSETID"_s));
    fields.insert(prefix + u"FileType"_s, str(fileType));
    fields.insert(prefix + u"Width"_s, intField(w));
    fields.insert(prefix + u"Height"_s, intField(h));
    fields.insert(prefix + u"Fingerprint"_s, str(checksum));
}

/// What a test photo looks like.
struct PhotoSpec {
    QString asset; ///< asset record name
    QString master; ///< master record name (defaults to "M-" + asset)
    QString filename = u"IMG_0001.HEIC"_s;
    qint64 assetDateMs = 1533021744816;
    qint64 addedDateMs = 1533021746602;
    enum Kind { Photo, Video, Live } kind = Photo;
    bool favorite = false;
    bool hidden = false;
    bool deleted = false;
    bool edited = false;
    bool screenshot = false;
    QString caption;
    bool withLocation = false;
    qint64 originalSize = 1884695;
    qint64 liveSize = 3294075;
    qint64 durationMs = 0;
    qint64 urlExpiry = 4102444800; ///< "e=" of the download URLs (2100-01-01)
    QString zone = u"PrimarySync"_s;
    /// A shared album copy: no resOriginal, a 2048 px resJPEGLarge instead (the
    /// fakes' guess at a reduced shared-album copy; no reference shows either way).
    bool noOriginal = false;

    QString masterName() const
    {
        return master.isEmpty() ? u"M-"_s + asset : master;
    }
    QString checksum(const QString &what) const
    {
        return u"C"_s + what + u"-"_s + masterName();
    }
};

/// The binary plist icloud.com stores in locationEnc (lat 37.7749, lon -122.4194, alt 16.5).
inline QString locationEncValue()
{
    // Built by hand: dict {alt, lat, lon} of reals.
    QByteArray b = "bplist00";
    const int dictOff = b.size();
    b.append(char(0xD3)); // dict, 3 entries
    b.append(char(1)).append(char(2)).append(char(3)); // key refs
    b.append(char(4)).append(char(5)).append(char(6)); // value refs
    QList<int> offsets{dictOff};
    auto ascii = [&](const char *s) {
        offsets.append(b.size());
        b.append(char(0x50 | int(qstrlen(s))));
        b.append(s);
    };
    auto real = [&](double d) {
        offsets.append(b.size());
        b.append(char(0x23));
        quint64 bits = 0;
        std::memcpy(&bits, &d, 8);
        for (int i = 7; i >= 0; --i) {
            b.append(char((bits >> (i * 8)) & 0xFF));
        }
    };
    ascii("alt");
    ascii("lat");
    ascii("lon");
    real(16.5);
    real(37.7749);
    real(-122.4194);
    const int tableOff = b.size();
    for (int o : offsets) {
        b.append(char(o));
    }
    QByteArray trailer(32, '\0');
    trailer[6] = 1; // offset int size
    trailer[7] = 1; // object ref size
    trailer[15] = char(offsets.size()); // num objects
    trailer[23] = 0; // top object
    trailer[31] = char(tableOff);
    b.append(trailer);
    return QString::fromLatin1(b.toBase64());
}

inline QJsonObject masterRecord(const PhotoSpec &s)
{
    QJsonObject f;
    const bool video = s.kind == PhotoSpec::Video;
    f.insert(u"filenameEnc"_s, enc(s.filename));
    f.insert(u"itemType"_s, str(video ? u"com.apple.quicktime-movie"_s : u"public.heic"_s));
    f.insert(u"dataClassType"_s, intField(video ? 2 : 1));
    f.insert(u"originalOrientation"_s, intField(1));
    if (s.noOriginal && !video) {
        addResource(f, u"resJPEGLarge"_s, u"public.jpeg"_s, 2048, 1536, s.originalSize, s.checksum(u"large"_s), s.urlExpiry);
    } else {
        addResource(f, u"resOriginal"_s, video ? u"com.apple.quicktime-movie"_s : u"public.heic"_s, 4032, 3024, s.originalSize, s.checksum(u"orig"_s), s.urlExpiry);
    }
    addResource(f, u"resJPEGThumb"_s, u"public.jpeg"_s, 360, 480, 66936, s.checksum(u"thumb"_s), s.urlExpiry);
    addResource(f, u"resJPEGMed"_s, u"public.jpeg"_s, 1536, 2048, 664594, s.checksum(u"med"_s), s.urlExpiry);
    if (video) {
        addResource(f, u"resVidSmall"_s, u"com.apple.quicktime-movie"_s, 436, 581, 503598, s.checksum(u"vsmall"_s), s.urlExpiry);
        addResource(f, u"resVidMed"_s, u"com.apple.quicktime-movie"_s, 653, 872, 1807733, s.checksum(u"vmed"_s), s.urlExpiry);
    }
    if (s.kind == PhotoSpec::Live) {
        addResource(f, u"resOriginalVidCompl"_s, u"com.apple.quicktime-movie"_s, 980, 1308, s.liveSize, s.checksum(u"live"_s), s.urlExpiry);
    }
    return QJsonObject{{u"recordName"_s, s.masterName()},
                       {u"recordType"_s, u"CPLMaster"_s},
                       {u"fields"_s, f},
                       {u"pluginFields"_s, QJsonObject{}},
                       {u"recordChangeTag"_s, u"mt1"_s},
                       {u"deleted"_s, false},
                       {u"zoneID"_s, QJsonObject{{u"zoneName"_s, s.zone}, {u"ownerRecordName"_s, u"_owner123"_s}}}};
}

inline QJsonObject assetRecord(const PhotoSpec &s, const QString &changeTag = u"at1"_s)
{
    QJsonObject f;
    f.insert(u"assetDate"_s, timestamp(s.assetDateMs));
    f.insert(u"addedDate"_s, timestamp(s.addedDateMs));
    f.insert(u"orientation"_s, intField(6));
    f.insert(u"assetSubtype"_s, intField(0));
    f.insert(u"assetSubtypeV2"_s, intField(s.screenshot ? 3 : (s.kind == PhotoSpec::Live ? 2 : 0)));
    f.insert(u"assetHDRType"_s, intField(0));
    f.insert(u"timeZoneOffset"_s, intField(25200));
    f.insert(u"masterRef"_s,
             typed(QJsonObject{{u"recordName"_s, s.masterName()},
                               {u"action"_s, u"DELETE_SELF"_s},
                               {u"zoneID"_s, QJsonObject{{u"zoneName"_s, s.zone}, {u"ownerRecordName"_s, u"_owner123"_s}}}},
                   u"REFERENCE"_s));
    f.insert(u"adjustmentRenderType"_s, intField(0));
    f.insert(u"isHidden"_s, intField(s.hidden ? 1 : 0));
    f.insert(u"isFavorite"_s, intField(s.favorite ? 1 : 0));
    f.insert(u"duration"_s, intField(s.durationMs));
    f.insert(u"burstFlags"_s, intField(0));
    f.insert(u"customRenderedValue"_s, intField(0));
    f.insert(u"vidComplDurValue"_s, intField(s.kind == PhotoSpec::Live ? 2768333333 : 0));
    f.insert(u"vidComplDurScale"_s, intField(s.kind == PhotoSpec::Live ? 1000000000 : 0));
    f.insert(u"vidComplDispValue"_s, intField(0));
    f.insert(u"vidComplDispScale"_s, intField(0));
    f.insert(u"vidComplVisibilityState"_s, intField(0));
    if (s.deleted) {
        f.insert(u"isDeleted"_s, intField(1));
        f.insert(u"dateExpunged"_s, timestamp(s.addedDateMs + 1000));
    }
    if (!s.caption.isEmpty()) {
        f.insert(u"captionEnc"_s, enc(s.caption));
    }
    if (s.withLocation) {
        f.insert(u"locationEnc"_s, typed(locationEncValue(), u"ENCRYPTED_BYTES"_s));
    }
    if (s.edited) {
        f.insert(u"adjustmentType"_s, str(u"com.apple.photo"_s));
        if (s.kind == PhotoSpec::Video) {
            addResource(f, u"resVidFull"_s, u"com.apple.quicktime-movie"_s, 1920, 1080, 777777, s.checksum(u"editvid"_s), s.urlExpiry);
        } else {
            addResource(f, u"resJPEGFull"_s, u"public.jpeg"_s, 4032, 3024, 2222222, s.checksum(u"edit"_s), s.urlExpiry);
        }
        addResource(f, u"resJPEGThumb"_s, u"public.jpeg"_s, 360, 480, 55555, s.checksum(u"editthumb"_s), s.urlExpiry);
    }
    return QJsonObject{{u"recordName"_s, s.asset},
                       {u"recordType"_s, u"CPLAsset"_s},
                       {u"fields"_s, f},
                       {u"pluginFields"_s, QJsonObject{}},
                       {u"recordChangeTag"_s, changeTag},
                       {u"deleted"_s, false},
                       {u"zoneID"_s, QJsonObject{{u"zoneName"_s, s.zone}, {u"ownerRecordName"_s, u"_owner123"_s}}}};
}

inline QJsonObject albumRecord(const QString &name, const QString &title, int albumType = 0, const QString &parent = {}, qint64 position = 1024)
{
    QJsonObject f{{u"recordModificationDate"_s, timestamp(1555410486949)},
                  {u"sortAscending"_s, intField(1)},
                  {u"sortType"_s, intField(0)},
                  {u"albumType"_s, intField(albumType)},
                  {u"position"_s, intField(position)},
                  {u"sortTypeExt"_s, intField(0)}};
    if (!title.isEmpty()) {
        f.insert(u"albumNameEnc"_s, enc(title));
    }
    if (!parent.isEmpty()) {
        f.insert(u"parentId"_s, str(parent));
    }
    return QJsonObject{{u"recordName"_s, name}, {u"recordType"_s, u"CPLAlbum"_s}, {u"fields"_s, f}, {u"recordChangeTag"_s, u"al1"_s}};
}

inline QJsonObject relationRecord(const QString &asset, const QString &album, qint64 position)
{
    return QJsonObject{{u"recordName"_s, QString(asset + u"-IN-"_s + album)},
                       {u"recordType"_s, u"CPLContainerRelation"_s},
                       {u"fields"_s,
                        QJsonObject{{u"itemId"_s, str(asset)}, {u"position"_s, intField(position)}, {u"containerId"_s, str(album)}}},
                       {u"recordChangeTag"_s, u"rel1"_s},
                       {u"deleted"_s, false}};
}

/// In-memory photos container.
class PhotosServer
{
public:
    struct Zone {
        QString name;
        bool shared = false; // served by the shared database
        QList<PhotoSpec> photos;
        QMap<QString, QJsonObject> assetOverrides; // asset name -> record replacing the generated one
        QList<QJsonObject> albums;
        QList<QJsonObject> relations;
        QList<QPair<int, QJsonObject>> log; // seq -> record (or tombstone)
        int seq = 1;
        int expiredBelow = 0; // tokens with seq < this are refused
        /// SharedCollection zones: the "cloudkit.title" of the zone's share record
        /// (pyicloud tests/test_photos_shared_album_add.py:227-245); empty = no title.
        QString shareTitle;
        bool shareRecord = true; ///< answer the share lookup with a record (else NOT_FOUND)
    };

    /// One album of the legacy shared streams service (pyicloud services/photos/shared_streams.py:72-86).
    struct StreamAlbum {
        QString guid;
        QString ctag = u"ctag-1"_s;
        QString name;
        QString owner = u"12345"_s;
        QList<PhotoSpec> photos;
    };
    QList<StreamAlbum> streams;
    QStringList sharedStreamExtraKeys; ///< extra album keys to send (unknown-field reports)
    int sharedStreamsStatus = 0; ///< non-zero: every shared streams request gets this HTTP status
    /// Non-zero: every request to the shared database gets this HTTP status
    /// (service-unavailable mode; zones/list of the private database still works).
    int sharedDatabaseStatus = 0;

    QMap<QString, Zone> zones;
    QString indexingState = u"FINISHED"_s;
    int changesPageSize = 50;
    int albumPageSize = 1000;
    bool sendRelationsWithAlbumQuery = false;
    /// Added to the All Photos count (a stale count, as indexes can lag).
    int allCountSkew = 0;
    /// All Photos pages: startRank -> answer delay in ms (SignedInSession's transport).
    QHash<int, int> pageDelayMs;
    /// All Photos pages: startRank -> at most this many items (a short page).
    QHash<int, int> shortPages;
    /// No change token anywhere (zones/list, CheckIndexingState, queries).
    bool withholdTokens = false;

    int delayFor(const HttpRequest &r) const
    {
        if (pageDelayMs.isEmpty() || !r.url.path().endsWith("/records/query"_L1)) {
            return 0;
        }
        const QJsonObject q = QJsonDocument::fromJson(r.body).object().value("query"_L1).toObject();
        if (q.value("recordType"_L1).toString() != "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_L1) {
            return 0;
        }
        for (const QJsonValue &f : q.value("filterBy"_L1).toArray()) {
            if (f.toObject().value("fieldName"_L1).toString() == "startRank"_L1) {
                return pageDelayMs.value(f.toObject().value("fieldValue"_L1).toObject().value("value"_L1).toInt(), 0);
            }
        }
        return 0;
    }
    QStringList failures;
    QList<HttpRequest> requests;
    /// Scripted answers consumed before the model (path suffix -> responses).
    std::deque<QPair<QString, HttpResponse>> scripted;
    /// Called before each model answer; return a response to override it.
    std::function<std::optional<HttpResponse>(const HttpRequest &)> interceptor;

    PhotosServer()
    {
        zone(u"PrimarySync"_s);
    }

    Zone &zone(const QString &name = u"PrimarySync"_s)
    {
        if (!zones.contains(name)) {
            Zone z;
            z.name = name;
            zones.insert(name, z);
        }
        return zones[name];
    }

    void addPhoto(const PhotoSpec &spec, bool logIt = true)
    {
        Zone &z = zone(spec.zone);
        z.photos.append(spec);
        if (logIt) {
            z.log.append({z.seq++, masterRecord(spec)});
            z.log.append({z.seq++, assetRecord(spec)});
        }
    }

    void updatePhoto(const PhotoSpec &spec, const QString &changeTag = u"at2"_s)
    {
        Zone &z = zone(spec.zone);
        for (auto &p : z.photos) {
            if (p.asset == spec.asset) {
                p = spec;
            }
        }
        z.assetOverrides.insert(spec.asset, assetRecord(spec, changeTag));
        z.log.append({z.seq++, assetRecord(spec, changeTag)});
    }

    void removePhoto(const QString &asset, const QString &zoneName = u"PrimarySync"_s)
    {
        Zone &z = zone(zoneName);
        QString master;
        for (qsizetype i = 0; i < z.photos.size(); ++i) {
            if (z.photos[i].asset == asset) {
                master = z.photos[i].masterName();
                z.photos.removeAt(i);
                break;
            }
        }
        z.log.append({z.seq++, QJsonObject{{u"recordName"_s, asset}, {u"deleted"_s, true}}});
        if (!master.isEmpty()) {
            z.log.append({z.seq++, QJsonObject{{u"recordName"_s, master}, {u"deleted"_s, true}}});
        }
    }

    void addAlbum(const QJsonObject &album, const QString &zoneName = u"PrimarySync"_s, bool logIt = false)
    {
        Zone &z = zone(zoneName);
        z.albums.append(album);
        if (logIt) {
            z.log.append({z.seq++, album});
        }
    }

    void addRelation(const QString &asset, const QString &album, qint64 position, const QString &zoneName = u"PrimarySync"_s, bool logIt = false)
    {
        Zone &z = zone(zoneName);
        z.relations.append(relationRecord(asset, album, position));
        if (logIt) {
            z.log.append({z.seq++, relationRecord(asset, album, position)});
        }
    }

    QString token(const Zone &z) const
    {
        if (withholdTokens) {
            return {};
        }
        return u"TOKEN-"_s + z.name + u'-' + QString::number(z.seq);
    }

    std::optional<HttpResponse> takeScripted(const HttpRequest &r)
    {
        for (auto it = scripted.begin(); it != scripted.end(); ++it) {
            if (r.url.path().endsWith(it->first)) {
                HttpResponse resp = it->second;
                scripted.erase(it);
                return resp;
            }
        }
        return std::nullopt;
    }

    QList<PhotoSpec> listFor(const Zone &z, const QString &recordType, const QJsonArray &filters) const
    {
        QString parent;
        QString smart;
        for (const QJsonValue &f : filters) {
            const QJsonObject fo = f.toObject();
            if (fo.value("fieldName"_L1).toString() == "parentId"_L1) {
                parent = fo.value("fieldValue"_L1).toObject().value("value"_L1).toString();
            }
            if (fo.value("fieldName"_L1).toString() == "smartAlbum"_L1) {
                smart = fo.value("fieldValue"_L1).toObject().value("value"_L1).toString();
            }
        }
        QList<PhotoSpec> out;
        if (recordType == "CPLContainerRelationLiveByAssetDate"_L1) {
            QSet<QString> members;
            for (const auto &rel : z.relations) {
                const QJsonObject f = rel.value("fields"_L1).toObject();
                if (f.value("containerId"_L1).toObject().value("value"_L1).toString() == parent) {
                    members.insert(f.value("itemId"_L1).toObject().value("value"_L1).toString());
                }
            }
            for (const auto &p : z.photos) {
                if (members.contains(p.asset) && !p.deleted) {
                    out.append(p);
                }
            }
        } else {
            for (const auto &p : z.photos) {
                if (recordType == "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_L1 && !p.hidden && !p.deleted) {
                    out.append(p);
                } else if (recordType == "CPLAssetAndMasterHiddenByAssetDate"_L1 && p.hidden && !p.deleted) {
                    out.append(p);
                } else if (recordType == "CPLAssetAndMasterDeletedByExpungedDate"_L1 && p.deleted) {
                    out.append(p);
                } else if (recordType == "CPLAssetAndMasterInSmartAlbumByAssetDate"_L1 && smart == "FAVORITE"_L1 && p.favorite && !p.deleted) {
                    out.append(p);
                }
            }
        }
        // As on the real service (a live run, 2026-12): rank 0 is the NEWEST item.
        std::stable_sort(out.begin(), out.end(), [](const PhotoSpec &a, const PhotoSpec &b) {
            return a.assetDateMs > b.assetDateMs;
        });
        return out;
    }

    QJsonObject assetJson(const Zone &z, const PhotoSpec &p) const
    {
        return z.assetOverrides.value(p.asset, assetRecord(p));
    }

    HttpResponse handlePhotos(const HttpRequest &r)
    {
        requests.append(r);
        if (auto s = takeScripted(r)) {
            return *s;
        }
        if (interceptor) {
            if (auto resp = interceptor(r)) {
                return *resp;
            }
        }
        const QString path = r.url.path();
        const bool sharedDb = path.contains("/production/shared/"_L1);
        if (sharedDb && sharedDatabaseStatus != 0) {
            return jsonResponse(sharedDatabaseStatus, QJsonObject{{u"serverErrorCode"_s, u"SERVICE_UNAVAILABLE"_s}, {u"reason"_s, u"unavailable"_s}});
        }
        const QJsonObject body = QJsonDocument::fromJson(r.body).object();
        if (r.header("Content-Type") != "text/plain") {
            failures << u"content type on "_s + path;
        }
        const QUrlQuery q(r.url);
        if (q.queryItemValue(u"remapEnums"_s) != "true"_L1 || q.queryItemValue(u"getCurrentSyncToken"_s) != "true"_L1) {
            failures << u"missing remapEnums/getCurrentSyncToken on "_s + path;
        }
        const QString zoneName = body.value("zoneID"_L1).toObject().value("zoneName"_L1).toString();

        if (path.endsWith("/zones/list"_L1)) {
            QJsonArray arr;
            for (const Zone &z : std::as_const(zones)) {
                if (z.shared != sharedDb) {
                    continue;
                }
                arr.append(QJsonObject{{u"zoneID"_s,
                                        QJsonObject{{u"zoneName"_s, z.name},
                                                    {u"ownerRecordName"_s, u"_owner123"_s},
                                                    {u"zoneType"_s, u"REGULAR_CUSTOM_ZONE"_s}}},
                                       {u"syncToken"_s, token(z)},
                                       {u"deleted"_s, false}});
            }
            return jsonResponse(200, QJsonObject{{u"zones"_s, arr}, {u"moreComing"_s, false}, {u"syncToken"_s, u"DBTOKEN"_s}});
        }
        if (!zones.contains(zoneName) && !path.endsWith("/changes/zone"_L1) && !path.endsWith("/batch"_L1)) {
            return jsonResponse(404, QJsonObject{{u"serverErrorCode"_s, u"ZONE_NOT_FOUND"_s}, {u"reason"_s, u"zone not found"_s}});
        }
        if (path.endsWith("/records/query"_L1)) {
            const Zone &z = zones[zoneName];
            const QJsonObject query = body.value("query"_L1).toObject();
            const QString type = query.value("recordType"_L1).toString();
            if (type == "CheckIndexingState"_L1) {
                return jsonResponse(200,
                                    QJsonObject{{u"records"_s,
                                                 QJsonArray{QJsonObject{{u"recordName"_s, u"_ac333066"_s},
                                                                        {u"recordType"_s, u"CheckIndexingState"_s},
                                                                        {u"fields"_s,
                                                                         QJsonObject{{u"progress"_s, intField(100)}, {u"state"_s, str(indexingState)}}}}}},
                                                {u"syncToken"_s, token(z)}});
            }
            const bool sharedAlbum = zoneName.startsWith("SharedCollection-"_L1);
            if (sharedAlbum && type != "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_L1) {
                // pyicloud tests/test_photos_shared_album_add.py:213-221: a shared album zone
                // has no album records to query, which answers 400; it offers only All Photos.
                failures << u"query "_s + type + u" on a shared album zone"_s;
                return jsonResponse(400, QJsonObject{{u"serverErrorCode"_s, u"BAD_REQUEST"_s}, {u"reason"_s, u"unsupported query"_s}});
            }
            if (type == "CPLAlbumByPositionLive"_L1) {
                QString parent;
                for (const QJsonValue &f : query.value("filterBy"_L1).toArray()) {
                    parent = f.toObject().value("fieldValue"_L1).toObject().value("value"_L1).toString();
                }
                QList<QJsonObject> matching;
                for (const auto &a : z.albums) {
                    const QString p = a.value("fields"_L1).toObject().value("parentId"_L1).toObject().value("value"_L1).toString();
                    if (p == parent || (parent.isEmpty() && p.isEmpty())) {
                        matching.append(a);
                    }
                }
                if (parent.isEmpty()) {
                    matching.prepend(albumRecord(u"----Root-Folder----"_s, {}, 3, {}, 0));
                }
                const int start = body.value("continuationMarker"_L1).toString().toInt();
                QJsonArray recs;
                for (int i = start; i < matching.size() && i < start + albumPageSize; ++i) {
                    recs.append(matching[i]);
                }
                QJsonObject resp{{u"records"_s, recs}, {u"syncToken"_s, token(z)}};
                if (start + albumPageSize < matching.size()) {
                    resp.insert(u"continuationMarker"_s, QString::number(start + albumPageSize));
                }
                return jsonResponse(200, resp);
            }
            const QJsonArray filters = query.value("filterBy"_L1).toArray();
            int startRank = -1;
            bool ascending = false;
            bool descending = false;
            for (const QJsonValue &f : filters) {
                const QJsonObject fo = f.toObject();
                if (fo.value("fieldName"_L1).toString() == "startRank"_L1) {
                    startRank = fo.value("fieldValue"_L1).toObject().value("value"_L1).toInt();
                }
                if (fo.value("fieldName"_L1).toString() == "direction"_L1) {
                    ascending = fo.value("fieldValue"_L1).toObject().value("value"_L1).toString() == "ASCENDING"_L1;
                    descending = fo.value("fieldValue"_L1).toObject().value("value"_L1).toString() == "DESCENDING"_L1;
                }
            }
            if (startRank < 0 || (!ascending && !descending)) {
                failures << u"list query without startRank/direction"_s;
            }
            if (descending && type != "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_L1) {
                failures << u"DESCENDING on "_s + type + u" (only All Photos pages newest first in the reference)"_s;
            }
            const int limit = body.value("resultsLimit"_L1).toInt();
            if (limit <= 0 || !body.value("desiredKeys"_L1).isArray()) {
                failures << u"list query without resultsLimit/desiredKeys"_s;
            }
            const QList<PhotoSpec> list = listFor(z, type, filters);
            QJsonArray masters;
            QJsonArray assets;
            QJsonArray relations;
            if (descending) {
                // Rank 0 is the newest; a DESCENDING page at rank r holds r, r-1, ...: from
                // older to newer (a page at count-1 starts with the OLDEST item, as seen live).
                for (int i = qMin(startRank, int(list.size()) - 1); i >= 0 && i > startRank - limit / 2; --i) {
                    masters.append(masterRecord(list[i]));
                    assets.append(assetJson(z, list[i]));
                }
                QJsonArray recs = masters;
                for (const auto &a : assets) {
                    recs.append(a);
                }
                return jsonResponse(200, QJsonObject{{u"records"_s, recs}, {u"syncToken"_s, token(z)}});
            }
            int items = limit / 2;
            if (type == "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_L1 && shortPages.contains(startRank)) {
                items = qMin(items, shortPages.value(startRank));
            }
            for (int i = startRank; i >= 0 && i < list.size() && i < startRank + items; ++i) {
                masters.append(masterRecord(list[i]));
                assets.append(assetJson(z, list[i]));
                if (sendRelationsWithAlbumQuery && type == "CPLContainerRelationLiveByAssetDate"_L1) {
                    for (const auto &rel : z.relations) {
                        if (rel.value("fields"_L1).toObject().value("itemId"_L1).toObject().value("value"_L1).toString() == list[i].asset) {
                            relations.append(rel);
                        }
                    }
                }
            }
            QJsonArray recs = masters;
            for (const auto &a : assets) {
                recs.append(a);
            }
            for (const auto &a : relations) {
                recs.append(a);
            }
            QJsonObject resp{{u"records"_s, recs}, {u"syncToken"_s, token(z)}};
            if (startRank + limit / 2 < list.size()) {
                resp.insert(u"continuationMarker"_s, QString(u"CONT-"_s + QString::number(startRank + limit / 2)));
            }
            return jsonResponse(200, resp);
        }
        if (path.endsWith("/internal/records/query/batch"_L1)) {
            QJsonArray out;
            for (const QJsonValue &b : body.value("batch"_L1).toArray()) {
                const QJsonObject bo = b.toObject();
                const Zone &z = zones[bo.value("zoneID"_L1).toObject().value("zoneName"_L1).toString()];
                const QString id =
                    bo.value("query"_L1).toObject().value("filterBy"_L1).toObject().value("fieldValue"_L1).toObject().value("value"_L1).toArray().first().toString();
                qint64 count = 0;
                if (id == "CPLAssetByAssetDateWithoutHiddenOrDeleted"_L1) {
                    count = listFor(z, u"CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"_s, {}).size() + allCountSkew;
                } else if (id == "CPLAssetHiddenByAssetDate"_L1) {
                    count = listFor(z, u"CPLAssetAndMasterHiddenByAssetDate"_s, {}).size();
                } else if (id == "CPLAssetDeletedByExpungedDate"_L1) {
                    count = listFor(z, u"CPLAssetAndMasterDeletedByExpungedDate"_s, {}).size();
                } else if (id.startsWith("CPLContainerRelationNotDeletedByAssetDate:"_L1)) {
                    const QJsonArray filter{QJsonObject{{u"fieldName"_s, u"parentId"_s},
                                                        {u"fieldValue"_s, QJsonObject{{u"value"_s, id.section(u':', 1)}}}}};
                    count = listFor(z, u"CPLContainerRelationLiveByAssetDate"_s, filter).size();
                }
                out.append(QJsonObject{{u"records"_s,
                                        QJsonArray{QJsonObject{{u"recordName"_s, id},
                                                               {u"recordType"_s, u"IndexCountResult"_s},
                                                               {u"fields"_s, QJsonObject{{u"itemCount"_s, intField(count)}}}}}},
                                       {u"syncToken"_s, token(z)}});
            }
            return jsonResponse(200, QJsonObject{{u"batch"_s, out}});
        }
        if (path.endsWith("/changes/zone"_L1)) {
            const QJsonObject zr = body.value("zones"_L1).toArray().first().toObject();
            const QString zn = zr.value("zoneID"_L1).toObject().value("zoneName"_L1).toString();
            if (!zones.contains(zn)) {
                return jsonResponse(200, QJsonObject{{u"zones"_s, QJsonArray{QJsonObject{{u"zoneID"_s, QJsonObject{{u"zoneName"_s, zn}}},
                                                                                         {u"serverErrorCode"_s, u"ZONE_NOT_FOUND"_s}}}}});
            }
            const Zone &z = zones[zn];
            const QString tok = zr.value("syncToken"_L1).toString();
            int from = 0;
            if (!tok.isEmpty()) {
                from = tok.section(u'-', -1).toInt();
                if (!tok.startsWith(u"TOKEN-"_s + zn + u'-') || from < z.expiredBelow) {
                    return jsonResponse(200,
                                        QJsonObject{{u"zones"_s,
                                                     QJsonArray{QJsonObject{{u"zoneID"_s, QJsonObject{{u"zoneName"_s, zn}}},
                                                                            {u"serverErrorCode"_s, u"CHANGE_TOKEN_EXPIRED"_s},
                                                                            {u"reason"_s, u"sync token expired"_s}}}}});
                }
            }
            QJsonArray recs;
            int last = from;
            bool more = false;
            for (const auto &e : z.log) {
                if (e.first < from) {
                    continue;
                }
                if (recs.size() >= changesPageSize) {
                    more = true;
                    break;
                }
                recs.append(e.second);
                last = e.first + 1;
            }
            const QString next = u"TOKEN-"_s + zn + u'-' + QString::number(more ? last : z.seq);
            return jsonResponse(200,
                                QJsonObject{{u"zones"_s,
                                             QJsonArray{QJsonObject{{u"zoneID"_s, QJsonObject{{u"zoneName"_s, zn}, {u"ownerRecordName"_s, u"_owner123"_s}}},
                                                                    {u"syncToken"_s, next},
                                                                    {u"moreComing"_s, more},
                                                                    {u"records"_s, recs}}}}});
        }
        if (path.endsWith("/records/lookup"_L1)) {
            const Zone &z = zones[zoneName];
            QJsonArray recs;
            for (const QJsonValue &v : body.value("records"_L1).toArray()) {
                const QString name = v.toObject().value("recordName"_L1).toString();
                bool found = false;
                if (name == "cloudkit.zoneshare"_L1 && z.shareRecord && zoneName.startsWith("SharedCollection-"_L1)) {
                    QJsonObject fields;
                    if (!z.shareTitle.isEmpty()) {
                        fields.insert(u"cloudkit.title"_s, str(z.shareTitle));
                    }
                    recs.append(QJsonObject{{u"recordName"_s, name}, {u"recordType"_s, u"cloudkit.share"_s}, {u"fields"_s, fields}, {u"recordChangeTag"_s, u"sh1"_s}});
                    continue;
                }
                if (hiddenUploads.value(name) > 0) {
                    --hiddenUploads[name]; // not indexed yet
                    recs.append(QJsonObject{{u"recordName"_s, name}, {u"reason"_s, u"Record not found"_s}, {u"serverErrorCode"_s, u"NOT_FOUND"_s}});
                    continue;
                }
                for (const auto &a : z.albums) {
                    if (a.value("recordName"_L1).toString() == name) {
                        recs.append(a);
                        found = true;
                    }
                }
                for (const auto &rel : z.relations) {
                    if (!found && rel.value("recordName"_L1).toString() == name) {
                        recs.append(rel);
                        found = true;
                    }
                }
                for (const auto &p : z.photos) {
                    if (found) {
                        break;
                    }
                    if (p.asset == name) {
                        recs.append(assetJson(z, p));
                        found = true;
                        break;
                    }
                    if (p.masterName() == name) {
                        recs.append(masterRecord(p));
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    recs.append(QJsonObject{{u"recordName"_s, name}, {u"reason"_s, u"Record not found"_s}, {u"serverErrorCode"_s, u"NOT_FOUND"_s}});
                }
            }
            return jsonResponse(200, QJsonObject{{u"records"_s, recs}});
        }
        if (path.endsWith("/records/modify"_L1)) {
            return handleModify(body, zoneName);
        }
        failures << u"unexpected photos request "_s + path;
        return emptyResponse(404);
    }

    // --- legacy shared streams (p42-sharedstreams.icloud.com) ----------------
    //
    // Shapes from pyicloud services/photos/shared_streams.py and its tests
    // (hand-written there): webgetalbumslist -> {"albums": [...]}, webgetassetcount
    // -> {"albumassetcount": N}, webgetassets -> CloudKit-style records.

    /// An album's "albumlocation". As seen live: not the dsid but an opaque
    /// per-account id in the path (<host>/<id>/sharedstreams/).
    static QString streamsBase(const QString &dsid)
    {
        Q_UNUSED(dsid)
        return u"https://p42-sharedstreams.icloud.com:443/"_s + streamLocationId() + u"/sharedstreams/"_s;
    }
    static QString streamLocationId()
    {
        return u"B8xJNHZ-opaque-Location-Id9"_s;
    }

    /// A record as the shared streams service sends it (shape of a live
    /// webgetassets answer, 2026-12): every CloudKit record key present, unset
    /// ones null (also "serverErrorCode"); NUMBER_INT64 field types; resource
    /// tokens with size 0 and the size in <prefix>FileSize; assets without
    /// assetDate (the master's originalCreationDate is the capture date); no
    /// itemType on the master (resOriginalFileType says it, public.jpeg for photos).
    static QJsonObject streamRecord(QJsonObject r, const PhotoSpec &spec)
    {
        QJsonObject f = r.value("fields"_L1).toObject();
        QJsonObject out;
        for (auto it = f.begin(); it != f.end(); ++it) {
            QJsonObject field = it.value().toObject();
            if (field.value("type"_L1).toString() == "INT64"_L1) {
                field.insert(u"type"_s, u"NUMBER_INT64"_s);
            }
            if (field.value("type"_L1).toString() == "ENCRYPTED_BYTES"_L1) {
                field.insert(u"type"_s, u"BYTES"_s);
            }
            field.insert(u"appliedCryptoFeatures"_s, QJsonValue::Null);
            field.insert(u"isEncrypted"_s, QJsonValue::Null);
            if (field.value("type"_L1).toString() == "ASSETID"_L1) {
                QJsonObject token = field.value("value"_L1).toObject();
                const QString prefix = it.key().chopped(3);
                out.insert(prefix + u"FileSize"_s, QJsonObject{{u"type"_s, u"NUMBER_INT64"_s}, {u"value"_s, token.value("size"_L1)}});
                token.insert(u"size"_s, 0);
                token.insert(u"wrappingKey"_s, QJsonValue::Null);
                field.insert(u"value"_s, token);
            }
            out.insert(it.key(), field);
        }
        const bool master = r.value("recordType"_L1).toString() == "CPLMaster"_L1;
        if (master) {
            out.remove(u"itemType"_s);
            out.remove(u"originalOrientation"_s);
            // The "original" a stream offers is a JPEG copy, even of a HEIC photo.
            if (out.contains(u"resOriginalFileType"_s) && spec.kind != PhotoSpec::Video) {
                out.insert(u"resOriginalFileType"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, u"public.jpeg"_s}});
            }
            out.insert(u"originalCreationDate"_s, QJsonObject{{u"type"_s, u"TIMESTAMP"_s}, {u"value"_s, double(spec.assetDateMs)}});
            out.insert(u"resourceState"_s, QJsonObject{{u"type"_s, u"NUMBER_INT64"_s}, {u"value"_s, 101}});
        } else {
            for (const QString &k : {u"assetDate"_s, u"orientation"_s, u"assetSubtype"_s, u"assetSubtypeV2"_s, u"assetHDRType"_s, u"timeZoneOffset"_s, u"isHidden"_s,
                                     u"isFavorite"_s, u"duration"_s, u"burstFlags"_s, u"customRenderedValue"_s, u"vidComplDurScale"_s, u"vidComplVisibilityState"_s}) {
                out.remove(k);
            }
            out.insert(u"assetPosition"_s, QJsonObject{{u"type"_s, u"NUMBER_INT64"_s}, {u"value"_s, 1798518924588.0}});
            out.insert(u"batchGroupId"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, u"BATCH-1"_s}});
            out.insert(u"contributedBy"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, u"contributor"_s}});
        }
        r.insert(u"fields"_s, out);
        for (const QString &k : {u"serverErrorCode"_s, u"reason"_s, u"retryAfter"_s, u"share"_s, u"zoneID"_s, u"owner"_s, u"parent"_s}) {
            r.insert(k, QJsonValue::Null);
        }
        r.insert(u"chainingKeyList"_s, QJsonArray{});
        r.insert(u"modified"_s, QJsonObject{{u"deviceID"_s, QJsonValue::Null}, {u"timestamp"_s, 978307200000.0}, {u"userRecordName"_s, QJsonValue::Null}});
        return r;
    }

    HttpResponse handleSharedStreams(const HttpRequest &r, const QString &dsid)
    {
        requests.append(r);
        if (auto s = takeScripted(r)) {
            return *s;
        }
        if (sharedStreamsStatus != 0) {
            return jsonResponse(sharedStreamsStatus, QJsonObject{{u"error"_s, u"unavailable"_s}});
        }
        if (r.method != "POST" || r.header("Content-Type") != "text/plain") {
            failures << u"shared streams request not a text POST"_s;
        }
        const QString path = r.url.path();
        const QString prefix = u"/"_s + dsid + u"/sharedstreams/"_s;
        const QString albumPrefix = u"/"_s + streamLocationId() + u"/sharedstreams/"_s;
        if (!path.startsWith(prefix) && !path.startsWith(albumPrefix)) {
            failures << u"shared streams path "_s + path;
            return emptyResponse(404);
        }
        const QString endpoint = path.mid(path.startsWith(prefix) ? prefix.size() : albumPrefix.size());
        if (endpoint != "webgetalbumslist"_L1 && path.startsWith(prefix)) {
            failures << u"album endpoint not under the album location: "_s + endpoint;
        }
        const QJsonObject body = QJsonDocument::fromJson(r.body).object();
        if (endpoint == "webgetalbumslist"_L1) {
            QJsonArray albums;
            for (const StreamAlbum &a : std::as_const(streams)) {
                QJsonObject o{{u"attributes"_s,
                               QJsonObject{{u"name"_s, a.name}, {u"creationDate"_s, u"1609459200000"_s}, {u"allowcontributions"_s, true}, {u"ispublic"_s, false}}},
                              {u"albumlocation"_s, streamsBase(dsid)},
                              {u"albumctag"_s, a.ctag},
                              {u"albumguid"_s, a.guid},
                              {u"ownerdsid"_s, a.owner},
                              {u"sharingtype"_s, u"subscribed"_s},
                              {u"iswebuploadsupported"_s, true}};
                for (const QString &k : std::as_const(sharedStreamExtraKeys)) {
                    o.insert(k, u"x"_s);
                }
                albums.append(o);
            }
            albums.append(QJsonObject{{u"attributes"_s, QJsonObject{{u"name"_s, u"broken"_s}}}}); // malformed: no guid
            return jsonResponse(200, QJsonObject{{u"albums"_s, albums}});
        }
        const QString guid = body.value("albumguid"_L1).toString();
        const StreamAlbum *album = nullptr;
        for (const StreamAlbum &a : std::as_const(streams)) {
            if (a.guid == guid) {
                album = &a;
            }
        }
        if (!album) {
            return jsonResponse(404, QJsonObject{{u"error"_s, u"no such album"_s}});
        }
        if (endpoint == "webgetassetcount"_L1) {
            return jsonResponse(200, QJsonObject{{u"albumassetcount"_s, double(album->photos.size())}});
        }
        if (endpoint == "webgetassets"_L1) {
            const int offset = body.value("offset"_L1).toString().toInt();
            const int limit = body.value("limit"_L1).toString().toInt(); // offset + count (shared_streams.py:178)
            if (body.value("albumctag"_L1).toString() != album->ctag) {
                failures << u"webgetassets with a stale ctag"_s;
            }
            QJsonArray recs;
            for (int i = offset; i < limit && i < album->photos.size(); ++i) {
                recs.append(streamRecord(masterRecord(album->photos[i]), album->photos[i]));
                recs.append(streamRecord(assetRecord(album->photos[i]), album->photos[i]));
            }
            return jsonResponse(200, QJsonObject{{u"records"_s, recs}});
        }
        failures << u"unexpected shared streams endpoint "_s + endpoint;
        return emptyResponse(404);
    }

    // --- writes: records/modify --------------------------------------------
    //
    // Semantics as the CloudKit Web Services reference describes them and the
    // pyicloud browser captures show: an update must carry the record's current
    // recordChangeTag (else CONFLICT), a create of an existing record is a
    // CONFLICT, an atomic batch with a failed record applies nothing and marks
    // the other records ATOMIC_ERROR. Written records come back with a new
    // recordChangeTag and a "modified" timestamp.

    qint64 clockMs = 1700000000000; ///< modified.timestamp of the next write (advances by 1000)
    int tagCounter = 100;
    int albumCounter = 0;
    /// forceDelete of a relation that does not exist: NOT_FOUND instead of a tombstone.
    bool forceDeleteMissingIsNotFound = false;
    /// Reject one operation with this record error (return nullopt to let it through).
    std::function<std::optional<QJsonObject>(const QJsonObject &operation)> modifyFault;
    /// Called before a modify request is answered (e.g. to change a record as another device would).
    std::function<void()> beforeModify;
    QList<QJsonObject> modifyBodies;

    static QJsonObject recordError(const QString &name, const QString &code, const QString &reason)
    {
        return QJsonObject{{u"recordName"_s, name}, {u"serverErrorCode"_s, code}, {u"reason"_s, reason}};
    }

    QJsonObject stamped(QJsonObject record, const QString &tag, qint64 when) const
    {
        record.insert(u"recordChangeTag"_s, tag);
        record.insert(u"modified"_s, QJsonObject{{u"timestamp"_s, double(when)}, {u"userRecordName"_s, u"_owner123"_s}, {u"deviceID"_s, u"2"_s}});
        return record;
    }

    /// Another device changes an asset's favorite flag (new tag, logged for changes/zone).
    void deviceSetsFavorite(const QString &asset, bool favorite, const QString &zoneName = u"PrimarySync"_s)
    {
        Zone &z = zone(zoneName);
        for (auto &p : z.photos) {
            if (p.asset == asset) {
                p.favorite = favorite;
                const QJsonObject rec = stamped(assetRecord(p), u"at"_s + QString::number(++tagCounter), clockMs += 1000);
                z.assetOverrides.insert(asset, rec);
                z.log.append({z.seq++, rec});
            }
        }
    }

    QString assetTag(const QString &asset, const QString &zoneName = u"PrimarySync"_s) const
    {
        const Zone &z = zones[zoneName];
        for (const auto &p : z.photos) {
            if (p.asset == asset) {
                return assetJson(z, p).value("recordChangeTag"_L1).toString();
            }
        }
        return {};
    }

    bool isFavorite(const QString &asset, const QString &zoneName = u"PrimarySync"_s) const
    {
        for (const auto &p : zones[zoneName].photos) {
            if (p.asset == asset) {
                return p.favorite;
            }
        }
        return false;
    }

    std::optional<QJsonObject> albumJson(const QString &name, const QString &zoneName = u"PrimarySync"_s) const
    {
        for (const auto &a : zones[zoneName].albums) {
            if (a.value("recordName"_L1).toString() == name) {
                return a;
            }
        }
        return std::nullopt;
    }

    bool hasRelation(const QString &asset, const QString &album, const QString &zoneName = u"PrimarySync"_s) const
    {
        for (const auto &r : zones[zoneName].relations) {
            if (r.value("recordName"_L1).toString() == asset + u"-IN-"_s + album) {
                return true;
            }
        }
        return false;
    }

    HttpResponse handleModify(const QJsonObject &body, const QString &zoneName)
    {
        modifyBodies.append(body);
        if (beforeModify) {
            beforeModify();
        }
        Zone &z = zones[zoneName];
        if (!body.value("atomic"_L1).isBool()) {
            failures << u"records/modify without atomic"_s;
        }
        const bool atomic = body.value("atomic"_L1).toBool();
        struct Planned {
            QJsonObject answer;
            std::function<void()> apply;
            bool failed = false;
        };
        QList<Planned> plan;
        for (const QJsonValue &v : body.value("operations"_L1).toArray()) {
            const QJsonObject op = v.toObject();
            const QString type = op.value("operationType"_L1).toString();
            const QJsonObject rec = op.value("record"_L1).toObject();
            const QString name = rec.value("recordName"_L1).toString();
            const QString recordType = rec.value("recordType"_L1).toString();
            const QJsonObject fields = rec.value("fields"_L1).toObject();
            const QString tag = rec.value("recordChangeTag"_L1).toString();
            for (auto it = fields.begin(); it != fields.end(); ++it) {
                if (it.value().toObject().contains("type"_L1)) {
                    failures << u"typed field in a modify request (the browser sends {value} only): "_s + it.key();
                }
            }
            if (modifyFault) {
                if (auto e = modifyFault(op)) {
                    plan.append({*e, {}, true});
                    continue;
                }
            }
            const QString newTag = u"t"_s + QString::number(++tagCounter);
            const qint64 when = (clockMs += 1000);
            if (type == "update"_L1 && recordType == "CPLAsset"_L1) {
                int idx = -1;
                for (int i = 0; i < z.photos.size(); ++i) {
                    if (z.photos[i].asset == name) {
                        idx = i;
                    }
                }
                if (idx < 0) {
                    plan.append({recordError(name, u"NOT_FOUND"_s, u"Record not found"_s), {}, true});
                    continue;
                }
                if (tag != assetJson(z, z.photos[idx]).value("recordChangeTag"_L1).toString()) {
                    plan.append({recordError(name, u"CONFLICT"_s, u"record changed"_s), {}, true});
                    continue;
                }
                if (fields.keys() != QStringList{u"isFavorite"_s}) {
                    failures << u"unexpected CPLAsset fields: "_s + fields.keys().join(u',');
                }
                PhotoSpec spec = z.photos[idx];
                spec.favorite = fields.value("isFavorite"_L1).toObject().value("value"_L1).toInt() == 1;
                const QJsonObject saved = stamped(assetRecord(spec, newTag), newTag, when);
                plan.append({saved, [&z, idx, spec, saved, name]() {
                                 z.photos[idx] = spec;
                                 z.assetOverrides.insert(name, saved);
                                 z.log.append({z.seq++, saved});
                             }});
                continue;
            }
            if (recordType == "CPLAlbum"_L1 && (type == "update"_L1 || type == "create"_L1)) {
                int idx = -1;
                for (int i = 0; i < z.albums.size(); ++i) {
                    if (z.albums[i].value("recordName"_L1).toString() == name) {
                        idx = i;
                    }
                }
                QJsonObject album;
                QString recordName = name;
                if (type == "create"_L1) {
                    if (!name.isEmpty()) {
                        failures << u"album create with a client record name (the browser lets the server pick)"_s;
                    }
                    recordName = u"ALBUM-NEW-"_s + QString::number(++albumCounter);
                    album = QJsonObject{{u"recordName"_s, recordName}, {u"recordType"_s, u"CPLAlbum"_s}, {u"fields"_s, QJsonObject{}}};
                    for (const QString &k : {u"albumNameEnc"_s, u"albumType"_s, u"isDeleted"_s, u"isExpunged"_s, u"position"_s, u"sortAscending"_s, u"sortType"_s}) {
                        if (!fields.contains(k)) {
                            failures << u"album create without "_s + k;
                        }
                    }
                } else {
                    if (idx < 0) {
                        plan.append({recordError(name, u"NOT_FOUND"_s, u"Record not found"_s), {}, true});
                        continue;
                    }
                    album = z.albums[idx];
                    if (tag != album.value("recordChangeTag"_L1).toString()) {
                        plan.append({recordError(name, u"CONFLICT"_s, u"record changed"_s), {}, true});
                        continue;
                    }
                }
                QJsonObject f = album.value("fields"_L1).toObject();
                for (auto it = fields.begin(); it != fields.end(); ++it) {
                    const QJsonValue value = it.value().toObject().value("value"_L1);
                    if (it.key() == "albumNameEnc"_L1) {
                        f.insert(it.key(), typed(value, u"ENCRYPTED_BYTES"_s));
                    } else if (it.key() == "userModificationDate"_L1) {
                        f.insert(it.key(), typed(value, u"TIMESTAMP"_s));
                    } else {
                        f.insert(it.key(), typed(value, u"INT64"_s));
                    }
                }
                album.insert(u"fields"_s, f);
                const QJsonObject saved = stamped(album, newTag, when);
                plan.append({saved, [&z, idx, saved]() {
                                 if (idx < 0) {
                                     z.albums.append(saved);
                                 } else {
                                     z.albums[idx] = saved;
                                 }
                                 z.log.append({z.seq++, saved});
                             }});
                continue;
            }
            if (type == "create"_L1 && recordType == "CPLContainerRelation"_L1) {
                const QString item = fields.value("itemId"_L1).toObject().value("value"_L1).toString();
                const QString container = fields.value("containerId"_L1).toObject().value("value"_L1).toString();
                if (name != item + u"-IN-"_s + container) {
                    failures << u"relation name is not <asset>-IN-<album>"_s;
                }
                if (hasRelation(item, container, zoneName)) {
                    plan.append({recordError(name, u"CONFLICT"_s, u"record to insert already exists"_s), {}, true});
                    continue;
                }
                const qint64 position = qint64(fields.value("position"_L1).toObject().value("value"_L1).toDouble());
                const QJsonObject saved = stamped(relationRecord(item, container, position), newTag, when);
                plan.append({saved, [&z, saved]() {
                                 z.relations.append(saved);
                                 z.log.append({z.seq++, saved});
                             }});
                continue;
            }
            if (type == "forceDelete"_L1) {
                int idx = -1;
                for (int i = 0; i < z.relations.size(); ++i) {
                    if (z.relations[i].value("recordName"_L1).toString() == name) {
                        idx = i;
                    }
                }
                if (idx < 0 && forceDeleteMissingIsNotFound) {
                    plan.append({recordError(name, u"NOT_FOUND"_s, u"Record not found"_s), {}, true});
                    continue;
                }
                const QJsonObject tomb{{u"recordName"_s, name}, {u"deleted"_s, true}};
                plan.append({tomb, [&z, name, tomb]() {
                                 for (int i = 0; i < z.relations.size(); ++i) {
                                     if (z.relations[i].value("recordName"_L1).toString() == name) {
                                         z.relations.removeAt(i);
                                         break;
                                     }
                                 }
                                 z.log.append({z.seq++, tomb});
                             }});
                continue;
            }
            failures << u"unexpected modify operation "_s + type + u' ' + recordType;
            plan.append({recordError(name, u"BAD_REQUEST"_s, u"unexpected"_s), {}, true});
        }
        bool anyFailed = false;
        for (const auto &p : plan) {
            anyFailed = anyFailed || p.failed;
        }
        QJsonArray records;
        for (const auto &p : plan) {
            if (p.failed) {
                records.append(p.answer);
            } else if (atomic && anyFailed) {
                records.append(recordError(p.answer.value("recordName"_L1).toString(), u"ATOMIC_ERROR"_s, u"atomic batch failed"_s));
            } else {
                p.apply();
                records.append(p.answer);
            }
        }
        return jsonResponse(200, QJsonObject{{u"records"_s, records}, {u"syncToken"_s, token(z)}});
    }

    // --- upload: photosupload (pyicloud tests/fixtures/photos_upload) -------

    struct Reservation {
        QString zone;
        qint64 size = 0;
    };
    QMap<QString, Reservation> reservations; ///< client uuid -> reservation
    struct Receipt {
        QString uuid;
        qint64 size = 0;
        QByteArray checksum;
    };
    QMap<QString, Receipt> receipts; ///< receipt token -> stored bytes
    QMap<QByteArray, QPair<QString, QString>> uploadedByChecksum; ///< content checksum -> (asset, master)
    int uploadCounter = 0;
    /// Lookups of a new upload's records answered NOT_FOUND before they are "indexed".
    int uploadIndexDelayLookups = 1;
    QMap<QString, int> hiddenUploads;
    /// putAsset response.status to answer instead (e.g. 503 retryable rejection).
    int putAssetStatus = 0;
    QList<HttpRequest> uploadRequests;

    HttpResponse handleUpload(const HttpRequest &r)
    {
        uploadRequests.append(r);
        requests.append(r);
        if (auto s = takeScripted(r)) {
            return *s;
        }
        const QString path = r.url.path();
        const QJsonDocument doc = QJsonDocument::fromJson(r.body);
        if (r.header("Content-Type") != "application/json") {
            failures << u"content type on "_s + path;
        }
        const QUrlQuery q(r.url);
        if (q.queryItemValue(u"dsid"_s).isEmpty() || q.queryItemValue(u"remapEnums"_s) != "true"_L1) {
            failures << u"missing dsid/remapEnums on "_s + path;
        }
        if (path == "/photosupload/createUploadUrl"_L1) {
            const QJsonObject body = doc.object();
            const QJsonObject assets = body.value("assets"_L1).toObject();
            QJsonObject urls;
            for (auto it = assets.begin(); it != assets.end(); ++it) {
                reservations.insert(it.key(), {body.value("zoneName"_L1).toString(), qint64(it.value().toDouble())});
                urls.insert(it.key(),
                            QString(u"https://cws.icloud-content.com:443/12345/singleFileUpload?tk=placeholder-token&c=com.apple.imports.fdb&z=PhotosUploadImport&uuid="_s
                                + it.key() + u"&e=1798745600"_s));
            }
            return jsonResponse(200, QJsonObject{{u"uploadUrls"_s, urls}});
        }
        if (path == "/photosupload/putAsset"_L1) {
            const QJsonObject body = doc.object();
            const QJsonArray files = body.value("files"_L1).toArray();
            if (files.size() != 1 || body.value("importGroup"_L1).toString().isEmpty() || body.value("localTimeZoneId"_L1).toString().isEmpty()) {
                failures << u"putAsset body shape"_s;
            }
            const QJsonObject file = files.first().toObject();
            const QJsonObject receipt = file.value("singleFileUploadRequest"_L1).toObject();
            const QString token = receipt.value("receipt"_L1).toString();
            if (!receipts.contains(token) || file.value("fileName"_L1).toString().isEmpty() || !file.value("lastModDate"_L1).isDouble()
                || !file.value("timeZoneOffset"_L1).isDouble()) {
                failures << u"putAsset without a known receipt / file fields"_s;
                return jsonResponse(400, QJsonObject{{u"error"_s, u"bad receipt"_s}});
            }
            const Receipt rc = receipts.value(token);
            QJsonArray answer;
            if (putAssetStatus >= 400) {
                answer.append(QJsonObject{{u"uploadJobId"_s, u"JOB#X"_s},
                                          {u"cplMaster"_s, u"UPM-X"_s},
                                          {u"cplAsset"_s, u"UP-X"_s},
                                          {u"response"_s, QJsonObject{{u"status"_s, putAssetStatus}, {u"isRetryable"_s, true}}}});
                HttpResponse resp;
                resp.status = 200;
                resp.headers = {{"Content-Type", "application/json"}};
                resp.body = QJsonDocument(answer).toJson(QJsonDocument::Compact);
                return resp;
            }
            if (uploadedByChecksum.contains(rc.checksum)) {
                const auto names = uploadedByChecksum.value(rc.checksum);
                answer.append(QJsonObject{{u"cplMaster"_s, names.second},
                                          {u"cplAsset"_s, names.first},
                                          {u"response"_s, QJsonObject{{u"status"_s, 409}, {u"errorMessage"_s, u"duplicate asset"_s}}}});
            } else {
                const int n = ++uploadCounter;
                PhotoSpec spec;
                spec.asset = u"UP-%1"_s.arg(n);
                spec.master = u"UPM-%1"_s.arg(n);
                spec.filename = file.value("fileName"_L1).toString();
                spec.assetDateMs = qint64(file.value("lastModDate"_L1).toDouble());
                spec.addedDateMs = clockMs;
                spec.originalSize = rc.size;
                spec.zone = body.value("zoneName"_L1).toString();
                addPhoto(spec);
                uploadedByChecksum.insert(rc.checksum, {spec.asset, spec.master});
                hiddenUploads.insert(spec.asset, uploadIndexDelayLookups);
                hiddenUploads.insert(spec.master, uploadIndexDelayLookups);
                answer.append(QJsonObject{{u"uploadJobId"_s, QString(spec.master + u"#"_s + spec.zone + u":"_s + spec.asset)},
                                          {u"cplMaster"_s, spec.master},
                                          {u"cplAsset"_s, spec.asset},
                                          {u"response"_s, QJsonObject{{u"status"_s, 200}, {u"isRetryable"_s, false}}}});
            }
            HttpResponse resp;
            resp.status = 200;
            resp.headers = {{"Content-Type", "application/json"}};
            resp.body = QJsonDocument(answer).toJson(QJsonDocument::Compact);
            return resp;
        }
        if (path == "/photosupload/uploadStatus"_L1) {
            QJsonObject out;
            for (const QJsonValue &v : doc.object().value("uploadJobIds"_L1).toArray()) {
                out.insert(v.toString(), v.toString().startsWith("UPM-"_L1) ? QJsonObject{{u"progress"_s, 95}} : QJsonObject{{u"errorCode"_s, 404}});
            }
            return jsonResponse(200, out);
        }
        failures << u"unexpected upload request "_s + path;
        return emptyResponse(404);
    }

    /// The content host: store bytes sent to a reserved URL and return its receipt body.
    HttpResponse receiveBytes(const QUrl &url, const QByteArray &bytes)
    {
        const QString uuid = QUrlQuery(url).queryItemValue(u"uuid"_s);
        if (url.scheme() != "https"_L1 || !reservations.contains(uuid)) {
            failures << u"bytes sent to an unreserved URL"_s;
            return emptyResponse(403);
        }
        if (reservations.value(uuid).size != bytes.size()) {
            failures << u"byte count differs from the reservation"_s;
        }
        const QByteArray checksum = QCryptographicHash::hash(bytes, QCryptographicHash::Sha1);
        const QString token = u"receipt-"_s + uuid;
        receipts.insert(token, {uuid, bytes.size(), checksum});
        return jsonResponse(200,
                            QJsonObject{{u"singleFile"_s,
                                         QJsonObject{{u"referenceChecksum"_s, QString::fromLatin1(checksum.toBase64())},
                                                     {u"size"_s, double(bytes.size())},
                                                     {u"fileChecksum"_s, QString::fromLatin1(checksum.toHex())},
                                                     {u"wrappingKey"_s, u"placeholderWrappingKey=="_s},
                                                     {u"receipt"_s, token}}}});
    }

    QList<HttpRequest> matching(const QString &suffix, const QString &recordType = {}) const
    {
        QList<HttpRequest> out;
        for (const auto &r : requests) {
            if (!r.url.path().endsWith(suffix)) {
                continue;
            }
            if (!recordType.isEmpty()
                && QJsonDocument::fromJson(r.body).object().value("query"_L1).toObject().value("recordType"_L1).toString() != recordType) {
                continue;
            }
            out.append(r);
        }
        return out;
    }
};

/// Byte uploads to the content host, answered by a PhotosServer. Each job sends
/// the file in \c steps progress events \c stepMs apart; with \c hold set it
/// stops before the last step until release() (for cancel tests).
class FakeUploadJob : public icloud::UploadJob
{
public:
    void abort() override
    {
        aborted = true;
    }
    bool aborted = false;
};

class FakeUploadTransport : public icloud::UploadTransport
{
public:
    explicit FakeUploadTransport(PhotosServer *s)
        : server(s)
    {
    }
    icloud::UploadJob *post(const QUrl &url, const QString &path, qint64 size) override
    {
        urls.append(url);
        auto *job = new FakeUploadJob;
        jobs.append(job);
        QFile f(path);
        const QByteArray bytes = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        step(job, url, bytes, size, 1);
        return job;
    }
    void release()
    {
        hold = false;
        for (const auto &p : std::as_const(held)) {
            p();
        }
        held.clear();
    }

    PhotosServer *server;
    int steps = 3;
    int stepMs = 0;
    bool hold = false;
    int failStatus = 0; ///< answer this HTTP status instead of storing the bytes
    QList<QUrl> urls;
    QList<QPointer<FakeUploadJob>> jobs;
    QList<std::function<void()>> held;

private:
    void step(FakeUploadJob *job, const QUrl &url, const QByteArray &bytes, qint64 size, int i)
    {
        QPointer<FakeUploadJob> guard(job);
        QTimer::singleShot(stepMs, job, [this, guard, url, bytes, size, i]() {
            if (!guard || guard->aborted) {
                return;
            }
            Q_EMIT guard->progress(size * i / (steps + 1), size);
            if (i < steps) {
                step(guard, url, bytes, size, i + 1);
                return;
            }
            auto finish = [this, guard, url, bytes]() {
                if (!guard || guard->aborted) {
                    return;
                }
                if (failStatus) {
                    Q_EMIT guard->finished(failStatus, {}, {});
                    return;
                }
                const HttpResponse r = server->receiveBytes(url, bytes);
                Q_EMIT guard->finished(r.status, r.body, {});
            };
            if (hold) {
                held.append(finish);
            } else {
                finish();
            }
        });
    }
};

/// A Session signed in (via restore against FakeApple) whose photos requests go to a PhotosServer.
struct SignedInSession {
    FakeApple apple;
    PhotosServer server;
    ScriptedTransport *transport = nullptr;
    std::unique_ptr<icloud::Session> session;

    bool start()
    {
        transport = new ScriptedTransport;
        transport->delayMs = [this](const HttpRequest &r) {
            return server.delayFor(r);
        };
        transport->handler = [this](const HttpRequest &r) {
            if (r.url.host() == "p42-ckdatabasews.icloud.com"_L1) {
                return server.handlePhotos(r);
            }
            if (r.url.host() == "p42-uploadphotos.icloud.com"_L1) {
                return server.handleUpload(r);
            }
            if (r.url.host() == "p42-sharedstreams.icloud.com"_L1) {
                return server.handleSharedStreams(r, apple.dsid);
            }
            return apple.handle(r);
        };
        session = std::make_unique<icloud::Session>(transport);
        session->setPersistDelay(10);
        icloud::SessionData data;
        data.accountName = apple.account;
        QNetworkCookie c("X-APPLE-WEBAUTH-TOKEN", apple.webAuthToken);
        c.setDomain(u".icloud.com"_s);
        c.setPath(u"/"_s);
        data.cookies = {c};
        QSignalSpy signedIn(session.get(), &icloud::Session::signedIn);
        session->restore(data);
        return signedIn.wait(2000) || session->state() == icloud::Session::State::SignedIn;
    }
};

} // namespace fake
