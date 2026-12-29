// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QJsonObject>
#include <QList>
#include <QNetworkCookie>
#include <QString>

#include <optional>

namespace icloud
{

/**
 * Everything needed to resume an iCloud web session without the password:
 * the idmsa session headers, the session and trust tokens, and all cookies
 * (including session cookies). Treat the whole value as a secret; store it
 * in the keyring, never in a plain config file.
 */
struct SessionData {
    static constexpr int kFormatVersion = 1;

    /// Normalised Apple ID (trimmed, lower case) the session belongs to.
    QString accountName;
    /// Random per-installation OAuth state / frame id ("auth-<uuid>").
    QString clientId;
    /// X-Apple-Session-Token (dsWebAuthToken for accountLogin).
    QString sessionToken;
    /// X-Apple-TwoSV-Trust-Token: lets a later password sign-in skip 2FA.
    QString trustToken;
    /// X-Apple-ID-Account-Country.
    QString accountCountry;
    /// X-Apple-ID-Session-Id.
    QString sessionId;
    /// scnt.
    QString scnt;
    /// X-Apple-Auth-Attributes.
    QString authAttributes;
    /// Every cookie, including ones without an expiry date.
    QList<QNetworkCookie> cookies;
    /// dsInfo.dsid of the last successful sign-in or restore (empty before).
    /// Lets the app find the account's local library before the session is
    /// validated (e.g. when starting offline). Optional in the JSON form.
    QString dsid;

    bool isEmpty() const;
    QJsonObject toJson() const;
    /// Returns std::nullopt for an unknown format version or a malformed object.
    static std::optional<SessionData> fromJson(const QJsonObject &json);

    bool operator==(const SessionData &other) const;
};

} // namespace icloud
