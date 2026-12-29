// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/photosparser.h>

#include "bplist_p.h"

#include <QJsonValue>
#include <QTimeZone>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <QVariantMap>

using namespace Qt::StringLiterals;

namespace icloud::PhotosParser
{
namespace
{

const QString kAsset = u"CPLAsset"_s;
const QString kMaster = u"CPLMaster"_s;
const QString kAlbum = u"CPLAlbum"_s;
const QString kRelation = u"CPLContainerRelation"_s;

QJsonValue fieldValue(const QJsonObject &fields, const QString &name)
{
    const QJsonValue f = fields.value(name);
    if (f.isObject()) {
        return f.toObject().value("value"_L1);
    }
    return QJsonValue(QJsonValue::Undefined);
}

QString fieldType(const QJsonObject &fields, const QString &name)
{
    return fields.value(name).toObject().value("type"_L1).toString();
}

std::optional<qint64> intField(const QJsonObject &fields, const QString &name)
{
    const QJsonValue v = fieldValue(fields, name);
    if (v.isDouble()) {
        return qint64(v.toDouble());
    }
    if (v.isBool()) {
        return v.toBool() ? 1 : 0;
    }
    if (v.isString()) {
        bool ok = false;
        const qint64 n = v.toString().toLongLong(&ok);
        if (ok) {
            return n;
        }
    }
    return std::nullopt;
}

std::optional<double> doubleField(const QJsonObject &fields, const QString &name)
{
    const QJsonValue v = fieldValue(fields, name);
    if (v.isDouble()) {
        return v.toDouble();
    }
    return std::nullopt;
}

QString stringField(const QJsonObject &fields, const QString &name)
{
    const QJsonValue v = fieldValue(fields, name);
    return v.isString() ? v.toString() : QString();
}

QDateTime timestampField(const QJsonObject &fields, const QString &name)
{
    const auto ms = intField(fields, name);
    if (!ms) {
        return {};
    }
    return QDateTime::fromMSecsSinceEpoch(*ms, QTimeZone::UTC);
}

bool flagField(const QJsonObject &fields, const QString &name)
{
    const auto v = intField(fields, name);
    return v && *v != 0;
}

QString referenceName(const QJsonObject &fields, const QString &name)
{
    const QJsonValue v = fieldValue(fields, name);
    if (v.isObject()) {
        return v.toObject().value("recordName"_L1).toString();
    }
    return {};
}

std::optional<QString> strictUtf8(const QByteArray &bytes)
{
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    QString s = decoder(bytes);
    if (decoder.hasError()) {
        return std::nullopt;
    }
    return s;
}

struct ResPrefixMatch {
    QString prefix;
    QString suffix;
};

/// "resJPEGThumbRes" -> {"resJPEGThumb", "Res"}.
std::optional<ResPrefixMatch> splitResourceField(const QString &name)
{
    static const QRegularExpression re(u"^(res[A-Za-z0-9]+?)(Res|Width|Height|FileType|Fingerprint|FileSize)$"_s);
    const auto m = re.match(name);
    if (!m.hasMatch()) {
        return std::nullopt;
    }
    return ResPrefixMatch{m.captured(1), m.captured(2)};
}

const QSet<QString> &knownAssetFields()
{
    static const QSet<QString> s{
        u"masterRef"_s,
        u"assetDate"_s,
        u"addedDate"_s,
        u"dateExpunged"_s,
        u"isDeleted"_s,
        u"isExpunged"_s,
        u"isFavorite"_s,
        u"isHidden"_s,
        u"orientation"_s,
        u"duration"_s,
        u"assetSubtype"_s,
        u"assetSubtypeV2"_s,
        u"assetHDRType"_s,
        u"burstFlags"_s,
        u"burstFlagsExt"_s,
        u"burstId"_s,
        u"captionEnc"_s,
        u"extendedDescEnc"_s,
        u"keywordsEnc"_s,
        u"locationEnc"_s,
        u"locationV2Enc"_s,
        u"locationLatitude"_s,
        u"locationLongitude"_s,
        u"adjustmentRenderType"_s,
        u"adjustmentType"_s,
        u"adjustedMediaMetaDataEnc"_s,
        u"adjustmentSimpleDataEnc"_s,
        u"timeZoneOffset"_s,
        u"vidComplDurValue"_s,
        u"vidComplDurScale"_s,
        u"vidComplDispValue"_s,
        u"vidComplDispScale"_s,
        u"vidComplVisibilityState"_s,
        u"customRenderedValue"_s,
        u"remappedRef"_s,
        u"isKeyAsset"_s,
        u"recordModificationDate"_s,
        // Legacy shared streams (webgetassets), seen on a real account. Read: filenameEnc
        // (the master's is used). Deliberately ignored: the album position and
        // upload batch bookkeeping, the contributor id, the Live Photo pairing id.
        u"filenameEnc"_s,
        u"assetPosition"_s,
        u"assetServerTimestampRefSec"_s,
        u"batchCreateDate"_s,
        u"batchGroupId"_s,
        u"contributedBy"_s,
        u"mediaGroupId"_s,
    };
    return s;
}

const QSet<QString> &knownMasterFields()
{
    static const QSet<QString> s{
        u"itemType"_s,
        u"dataClassType"_s,
        u"filenameEnc"_s,
        u"originalOrientation"_s,
        u"isDeleted"_s,
        u"isExpunged"_s,
        u"remappedRef"_s,
        u"recordModificationDate"_s,
        // Sent with the desiredKeys of every asset query; set on items in Recently
        // Deleted. The asset record's dateExpunged is the one used (trashed date),
        // so the master's copy is deliberately ignored.
        u"dateExpunged"_s,
        // Legacy shared streams (webgetassets): the capture date (used when the
        // asset has no assetDate) and a resource state (ignored).
        u"originalCreationDate"_s,
        u"resourceState"_s,
    };
    return s;
}

/// Collect every res<Prefix>* rendition of a record.
void collectResources(const QJsonObject &fields, bool onAsset, PhotoRecord &out, ParseStats *stats)
{
    QMap<QString, ResourceVersion> byPrefix;
    QHash<QString, qint64> fileSizes; // <prefix>FileSize: the shared streams service's size (its tokens say 0)
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        const auto m = splitResourceField(it.key());
        if (!m) {
            continue;
        }
        ResourceVersion &r = byPrefix[m->prefix];
        r.prefix = m->prefix;
        r.onAssetRecord = onAsset;
        r.kind = versionKindForPrefix(m->prefix);
        const QJsonValue v = it.value().toObject().value("value"_L1);
        if (m->suffix == "Res"_L1) {
            const QJsonObject token = v.toObject();
            r.size = qint64(token.value("size"_L1).toDouble());
            r.fileChecksum = token.value("fileChecksum"_L1).toString();
            const QString url = token.value("downloadURL"_L1).toString();
            if (!url.isEmpty()) {
                r.downloadUrl = QUrl(url);
            }
        } else if (m->suffix == "Width"_L1) {
            r.width = int(v.toDouble());
        } else if (m->suffix == "Height"_L1) {
            r.height = int(v.toDouble());
        } else if (m->suffix == "FileType"_L1) {
            r.fileType = v.toString();
        } else if (m->suffix == "Fingerprint"_L1) {
            r.fingerprint = v.toString();
        } else if (m->suffix == "FileSize"_L1) {
            fileSizes.insert(m->prefix, qint64(v.toDouble()));
        }
    }
    for (auto it = byPrefix.cbegin(); it != byPrefix.cend(); ++it) {
        const ResourceVersion &r = it.value();
        // A rendition needs its Res token (size/URL); bare dimensions are not one.
        if (!fields.contains(r.prefix + u"Res"_s)) {
            continue;
        }
        if (r.kind == VersionKind::Unknown && stats) {
            ++stats->unknownResourcePrefixes[r.prefix];
        }
        ResourceVersion copy = r;
        if (copy.size <= 0) {
            copy.size = fileSizes.value(r.prefix, 0);
        }
        out.resources.append(copy);
    }
}

void countUnknownFields(const QJsonObject &fields, const QString &type, ParseStats *stats)
{
    if (!stats) {
        return;
    }
    const bool asset = type == kAsset;
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        const QString &k = it.key();
        if (splitResourceField(k)) {
            continue;
        }
        const bool known = asset ? knownAssetFields().contains(k) : knownMasterFields().contains(k);
        if (!known) {
            ++stats->unknownFields[type + u'.' + k];
        }
    }
}

