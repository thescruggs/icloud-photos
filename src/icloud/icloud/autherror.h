// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QMetaType>
#include <QObject>
#include <QString>

namespace icloud
{

/// Why a sign-in, restore, code check or authenticated request failed.
class AuthError
{
    Q_GADGET
    Q_PROPERTY(Kind kind MEMBER kind)
    Q_PROPERTY(int httpStatus MEMBER httpStatus)
    Q_PROPERTY(QString appleCode MEMBER appleCode)
    Q_PROPERTY(QString message MEMBER message)
public:
    enum class Kind {
        None,
        /// Apple ID or password rejected (idmsa 401, e.g. code -20101).
        BadCredentials,
        /// Account locked or disabled (service error -20209, or the code entry is locked).
        AccountLocked,
        /// The 6-digit verification code was rejected; another code may be entered.
        TwoFactorCodeWrong,
        /// No usable network or the request timed out; nothing was decided by Apple.
        Network,
        /// Apple answered with something this client does not understand.
        ProtocolChanged,
        /// Apple asked us to slow down (HTTP 429/503, -900007, too many codes).
        RateLimited,
        /// Apple's servers failed (other 5xx).
        ServerError,
        /// The saved session is no longer accepted; sign in with the password again.
        SessionExpired,
        /// The account needs something this client cannot do (security keys,
        /// legacy two-step verification, new terms, China mainland, iCloud setup).
        Unsupported,
        /// The operation was cancelled by the caller.
        Cancelled,
    };
    Q_ENUM(Kind)

    Kind kind = Kind::None;
    /// HTTP status of the response that caused the error, 0 if none.
    int httpStatus = 0;
    /// Apple's error code from the body, if any (e.g. "-20101"). Not secret.
    QString appleCode;
    /// Short English description for logs and as a fallback UI string.
    /// Never contains passwords, codes, tokens or cookies.
    QString message;

    bool isError() const
    {
        return kind != Kind::None;
    }
    static AuthError make(Kind kind, QString message, int httpStatus = 0, QString appleCode = {})
    {
        AuthError e;
        e.kind = kind;
        e.message = std::move(message);
        e.httpStatus = httpStatus;
        e.appleCode = std::move(appleCode);
        return e;
    }
    /// e.g. "BadCredentials (HTTP 401, -20101): Apple ID or password incorrect"
    QString toString() const;
};

} // namespace icloud

Q_DECLARE_METATYPE(icloud::AuthError)
