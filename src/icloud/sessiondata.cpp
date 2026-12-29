// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/autherror.h>
#include <icloud/sessiondata.h>

#include <QJsonArray>
#include <QMetaEnum>

namespace icloud
{

QString AuthError::toString() const
{
    const char *name = QMetaEnum::fromType<Kind>().valueToKey(int(kind));
    QString out = QString::fromLatin1(name ? name : "Unknown");
    QStringList details;
    if (httpStatus) {
        details << QStringLiteral("HTTP %1").arg(httpStatus);
    }
    if (!appleCode.isEmpty()) {
        details << appleCode;
    }
    if (!details.isEmpty()) {
        out += QStringLiteral(" (") + details.join(QStringLiteral(", ")) + QLatin1Char(')');
    }
    if (!message.isEmpty()) {
        out += QStringLiteral(": ") + message;
    }
    return out;
}

bool SessionData::isEmpty() const
{
    return sessionToken.isEmpty() && trustToken.isEmpty() && cookies.isEmpty();
}

QJsonObject SessionData::toJson() const
{
    QJsonArray cookieArray;
    for (const QNetworkCookie &c : cookies) {
        QJsonObject o;
        o[QStringLiteral("name")] = QString::fromLatin1(c.name().toBase64());
        o[QStringLiteral("value")] = QString::fromLatin1(c.value().toBase64());
        o[QStringLiteral("domain")] = c.domain();
        o[QStringLiteral("path")] = c.path();
        if (c.expirationDate().isValid()) {
            o[QStringLiteral("expires")] = c.expirationDate().toUTC().toString(Qt::ISODate);
        }
        o[QStringLiteral("secure")] = c.isSecure();
        o[QStringLiteral("httpOnly")] = c.isHttpOnly();
        cookieArray.append(o);
    }
    return QJsonObject{
        {QStringLiteral("version"), kFormatVersion},
        {QStringLiteral("accountName"), accountName},
        {QStringLiteral("clientId"), clientId},
        {QStringLiteral("sessionToken"), sessionToken},
        {QStringLiteral("trustToken"), trustToken},
        {QStringLiteral("accountCountry"), accountCountry},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("scnt"), scnt},
        {QStringLiteral("authAttributes"), authAttributes},
        {QStringLiteral("cookies"), cookieArray},
        {QStringLiteral("dsid"), dsid},
    };
}

std::optional<SessionData> SessionData::fromJson(const QJsonObject &json)
{
    if (json.value(QStringLiteral("version")).toInt(-1) != kFormatVersion) {
        return std::nullopt;
    }
    const QJsonValue cookiesValue = json.value(QStringLiteral("cookies"));
    if (!cookiesValue.isUndefined() && !cookiesValue.isArray()) {
        return std::nullopt;
    }
    SessionData d;
    d.accountName = json.value(QStringLiteral("accountName")).toString();
    d.clientId = json.value(QStringLiteral("clientId")).toString();
    d.sessionToken = json.value(QStringLiteral("sessionToken")).toString();
    d.trustToken = json.value(QStringLiteral("trustToken")).toString();
    d.accountCountry = json.value(QStringLiteral("accountCountry")).toString();
    d.sessionId = json.value(QStringLiteral("sessionId")).toString();
    d.scnt = json.value(QStringLiteral("scnt")).toString();
    d.authAttributes = json.value(QStringLiteral("authAttributes")).toString();
    d.dsid = json.value(QStringLiteral("dsid")).toString();
    const QJsonArray array = cookiesValue.toArray();
    for (const QJsonValue &v : array) {
        if (!v.isObject()) {
            return std::nullopt;
        }
        const QJsonObject o = v.toObject();
        QNetworkCookie c(QByteArray::fromBase64(o.value(QStringLiteral("name")).toString().toLatin1()),
                         QByteArray::fromBase64(o.value(QStringLiteral("value")).toString().toLatin1()));
        if (c.name().isEmpty()) {
            return std::nullopt;
        }
        c.setDomain(o.value(QStringLiteral("domain")).toString());
        c.setPath(o.value(QStringLiteral("path")).toString());
        const QString expires = o.value(QStringLiteral("expires")).toString();
        if (!expires.isEmpty()) {
            c.setExpirationDate(QDateTime::fromString(expires, Qt::ISODate));
        }
        c.setSecure(o.value(QStringLiteral("secure")).toBool());
        c.setHttpOnly(o.value(QStringLiteral("httpOnly")).toBool());
        d.cookies.append(c);
    }
    return d;
}

bool SessionData::operator==(const SessionData &o) const
{
    if (accountName != o.accountName || clientId != o.clientId || sessionToken != o.sessionToken || trustToken != o.trustToken
        || accountCountry != o.accountCountry || sessionId != o.sessionId || scnt != o.scnt || authAttributes != o.authAttributes
        || dsid != o.dsid || cookies.size() != o.cookies.size()) {
        return false;
    }
    for (qsizetype i = 0; i < cookies.size(); ++i) {
        const QNetworkCookie &a = cookies[i];
        const QNetworkCookie &b = o.cookies[i];
        if (!a.hasSameIdentifier(b) || a.value() != b.value() || a.isSecure() != b.isSecure() || a.isHttpOnly() != b.isHttpOnly()
            || a.expirationDate().toUTC().toSecsSinceEpoch() != b.expirationDate().toUTC().toSecsSinceEpoch()
            || a.expirationDate().isValid() != b.expirationDate().isValid()) {
            return false;
        }
    }
    return true;
}

} // namespace icloud