bool hasServerError(const QJsonObject &record)
{
    // The shared streams service sends every CloudKit record key, unset ones as
    // null ("serverErrorCode": null on every good record).
    const QJsonValue v = record.value("serverErrorCode"_L1);
    return v.isString() && !v.toString().isEmpty();
}

/// Pair assets with masters of one response; leftovers become single-record PhotoRecords.
void pairRecords(const QList<QJsonObject> &assets, const QHash<QString, QJsonObject> &masters, const QString &zoneName, bool keepSingles,
                 QList<PhotoRecord> &out, ParseStats &stats)
{
    QSet<QString> usedMasters;
    QList<QJsonObject> singles;
    for (const QJsonObject &asset : assets) {
        const QJsonObject fields = asset.value("fields"_L1).toObject();
        const QString masterName = referenceName(fields, u"masterRef"_s);
        const auto m = masters.constFind(masterName);
        if (!masterName.isEmpty() && m != masters.cend()) {
            if (auto p = parsePhoto(asset, *m, zoneName, &stats)) {
                out.append(*p);
            }
            usedMasters.insert(masterName);
        } else if (keepSingles) {
            singles.append(asset);
        } else {
            stats.skip(masterName.isEmpty() ? u"asset without masterRef"_s : u"master record missing"_s);
        }
    }
    if (!keepSingles) {
        return;
    }
    for (const QJsonObject &asset : std::as_const(singles)) {
        if (auto p = parsePhoto(asset, {}, zoneName, &stats)) {
            out.append(*p);
        }
    }
    for (auto it = masters.cbegin(); it != masters.cend(); ++it) {
        if (!usedMasters.contains(it.key())) {
            if (auto p = parsePhoto({}, it.value(), zoneName, &stats)) {
                out.append(*p);
            }
        }
    }
}

} // namespace

VersionKind versionKindForPrefix(const QString &prefix)
{
    static const QHash<QString, VersionKind> table{
        {u"resJPEGThumb"_s, VersionKind::Thumb},
        {u"resJPEGMed"_s, VersionKind::Medium},
        {u"resJPEGLarge"_s, VersionKind::Large},
        {u"resJPEGFull"_s, VersionKind::Full},
        {u"resOriginal"_s, VersionKind::Original},
        {u"resOriginalAlt"_s, VersionKind::OriginalAlt},
        {u"resOriginalVidCompl"_s, VersionKind::LiveVideo},
        {u"resVidSmall"_s, VersionKind::VideoSmall},
        {u"resVidMed"_s, VersionKind::VideoMedium},
        {u"resVidFull"_s, VersionKind::VideoFull},
        {u"resSidecar"_s, VersionKind::Sidecar},
    };
    return table.value(prefix, VersionKind::Unknown);
}

