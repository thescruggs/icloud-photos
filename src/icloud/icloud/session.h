// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/autherror.h>
#include <icloud/sessiondata.h>
#include <icloud/transport.h>

#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QUrl>
#include <QVariantList>

#include <functional>
#include <memory>

namespace icloud
{

/// A trusted phone number offered for SMS delivery of the 2FA code.
struct TrustedPhoneNumber {
    Q_GADGET
    Q_PROPERTY(int id MEMBER id)
    Q_PROPERTY(QString obfuscatedNumber MEMBER obfuscatedNumber)
    Q_PROPERTY(QString pushMode MEMBER pushMode)
public:
    int id = 0;
    /// As Apple shows it, e.g. "(•••) •••-••80". Not secret.
    QString obfuscatedNumber;
    /// "sms" or "voice".
    QString pushMode;
    /// Apple's "nonFTEU" flag, echoed back when requesting an SMS: -1 absent, 0 false, 1 true.
    int nonFteu = -1;
};

/// Result of an authenticated request made through Session.
struct ApiResponse {
    int status = 0;
    HttpHeaders headers;
    QByteArray body;
    /// Parsed body when it is JSON, otherwise null.
    QJsonDocument json;
    /// Kind None on 2xx. Otherwise Network, SessionExpired (401/421),
    /// AccountLocked, RateLimited (429/503), ServerError (5xx), Cancelled, or
    /// ProtocolChanged for any other status (inspect status/json for details).
    AuthError error;

    bool ok() const
    {
        return !error.isError();
    }
};

/// Options for Session::request().
struct RequestOptions {
    /// Append clientBuildNumber, clientMasteringNumber, clientId and dsid to the query.
    bool addClientParams = true;
    /// Send the session's iCloud cookies. Disable for pre-signed content URLs.
    bool sendCookies = true;
    QByteArray accept = QByteArrayLiteral("application/json");
    QByteArray contentType = QByteArrayLiteral("text/plain");
    HttpHeaders extraHeaders;
};

/**
 * An iCloud web session: Apple ID sign-in (SRP-6a + two-factor), session
 * restore, sign-out, and authenticated requests to the iCloud web services.
 *
 * Fully asynchronous; every operation reports through signals. The password
 * is reduced to its SHA-256 digest as soon as signIn() is called and that is
 * wiped once the SRP proof is computed. Nothing secret is ever logged.
 *
 * Persistence is the caller's job: listen to sessionDataChanged(), store
 * sessionData() securely, and pass it to restore() on the next start.
 */
class Session : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)
    Q_PROPERTY(QString accountName READ accountName NOTIFY accountNameChanged)
    Q_PROPERTY(QVariantList trustedPhoneNumbers READ trustedPhoneNumbersVariant NOTIFY twoFactorRequired)
    Q_PROPERTY(CodeDelivery codeDelivery READ codeDelivery NOTIFY codeDeliveryChanged)
    Q_PROPERTY(int codeLength READ codeLength NOTIFY twoFactorRequired)
