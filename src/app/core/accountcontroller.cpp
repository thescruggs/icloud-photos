// SPDX-License-Identifier: GPL-3.0-or-later
#include "accountcontroller.h"

#include "secretstore.h"

#include <KLocalizedString>

#include <QJsonDocument>
#include <QLoggingCategory>
#include <QVariantMap>

#include <algorithm>

using namespace Qt::StringLiterals;
using icloud::AuthError;
using icloud::Session;
using Kind = icloud::AuthError::Kind;

Q_LOGGING_CATEGORY(lcAccount, "nimbus.app.account", QtInfoMsg)

AccountController::AccountController(SecretStore *secrets, icloud::Transport *transport, QObject *parent)
    : QObject(parent)
    , m_secrets(secrets)
    , m_session(new Session(transport, this))
{
    m_offlineTimer.setSingleShot(true);
    connect(&m_offlineTimer, &QTimer::timeout, this, [this]() {
        if (m_offline && m_session->state() == Session::State::SignedOut) {
            qCInfo(lcAccount) << "offline; checking the saved session again";
            retry();
        }
    });
    connect(m_session, &Session::stateChanged, this, &AccountController::updateStatus);
    connect(m_session, &Session::accountNameChanged, this, &AccountController::appleIdChanged);

    connect(m_session, &Session::signedIn, this, [this]() {
        m_reconnecting = false;
        m_badCredentials = 0;
        m_codeRejected = 0;
        setOffline(false);
        setAppleId(m_session->accountName());
        clearError();
        setInfo({});
        persist();
        updateStatus();
        Q_EMIT signedInChanged();
    });
    connect(m_session, &Session::signInFailed, this, [this](const AuthError &e) {
        setError(e, Context::SignIn);
        updateStatus();
    });
    connect(m_session, &Session::restoreFailed, this, [this](const AuthError &e) {
        const bool wasReconnect = m_reconnecting;
        m_reconnecting = false;
        if (!m_session->accountName().isEmpty()) {
            setAppleId(m_session->accountName());
        }
        // Unreachable (or Apple briefly unable to answer): keep the account and
        // show its local library; try again later.
        const bool unreachable = e.kind == Kind::Network || e.kind == Kind::ServerError || e.kind == Kind::RateLimited;
        const bool haveSession = m_saved ? !m_saved->isEmpty() : !m_session->sessionData().isEmpty();
        if (unreachable && haveSession) {
            setError(e, Context::Restore);
            setOffline(true);
            scheduleOfflineRetry();
        } else if (wasReconnect && e.kind != Kind::Cancelled) {
            setOffline(false);
            setErrorText(i18nc("@info", "Your iCloud session has expired. Enter your password to sign in again."), Kind::SessionExpired, false);
        } else {
            setOffline(false);
            setError(e, Context::Restore);
        }
        updateStatus();
        if (wasReconnect) {
            Q_EMIT signedInChanged();
        }
    });
    connect(m_session, &Session::twoFactorRequired, this, [this]() {
        setInfo({});
        Q_EMIT twoFactorChanged();
        updateStatus();
    });
    connect(m_session, &Session::codeDeliveryChanged, this, &AccountController::twoFactorChanged);
    connect(m_session, &Session::twoFactorCodeRejected, this, [this](const AuthError &e) {
        ++m_codeRejected;
        setError(e, Context::Code);
        Q_EMIT codeRejected();
        updateStatus();
    });
    connect(m_session, &Session::smsCodeSent, this, [this](int id) {
        QString number;
        for (const auto &p : m_session->trustedPhoneNumbers()) {
            if (p.id == id) {
                number = p.obfuscatedNumber;
            }
        }
        clearError();
        setInfo(number.isEmpty() ? i18nc("@info", "A code was sent by text message.") : i18nc("@info %1 is a partly hidden phone number", "A code was sent to %1.", number));
        Q_EMIT twoFactorChanged();
    });
    connect(m_session, &Session::smsCodeRequestFailed, this, [this](const AuthError &e) {
        setError(e, Context::Sms);
    });
    connect(m_session, &Session::sessionDataChanged, this, &AccountController::persist);
    connect(m_session, &Session::signedOut, this, [this]() {
        if (m_secrets) {
            m_secrets->remove(QString::fromLatin1(kWalletKey));
        }
        m_saved.reset();
        setOffline(false);
        updateStatus();
        notifyKnownDsid();
        Q_EMIT signedInChanged();
        Q_EMIT signedOut();
    });
    connect(m_session, &Session::sessionExpired, this, [this]() {
        if (m_session->state() != Session::State::SignedIn) {
            return;
        }
        const QDateTime now = QDateTime::currentDateTimeUtc();
        if (!m_lastReconnect.isValid() || m_lastReconnect.msecsTo(now) >= m_reconnectIntervalMs) {
            // Re-validate without the password first: Apple often renews the
            // session from the saved token. Failure lands on the password page.
            qCInfo(lcAccount) << "session refused; re-validating the saved session";
            m_lastReconnect = now;
            m_reconnecting = true;
            m_session->restore(m_session->sessionData());
            updateStatus();
            return;
        }
        // Refused again right after a successful re-validation: ask for the
        // password. expireSession() keeps the Apple ID and the trust token,
        // so the password sign-in can skip two-factor authentication.
        qCInfo(lcAccount) << "session refused again; asking for the password";
        const QString id = m_session->accountName();
        m_session->expireSession();
        setAppleId(id);
        setErrorText(i18nc("@info", "Your iCloud session has expired. Enter your password to sign in again."), Kind::SessionExpired, false);
        updateStatus();
        Q_EMIT signedInChanged();
    });
}