QString prefixForVersionKind(VersionKind kind)
{
    switch (kind) {
    case VersionKind::Thumb:
        return u"resJPEGThumb"_s;
    case VersionKind::Medium:
        return u"resJPEGMed"_s;
    case VersionKind::Large:
        return u"resJPEGLarge"_s;
    case VersionKind::Full:
        return u"resJPEGFull"_s;
    case VersionKind::Original:
        return u"resOriginal"_s;
    case VersionKind::OriginalAlt:
        return u"resOriginalAlt"_s;
    case VersionKind::LiveVideo:
        return u"resOriginalVidCompl"_s;
    case VersionKind::VideoSmall:
        return u"resVidSmall"_s;
    case VersionKind::VideoMedium:
        return u"resVidMed"_s;
    case VersionKind::VideoFull:
        return u"resVidFull"_s;
    case VersionKind::Sidecar:
        return u"resSidecar"_s;
    case VersionKind::Unknown:
        break;
    }
    return {};
}

bool isMovieType(const QString &uti)
{
    static const QSet<QString> movies{
        u"com.apple.quicktime-movie"_s,
        u"public.mpeg-4"_s,
        u"com.apple.m4v-video"_s,
        u"public.movie"_s,
        u"public.avi"_s,
        u"public.3gpp"_s,
    };
    return movies.contains(uti);
}

bool isImageType(const QString &uti)
{
    return uti.startsWith("public."_L1) ? (uti == "public.jpeg"_L1 || uti == "public.heic"_L1 || uti == "public.png"_L1 || uti == "public.tiff"_L1 || uti == "public.heif"_L1
                                           || uti == "public.camera-raw-image"_L1)
                                        : (uti == "com.compuserve.gif"_L1 || uti == "org.webmproject.webp"_L1 || uti == "com.adobe.raw-image"_L1
                                           || uti == "com.microsoft.bmp"_L1 || uti.endsWith("-raw-image"_L1) || uti == "com.apple.private.photos.heic"_L1);
}

bool isKnownAssetField(const QString &name)
{
    return knownAssetFields().contains(name) || splitResourceField(name).has_value();
}

bool isKnownMasterField(const QString &name)
{
    return knownMasterFields().contains(name) || splitResourceField(name).has_value();
}

qint64 recordModifiedMs(const QJsonObject &record)
{
    return qint64(record.value("modified"_L1).toObject().value("timestamp"_L1).toDouble());
}