public:
    enum class State {
        SignedOut,
        /// restore() is validating a saved session.
        Restoring,
        /// signIn() is running (SRP, accountLogin, fetching the 2FA challenge).
        SigningIn,
        /// Waiting for submitTwoFactorCode() (or requestSmsCode()).
        AwaitingTwoFactor,
        /// A submitted code is being checked and the session trusted.
        VerifyingCode,
        SignedIn,
    };
    Q_ENUM(State)

    /// Where the code the user is about to type was sent.
    enum class CodeDelivery {
        /// A prompt on the account's trusted Apple devices.
        TrustedDevice,
        /// A text message to smsPhoneNumberId().
        Sms,
    };
    Q_ENUM(CodeDelivery)

    using ApiCallback = std::function<void(const ApiResponse &)>;

    /// Uses a NetworkTransport when \a transport is null. Takes ownership of
    /// \a transport if it has no parent.
    explicit Session(Transport *transport = nullptr, QObject *parent = nullptr);
    ~Session() override;

    State state() const;
    /// True while a request of the sign-in state machine is in flight.
    bool isBusy() const;
    QString accountName() const;

    /**
     * Start a password sign-in. Makes exactly one password attempt; never
     * retries on its own. If a session for the same Apple ID was restored
     * earlier, its trust token is sent so Apple may skip 2FA.
     * Allowed in SignedOut and AwaitingTwoFactor (restarts); ignored otherwise.
     */
    Q_INVOKABLE void signIn(const QString &appleId, const QString &password);
    /// Submit the 6-digit code. Emits twoFactorCodeRejected() and stays in
    /// AwaitingTwoFactor if Apple rejects it.
    Q_INVOKABLE void submitTwoFactorCode(const QString &code);
    /// Ask Apple to text a code to one of trustedPhoneNumbers(). Subsequent
    /// submitTwoFactorCode() calls verify against that number.
    Q_INVOKABLE void requestSmsCode(int phoneNumberId);
    /// Abandon a sign-in or restore in progress (emits signInFailed/restoreFailed with Cancelled).
    Q_INVOKABLE void cancel();
    /// Log out on the server (best effort), forget all tokens, cookies and the
    /// trust token, then emit sessionDataChanged() and signedOut().
    Q_INVOKABLE void signOut();

    /**
     * End the web session without signing out: forget the session token, the
     * iCloud cookies and the account information, but keep the Apple ID, the
     * trust token and Apple's sign-in cookies, so the next signIn() for the
     * same Apple ID can skip two-factor authentication. Sends nothing.
     * Allowed in SignedIn, Restoring and SignedOut; goes to SignedOut and
     * emits sessionDataChanged() (never signedOut()).
     */
    Q_INVOKABLE void expireSession();

    /**
     * Resume a saved session: POST /validate; if that is refused, try
     * accountLogin with the saved session token. Emits signedIn() or
     * restoreFailed(). On failure the data is kept (cookies, trust token) so
     * a following signIn() for the same Apple ID can skip 2FA.
     * Allowed in SignedOut and SignedIn (re-validation).
     */
    void restore(const SessionData &data);
    /// Snapshot of the current cookies and tokens.
    SessionData sessionData() const;

    QList<TrustedPhoneNumber> trustedPhoneNumbers() const;
    QVariantList trustedPhoneNumbersVariant() const;
    CodeDelivery codeDelivery() const;
    int smsPhoneNumberId() const;
    int codeLength() const;

    // ---- Signed-in account information -------------------------------------

    /// dsInfo.dsid; empty unless signed in.
    QString dsid() const;
    /// The dsInfo object from accountLogin/validate (names, Apple ID aliases...).
    QJsonObject accountInfo() const;
    /// The full webservices map.
    QJsonObject webservices() const;
    /// URL of webservice \a key (e.g. "ckdatabasews"); invalid if missing or not HTTPS.
    QUrl webserviceUrl(const QString &key) const;

    // ---- Authenticated requests (for the CloudKit photos client) -----------

    /**
     * Send a request carrying the session cookies, the iCloud Origin/Referer
     * and (by default) the clientBuildNumber/clientMasteringNumber/clientId/
     * dsid query parameters. \a callback runs asynchronously, and only if
     * \a context is still alive. Fails with SessionExpired when not signed in.
     * A 401/421 answer also emits sessionExpired().
     */
    void request(const QByteArray &method,
                 const QUrl &url,
                 const QByteArray &body,
                 QObject *context,
                 ApiCallback callback,
                 const RequestOptions &options = {});
    void getJson(const QUrl &url, QObject *context, ApiCallback callback);
    /// POST \a body serialised compactly (Content-Type text/plain, as icloud.com does).
    void postJson(const QUrl &url, const QJsonValue &body, QObject *context, ApiCallback callback);

    /// When Apple refuses the first signin/init with -900007, send a second
    /// init with a fresh key (the browser and icloudpd do this). No password
    /// proof is sent by init. Default: true.
    void setRetryRefusedInit(bool retry);

    /// Delay before sessionDataChanged() is emitted for cookie updates made by
    /// authenticated requests while signed in (default 2000 ms).
    void setPersistDelay(int milliseconds);

Q_SIGNALS:
    void stateChanged(icloud::Session::State state);
    void busyChanged(bool busy);
    void accountNameChanged();
    /// Sign-in needs a verification code. trustedPhoneNumbers() and codeDelivery() are set.
    void twoFactorRequired();
    /// The submitted code was wrong (or could not be checked); enter another one.
    void twoFactorCodeRejected(const icloud::AuthError &error);
    void codeDeliveryChanged();
    /// An SMS code was requested successfully.
    void smsCodeSent(int phoneNumberId);
    void smsCodeRequestFailed(const icloud::AuthError &error);
    void signedIn();
    void signInFailed(const icloud::AuthError &error);
    void restoreFailed(const icloud::AuthError &error);
    void signedOut();
    /// An authenticated request was answered with 401/421.
    void sessionExpired();
    /// sessionData() changed and should be persisted (or deleted when empty).
    void sessionDataChanged();

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace icloud

Q_DECLARE_METATYPE(icloud::TrustedPhoneNumber)