AccountController::~AccountController() = default;

void AccountController::start()
{
    if (m_started) {
        return;
    }
    m_started = true;
    if (!m_secrets) {
        updateStatus();
        return;
    }
    m_loadingSecret = true;
    updateStatus();
    m_secrets->read(QString::fromLatin1(kWalletKey), [this](bool found, const QByteArray &data, const QString &error) {
        onSecretLoaded(found, data, error);
    });
}

void AccountController::onSecretLoaded(bool found, const QByteArray &data, const QString &error)
{
    m_loadingSecret = false;
    if (!error.isEmpty()) {
        qCWarning(lcAccount) << "could not read the wallet:" << error;
        m_walletError = i18nc("@info", "The system wallet could not be opened, so you will have to sign in each time you start Nimbus Photos.");
        Q_EMIT walletErrorChanged();
    }
    if (found) {
        const QJsonDocument doc = QJsonDocument::fromJson(data);
        m_saved = icloud::SessionData::fromJson(doc.object());
        if (!m_saved) {
            qCWarning(lcAccount) << "saved session is unreadable; discarding it";
            if (m_secrets) {
                m_secrets->remove(QString::fromLatin1(kWalletKey));
            }
        }
    }
    if (m_saved && !m_saved->isEmpty()) {
        setAppleId(m_saved->accountName);
        notifyKnownDsid();
        m_session->restore(*m_saved);
    }
    updateStatus();
}

QString AccountController::knownDsid() const
{
    const QString live = m_session->dsid();
    if (!live.isEmpty()) {
        return live;
    }
    return m_saved ? m_saved->dsid : QString();
}

void AccountController::notifyKnownDsid()
{
    const QString now = knownDsid();
    if (now != m_lastDsid) {
        m_lastDsid = now;
        Q_EMIT knownDsidChanged();
    }
}

bool AccountController::isOffline() const
{
    return m_status == Status::Offline;
}

void AccountController::setOfflineRetryDelay(int milliseconds)
{
    m_offlineRetryMs = milliseconds;
}

void AccountController::setOffline(bool offline)
{
    if (!offline) {
        m_offlineTimer.stop();
        m_offlineDelayMs = 0;
    }
    m_offline = offline;
}

void AccountController::scheduleOfflineRetry()
{
    if (m_offlineRetryMs <= 0 || m_preview) {
        return;
    }
    m_offlineDelayMs = m_offlineDelayMs <= 0 ? m_offlineRetryMs : std::min(m_offlineDelayMs * 2, 5 * 60 * 1000);
    m_offlineTimer.start(m_offlineDelayMs);
}

icloud::Session *AccountController::session() const
{
    return m_session;
}

AccountController::Status AccountController::status() const
{
    return m_status;
}

bool AccountController::isBusy() const
{
    switch (m_status) {
    case Status::Restoring:
    case Status::SigningIn:
    case Status::VerifyingCode:
    case Status::Reconnecting:
        return true;
    default:
        return false;
    }
}

bool AccountController::isSignedIn() const
{
    return m_status == Status::SignedIn || m_status == Status::Reconnecting;
}

QString AccountController::appleId() const
{
    return m_appleId;
}

QString AccountController::accountName() const
{
    return m_session->accountName();
}

QString AccountController::errorText() const
{
    return m_errorText;
}