std::optional<QString> decodeTextField(const QJsonObject &fields, const QString &name)
{
    const QJsonValue v = fieldValue(fields, name);
    if (!v.isString()) {
        return std::nullopt;
    }
    const QString raw = v.toString();
    if (fieldType(fields, name) == "STRING"_L1) {
        return raw;
    }
    const auto decoded = QByteArray::fromBase64Encoding(raw.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (decoded && !raw.isEmpty()) {
        if (auto text = strictUtf8(*decoded)) {
            return text;
        }
        return std::nullopt;
    }
    return raw;
}

LocationDecode decodeLocationDetailed(const QByteArray &base64)
{
    LocationDecode out;
    if (base64.trimmed().isEmpty()) {
        out.outcome = u"empty value"_s;
        return out;
    }
    const auto bytes = QByteArray::fromBase64Encoding(base64, QByteArray::AbortOnBase64DecodingErrors);
    if (!bytes) {
        out.outcome = u"not base64"_s;
        return out;
    }
    const QByteArray &data = *bytes;
    if (data.isEmpty()) {
        out.outcome = u"zero-length data"_s;
        return out;
    }
    std::optional<QVariant> plist;
    QString shape;
    if (data.startsWith("bplist00")) {
        shape = u"binary plist"_s;
        plist = detail::parseBinaryPlist(data);
    } else if (data.trimmed().startsWith("<?xml") || data.trimmed().startsWith("<plist")) {
        // Seen on a real account: older items carry an XML plist instead of a binary one.
        shape = u"XML plist"_s;
        plist = detail::parseXmlPlist(data);
    } else {
        // Neither plist form. Mostly printable text, or random-looking bytes (encrypted?).
        int printable = 0;
        for (const char c : data) {
            if ((c >= 0x20 && c < 0x7f) || c == '\n' || c == '\r' || c == '\t') {
                ++printable;
            }
        }
        out.outcome = printable * 10 >= data.size() * 9 ? u"not a plist (text, %1 bytes)"_s.arg(data.size())
                                                       : u"not a plist (binary, %1 bytes: encrypted-looking)"_s.arg(data.size());
        return out;
    }
    if (!plist) {
        out.outcome = shape + u": parse error"_s;
        return out;
    }
    if (plist->typeId() != QMetaType::QVariantMap) {
        out.outcome = shape + u": not a dictionary"_s;
        return out;
    }
    const QVariantMap map = plist->toMap();
    out.keys = map.keys();
    if (!map.contains(u"lat"_s) || !map.contains(u"lon"_s)) {
        out.outcome = shape + u": no lat/lon keys"_s;
        return out;
    }
    bool okLat = false;
    bool okLon = false;
    const double la = map.value(u"lat"_s).toDouble(&okLat);
    const double lo = map.value(u"lon"_s).toDouble(&okLon);
    if (!okLat || !okLon || la < -90 || la > 90 || lo < -180 || lo > 180) {
        out.outcome = shape + u": coordinates not numbers or out of range"_s;
        return out;
    }
    GeoLocation g;
    g.latitude = la;
    g.longitude = lo;
    bool okAlt = false;
    const double alt = map.value(u"alt"_s).toDouble(&okAlt);
    if (map.contains(u"alt"_s) && okAlt) {
        g.altitude = alt;
    }
    out.location = g;
    out.outcome = u"decoded ("_s + shape + u')';
    return out;
}

std::optional<GeoLocation> decodeLocation(const QByteArray &base64, QStringList *keys)
{
    LocationDecode d = decodeLocationDetailed(base64);
    if (keys) {
        *keys = d.keys;
    }
    return d.location;
}

std::optional<PhotoRecord> parsePhoto(const QJsonObject &asset, const QJsonObject &master, const QString &zoneName, ParseStats *stats)
{
    ParseStats local;
    ParseStats *st = stats ? stats : &local;
    PhotoRecord p;
    p.zoneName = zoneName;

    if (!asset.isEmpty()) {
        p.assetRecordName = asset.value("recordName"_L1).toString();
        if (p.assetRecordName.isEmpty()) {
            st->skip(u"asset record without recordName"_s);
            return std::nullopt;
        }
        if (!asset.value("fields"_L1).isObject()) {
            st->skip(u"asset record without fields"_s);
            return std::nullopt;
        }
        p.hasAsset = true;
        p.assetChangeTag = asset.value("recordChangeTag"_L1).toString();
        p.assetModifiedMs = recordModifiedMs(asset);
        const QJsonObject f = asset.value("fields"_L1).toObject();
        countUnknownFields(f, kAsset, stats);
        p.masterRecordName = referenceName(f, u"masterRef"_s);
        if (p.masterRecordName.isEmpty() && master.isEmpty()) {
            st->skip(u"asset without masterRef"_s);
            return std::nullopt;
        }
        p.assetDate = timestampField(f, u"assetDate"_s);
        p.addedDate = timestampField(f, u"addedDate"_s);
        p.expungedDate = timestampField(f, u"dateExpunged"_s);
        p.timeZoneOffset = int(intField(f, u"timeZoneOffset"_s).value_or(0));
        p.favorite = flagField(f, u"isFavorite"_s);
        p.hidden = flagField(f, u"isHidden"_s);
        p.deleted = flagField(f, u"isDeleted"_s);
        p.expunged = flagField(f, u"isExpunged"_s);
        p.durationMs = qMax<qint64>(0, intField(f, u"duration"_s).value_or(0));
        const qint64 durValue = intField(f, u"vidComplDurValue"_s).value_or(0);
        const qint64 durScale = intField(f, u"vidComplDurScale"_s).value_or(0);
        if (durValue > 0 && durScale > 0) {
            p.livePhotoDurationMs = qint64(double(durValue) * 1000.0 / double(durScale));
        }
        p.adjustmentType = stringField(f, u"adjustmentType"_s);
        p.caption = decodeTextField(f, u"captionEnc"_s).value_or(QString());
        p.assetSubtype = int(intField(f, u"assetSubtype"_s).value_or(-1));
        p.assetSubtypeV2 = int(intField(f, u"assetSubtypeV2"_s).value_or(-1));
        p.burstId = stringField(f, u"burstId"_s);
        p.orientation = int(intField(f, u"orientation"_s).value_or(0));
        ++st->assetSubtypes[u"assetSubtype=%1 assetSubtypeV2=%2"_s.arg(p.assetSubtype).arg(p.assetSubtypeV2)];

        // locationEnc, else locationV2Enc (seen on a real account with the same XML plist).
        // An empty string is "no location" (3 of a real account's records), not an error.
        QJsonValue loc = fieldValue(f, u"locationEnc"_s);
        if (!loc.isString() || loc.toString().isEmpty()) {
            const QJsonValue v2 = fieldValue(f, u"locationV2Enc"_s);
            if (v2.isString() && !v2.toString().isEmpty()) {
                loc = v2;
            }
        }
        if (loc.isString()) {
            const LocationDecode d = decodeLocationDetailed(loc.toString().toLatin1());
            p.location = d.location;
            if (p.location) {
                ++st->locationsDecoded;
            } else if (!loc.toString().isEmpty()) {
                ++st->locationsUndecodable;
            }
            ++st->locationOutcomes[d.outcome];
            for (const QString &k : d.keys) {
                ++st->locationKeys[k];
            }
        } else if (f.contains(u"locationEnc"_s) || f.contains(u"locationV2Enc"_s)) {
            ++st->locationOutcomes[u"field present without a text value"_s];
        } else {
            ++st->locationOutcomes[u"no location field"_s];
        }
        if (!p.location) {
            const auto lat = doubleField(f, u"locationLatitude"_s);
            const auto lon = doubleField(f, u"locationLongitude"_s);
            if (lat && lon && *lat >= -90 && *lat <= 90 && *lon >= -180 && *lon <= 180) {
                p.location = GeoLocation{*lat, *lon, std::nullopt};
            }
        }
        collectResources(f, true, p, stats);
        p.isScreenshot = p.assetSubtypeV2 == 3;
        p.isBurst = !p.burstId.isEmpty();
    }

    if (!master.isEmpty()) {
        const QString name = master.value("recordName"_L1).toString();
        if (name.isEmpty()) {
            st->skip(u"master record without recordName"_s);
            return std::nullopt;
        }
        if (!master.value("fields"_L1).isObject()) {
            st->skip(u"master record without fields"_s);
            return std::nullopt;
        }
        p.hasMaster = true;
        p.masterRecordName = name;
        p.masterChangeTag = master.value("recordChangeTag"_L1).toString();
        p.masterModifiedMs = recordModifiedMs(master);
        const QJsonObject f = master.value("fields"_L1).toObject();
        countUnknownFields(f, kMaster, stats);
        if (f.contains(u"filenameEnc"_s)) {
            const auto fn = decodeTextField(f, u"filenameEnc"_s);
            if (fn && !fn->isEmpty()) {
                p.filename = *fn;
            } else {
                ++st->filenamesUndecodable;
            }
        }
        p.itemType = stringField(f, u"itemType"_s);
        if (p.itemType.isEmpty()) {
            p.itemType = stringField(f, u"resOriginalFileType"_s);
        }
        p.width = int(intField(f, u"resOriginalWidth"_s).value_or(0));
        p.height = int(intField(f, u"resOriginalHeight"_s).value_or(0));
        p.originalOrientation = int(intField(f, u"originalOrientation"_s).value_or(0));
        p.dataClassType = int(intField(f, u"dataClassType"_s).value_or(-1));
        collectResources(f, false, p, stats);
        if (!p.assetDate.isValid()) {
            // Legacy shared stream assets carry no assetDate; the master has the capture date.
            p.assetDate = timestampField(f, u"originalCreationDate"_s);
            if (!p.assetDate.isValid()) {
                p.assetDate = p.addedDate;
            }
        }

        const bool hasLiveVideo = f.contains(u"resOriginalVidComplRes"_s) || f.contains(u"resOriginalVidComplFileType"_s);
        // Video transcodes on the master without a Live Photo video: a video whose
        // original iCloud cannot play itself (itemType "unsupported", e.g. AVI or
        // MKV; 12 such items on a real account counted in Apple's Video album).
        const bool hasTranscodes = p.resourceOn(VersionKind::VideoSmall, false) || p.resourceOn(VersionKind::VideoMedium, false);
        if (isMovieType(p.itemType) || (hasTranscodes && !hasLiveVideo && !isImageType(p.itemType))) {
            p.mediaKind = PhotoMediaKind::Video;
        } else if (hasLiveVideo) {
            p.mediaKind = PhotoMediaKind::LivePhoto;
        }
        if (p.hasAsset) {
            static const char *const names[] = {"photo", "video", "live"};
            ++st->kindSubtypes[u"%1 %2 assetSubtype=%3 assetSubtypeV2=%4"_s.arg(QLatin1String(names[int(p.mediaKind)]),
                                                                                p.itemType.isEmpty() ? u"?"_s : p.itemType)
                                   .arg(p.assetSubtype)
                                   .arg(p.assetSubtypeV2)];
        }
    } else if (p.hasAsset && p.assetSubtypeV2 == 2) {
        // Only the asset record: assetSubtypeV2 2 was seen on every Live Photo.
        p.mediaKind = PhotoMediaKind::LivePhoto;
    }

    p.adjusted = !p.adjustmentType.isEmpty() || p.resourceOn(VersionKind::Full, true) || p.resourceOn(VersionKind::VideoFull, true);
    ++st->photosParsed;
    return p;
}

std::optional<AlbumRecord> parseAlbum(const QJsonObject &record, const QString &zoneName, ParseStats *stats)
{
    ParseStats local;
    ParseStats *st = stats ? stats : &local;
    AlbumRecord a;
    a.zoneName = zoneName;
    a.recordName = record.value("recordName"_L1).toString();
    if (a.recordName.isEmpty()) {
        st->skip(u"album record without recordName"_s);
        return std::nullopt;
    }
    const QJsonObject f = record.value("fields"_L1).toObject();
    a.changeTag = record.value("recordChangeTag"_L1).toString();
    a.serverModifiedMs = recordModifiedMs(record);
    a.albumType = int(intField(f, u"albumType"_s).value_or(0));
    a.position = intField(f, u"position"_s).value_or(0);
    a.sortAscending = int(intField(f, u"sortAscending"_s).value_or(1));
    a.sortType = int(intField(f, u"sortType"_s).value_or(0));
    a.deleted = flagField(f, u"isDeleted"_s);
    a.modified = timestampField(f, u"recordModificationDate"_s);
    a.parentId = stringField(f, u"parentId"_s);
    if (a.parentId.isEmpty()) {
        a.parentId = referenceName(f, u"parentId"_s);
    }
    if (f.contains(u"albumNameEnc"_s)) {
        const auto name = decodeTextField(f, u"albumNameEnc"_s);
        if (!name) {
            st->skip(u"album name undecodable"_s);
            return std::nullopt;
        }
        a.name = *name;
    } else if (!a.isRootFolder() && !a.deleted) {
        st->skip(u"album without albumNameEnc"_s);
        return std::nullopt;
    }
    ++st->albumsParsed;
    return a;
}

std::optional<RelationRecord> parseRelation(const QJsonObject &record, const QString &zoneName, ParseStats *stats)
{
    ParseStats local;
    ParseStats *st = stats ? stats : &local;
    RelationRecord r;
    r.zoneName = zoneName;
    r.recordName = record.value("recordName"_L1).toString();
    const QJsonObject f = record.value("fields"_L1).toObject();
    r.changeTag = record.value("recordChangeTag"_L1).toString();
    r.serverModifiedMs = recordModifiedMs(record);
    r.itemId = stringField(f, u"itemId"_s);
    if (r.itemId.isEmpty()) {
        r.itemId = referenceName(f, u"itemId"_s);
    }
    r.containerId = stringField(f, u"containerId"_s);
    if (r.containerId.isEmpty()) {
        r.containerId = referenceName(f, u"containerId"_s);
    }
    r.position = intField(f, u"position"_s).value_or(0);
    r.deleted = flagField(f, u"isDeleted"_s);
    r.isKeyAsset = flagField(f, u"isKeyAsset"_s);
    if (r.recordName.isEmpty() || r.itemId.isEmpty() || r.containerId.isEmpty()) {
        st->skip(u"container relation without itemId/containerId"_s);
        return std::nullopt;
    }
    ++st->relationsParsed;
    return r;
}

QList<PhotoZone> parseZones(const QJsonObject &response, PhotosDatabase database, ParseStats *stats)
{
    QList<PhotoZone> out;
    const QJsonArray zones = response.value("zones"_L1).toArray();
    for (const QJsonValue &v : zones) {
        const QJsonObject z = v.toObject();
        const QJsonObject id = z.value("zoneID"_L1).toObject();
        PhotoZone zone;
        zone.id.database = database;
        zone.id.zoneName = id.value("zoneName"_L1).toString();
        zone.id.ownerRecordName = id.value("ownerRecordName"_L1).toString();
        if (id.contains("zoneType"_L1)) {
            zone.id.zoneType = id.value("zoneType"_L1).toString();
        }
        zone.syncToken = z.value("syncToken"_L1).toString();
        zone.deleted = z.value("deleted"_L1).toBool();
        zone.serverErrorCode = z.value("serverErrorCode"_L1).toString();
        if (zone.id.zoneName.isEmpty()) {
            if (stats) {
                stats->skip(u"zone entry without zoneName"_s);
            }
            continue;
        }
        zone.kind = PhotoZone::kindForName(zone.id.zoneName);
        out.append(zone);
    }
    return out;
}

std::optional<IndexingState> parseIndexingState(const QJsonObject &response)
{
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        const QJsonObject r = v.toObject();
        if (r.value("recordType"_L1).toString() != "CheckIndexingState"_L1) {
            continue;
        }
        const QJsonObject f = r.value("fields"_L1).toObject();
        IndexingState s;
        s.state = stringField(f, u"state"_s);
        s.progress = int(intField(f, u"progress"_s).value_or(-1));
        const QJsonValue err = fieldValue(f, u"error"_s);
        if (err.isString()) {
            s.error = err.toString();
        }
        s.syncToken = response.value("syncToken"_L1).toString();
        return s;
    }
    return std::nullopt;
}

