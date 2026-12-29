// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/jsonscrubber.h>

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QSet>
#include <QUrlQuery>

using namespace Qt::StringLiterals;

namespace icloud
{
namespace
{

const QSet<QString> &safeStringKeys()
{
    static const QSet<QString> s{
        u"recordType"_s,
        u"type"_s,
        u"zoneType"_s,
        u"comparator"_s,
        u"fieldName"_s,
        u"serverErrorCode"_s,
        u"operationType"_s,
        u"action"_s,
        u"sharingtype"_s, // shared streams: "owned" and the like
    };
    return s;
}

/// Fields whose "value" is a protocol word, not user data.
bool isSafeFieldValue(const QString &field)
{
    static const QSet<QString> s{u"itemType"_s, u"adjustmentType"_s, u"state"_s, u"error"_s};
    return s.contains(field) || field.endsWith("FileType"_L1);
}

const QSet<QString> &safeFilterFields()
{
    static const QSet<QString> s{u"direction"_s, u"smartAlbum"_s};
    return s;
}

} // namespace

JsonScrubber::JsonScrubber(const QByteArray &key)
    : m_key(key)
{
    if (m_key.isEmpty()) {
        m_key.resize(32);
        QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(m_key.data()), 8);
    }
}

QString JsonScrubber::placeholder(const QString &value) const
{
    if (value.isEmpty()) {
        return value;
    }
    QByteArray stream;
    int counter = 0;
    QString out;
    out.reserve(value.size());
    int pos = 0;
    for (const QChar c : value) {
        if (pos >= stream.size()) {
            QMessageAuthenticationCode mac(QCryptographicHash::Sha256, m_key);
            mac.addData(value.toUtf8());
            mac.addData(QByteArray::number(counter++));
            stream += mac.result();
        }
        const quint8 b = quint8(stream.at(pos++));
        if (c >= u'0' && c <= u'9') {
            out += QChar(u'0' + b % 10);
        } else if (c >= u'a' && c <= u'z') {
            out += QChar(u'a' + b % 26);
        } else if (c >= u'A' && c <= u'Z') {
            out += QChar(u'A' + b % 26);
        } else if (c.isLetterOrNumber()) {
            out += QChar(u'x');
        } else {
            out += c;
        }
    }
    return out;
}

QString JsonScrubber::scrubZoneName(const QString &name) const
{
    if (name == "PrimarySync"_L1) {
        return name;
    }
    for (const auto prefix : {"SharedSync-"_L1, "SharedCollection-"_L1, "PrimarySync"_L1}) {
        if (name.startsWith(prefix)) {
            return prefix + placeholder(name.mid(prefix.size()));
        }
    }
    return placeholder(name);
}

QString JsonScrubber::scrubIndexId(const QString &id) const
{
    // "CPLAssetInSmartAlbumByAssetDate:Favorite" is a protocol word; the
    // part after the colon of a container relation id is an album record name.
    const qsizetype colon = id.indexOf(u':');
    if (colon < 0) {
        return id;
    }
    const QString head = id.left(colon);
    if (head.startsWith("CPLContainerRelation"_L1)) {
        return head + u':' + placeholder(id.mid(colon + 1));
    }
    return id;
}

QString JsonScrubber::scrubUrl(const QString &url) const
{
    const QUrl u(url);
    if (!u.isValid() || u.host().isEmpty()) {
        return placeholder(url);
    }
    const QString host = u.host();
    const bool appleHost = host.endsWith(".icloud-content.com"_L1) || host.endsWith(".icloud.com"_L1) || host.endsWith(".apple.com"_L1);
    QStringList segments = u.path(QUrl::FullyDecoded).split(u'/');
    for (QString &s : segments) {
        if (s.isEmpty() || s == "${f}"_L1 || s == "B"_L1) {
            continue;
        }
        s = placeholder(s);
    }
    // Built by hand: QUrl would percent-encode the "${f}" placeholder.
    QString out = u.scheme() + u"://"_s + (appleHost ? host : u"host.example.invalid"_s) + segments.join(u'/');
    const auto items = QUrlQuery(u).queryItems(QUrl::FullyDecoded);
    QStringList query;
    for (const auto &item : items) {
        query << item.first + u'=' + placeholder(item.second);
    }
    if (!query.isEmpty()) {
        out += u'?' + query.join(u'&');
    }
    return out;
}

QString JsonScrubber::scrubEncoded(const QString &fieldName, const QString &base64) const
{
    const auto decoded = QByteArray::fromBase64Encoding(base64.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) {
        return placeholder(base64);
    }
    const QByteArray bytes = *decoded;
    if (bytes.startsWith("bplist")) {
        QByteArray masked = bytes.left(8);
        masked.append(QByteArray(bytes.size() - masked.size(), '\0'));
        return QString::fromLatin1(masked.toBase64());
    }
    QString text = QString::fromUtf8(bytes);
    if (fieldName == "filenameEnc"_L1) {
        const qsizetype dot = text.lastIndexOf(u'.');
        if (dot > 0 && text.size() - dot <= 6) {
            text = placeholder(text.left(dot)) + text.mid(dot);
        } else {
            text = placeholder(text);
        }
    } else {
        text = placeholder(text);
    }
    return QString::fromLatin1(text.toUtf8().toBase64());
}

