// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/autherror.h>
#include <icloud/session.h>

#include <QDateTime>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVariantList>

#include <optional>

class SecretStore;

/**
 * Owns the one icloud::Session of the app and drives the sign-in UI.
 *
 * At start() it reads the saved SessionData from the SecretStore and
 * restores it. It persists whatever the Session reports through
 * sessionDataChanged() and deletes the entry on sign-out. The password is
 * never stored: signIn() hands it straight to the Session.
 *
 * When the saved session cannot be checked because iCloud is unreachable,
 * the status is Offline: the app shows the local library of that account
 * (knownDsid()) and the restore is retried with a growing delay (and on
 * retry()). When the session expires for good, Session::expireSession()
 * keeps the trust token, so the password page does not lead to another
 * two-factor prompt.
 */
class AccountController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(Status status READ status NOTIFY statusChanged)
    Q_PROPERTY(bool busy READ isBusy NOTIFY statusChanged)
    Q_PROPERTY(bool signedIn READ isSignedIn NOTIFY statusChanged)
    Q_PROPERTY(bool offline READ isOffline NOTIFY statusChanged)
    Q_PROPERTY(QString appleId READ appleId NOTIFY appleIdChanged)
    Q_PROPERTY(QString accountName READ accountName NOTIFY appleIdChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    /// icloud::AuthError::Kind as int; 0 when there is no error.
    Q_PROPERTY(int errorKind READ errorKindInt NOTIFY errorChanged)
    Q_PROPERTY(bool canRetry READ canRetry NOTIFY errorChanged)
    Q_PROPERTY(QString lockoutWarning READ lockoutWarning NOTIFY errorChanged)
    Q_PROPERTY(QString infoText READ infoText NOTIFY infoTextChanged)
    Q_PROPERTY(QString walletError READ walletError NOTIFY walletErrorChanged)
    Q_PROPERTY(QVariantList trustedPhoneNumbers READ trustedPhoneNumbers NOTIFY twoFactorChanged)
    Q_PROPERTY(int codeLength READ codeLength NOTIFY twoFactorChanged)
    Q_PROPERTY(bool codeSentBySms READ codeSentBySms NOTIFY twoFactorChanged)
    Q_PROPERTY(int codeRejectedCount READ codeRejectedCount NOTIFY codeRejected)
public:
    enum class Status {
        /// Reading the wallet and validating the saved session at launch.
        Restoring,
        /// Needs the password (first run, signed out, session expired).
        SignedOut,
        SigningIn,
        AwaitingCode,
        VerifyingCode,
        SignedIn,
        /// The signed-in session was refused; re-validating it without the password.
        Reconnecting,
        /// A saved session exists but iCloud could not be reached to check it.
        Offline,
    };
    Q_ENUM(Status)

    static constexpr auto kWalletService = "org.thescruggs.nimbusphotos";
    static constexpr auto kWalletKey = "icloud-session";

    /// Does not take ownership of \a secrets. \a transport: see icloud::Session.
    explicit AccountController(SecretStore *secrets, icloud::Transport *transport = nullptr, QObject *parent = nullptr);
    ~AccountController() override;

    /// Load the saved session and restore it (or go to SignedOut).
    void start();

    icloud::Session *session() const;

    Status status() const;
    bool isBusy() const;
    bool isSignedIn() const;
    bool isOffline() const;
    /// The dsid of the signed-in account, else of the saved session (may be
    /// empty for sessions saved by older versions). Never shown or logged.
    QString knownDsid() const;
    QString appleId() const;
    QString accountName() const;
    QString errorText() const;
    icloud::AuthError::Kind errorKind() const;
    int errorKindInt() const
    {
        return int(errorKind());
    }
    bool canRetry() const;
    QString lockoutWarning() const;
    QString infoText() const;
    QString walletError() const;
    QVariantList trustedPhoneNumbers() const;
    int codeLength() const;
    bool codeSentBySms() const;
    int codeRejectedCount() const;

    Q_INVOKABLE void signIn(const QString &appleId, const QString &password);
    Q_INVOKABLE void submitCode(const QString &code);
    Q_INVOKABLE void requestSmsCode(int phoneNumberId);
    /// Abandon the sign-in in progress and go back to the password page.
    Q_INVOKABLE void cancel();
    /// Retry what failed when that needs no password (restoring the saved session).
    Q_INVOKABLE void retry();
    Q_INVOKABLE void signOut();
    Q_INVOKABLE void clearError();

    /// Developer previews only (--demo-page): show a page without any network.
    void setPreview(Status status, const QVariantList &phones = {});
    /// Developer previews only: show the message a sign-in failure would show.
    void previewSignInError(const icloud::AuthError &error);

    /// Minimum time between two silent re-validations after sessionExpired().
    void setReconnectInterval(int milliseconds);
    /// First delay before re-checking the saved session while Offline (doubles up to 5 minutes; 0 = never).
    void setOfflineRetryDelay(int milliseconds);

Q_SIGNALS:
    void statusChanged();
    void appleIdChanged();
    void errorChanged();
    void infoTextChanged();
    void walletErrorChanged();
    void twoFactorChanged();
    void codeRejected();
    /// The session became usable (sign-in, restore or reconnect).
    void signedInChanged();
    /// The user signed out; local data of the account should be removed.
    void signedOut();
    /// knownDsid() may have changed.
    void knownDsidChanged();

private:
    enum class Context {
        SignIn,
        Restore,
        Code,
        Sms,
    };
    void setError(const icloud::AuthError &error, Context context);
    void setErrorText(const QString &text, icloud::AuthError::Kind kind, bool canRetry);
    void setInfo(const QString &text);
    void setAppleId(const QString &id);
    void updateStatus();
    void persist();
    void onSecretLoaded(bool found, const QByteArray &data, const QString &error);
    void setOffline(bool offline);
    void scheduleOfflineRetry();
    void notifyKnownDsid();

    QPointer<SecretStore> m_secrets;
    icloud::Session *m_session = nullptr;
    Status m_status = Status::Restoring;
    bool m_loadingSecret = false;
    bool m_started = false;
    bool m_reconnecting = false;
    bool m_offline = false;
    QTimer m_offlineTimer;
    int m_offlineRetryMs = 15000;
    int m_offlineDelayMs = 0;
    QString m_lastDsid;
    QDateTime m_lastReconnect;
    int m_reconnectIntervalMs = 10 * 60 * 1000;
    std::optional<icloud::SessionData> m_saved;
    QString m_appleId;
    QString m_errorText;
    icloud::AuthError::Kind m_errorKind = icloud::AuthError::Kind::None;
    bool m_canRetry = false;
    int m_badCredentials = 0;
    QString m_info;
    QString m_walletError;
    int m_codeRejected = 0;
    std::optional<Status> m_preview;
    QVariantList m_previewPhones;
};