QHash<QString, QJsonObject> mastersByName(const QJsonObject &response)
{
    QHash<QString, QJsonObject> out;
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        const QJsonObject r = v.toObject();
        if (r.value("recordType"_L1).toString() == kMaster && !hasServerError(r)) {
            out.insert(r.value("recordName"_L1).toString(), r);
        }
    }
    return out;
}

AssetPage parseAssetPage(const QJsonObject &response, const QString &zoneName, int startRank, const QHash<QString, QJsonObject> *previousMasters)
{
    AssetPage page;
    page.startRank = startRank;
    page.syncToken = response.value("syncToken"_L1).toString();
    page.continuationMarker = response.value("continuationMarker"_L1).toString();
    QHash<QString, QJsonObject> masters = previousMasters ? *previousMasters : QHash<QString, QJsonObject>{};
    QList<QJsonObject> assets;
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        ++page.stats.recordsSeen;
        if (!v.isObject()) {
            page.stats.skip(u"record is not an object"_s);
            continue;
        }
        const QJsonObject r = v.toObject();
        const QString type = r.value("recordType"_L1).toString();
        if (hasServerError(r)) {
            if (type == kAsset) {
                ++page.assetRecords;
            }
            page.stats.skip(u"record error "_s + r.value("serverErrorCode"_L1).toString());
            continue;
        }
        if (type == kAsset) {
            ++page.assetRecords;
            assets.append(r);
        } else if (type == kMaster) {
            masters.insert(r.value("recordName"_L1).toString(), r);
        } else if (type == kRelation) {
            if (auto rel = parseRelation(r, zoneName, &page.stats)) {
                page.relations.append(*rel);
            }
        } else {
            ++page.stats.otherRecordTypes[type.isEmpty() ? u"(none)"_s : type];
        }
    }
    pairRecords(assets, masters, zoneName, false, page.photos, page.stats);
    return page;
}