icloud::AuthError::Kind AccountController::errorKind() const
{
    return m_errorKind;
}

bool AccountController::canRetry() const
{
    return m_canRetry;
}

QString AccountController::lockoutWarning() const
{
    if (m_errorKind == Kind::BadCredentials && m_badCredentials >= 2) {
        return i18nc("@info",
                     "Repeated failed attempts can lock your Apple Account. If you are not sure of your password, reset it at iforgot.apple.com before "
                     "trying again.");
    }
    return {};
}

QString AccountController::infoText() const
{
    return m_info;
}

QString AccountController::walletError() const
{
    return m_walletError;
}

QVariantList AccountController::trustedPhoneNumbers() const
{
    if (m_preview) {
        return m_previewPhones;
    }
    QVariantList list;
    for (const auto &p : m_session->trustedPhoneNumbers()) {
        list.append(QVariantMap{{u"id"_s, p.id}, {u"number"_s, p.obfuscatedNumber}});
    }
    return list;
}

int AccountController::codeLength() const
{
    const int n = m_session->codeLength();
    return n > 0 ? n : 6;
}

bool AccountController::codeSentBySms() const
{
    return m_session->codeDelivery() == Session::CodeDelivery::Sms;
}

int AccountController::codeRejectedCount() const
{
    return m_codeRejected;
}

void AccountController::signIn(const QString &appleId, const QString &password)
{
    if (m_preview) {
        return;
    }
    const QString id = appleId.trimmed();
    if (id.isEmpty() || password.isEmpty()) {
        return;
    }
    if (m_session->state() != Session::State::SignedOut && m_session->state() != Session::State::AwaitingTwoFactor) {
        qCWarning(lcAccount) << "sign-in ignored while" << m_session->state();
        return;
    }
    if (id.compare(m_appleId, Qt::CaseInsensitive) != 0) {
        m_badCredentials = 0;
    }
    setAppleId(id);
    clearError();
    setInfo({});
    m_codeRejected = 0;
    m_session->signIn(id, password);
}

void AccountController::submitCode(const QString &code)
{
    if (m_preview || m_session->state() != Session::State::AwaitingTwoFactor) {
        return;
    }
    clearError();
    m_session->submitTwoFactorCode(code.trimmed());
}

void AccountController::requestSmsCode(int phoneNumberId)
{
    if (m_preview || m_session->state() != Session::State::AwaitingTwoFactor) {
        return;
    }
    clearError();
    setInfo({});
    m_session->requestSmsCode(phoneNumberId);
}

void AccountController::cancel()
{
    if (m_preview) {
        return;
    }
    switch (m_session->state()) {
    case Session::State::SigningIn:
    case Session::State::AwaitingTwoFactor:
    case Session::State::VerifyingCode:
    case Session::State::Restoring:
        m_session->cancel();
        break;
    default:
        break;
    }
    clearError();
    setInfo({});
    updateStatus();
}

void AccountController::retry()
{
    if ((!m_canRetry && !m_offline) || m_session->state() != Session::State::SignedOut) {
        return;
    }
    const icloud::SessionData data = m_saved ? *m_saved : m_session->sessionData();
    if (data.isEmpty()) {
        return;
    }
    clearError();
    m_session->restore(data);
    updateStatus();
}

void AccountController::signOut()
{
    if (m_preview) {
        return;
    }
    setOffline(false);
    m_reconnecting = false;
    m_lastReconnect = {};
    m_badCredentials = 0;
    clearError();
    setInfo({});
    m_session->signOut();
}

void AccountController::clearError()
{
    if (m_errorText.isEmpty() && m_errorKind == Kind::None && !m_canRetry) {
        return;
    }
    m_errorText.clear();
    m_errorKind = Kind::None;
    m_canRetry = false;
    Q_EMIT errorChanged();
}

void AccountController::setPreview(Status status, const QVariantList &phones)
{
    m_preview = status;
    m_previewPhones = phones;
    Q_EMIT twoFactorChanged();
    updateStatus();
}

void AccountController::previewSignInError(const AuthError &error)
{
    if (m_preview) {
        setError(error, Context::SignIn);
    }
}

void AccountController::setReconnectInterval(int milliseconds)
{
    m_reconnectIntervalMs = milliseconds;
}