QJsonValue JsonScrubber::scrubField(const QString &name, const QJsonObject &field) const
{
    QJsonObject out;
    for (auto it = field.begin(); it != field.end(); ++it) {
        const QJsonValue v = it.value();
        if (it.key() != "value"_L1) {
            out.insert(it.key(), scrubValue(v, it.key()));
            continue;
        }
        if (v.isString()) {
            if (isSafeFieldValue(name)) {
                out.insert(it.key(), v);
            } else if (name.endsWith("Enc"_L1)) {
                out.insert(it.key(), scrubEncoded(name, v.toString()));
            } else {
                out.insert(it.key(), placeholder(v.toString()));
            }
        } else if (v.isArray() && name == "indexCountID"_L1) {
            QJsonArray arr;
            for (const QJsonValue &e : v.toArray()) {
                arr.append(e.isString() ? QJsonValue(scrubIndexId(e.toString())) : e);
            }
            out.insert(it.key(), arr);
        } else {
            out.insert(it.key(), scrubValue(v, it.key()));
        }
    }
    return out;
}

QJsonValue JsonScrubber::scrubFields(const QJsonObject &fields) const
{
    QJsonObject out;
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        if (it.value().isObject()) {
            out.insert(it.key(), scrubField(it.key(), it.value().toObject()));
        } else {
            out.insert(it.key(), scrubValue(it.value(), it.key()));
        }
    }
    return out;
}

QJsonValue JsonScrubber::scrubFilter(const QJsonObject &filter) const
{
    const QString field = filter.value("fieldName"_L1).toString();
    QJsonObject out;
    for (auto it = filter.begin(); it != filter.end(); ++it) {
        if (it.key() == "fieldValue"_L1 && it.value().isObject()) {
            const QJsonObject fv = it.value().toObject();
            if (safeFilterFields().contains(field)) {
                out.insert(it.key(), fv);
            } else {
                out.insert(it.key(), scrubField(field, fv));
            }
        } else {
            out.insert(it.key(), scrubValue(it.value(), it.key()));
        }
    }
    return out;
}

QJsonValue JsonScrubber::scrubObject(const QJsonObject &object) const
{
    if (object.contains("fieldName"_L1) && object.contains("fieldValue"_L1)) {
        return scrubFilter(object);
    }
    QJsonObject out;
    for (auto it = object.begin(); it != object.end(); ++it) {
        const QString &k = it.key();
        if (k == "fields"_L1 && it.value().isObject()) {
            out.insert(k, scrubFields(it.value().toObject()));
        } else {
            out.insert(k, scrubValue(it.value(), k));
        }
    }
    return out;
}

QJsonValue JsonScrubber::scrubValue(const QJsonValue &value, const QString &key) const
{
    switch (value.type()) {
    case QJsonValue::Object:
        return scrubObject(value.toObject());
    case QJsonValue::Array: {
        QJsonArray out;
        for (const QJsonValue &v : value.toArray()) {
            out.append(scrubValue(v, key));
        }
        return out;
    }
    case QJsonValue::String: {
        const QString s = value.toString();
        if (safeStringKeys().contains(key)) {
            return s;
        }
        if (key == "zoneName"_L1) {
            return scrubZoneName(s);
        }
        if (key == "downloadURL"_L1 || key == "url"_L1 || key == "albumlocation"_L1 || key == "publicurl"_L1) {
            return scrubUrl(s);
        }
        if (key == "desiredKeys"_L1) {
            return s; // field names
        }
        return placeholder(s);
    }
    case QJsonValue::Double:
        // Account ids are numbers in some answers (shared streams "ownerdsid"): never keep them.
        if (key.compare("dsid"_L1, Qt::CaseInsensitive) == 0 || key.compare("ownerdsid"_L1, Qt::CaseInsensitive) == 0) {
            return placeholder(QString::number(qint64(value.toDouble())));
        }
        return value;
    default:
        return value;
    }
}

QJsonValue JsonScrubber::scrub(const QJsonValue &value) const
{
    return scrubValue(value, {});
}

QByteArray JsonScrubber::scrubJson(const QByteArray &json) const
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (err.error != QJsonParseError::NoError) {
        return "\"<non-JSON body of " + QByteArray::number(json.size()) + " bytes removed>\"\n";
    }
    QJsonDocument out;
    if (doc.isObject()) {
        out = QJsonDocument(scrub(doc.object()).toObject());
    } else {
        out = QJsonDocument(scrub(doc.array()).toArray());
    }
    return out.toJson(QJsonDocument::Indented);
}

} // namespace icloud