QList<AlbumRecord> parseAlbums(const QJsonObject &response, const QString &zoneName, ParseStats *stats)
{
    QList<AlbumRecord> out;
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        const QJsonObject r = v.toObject();
        if (stats) {
            ++stats->recordsSeen;
        }
        const QString type = r.value("recordType"_L1).toString();
        if (type != kAlbum) {
            if (stats) {
                ++stats->otherRecordTypes[type.isEmpty() ? u"(none)"_s : type];
            }
            continue;
        }
        if (auto a = parseAlbum(r, zoneName, stats)) {
            out.append(*a);
        }
    }
    return out;
}

CountResult parseCounts(const QJsonObject &response, const QStringList &requested)
{
    CountResult out;
    const QJsonArray batch = response.value("batch"_L1).toArray();
    for (qsizetype i = 0; i < batch.size(); ++i) {
        const QJsonArray records = batch.at(i).toObject().value("records"_L1).toArray();
        if (records.isEmpty()) {
            continue;
        }
        const QJsonObject r = records.first().toObject();
        const auto count = intField(r.value("fields"_L1).toObject(), u"itemCount"_s);
        if (!count) {
            continue;
        }
        QString key = r.value("recordName"_L1).toString();
        if (!requested.contains(key)) {
            key = i < requested.size() ? requested.at(i) : key;
        }
        if (!key.isEmpty()) {
            out.insert(key, *count);
        }
    }
    return out;
}