void AccountController::setError(const AuthError &e, Context context)
{
    QString text;
    bool retry = false;
    switch (e.kind) {
    case Kind::None:
    case Kind::Cancelled:
        clearError();
        return;
    case Kind::BadCredentials:
        ++m_badCredentials;
        text = i18nc("@info", "The Apple ID or password is incorrect.");
        break;
    case Kind::AccountLocked:
        text = context == Context::Code ? i18nc("@info", "Too many incorrect codes. Your Apple Account is temporarily locked; visit iforgot.apple.com to unlock it.")
                                        : i18nc("@info", "This Apple Account is locked or disabled. Visit iforgot.apple.com to unlock it.");
        break;
    case Kind::TwoFactorCodeWrong:
        text = i18nc("@info", "That code is incorrect. Check it and enter it again.");
        break;
    case Kind::Network:
        text = context == Context::Restore ? i18nc("@info", "Could not reach iCloud. Check your network connection.")
                                           : i18nc("@info", "Could not reach Apple. Check your network connection and try again.");
        retry = context == Context::Restore;
        break;
    case Kind::ProtocolChanged:
        text = i18nc("@info",
                     "Apple answered in a way Nimbus Photos does not understand. Apple may have changed how sign-in works, so trying again is unlikely "
                     "to help. Check for an update of Nimbus Photos.");
        break;
    case Kind::RateLimited:
        text = context == Context::Sms ? i18nc("@info", "Too many codes were requested. Wait a while before asking for another one.")
                                       : i18nc("@info", "Apple asked us to slow down. Wait a few minutes before trying again.");
        retry = context == Context::Restore;
        break;
    case Kind::ServerError:
        text = i18nc("@info", "Apple's servers are having trouble. Try again later.");
        retry = context == Context::Restore;
        break;
    case Kind::SessionExpired:
        text = i18nc("@info", "Your iCloud session has expired. Enter your password to sign in again.");
        break;
    case Kind::Unsupported:
        text = i18nc("@info %1 is Apple's explanation in English",
                     "This Apple Account needs something Nimbus Photos cannot do yet (%1). Sign in at icloud.com in a web browser to resolve it.",
                     e.message);
        break;
    }
    if (context == Context::Sms && e.kind != Kind::RateLimited) {
        text = i18nc("@info %1 is the reason", "Could not send a text message: %1", text);
    }
    setErrorText(text, e.kind, retry);
}

void AccountController::setErrorText(const QString &text, Kind kind, bool canRetry)
{
    m_errorText = text;
    m_errorKind = kind;
    m_canRetry = canRetry;
    Q_EMIT errorChanged();
}

void AccountController::setInfo(const QString &text)
{
    if (m_info != text) {
        m_info = text;
        Q_EMIT infoTextChanged();
    }
}

void AccountController::setAppleId(const QString &id)
{
    if (m_appleId != id) {
        m_appleId = id;
        Q_EMIT appleIdChanged();
    }
}

void AccountController::updateStatus()
{
    Status s = Status::SignedOut;
    if (m_preview) {
        s = *m_preview;
    } else if (m_loadingSecret) {
        s = Status::Restoring;
    } else {
        switch (m_session->state()) {
        case Session::State::SignedOut:
            s = m_offline ? Status::Offline : Status::SignedOut;
            break;
        case Session::State::Restoring:
            s = m_reconnecting ? Status::Reconnecting : Status::Restoring;
            break;
        case Session::State::SigningIn:
            s = Status::SigningIn;
            break;
        case Session::State::AwaitingTwoFactor:
            s = Status::AwaitingCode;
            break;
        case Session::State::VerifyingCode:
            s = Status::VerifyingCode;
            break;
        case Session::State::SignedIn:
            s = Status::SignedIn;
            break;
        }
    }
    if (s != m_status) {
        m_status = s;
        Q_EMIT statusChanged();
    }
}

void AccountController::persist()
{
    if (!m_secrets || m_preview) {
        return;
    }
    const icloud::SessionData data = m_session->sessionData();
    const QString key = QString::fromLatin1(kWalletKey);
    if (data.isEmpty()) {
        m_saved.reset();
        m_secrets->remove(key);
        notifyKnownDsid();
        return;
    }
    m_saved = data;
    notifyKnownDsid();
    m_secrets->write(key, QJsonDocument(data.toJson()).toJson(QJsonDocument::Compact), [this](bool ok, const QString &error) {
        if (!ok) {
            qCWarning(lcAccount) << "could not save the session to the wallet:" << error;
            m_walletError = i18nc("@info", "The session could not be saved to the system wallet, so you will have to sign in again next time.");
            Q_EMIT walletErrorChanged();
        }
    });
}
