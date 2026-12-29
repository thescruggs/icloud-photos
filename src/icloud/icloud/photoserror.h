// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QMetaType>
#include <QString>

namespace icloud
{

/// Why a PhotosClient request failed.
struct PhotosError {
    enum class Kind {
        None,
        /// No response (DNS, TLS, timeout...). Retried a few times before reporting.
        Network,
        /// 401/421 or AUTHENTICATION_*: sign in again. The client stops until reset().
        SessionExpired,
        /// 429/503 or THROTTLED/TRY_AGAIN_LATER/ZONE_BUSY still failing after the retries.
        RateLimited,
        /// 5xx still failing after the retries.
        ServerError,
        /// ZONE_NOT_FOUND.
        ZoneNotFound,
        /// The sync token was refused (CHANGE_TOKEN_EXPIRED): re-index the zone.
        SyncTokenExpired,
        /// CheckIndexingState did not say FINISHED.
        IndexingNotFinished,
        /// The answer could not be understood (bad JSON, unexpected shape or status).
        Protocol,
        /// The request was cancelled (cancelAll(), or the client was destroyed).
        Cancelled,

        // --- writes (records/modify, upload) ---------------------------------
        /// A record's change tag is stale (serverErrorCode CONFLICT): refresh it and retry.
        Conflict,
        /// Some records of a batch were applied and others were not (see ModifyResult).
        PartialFailure,
        /// The record to change does not exist (NOT_FOUND).
        NotFound,
        /// The server refused the change for another reason (see serverErrorCode).
        Rejected,
        /// A write was sent but no answer arrived (network error, 5xx): it may or
        /// may not have been applied. Never retried automatically; refresh first.
        OutcomeUnknown,
        /// The operation is not offered for this zone or item (e.g. Shared Library
        /// items you joined); nothing was sent.
        Unsupported,
        /// The arguments were refused before anything was sent (empty name, bad file...).
        InvalidInput,

        /// The account's sign-in did not offer the web service a call needs
        /// (e.g. no "sharedstreams" in the webservices map); nothing was sent.
        ServiceUnavailable,
    };

    Kind kind = Kind::None;
    int httpStatus = 0;
    QString serverErrorCode; ///< CloudKit serverErrorCode, if any
    QString message; ///< short English text; never contains tokens, URLs or record data
    int retryAfterMs = -1; ///< from Retry-After / retryAfter, when given

    bool isError() const
    {
        return kind != Kind::None;
    }
    static PhotosError make(Kind kind, QString message, int httpStatus = 0, QString serverErrorCode = {})
    {
        PhotosError e;
        e.kind = kind;
        e.message = std::move(message);
        e.httpStatus = httpStatus;
        e.serverErrorCode = std::move(serverErrorCode);
        return e;
    }
    /// e.g. "RateLimited (HTTP 429, THROTTLED): ..."
    QString toString() const;
    static QString kindName(Kind kind);
};

/// A value or an error.
template<typename T>
struct PhotosResult {
    PhotosError error;
    T value{};

    bool ok() const
    {
        return !error.isError();
    }
};

} // namespace icloud

Q_DECLARE_METATYPE(icloud::PhotosError)