ZoneChanges parseZoneChanges(const QJsonObject &zoneEntry, const ZoneId &zone)
{
    ZoneChanges c;
    c.zone = zone;
    c.syncToken = zoneEntry.value("syncToken"_L1).toString();
    c.moreComing = zoneEntry.value("moreComing"_L1).toBool();
    QList<QJsonObject> assets;
    QHash<QString, QJsonObject> masters;
    const QJsonArray records = zoneEntry.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        ++c.stats.recordsSeen;
        const QJsonObject r = v.toObject();
        const QString name = r.value("recordName"_L1).toString();
        const QString type = r.value("recordType"_L1).toString();
        if (name.isEmpty()) {
            c.stats.skip(u"change without recordName"_s);
            continue;
        }
        if (hasServerError(r)) {
            c.stats.skip(u"record error "_s + r.value("serverErrorCode"_L1).toString());
            continue;
        }
        if (r.value("deleted"_L1).toBool()) {
            c.tombstones.append({name, type});
            ++c.stats.tombstones;
            continue;
        }
        if (type == kAsset) {
            assets.append(r);
        } else if (type == kMaster) {
            masters.insert(name, r);
        } else if (type == kAlbum) {
            if (auto a = parseAlbum(r, zone.zoneName, &c.stats)) {
                c.albums.append(*a);
            }
        } else if (type == kRelation) {
            if (auto rel = parseRelation(r, zone.zoneName, &c.stats)) {
                c.relations.append(*rel);
            }
        } else {
            ++c.stats.otherRecordTypes[type.isEmpty() ? u"(none)"_s : type];
        }
    }
    pairRecords(assets, masters, zone.zoneName, true, c.photos, c.stats);
    return c;
}

LookupResult parseLookup(const QJsonObject &response, const QString &zoneName)
{
    LookupResult out;
    QList<QJsonObject> assets;
    QHash<QString, QJsonObject> masters;
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        ++out.stats.recordsSeen;
        const QJsonObject r = v.toObject();
        const QString type = r.value("recordType"_L1).toString();
        if (hasServerError(r)) {
            const QString code = r.value("serverErrorCode"_L1).toString();
            if (code == "NOT_FOUND"_L1) {
                out.notFound.append(r.value("recordName"_L1).toString());
            } else {
                out.stats.skip(u"record error "_s + code);
            }
            continue;
        }
        if (type == kAsset) {
            assets.append(r);
        } else if (type == kMaster) {
            masters.insert(r.value("recordName"_L1).toString(), r);
        } else if (type == kAlbum) {
            if (auto a = parseAlbum(r, zoneName, &out.stats)) {
                out.albums.append(*a);
            }
        } else if (type == kRelation) {
            if (auto rel = parseRelation(r, zoneName, &out.stats)) {
                out.relations.append(*rel);
            }
        } else {
            ++out.stats.otherRecordTypes[type.isEmpty() ? u"(none)"_s : type];
        }
    }
    pairRecords(assets, masters, zoneName, true, out.photos, out.stats);
    return out;
}

ZoneShare parseZoneShare(const QJsonObject &response)
{
    // pyicloud services/photos/service.py:1243-1251 and tests/test_photos_shared_album_add.py:227-262:
    // records/lookup of "cloudkit.zoneshare"; the title is the STRING field "cloudkit.title";
    // an error item or a share without that field gives no title.
    ZoneShare out;
    const QJsonArray records = response.value("records"_L1).toArray();
    for (const QJsonValue &v : records) {
        const QJsonObject r = v.toObject();
        if (hasServerError(r) || r.value("recordName"_L1).toString() != "cloudkit.zoneshare"_L1) {
            continue;
        }
        out.found = true;
        out.recordType = r.value("recordType"_L1).toString();
        const QJsonObject fields = r.value("fields"_L1).toObject();
        out.fieldNames = fields.keys();
        const QJsonValue title = fields.value("cloudkit.title"_L1).toObject().value("value"_L1);
        if (title.isString() && !title.toString().trimmed().isEmpty()) {
            out.title = title.toString().trimmed();
            break;
        }
    }
    return out;
}

bool isTrustedSharedStreamUrl(const QUrl &url)
{
    // Inferred: the client sends the session cookies to albumlocation, so only iCloud hosts over https.
    const QString host = url.host().toLower();
    return url.isValid() && url.scheme() == "https"_L1 && (host == "icloud.com"_L1 || host.endsWith(".icloud.com"_L1));
}

