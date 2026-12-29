// SPDX-License-Identifier: GPL-3.0-or-later
// Private: wire-format details of the icloud.com sign-in, kept apart from the
// state machine so they can be compared line by line with the references
// (icloudpd 1.37.0 src/pyicloud_ipd/base.py, pyicloud 2026.12.5 pyicloud/base.py).
#pragma once

#include <icloud/autherror.h>
#include <icloud/session.h>
#include <icloud/transport.h>

#include <QJsonValue>

#include <optional>

namespace icloud::authprotocol
{

inline constexpr char kAuthEndpoint[] = "https://idmsa.apple.com/appleauth/auth";
inline constexpr char kSetupEndpoint[] = "https://setup.icloud.com/setup/ws/1";
inline constexpr char kIdmsaOrigin[] = "https://idmsa.apple.com";
inline constexpr char kHomeOrigin[] = "https://www.icloud.com";
/// X-Apple-Widget-Key / X-Apple-OAuth-Client-Id of the icloud.com web client (both references).
inline constexpr char kWidgetKey[] = "d39ba9916b7251055b22c7f910e2ea796ee65e98b2ddecea8f5dde8d9d1a815d";
/// Desktop Chrome user agent, as icloudpd sends.
inline constexpr char kUserAgent[] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/138.0.0.0 Safari/537.36";
/// Query parameters for setup/CloudKit requests (pyicloud's current values).
inline constexpr char kClientBuildNumber[] = "2534Project66";
inline constexpr char kClientMasteringNumber[] = "2534B22";

enum class Step {
    SignInInit,
    SignInComplete,
    TwoFactor,
};

/// Whether the JSON body lists Apple service error \a code (serviceErrors or service_errors).
bool hasServiceError(const HttpResponse &response, const QString &code);

/// First Apple error code and message found in a JSON body.
struct AppleError {
    QString code;
    QString message;
};
AppleError appleError(const QByteArray &body);

/// Map a failed idmsa.apple.com response to an AuthError.
AuthError mapIdmsaError(const HttpResponse &response, Step step);
/// Map a failed setup.icloud.com / iCloud web service response to an AuthError.
AuthError mapSetupError(const HttpResponse &response);

struct InitChallenge {
    QByteArray salt;
    QByteArray serverPublic;
    QJsonValue c;
    int iterations = 0;
    QString protocol;
};
/// Parse a signin/init body; nullopt if any field is missing or of the wrong type.
std::optional<InitChallenge> parseInitResponse(const QByteArray &body);

struct TwoFactorOptions {
    QList<TrustedPhoneNumber> phones;
    bool hasTrustedDevices = true;
    bool securityKey = false;
    int codeLength = 6;
};
/// Parse GET /appleauth/auth: the HTML shell's boot_args script, or a JSON body.
TwoFactorOptions parseTwoFactorOptions(const QByteArray &body);

struct CodeVerdict {
    enum Outcome {
        Accepted,
        Rejected, ///< wrong code; the user may type another
        Fatal, ///< stop the sign-in
    };
    Outcome outcome = Fatal;
    AuthError error;
};
/// Judge the answer to POST verify/trusteddevice/securitycode or verify/phone/securitycode.
CodeVerdict evaluateCodeResponse(const HttpResponse &response, bool sms);

} // namespace icloud::authprotocol
