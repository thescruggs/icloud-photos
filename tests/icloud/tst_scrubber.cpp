// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/jsonscrubber.h>
#include <icloud/photosparser.h>

#include "fakephotos.h"

#include <QJsonDocument>
#include <QTest>

using namespace icloud;
using namespace fake;

namespace
{

/// Every string inside \a json, plus the base64-decoded content of strings that decode.
QStringList allStrings(const QJsonValue &v)
{
    QStringList out;
    if (v.isString()) {
        out << v.toString();
        const auto dec = QByteArray::fromBase64Encoding(v.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (dec) {
            out << QString::fromUtf8(dec.decoded);
        }
    } else if (v.isArray()) {
        for (const auto &e : v.toArray()) {
            out += allStrings(e);
        }
    } else if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            out << it.key();
            out += allStrings(it.value());
        }
    }
    return out;
}

} // namespace

class TestScrubber : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void noSecretSurvives()
    {
        PhotoSpec s;
        s.asset = u"SECRETASSET-1111-2222"_s;
        s.master = u"SECRETMASTER+abc/def"_s;
        s.filename = u"GrandmaSecretBirthday.HEIC"_s;
        s.caption = u"CaptionSecretWords"_s;
        s.withLocation = true;
        s.kind = PhotoSpec::Live;
        s.zone = u"SharedSync-SECRETZONE-9999"_s;
        QJsonObject asset = assetRecord(s);
        QJsonObject master = masterRecord(s);
        // owner / device / user ids as CloudKit returns them
        asset.insert(u"created"_s, QJsonObject{{u"timestamp"_s, 1533021772096.0}, {u"userRecordName"_s, u"_ownerSECRET"_s}, {u"deviceID"_s, u"DEVICESECRET"_s}});
        const QJsonObject album = albumRecord(u"ALBUMSECRET-1"_s, u"AlbumTitleSecret"_s, 0, u"FOLDERSECRET"_s);
        const QJsonObject response{
            {u"records"_s, QJsonArray{master, asset, album, relationRecord(s.asset, u"ALBUMSECRET-1"_s, 7)}},
            {u"syncToken"_s, u"TOKENSECRET=="_s},
            {u"continuationMarker"_s, u"MARKERSECRET"_s},
        };
        const QJsonObject request{
            {u"query"_s,
             QJsonObject{{u"recordType"_s, u"CPLContainerRelationLiveByAssetDate"_s},
                         {u"filterBy"_s,
                          QJsonArray{QJsonObject{{u"fieldName"_s, u"parentId"_s},
                                                 {u"comparator"_s, u"EQUALS"_s},
                                                 {u"fieldValue"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, u"ALBUMSECRET-1"_s}}}},
                                     QJsonObject{{u"fieldName"_s, u"direction"_s},
                                                 {u"comparator"_s, u"EQUALS"_s},
                                                 {u"fieldValue"_s, QJsonObject{{u"type"_s, u"STRING"_s}, {u"value"_s, u"ASCENDING"_s}}}}}}}},
            {u"zoneID"_s, QJsonObject{{u"zoneName"_s, s.zone}, {u"ownerRecordName"_s, u"_ownerSECRET"_s}}},
            {u"records"_s, QJsonArray{QJsonObject{{u"recordName"_s, u"LOOKUPSECRET"_s}}}},
            {u"batch"_s,
             QJsonArray{QJsonObject{{u"query"_s,
                                     QJsonObject{{u"recordType"_s, u"HyperionIndexCountLookup"_s},
                                                 {u"filterBy"_s,
                                                  QJsonObject{{u"fieldName"_s, u"indexCountID"_s},
                                                              {u"comparator"_s, u"IN"_s},
                                                              {u"fieldValue"_s,
                                                               QJsonObject{{u"type"_s, u"STRING_LIST"_s},
                                                                           {u"value"_s,
                                                                            QJsonArray{u"CPLContainerRelationNotDeletedByAssetDate:ALBUMSECRET-1"_s,
                                                                                       u"CPLAssetInSmartAlbumByAssetDate:Favorite"_s}}}}}}}}}}},
        };

        const JsonScrubber scrubber(QByteArray("fixed test key"));
        const QByteArray out = scrubber.scrubJson(QJsonDocument(response).toJson()) + scrubber.scrubJson(QJsonDocument(request).toJson());
        const QStringList strings = allStrings(QJsonDocument::fromJson(scrubber.scrubJson(QJsonDocument(response).toJson())).object())
            + allStrings(QJsonDocument::fromJson(scrubber.scrubJson(QJsonDocument(request).toJson())).object());
        const QString everything = QString::fromUtf8(out) + u'\n' + strings.join(u'\n');

        const QStringList secrets{u"SECRET"_s,
                                  u"Grandma"_s,
                                  u"Birthday"_s,
                                  u"Caption"_s,
                                  u"AlbumTitle"_s,
                                  u"icloud-content.com/B/CLIVE"_s,
                                  u"AkE7VTGas3vhs1PY"_s,
                                  u"dfGRo"_s,
                                  u"k+e8PCUMkDF5KRnurRqH4g=="_s,
                                  u"AeFBBYsTaK2qkoE8rGNy"_s,
                                  u"_owner123"_s};
        for (const QString &secret : secrets) {
            QVERIFY2(!everything.contains(secret), qPrintable(u"survived: "_s + secret));
        }
        // The location plist is gone: only the magic remains, no coordinates.
        const auto loc = PhotosParser::decodeLocation(locationEncValue().toLatin1());
        QVERIFY(loc); // the input was decodable...
        QVERIFY(!everything.contains(locationEncValue()));
        QVERIFY(!everything.contains(u"37.7749"_s));

        // Protocol words survive.
        for (const QString &kept : {u"CPLMaster"_s,
                                    u"CPLAsset"_s,
                                    u"CPLAlbum"_s,
                                    u"ASSETID"_s,
                                    u"ENCRYPTED_BYTES"_s,
                                    u"public.heic"_s,
                                    u"com.apple.quicktime-movie"_s,
                                    u"ASCENDING"_s,
                                    u"parentId"_s,
                                    u"SharedSync-"_s,
                                    u"CPLContainerRelationNotDeletedByAssetDate:"_s,
                                    u"CPLAssetInSmartAlbumByAssetDate:Favorite"_s,
                                    u"cvws.icloud-content.com"_s,
                                    u"${f}"_s}) {
            QVERIFY2(everything.contains(kept), qPrintable(u"lost: "_s + kept));
        }
        // Filenames keep their extension; numbers are kept.
        QVERIFY(strings.filter(u".HEIC"_s).size() >= 1);
        QVERIFY(everything.contains(u"1884695"_s));
    }

    void placeholdersAreConsistentAndShaped()
    {
        const JsonScrubber a(QByteArray("k1"));
        const QString name = u"F2A23C38-0020-42FE-A273-2923ADE3CAED"_s;
        const QString p = a.placeholder(name);
        QCOMPARE(p, a.placeholder(name));
        QCOMPARE(p.size(), name.size());
        QCOMPARE(p.count(u'-'), 4);
        QVERIFY(p != name);
        const JsonScrubber b(QByteArray("k2"));
        QVERIFY(b.placeholder(name) != p);
        // Same record name in two places maps to the same placeholder.
        const QJsonObject in{{u"recordName"_s, name}, {u"masterRef"_s, QJsonObject{{u"value"_s, QJsonObject{{u"recordName"_s, name}}}}}};
        const QJsonObject out = a.scrub(in).toObject();
        QCOMPARE(out.value("recordName"_L1).toString(), out.value("masterRef"_L1).toObject().value("value"_L1).toObject().value("recordName"_L1).toString());
    }

    void scrubsUrls()
    {
        const JsonScrubber s(QByteArray("k"));
        const QString url = s.scrubUrl(cdnUrl(u"AY6c+BsE0jjaXx9tmVGJM1D2VcEO"_s));
        QVERIFY(url.startsWith(u"https://cvws.icloud-content.com/B/"_s));
        QVERIFY(url.contains(u"/${f}?"_s));
        QVERIFY(!url.contains(u"AY6c"_s));
        QVERIFY(url.contains(u"o="_s) && url.contains(u"e="_s));
        QCOMPARE(s.scrubUrl(u"https://evil.example.com/x"_s).contains(u"evil"_s), false);
    }

    void sharedAlbumAnswersAreScrubbed()
    {
        // A legacy webgetalbumslist answer (keys from pyicloud shared_streams.py:72-86)
        // and a CloudKit share record with its title.
        const QJsonObject streams{
            {u"albums"_s,
             QJsonArray{QJsonObject{{u"albumguid"_s, u"GUIDSECRET-1234"_s},
                                    {u"albumctag"_s, u"CTAGSECRET"_s},
                                    {u"albumlocation"_s, u"https://p42-sharedstreams.icloud.com:443/123456789/sharedstreams/"_s},
                                    {u"publicurl"_s, u"https://www.icloud.com/sharedalbum/#PUBLICSECRET"_s},
                                    {u"ownerdsid"_s, u"987654321"_s},
                                    {u"sharingtype"_s, u"owned"_s},
                                    {u"attributes"_s, QJsonObject{{u"name"_s, u"WeddingSecretTitle"_s}, {u"creationDate"_s, u"1609459200000"_s}}}}}}};
        const QJsonObject share{
            {u"records"_s,
             QJsonArray{QJsonObject{{u"recordName"_s, u"cloudkit.zoneshare"_s},
                                    {u"recordType"_s, u"cloudkit.share"_s},
                                    {u"fields"_s, QJsonObject{{u"cloudkit.title"_s, QJsonObject{{u"value"_s, u"HikingSecretTitle"_s}, {u"type"_s, u"STRING"_s}}}}},
                                    {u"zoneID"_s, QJsonObject{{u"zoneName"_s, u"SharedCollection-ZONESECRET"_s}}}}}}};
        const JsonScrubber scrubber(QByteArray("fixed test key"));
        const QJsonObject a = QJsonDocument::fromJson(scrubber.scrubJson(QJsonDocument(streams).toJson())).object();
        const QJsonObject b = QJsonDocument::fromJson(scrubber.scrubJson(QJsonDocument(share).toJson())).object();
        const QString everything = (allStrings(a) + allStrings(b)).join(u'\n');
        for (const QString &secret : {u"SECRET"_s, u"123456789"_s, u"987654321"_s, u"Wedding"_s, u"Hiking"_s}) {
            QVERIFY2(!everything.contains(secret), qPrintable(u"survived: "_s + secret));
        }
        for (const QString &kept : {u"owned"_s, u"albumguid"_s, u"cloudkit.title"_s, u"cloudkit.share"_s, u"SharedCollection-"_s}) {
            QVERIFY2(everything.contains(kept), qPrintable(u"lost: "_s + kept));
        }
    }

    void nonJsonBody()
    {
        const JsonScrubber s;
        QVERIFY(s.scrubJson("\xff\xd8 jpeg bytes").contains("non-JSON"));
    }
};

QTEST_GUILESS_MAIN(TestScrubber)
#include "tst_scrubber.moc"