SharedStreamList parseSharedStreamAlbums(const QJsonObject &response)
{
    // pyicloud services/photos/shared_streams.py:71-86 (keys), :124-129 (creationDate in ms).
    static const QSet<QString> known{u"attributes"_s,
                                     u"albumlocation"_s,
                                     u"albumctag"_s,
                                     u"albumguid"_s,
                                     u"ownerdsid"_s,
                                     u"sharingtype"_s,
                                     u"iswebuploadsupported"_s,
                                     u"publicurl"_s};
    static const QSet<QString> knownAttributes{u"name"_s, u"creationDate"_s, u"allowcontributions"_s, u"ispublic"_s};
    SharedStreamList out;
    const QJsonArray albums = response.value("albums"_L1).toArray();
    auto text = [](const QJsonValue &v) {
        return v.isDouble() ? QString::number(qint64(v.toDouble())) : v.toString();
    };
    auto flag = [](const QJsonValue &v) {
        // Tolerant: true/false, or "1"/"true" strings.
        return v.isBool() ? v.toBool() : (v.isDouble() ? v.toDouble() != 0 : (v.toString() == "1"_L1 || v.toString().compare("true"_L1, Qt::CaseInsensitive) == 0));
    };
    for (const QJsonValue &v : albums) {
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (!known.contains(it.key())) {
                ++out.unknownFields[it.key()];
            }
        }
        const QJsonObject attrs = o.value("attributes"_L1).toObject();
        for (auto it = attrs.begin(); it != attrs.end(); ++it) {
            if (!knownAttributes.contains(it.key())) {
                ++out.unknownFields[u"attributes."_s + it.key()];
            }
        }
        SharedStreamAlbum a;
        a.guid = text(o.value("albumguid"_L1));
        a.ctag = text(o.value("albumctag"_L1));
        a.location = QUrl(o.value("albumlocation"_L1).toString());
        if (a.guid.isEmpty() || !isTrustedSharedStreamUrl(a.location)) {
            ++out.malformed;
            continue;
        }
        a.name = attrs.value("name"_L1).toString();
        a.ownerDsid = text(o.value("ownerdsid"_L1));
        a.sharingType = o.value("sharingtype"_L1).toString();
        a.publicUrl = o.value("publicurl"_L1).toString();
        bool ok = false;
        const qint64 ms = text(attrs.value("creationDate"_L1)).toLongLong(&ok);
        if (ok && ms > 0 && ms < 32503680000000) {
            a.created = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC);
        }
        a.allowContributions = flag(attrs.value("allowcontributions"_L1));
        a.isPublic = flag(attrs.value("ispublic"_L1));
        a.webUploadSupported = flag(o.value("iswebuploadsupported"_L1));
        out.albums.append(a);
    }
    return out;
}

QJsonArray desiredKeys()
{
    // pyicloud services/photos/service.py PHOTO_DESIRED_KEYS (icloudpd sends the same list).
    static const QJsonArray keys = [] {
        QJsonArray a;
        const QStringList prefixes{u"resJPEGFull"_s,
                                   u"resJPEGLarge"_s,
                                   u"resJPEGMed"_s,
                                   u"resJPEGThumb"_s,
                                   u"resVidFull"_s,
                                   u"resVidMed"_s,
                                   u"resVidSmall"_s,
                                   u"resSidecar"_s};
        const QStringList suffixes{u"Width"_s, u"Height"_s, u"FileType"_s, u"Fingerprint"_s, u"Res"_s};
        for (const QString &p : prefixes) {
            for (const QString &s : suffixes) {
                a.append(QString(p + s));
            }
        }
        for (const QString &k : {u"itemType"_s, u"dataClassType"_s, u"filenameEnc"_s, u"originalOrientation"_s}) {
            a.append(k);
        }
        for (const QString &p : {u"resOriginal"_s, u"resOriginalAlt"_s, u"resOriginalVidCompl"_s}) {
            for (const QString &s : suffixes) {
                a.append(QString(p + s));
            }
        }
        const QStringList rest{u"isDeleted"_s,
                               u"isExpunged"_s,
                               u"dateExpunged"_s,
                               u"remappedRef"_s,
                               u"recordName"_s,
                               u"recordType"_s,
                               u"recordChangeTag"_s,
                               u"masterRef"_s,
                               u"adjustmentRenderType"_s,
                               u"assetDate"_s,
                               u"addedDate"_s,
                               u"isFavorite"_s,
                               u"isHidden"_s,
                               u"orientation"_s,
                               u"duration"_s,
                               u"assetSubtype"_s,
                               u"assetSubtypeV2"_s,
                               u"assetHDRType"_s,
                               u"burstFlags"_s,
                               u"burstFlagsExt"_s,
                               u"burstId"_s,
                               u"captionEnc"_s,
                               u"locationEnc"_s,
                               u"locationV2Enc"_s,
                               u"locationLatitude"_s,
                               u"locationLongitude"_s,
                               u"adjustmentType"_s,
                               u"timeZoneOffset"_s,
                               u"vidComplDurValue"_s,
                               u"vidComplDurScale"_s,
                               u"vidComplDispValue"_s,
                               u"vidComplDispScale"_s,
                               u"vidComplVisibilityState"_s,
                               u"customRenderedValue"_s,
                               u"containerId"_s,
                               u"itemId"_s,
                               u"position"_s,
                               u"isKeyAsset"_s};
        for (const QString &k : rest) {
            a.append(k);
        }
        return a;
    }();
    return keys;
}

} // namespace icloud::PhotosParser
