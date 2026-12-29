// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/session.h>
#include <icloud/srp.h>

#include "authprotocol_p.h"

#include <QHash>
#include <QStringList>
#include <QJsonArray>
#include <QLoggingCategory>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>

Q_LOGGING_CATEGORY(lcAuth, "nimbus.icloud.auth", QtInfoMsg)

namespace icloud
{

using namespace Qt::StringLiterals;
namespace proto = authprotocol;

namespace
{

/// QNetworkCookieJar with its protected accessors opened up.
class CookieJar : public QNetworkCookieJar
{
public:
    using QNetworkCookieJar::allCookies;
    using QNetworkCookieJar::setAllCookies;
};

/// "POST idmsa.apple.com/appleauth/auth/signin/init" - never the query.
/// Method, host and path for debug logs, without account-specific path
/// segments: the shared streams service puts the dsid or an opaque
/// per-account id in its paths (/<dsid>/sharedstreams/…, /<id>/sharedstreams/…).
QString describe(const QByteArray &method, const QUrl &url)
{
    QStringList parts = url.path().split(u'/');
    for (QString &part : parts) {
        const bool hasDigit = std::any_of(part.cbegin(), part.cend(), [](QChar c) {
            return c.isDigit();
        });
        if ((hasDigit && part.size() >= 4) || part.size() >= 24) {
            part = u"<id>"_s;
        }
    }
    return QString::fromLatin1(method) + u' ' + url.host() + parts.join(u'/');
}

bool isSuccess(int status)
{
    return status >= 200 && status < 300;
}

enum class LoginContext {
    AfterSignIn,
    AfterTwoFactor,
    Restore,
};

} // namespace

struct Session::Private {
    Session *q;
    QPointer<Transport> transport;
    CookieJar jar;
    SessionData data;
    State state = State::SignedOut;
    int inFlight = 0;
    quint64 generation = 0;

    // Sign-in scratch state.
    QByteArray passwordDigest; // SHA-256(password); wiped after the SRP proof
    std::unique_ptr<Srp6aClient> srp;
    int initAttempts = 0;
    bool retryRefusedInit = true;

    // Two-factor state.
    QList<TrustedPhoneNumber> phones;
    bool hasTrustedDevices = true;
    CodeDelivery delivery = CodeDelivery::TrustedDevice;
    int smsPhoneId = 0;
    int codeLength = 6;

    // Signed-in state.
    QJsonObject loginData;
    QString dsid;

    QTimer persistTimer;

    quint64 apiSeq = 0;
    QHash<quint64, std::function<void(const ApiResponse &)>> pendingApi;

    // ---- plumbing ----------------------------------------------------------

    void setState(State s)
    {
        if (state == s) {
            return;
        }
        state = s;
        Q_EMIT q->stateChanged(s);
    }

    void changeInFlight(int delta)
    {
        const bool wasBusy = inFlight > 0;
        inFlight += delta;
        if (wasBusy != (inFlight > 0)) {
            Q_EMIT q->busyChanged(inFlight > 0);
        }
    }

    /// Invalidate everything in flight; pending API callbacks get Cancelled.
    void bumpGeneration()
    {
        ++generation;
        if (pendingApi.isEmpty()) {
            return;
        }
        const auto pending = std::exchange(pendingApi, {});
        QTimer::singleShot(0, q, [pending]() {
            ApiResponse response;
            response.error = AuthError::make(AuthError::Kind::Cancelled, u"session changed"_s);
            for (const auto &deliver : pending) {
                deliver(response);
            }
        });
    }

    void wipeSecrets()
    {
        ApplePassword::wipe(passwordDigest);
        srp.reset();
    }

    void resetData(const QString &accountName)
    {
        data = SessionData();
        data.accountName = accountName;
        data.clientId = u"auth-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces).toLower();
        jar.setAllCookies({});
    }

    void ensureClientId()
    {
        if (data.clientId.isEmpty()) {
            data.clientId = u"auth-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces).toLower();
        }
    }

    bool hasWebAuthCookie() const
    {
        const auto cookies = jar.allCookies();
        for (const QNetworkCookie &c : cookies) {
            if (c.name() == "X-APPLE-WEBAUTH-TOKEN" && !c.value().isEmpty()) {
                return true;
            }
        }
        return false;
    }

    /// Store cookies and the session headers Apple returned. Returns whether anything changed.
    bool absorb(const HttpResponse &response, const QUrl &url)
    {
        bool changed = false;
        const auto setCookieLines = response.headerValues("set-cookie");
        for (const QByteArray &line : setCookieLines) {
            const auto parsed = QNetworkCookie::parseCookies(line);
            if (!parsed.isEmpty()) {
                // QNetworkCookieJar validates domain/path and drops expired cookies.
                changed |= jar.setCookiesFromUrl(parsed, url);
                for (const QNetworkCookie &c : parsed) {
                    // Deletions (expired) do not report true; treat as change too.
                    if (c.expirationDate().isValid() && c.expirationDate() < QDateTime::currentDateTimeUtc()) {
                        changed = true;
                    }
                }
            }
        }
        const struct {
            const char *header;
            QString SessionData::*field;
        } map[] = {
            {"X-Apple-ID-Account-Country", &SessionData::accountCountry},
            {"X-Apple-ID-Session-Id", &SessionData::sessionId},
            {"X-Apple-Auth-Attributes", &SessionData::authAttributes},
            {"X-Apple-Session-Token", &SessionData::sessionToken},
            {"X-Apple-TwoSV-Trust-Token", &SessionData::trustToken},
            {"scnt", &SessionData::scnt},
        };
        for (const auto &m : map) {
            const QByteArray value = response.header(m.header);
            if (!value.isEmpty()) {
                const QString v = QString::fromLatin1(value);
                if (data.*m.field != v) {
                    data.*m.field = v;
                    changed = true;
                }
            }
        }
        return changed;
    }

    void attachCookies(HttpRequest &req) const
    {
        const auto cookies = jar.cookiesForUrl(req.url);
        if (cookies.isEmpty()) {
            return;
        }
        QByteArray header;
        for (const QNetworkCookie &c : cookies) {
            if (!header.isEmpty()) {
                header += "; ";
            }
            header += c.toRawForm(QNetworkCookie::NameAndValueOnly);
        }
        req.setHeader("Cookie", header);
    }

    /// Send a request, absorbing cookies/headers and following redirects.
    /// \a handler is dropped if the generation changed meanwhile (cancel/sign-out).
    void send(HttpRequest req, std::function<void(const HttpResponse &)> handler, bool withCookies = true, int redirectsLeft = 5)
    {
        if (!transport) {
            HttpResponse r;
            r.networkError = true;
            r.errorString = u"no transport"_s;
            QTimer::singleShot(0, q, [handler, r]() {
                handler(r);
            });
            return;
        }
        if (withCookies) {
            attachCookies(req);
        }
        const quint64 gen = generation;
        changeInFlight(+1);
        QPointer<Session> guard(q);
        transport->send(req, [this, guard, gen, req, handler, withCookies, redirectsLeft](const HttpResponse &response) {
            if (!guard) {
                return;
            }
            changeInFlight(-1);
            if (gen != generation) {
                qCDebug(lcAuth) << "dropping stale response for" << describe(req.method, req.url);
                return;
            }
            qCDebug(lcAuth).noquote() << describe(req.method, req.url) << "->"
                                      << (response.networkError ? response.errorString : QString::number(response.status));
            const bool changed = absorb(response, req.url);
            if (changed && state == State::SignedIn) {
                persistTimer.start();
            }
            const QByteArray location = response.header("location");
            if (response.status >= 300 && response.status < 400 && response.status != 304 && !location.isEmpty() && redirectsLeft > 0) {
                const QUrl target = req.url.resolved(QUrl::fromEncoded(location));
                if (target.scheme() == "https"_L1) {
                    HttpRequest next = req;
                    next.url = target;
                    next.headers.removeIf([](const auto &h) {
                        return h.first.compare("cookie", Qt::CaseInsensitive) == 0;
                    });
                    if (response.status == 303 || ((response.status == 301 || response.status == 302) && req.method != "GET")) {
                        next.method = "GET";
                        next.body.clear();
                        next.headers.removeIf([](const auto &h) {
                            return h.first.compare("content-type", Qt::CaseInsensitive) == 0;
                        });
                    }
                    send(next, handler, withCookies, redirectsLeft - 1);
                    return;
                }
            }
            handler(response);
        });
    }

    // ---- request builders --------------------------------------------------

    void addCommonHeaders(HttpRequest &req, bool idmsaOrigin) const
    {
        req.setHeader("User-Agent", proto::kUserAgent);
        const QByteArray origin = idmsaOrigin ? proto::kIdmsaOrigin : proto::kHomeOrigin;
        req.setHeader("Origin", origin);
        req.setHeader("Referer", origin + '/');
    }

    /// idmsa.apple.com request with the OAuth widget headers and session headers.
    HttpRequest idmsaRequest(const QByteArray &method, const QString &path, const QByteArray &body, bool signInOrigin, const QByteArray &accept = {}) const
    {
        HttpRequest req;
        req.method = method;
        req.url = QUrl(QString::fromLatin1(proto::kAuthEndpoint) + path);
        req.body = body;
        addCommonHeaders(req, signInOrigin);
        const QByteArray clientId = data.clientId.toLatin1();
        req.setHeader("Accept", accept.isEmpty() ? QByteArrayLiteral("application/json, text/javascript") : accept);
        req.setHeader("Content-Type", "application/json");
        req.setHeader("X-Apple-OAuth-Client-Id", proto::kWidgetKey);
        req.setHeader("X-Apple-OAuth-Client-Type", "firstPartyAuth");
        req.setHeader("X-Apple-OAuth-Redirect-URI", proto::kHomeOrigin);
        req.setHeader("X-Apple-OAuth-Require-Grant-Code", "true");
        req.setHeader("X-Apple-OAuth-Response-Mode", "web_message");
        req.setHeader("X-Apple-OAuth-Response-Type", "code");
        req.setHeader("X-Apple-OAuth-State", clientId);
        req.setHeader("X-Apple-Frame-Id", clientId);
        req.setHeader("X-Apple-Widget-Key", proto::kWidgetKey);
        if (!data.scnt.isEmpty()) {
            req.setHeader("scnt", data.scnt.toLatin1());
        }
        if (!data.sessionId.isEmpty()) {
            req.setHeader("X-Apple-ID-Session-Id", data.sessionId.toLatin1());
        }
        if (!data.authAttributes.isEmpty()) {
            req.setHeader("X-Apple-Auth-Attributes", data.authAttributes.toLatin1());
        }
        return req;
    }

    HttpRequest setupRequest(const QByteArray &method, const QString &path, const QByteArray &body, const QByteArray &contentType) const
    {
        HttpRequest req;
        req.method = method;
        req.url = QUrl(QString::fromLatin1(proto::kSetupEndpoint) + path);
        req.body = body;
        addCommonHeaders(req, false);
        req.setHeader("Accept", "application/json, text/javascript, */*");
        if (!contentType.isEmpty()) {
            req.setHeader("Content-Type", contentType);
        }
        return req;
    }

    QUrlQuery clientParams() const
    {
        QUrlQuery q;
        q.addQueryItem(u"clientBuildNumber"_s, QString::fromLatin1(proto::kClientBuildNumber));
        q.addQueryItem(u"clientMasteringNumber"_s, QString::fromLatin1(proto::kClientMasteringNumber));
        q.addQueryItem(u"clientId"_s, data.clientId);
        if (!dsid.isEmpty()) {
            q.addQueryItem(u"dsid"_s, dsid);
        }
        return q;
    }

    // ---- state machine -----------------------------------------------------

    void failSignIn(const AuthError &error)
    {
        wipeSecrets();
        bumpGeneration(); // drop anything still in flight
        phones.clear();
        qCInfo(lcAuth).noquote() << "sign-in failed:" << error.toString();
        setState(State::SignedOut);
        Q_EMIT q->signInFailed(error);
    }

    void failRestore(const AuthError &error)
    {
        bumpGeneration();
        loginData = {};
        dsid.clear();
        qCInfo(lcAuth).noquote() << "restore failed:" << error.toString();
        setState(State::SignedOut);
        Q_EMIT q->restoreFailed(error);
    }

    void fail(LoginContext ctx, const AuthError &error)
    {
        if (ctx == LoginContext::Restore) {
            failRestore(error);
        } else {
            failSignIn(error);
        }
    }

    void sendInit()
    {
        srp = std::make_unique<Srp6aClient>(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
        const QByteArray A = srp->publicValue();
        if (A.isEmpty()) {
            failSignIn(AuthError::make(AuthError::Kind::ProtocolChanged, u"could not generate the SRP key"_s));
            return;
        }
        const QJsonObject body{
            {u"a"_s, QString::fromLatin1(A.toBase64())},
            {u"accountName"_s, data.accountName},
            {u"protocols"_s, QJsonArray{u"s2k"_s, u"s2k_fo"_s}},
        };
        HttpRequest req = idmsaRequest("POST", u"/signin/init"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), true);
        send(req, [this](const HttpResponse &r) {
            onInit(r);
        });
    }

    void onInit(const HttpResponse &r)
    {
        if (r.status == 400 && proto::hasServiceError(r, u"-900007"_s) && initAttempts == 0 && retryRefusedInit) {
            // Apple sometimes refuses the first init; a fresh key with the new scnt gets past it.
            qCInfo(lcAuth) << "signin/init refused once (-900007); sending a new init";
            ++initAttempts;
            sendInit();
            return;
        }
        if (!isSuccess(r.status)) {
            failSignIn(proto::mapIdmsaError(r, proto::Step::SignInInit));
            return;
        }
        const auto challenge = proto::parseInitResponse(r.body);
        if (!challenge) {
            failSignIn(AuthError::make(AuthError::Kind::ProtocolChanged, u"unexpected signin/init response"_s, r.status));
            return;
        }
        // Build the pre-hash from the stored digest (never from the password itself).
        QByteArray kdfInput = challenge->protocol == "s2k"_L1 ? passwordDigest : passwordDigest.toHex();
        QByteArray key = ApplePassword::deriveKey(kdfInput, challenge->salt, challenge->iterations, 32);
        ApplePassword::wipe(kdfInput);
        ApplePassword::wipe(passwordDigest);
        if (key.isEmpty()) {
            failSignIn(AuthError::make(AuthError::Kind::ProtocolChanged, u"key derivation failed"_s));
            return;
        }
        const bool ok = srp->processChallenge(data.accountName.toUtf8(), key, challenge->salt, challenge->serverPublic);
        ApplePassword::wipe(key);
        if (!ok) {
            failSignIn(AuthError::make(AuthError::Kind::ProtocolChanged, u"invalid SRP challenge: "_s + srp->errorString()));
            return;
        }
        QJsonArray trustTokens;
        if (!data.trustToken.isEmpty()) {
            trustTokens.append(data.trustToken);
        }
        const QJsonObject body{
            {u"accountName"_s, data.accountName},
            {u"c"_s, challenge->c},
            {u"m1"_s, QString::fromLatin1(srp->clientProof().toBase64())},
            {u"m2"_s, QString::fromLatin1(srp->expectedServerProof().toBase64())},
            {u"rememberMe"_s, true},
            {u"trustTokens"_s, trustTokens},
        };
        srp.reset();
        HttpRequest req = idmsaRequest("POST", u"/signin/complete?isRememberMeEnabled=true"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), true);
        send(req, [this](const HttpResponse &r) {
            onComplete(r);
        });
    }

    void onComplete(const HttpResponse &r)
    {
        if (isSuccess(r.status)) {
            accountLogin(LoginContext::AfterSignIn);
            return;
        }
        if (r.status == 409) {
            const QJsonObject body = QJsonDocument::fromJson(r.body).object();
            const QString authType = body.value(u"authType"_s).toString();
            if (!authType.isEmpty() && authType != "hsa2"_L1) {
                failSignIn(AuthError::make(AuthError::Kind::Unsupported,
                                           u"this account uses legacy two-step verification (%1), which is not supported"_s.arg(authType),
                                           409));
                return;
            }
            beginTwoFactor();
            return;
        }
        if (r.status == 412) {
            // Accounts without 2FA get "precondition failed"; icloudpd completes the repair step.
            HttpRequest req = idmsaRequest("POST", u"/repair/complete"_s, "{}", false);
            send(req, [this](const HttpResponse &rr) {
                if (!isSuccess(rr.status)) {
                    failSignIn(proto::mapIdmsaError(rr, proto::Step::SignInComplete));
                    return;
                }
                accountLogin(LoginContext::AfterSignIn);
            });
            return;
        }
        failSignIn(proto::mapIdmsaError(r, proto::Step::SignInComplete));
    }

    void accountLogin(LoginContext ctx)
    {
        if (data.sessionToken.isEmpty()) {
            fail(ctx,
                 ctx == LoginContext::Restore ? AuthError::make(AuthError::Kind::SessionExpired, u"no session token saved"_s)
                                              : AuthError::make(AuthError::Kind::ProtocolChanged, u"Apple did not return a session token"_s));
            return;
        }
        const QJsonObject body{
            // null when unknown, as both references send None.
            {u"accountCountryCode"_s, data.accountCountry.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(data.accountCountry)},
            {u"dsWebAuthToken"_s, data.sessionToken},
            {u"extended_login"_s, true},
            {u"trustToken"_s, data.trustToken},
        };
        HttpRequest req = setupRequest("POST", u"/accountLogin"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json");
        send(req, [this, ctx](const HttpResponse &r) {
            onLoginData(r, ctx, u"accountLogin"_s);
        });
    }

    /// Handles an accountLogin or validate response.
    void onLoginData(const HttpResponse &r, LoginContext ctx, const QString &what)
    {
        if (r.networkError) {
            fail(ctx, AuthError::make(AuthError::Kind::Network, r.errorString));
            return;
        }
        if (!isSuccess(r.status)) {
            AuthError e = proto::mapSetupError(r);
            if (e.kind == AuthError::Kind::ProtocolChanged || e.kind == AuthError::Kind::SessionExpired) {
                if (ctx == LoginContext::Restore) {
                    e.kind = AuthError::Kind::SessionExpired;
                } else {
                    e.kind = AuthError::Kind::ProtocolChanged;
                    e.message = what + u" rejected the new session"_s + (e.message.isEmpty() ? QString() : u": "_s + e.message);
                }
            }
            fail(ctx, e);
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(r.body);
        if (!doc.isObject()) {
            fail(ctx, AuthError::make(AuthError::Kind::ProtocolChanged, u"%1 did not return a JSON object"_s.arg(what), r.status));
            return;
        }
        const QJsonObject json = doc.object();
        if (json.contains(u"domainToUse"_s)) {
            fail(ctx,
                 AuthError::make(AuthError::Kind::Unsupported,
                                 u"Apple requires the %1 domain for this account (China mainland accounts are not supported)"_s.arg(
                                     json.value(u"domainToUse"_s).toString()),
                                 r.status));
            return;
        }
        const QJsonObject dsInfo = json.value(u"dsInfo"_s).toObject();
        const QJsonValue dsidValue = dsInfo.value(u"dsid"_s);
        const QString newDsid = dsidValue.isString() ? dsidValue.toString()
            : dsidValue.isDouble()                   ? QString::number(qint64(dsidValue.toDouble()))
                                                     : QString();
        if (newDsid.isEmpty()) {
            fail(ctx, AuthError::make(AuthError::Kind::ProtocolChanged, u"%1 response has no dsInfo.dsid"_s.arg(what), r.status));
            return;
        }
        if (json.value(u"termsUpdateNeeded"_s).toBool()) {
            fail(ctx, AuthError::make(AuthError::Kind::Unsupported, u"Apple's updated iCloud terms must be accepted at icloud.com first"_s, r.status));
            return;
        }
        const bool trusted = json.value(u"hsaTrustedBrowser"_s).toBool();
        const bool challengeRequired = json.value(u"hsaChallengeRequired"_s).toBool();
        const int hsaVersion = dsInfo.value(u"hsaVersion"_s).toInt();
        const bool needsSecondFactor = (hsaVersion >= 1) && (!trusted || challengeRequired);
        if (needsSecondFactor) {
            switch (ctx) {
            case LoginContext::AfterSignIn:
                if (hsaVersion == 2) {
                    beginTwoFactor();
                } else {
                    failSignIn(AuthError::make(AuthError::Kind::Unsupported, u"legacy two-step verification is not supported"_s, r.status));
                }
                return;
            case LoginContext::AfterTwoFactor:
                failSignIn(AuthError::make(AuthError::Kind::ProtocolChanged, u"Apple did not trust this session after the code was accepted"_s, r.status));
                return;
            case LoginContext::Restore:
                failRestore(AuthError::make(AuthError::Kind::SessionExpired, u"the saved session is no longer trusted"_s, r.status));
                return;
            }
        }
        if (json.value(u"webservices"_s).toObject().isEmpty()) {
            fail(ctx, AuthError::make(AuthError::Kind::ProtocolChanged, u"%1 response has no webservices"_s.arg(what), r.status));
            return;
        }
        loginData = json;
        dsid = newDsid;
        data.dsid = newDsid;
        phones.clear();
        wipeSecrets();
        persistTimer.stop();
        setState(State::SignedIn);
        qCInfo(lcAuth) << "signed in";
        Q_EMIT q->sessionDataChanged();
        Q_EMIT q->signedIn();
    }

    // ---- two-factor --------------------------------------------------------

    void beginTwoFactor()
    {
        wipeSecrets();
        phones.clear();
        hasTrustedDevices = true;
        codeLength = 6;
        delivery = CodeDelivery::TrustedDevice;
        smsPhoneId = 0;
        // The HTML auth shell carries the trusted phone numbers in its boot_args.
        HttpRequest req = idmsaRequest("GET", QString(), {}, false, "text/html");
        req.headers.removeIf([](const auto &h) {
            return h.first.compare("content-type", Qt::CaseInsensitive) == 0;
        });
        send(req, [this](const HttpResponse &r) {
            proto::TwoFactorOptions options;
            if (isSuccess(r.status)) {
                options = proto::parseTwoFactorOptions(r.body);
            } else {
                qCInfo(lcAuth) << "could not load the 2FA options page; continuing without phone numbers";
            }
            if (options.securityKey) {
                failSignIn(AuthError::make(AuthError::Kind::Unsupported, u"this account signs in with security keys, which are not supported yet"_s));
                return;
            }
            if (options.phones.isEmpty()) {
                // Security-key accounts list no phone numbers; the JSON view says so (icloudpd).
                HttpRequest jreq = idmsaRequest("GET", QString(), {}, false, "application/json");
                jreq.headers.removeIf([](const auto &h) {
                    return h.first.compare("content-type", Qt::CaseInsensitive) == 0;
                });
                send(jreq, [this, options](const HttpResponse &jr) {
                    proto::TwoFactorOptions merged = options;
                    if (isSuccess(jr.status)) {
                        const proto::TwoFactorOptions j = proto::parseTwoFactorOptions(jr.body);
                        merged.securityKey = j.securityKey;
                        if (merged.phones.isEmpty()) {
                            merged.phones = j.phones;
                        }
                    }
                    if (merged.securityKey) {
                        failSignIn(AuthError::make(AuthError::Kind::Unsupported, u"this account signs in with security keys, which are not supported yet"_s));
                        return;
                    }
                    deliverCode(merged);
                });
                return;
            }
            deliverCode(options);
        });
    }

    void deliverCode(const proto::TwoFactorOptions &options)
    {
        phones = options.phones;
        hasTrustedDevices = options.hasTrustedDevices;
        codeLength = options.codeLength > 0 ? options.codeLength : 6;
        if (!hasTrustedDevices && !phones.isEmpty()) {
            // No Apple device can show a code: text one, as icloud.com and pyicloud do.
            const TrustedPhoneNumber phone = phones.first();
            sendSms(phone, [this, phone](const AuthError &error) {
                if (error.isError()) {
                    qCInfo(lcAuth).noquote() << "automatic SMS request failed:" << error.toString();
                } else {
                    delivery = CodeDelivery::Sms;
                    smsPhoneId = phone.id;
                }
                enterAwaitingCode();
            });
            return;
        }
        // Ask Apple to show the code on trusted devices (icloudpd, Apple's 2026 flow). Non-fatal.
        HttpRequest req = idmsaRequest("PUT", u"/verify/trusteddevice/securitycode"_s, {}, false, "application/json");
        req.headers.removeIf([](const auto &h) {
            return h.first.compare("content-type", Qt::CaseInsensitive) == 0;
        });
        send(req, [this](const HttpResponse &r) {
            if (!isSuccess(r.status)) {
                qCInfo(lcAuth) << "trusted-device prompt request returned" << r.status << "- continuing";
            }
            enterAwaitingCode();
        });
    }

    void enterAwaitingCode()
    {
        setState(State::AwaitingTwoFactor);
        Q_EMIT q->codeDeliveryChanged();
        Q_EMIT q->twoFactorRequired();
    }

    void sendSms(const TrustedPhoneNumber &phone, std::function<void(const AuthError &)> done)
    {
        QJsonObject phoneJson{{u"id"_s, phone.id}};
        if (phone.nonFteu >= 0) {
            phoneJson[u"nonFTEU"_s] = phone.nonFteu == 1;
        }
        const QJsonObject body{{u"phoneNumber"_s, phoneJson}, {u"mode"_s, u"sms"_s}};
        HttpRequest req = idmsaRequest("PUT", u"/verify/phone"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), false, "application/json");
        send(req, [done](const HttpResponse &r) {
            if (isSuccess(r.status)) {
                done({});
            } else {
                done(proto::mapIdmsaError(r, proto::Step::TwoFactor));
            }
        });
    }

    void onCodeVerified()
    {
        HttpRequest req = idmsaRequest("GET", u"/2sv/trust"_s, {}, false);
        send(req, [this](const HttpResponse &r) {
            if (!isSuccess(r.status)) {
                // pyicloud logs and carries on; accountLogin below tells whether trust was granted.
                qCInfo(lcAuth) << "2sv/trust returned" << r.status;
            }
            accountLogin(LoginContext::AfterTwoFactor);
        });
    }
};

Session::Session(Transport *transport, QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->q = this;
    if (!transport) {
        transport = new NetworkTransport(this);
    } else if (!transport->parent()) {
        transport->setParent(this);
    }
    d->transport = transport;
    d->resetData(QString());
    d->persistTimer.setSingleShot(true);
    d->persistTimer.setInterval(2000);
    connect(&d->persistTimer, &QTimer::timeout, this, &Session::sessionDataChanged);
    qRegisterMetaType<AuthError>();
    qRegisterMetaType<TrustedPhoneNumber>();
}

Session::~Session()
{
    d->wipeSecrets();
}

Session::State Session::state() const
{
    return d->state;
}

bool Session::isBusy() const
{
    return d->inFlight > 0;
}

QString Session::accountName() const
{
    return d->data.accountName;
}

void Session::signIn(const QString &appleId, const QString &password)
{
    if (d->state != State::SignedOut && d->state != State::AwaitingTwoFactor) {
        qCWarning(lcAuth) << "signIn() ignored in state" << d->state;
        return;
    }
    d->bumpGeneration();
    d->wipeSecrets();
    const QString account = appleId.trimmed().toLower();
    if (account.isEmpty() || password.isEmpty()) {
        const AuthError e = AuthError::make(AuthError::Kind::BadCredentials, u"Apple ID and password are required"_s);
        QTimer::singleShot(0, this, [this, e]() {
            Q_EMIT signInFailed(e);
        });
        return;
    }
    if (account != d->data.accountName) {
        d->resetData(account);
        Q_EMIT accountNameChanged();
    }
    d->ensureClientId();
    d->loginData = {};
    d->dsid.clear();
    {
        QByteArray utf8 = password.toUtf8();
        d->passwordDigest = Srp6aClient::digest(SrpHash::Sha256, utf8);
        ApplePassword::wipe(utf8);
    }
    d->initAttempts = 0;
    d->setState(State::SigningIn);
    qCInfo(lcAuth) << "starting sign-in";
    d->sendInit();
}

void Session::submitTwoFactorCode(const QString &code)
{
    if (d->state != State::AwaitingTwoFactor || isBusy()) {
        qCWarning(lcAuth) << "submitTwoFactorCode() ignored in state" << d->state;
        return;
    }
    const QString trimmed = code.trimmed();
    bool digits = trimmed.size() == d->codeLength;
    for (QChar c : trimmed) {
        digits = digits && c.isDigit() && c.unicode() < 128;
    }
    if (!digits) {
        const AuthError e = AuthError::make(AuthError::Kind::TwoFactorCodeWrong, u"the code must be %1 digits"_s.arg(d->codeLength));
        QTimer::singleShot(0, this, [this, e]() {
            Q_EMIT twoFactorCodeRejected(e);
        });
        return;
    }
    d->setState(State::VerifyingCode);
    HttpRequest req;
    if (d->delivery == CodeDelivery::Sms) {
        TrustedPhoneNumber phone;
        for (const auto &p : std::as_const(d->phones)) {
            if (p.id == d->smsPhoneId) {
                phone = p;
            }
        }
        QJsonObject phoneJson{{u"id"_s, d->smsPhoneId}};
        if (phone.nonFteu >= 0) {
            phoneJson[u"nonFTEU"_s] = phone.nonFteu == 1;
        }
        const QJsonObject body{
            {u"phoneNumber"_s, phoneJson},
            {u"securityCode"_s, QJsonObject{{u"code"_s, trimmed}}},
            {u"mode"_s, phone.pushMode.isEmpty() ? u"sms"_s : phone.pushMode},
        };
        req = d->idmsaRequest("POST", u"/verify/phone/securitycode"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), false, "application/json");
    } else {
        const QJsonObject body{{u"securityCode"_s, QJsonObject{{u"code"_s, trimmed}}}};
        req = d->idmsaRequest("POST", u"/verify/trusteddevice/securitycode"_s, QJsonDocument(body).toJson(QJsonDocument::Compact), false, "application/json");
    }
    const bool sms = d->delivery == CodeDelivery::Sms;
    d->send(req, [this, sms](const HttpResponse &r) {
        const proto::CodeVerdict verdict = proto::evaluateCodeResponse(r, sms);
        switch (verdict.outcome) {
        case proto::CodeVerdict::Accepted:
            d->onCodeVerified();
            return;
        case proto::CodeVerdict::Rejected:
            d->setState(State::AwaitingTwoFactor);
            Q_EMIT twoFactorCodeRejected(verdict.error);
            return;
        case proto::CodeVerdict::Fatal:
            d->failSignIn(verdict.error);
            return;
        }
    });
}

void Session::requestSmsCode(int phoneNumberId)
{
    if (d->state != State::AwaitingTwoFactor || isBusy()) {
        qCWarning(lcAuth) << "requestSmsCode() ignored in state" << d->state;
        return;
    }
    TrustedPhoneNumber phone;
    bool found = false;
    for (const auto &p : std::as_const(d->phones)) {
        if (p.id == phoneNumberId) {
            phone = p;
            found = true;
        }
    }
    if (!found) {
        const AuthError e = AuthError::make(AuthError::Kind::ProtocolChanged, u"unknown phone number id"_s);
        QTimer::singleShot(0, this, [this, e]() {
            Q_EMIT smsCodeRequestFailed(e);
        });
        return;
    }
    d->sendSms(phone, [this, phoneNumberId](const AuthError &error) {
        if (error.isError()) {
            Q_EMIT smsCodeRequestFailed(error);
            return;
        }
        d->delivery = CodeDelivery::Sms;
        d->smsPhoneId = phoneNumberId;
        Q_EMIT codeDeliveryChanged();
        Q_EMIT smsCodeSent(phoneNumberId);
    });
}

void Session::cancel()
{
    switch (d->state) {
    case State::SigningIn:
    case State::AwaitingTwoFactor:
    case State::VerifyingCode:
        d->failSignIn(AuthError::make(AuthError::Kind::Cancelled, u"cancelled"_s));
        break;
    case State::Restoring:
        d->failRestore(AuthError::make(AuthError::Kind::Cancelled, u"cancelled"_s));
        break;
    case State::SignedOut:
    case State::SignedIn:
        break;
    }
}

void Session::signOut()
{
    if (d->state == State::SignedIn && !d->dsid.isEmpty() && d->hasWebAuthCookie()) {
        // Best effort; the reply is ignored.
        HttpRequest req = d->setupRequest("POST", u"/logout"_s, R"({"trustBrowser":false,"allBrowsers":false})", "text/plain;charset=UTF-8");
        QUrl url = req.url;
        url.setQuery(d->clientParams());
        req.url = url;
        d->attachCookies(req);
        if (d->transport) {
            d->transport->send(req, [](const HttpResponse &) {});
        }
    }
    d->bumpGeneration();
    d->wipeSecrets();
    d->loginData = {};
    d->dsid.clear();
    d->phones.clear();
    d->persistTimer.stop();
    const bool hadAccount = !d->data.accountName.isEmpty();
    d->resetData(QString());
    if (hadAccount) {
        Q_EMIT accountNameChanged();
    }
    d->setState(State::SignedOut);
    qCInfo(lcAuth) << "signed out";
    Q_EMIT sessionDataChanged();
    Q_EMIT signedOut();
}

void Session::expireSession()
{
    if (d->state == State::SignedOut && d->data.sessionToken.isEmpty()) {
        return;
    }
    if (d->state != State::SignedIn && d->state != State::Restoring && d->state != State::SignedOut) {
        qCWarning(lcAuth) << "expireSession() ignored in state" << d->state;
        return;
    }
    d->bumpGeneration();
    d->wipeSecrets();
    d->loginData = {};
    d->dsid.clear();
    d->phones.clear();
    d->persistTimer.stop();
    // Keep the Apple ID, the client id, the trust token and Apple's idmsa
    // cookies (they identify this browser as trusted); drop the iCloud web
    // session (its cookies and tokens), which is what expired.
    SessionData kept;
    kept.accountName = d->data.accountName;
    kept.clientId = d->data.clientId;
    kept.trustToken = d->data.trustToken;
    kept.accountCountry = d->data.accountCountry;
    kept.dsid = d->data.dsid;
    QList<QNetworkCookie> cookies;
    const auto all = d->jar.allCookies();
    for (const QNetworkCookie &c : all) {
        if (!c.domain().endsWith("icloud.com"_L1)) {
            cookies.append(c);
        }
    }
    d->data = kept;
    d->jar.setAllCookies(cookies);
    d->setState(State::SignedOut);
    qCInfo(lcAuth) << "session expired; the trust token is kept for the next sign-in";
    Q_EMIT sessionDataChanged();
}

void Session::restore(const SessionData &data)
{
    if (d->state != State::SignedOut && d->state != State::SignedIn) {
        qCWarning(lcAuth) << "restore() ignored in state" << d->state;
        return;
    }
    d->bumpGeneration();
    d->wipeSecrets();
    const QString oldAccount = d->data.accountName;
    d->data = data;
    d->ensureClientId();
    d->jar.setAllCookies(data.cookies);
    d->loginData = {};
    d->dsid.clear();
    if (oldAccount != d->data.accountName) {
        Q_EMIT accountNameChanged();
    }
    d->setState(State::Restoring);
    qCInfo(lcAuth) << "restoring saved session";

    if (!d->hasWebAuthCookie()) {
        d->accountLogin(LoginContext::Restore);
        return;
    }
    HttpRequest req = d->setupRequest("POST", u"/validate"_s, "null", {});
    d->send(req, [this](const HttpResponse &r) {
        if (r.networkError) {
            d->failRestore(AuthError::make(AuthError::Kind::Network, r.errorString));
            return;
        }
        if (r.status >= 500) {
            d->failRestore(proto::mapSetupError(r));
            return;
        }
        if (isSuccess(r.status)) {
            d->onLoginData(r, LoginContext::Restore, u"validate"_s);
            return;
        }
        if (proto::hasServiceError(r, u"-20209"_s)) {
            d->failRestore(proto::mapSetupError(r));
            return;
        }
        // Token cookie refused: try the saved session token (pyicloud does the same).
        qCInfo(lcAuth) << "validate refused (" << r.status << "); trying accountLogin with the saved token";
        d->accountLogin(LoginContext::Restore);
    });
}

SessionData Session::sessionData() const
{
    SessionData out = d->data;
    out.cookies = d->jar.allCookies();
    return out;
}

QList<TrustedPhoneNumber> Session::trustedPhoneNumbers() const
{
    return d->phones;
}

QVariantList Session::trustedPhoneNumbersVariant() const
{
    QVariantList list;
    for (const auto &p : std::as_const(d->phones)) {
        list.append(QVariant::fromValue(p));
    }
    return list;
}

Session::CodeDelivery Session::codeDelivery() const
{
    return d->delivery;
}

int Session::smsPhoneNumberId() const
{
    return d->smsPhoneId;
}

int Session::codeLength() const
{
    return d->codeLength;
}

QString Session::dsid() const
{
    return d->dsid;
}

QJsonObject Session::accountInfo() const
{
    return d->loginData.value(u"dsInfo"_s).toObject();
}

QJsonObject Session::webservices() const
{
    return d->loginData.value(u"webservices"_s).toObject();
}

QUrl Session::webserviceUrl(const QString &key) const
{
    const QJsonValue entry = webservices().value(key);
    const QString urlString = entry.toObject().value(u"url"_s).toString();
    const QUrl url(urlString);
    if (!url.isValid() || url.scheme() != "https"_L1 || url.host().isEmpty()) {
        return {};
    }
    return url;
}

void Session::request(const QByteArray &method, const QUrl &url, const QByteArray &body, QObject *context, ApiCallback callback, const RequestOptions &options)
{
    QPointer<QObject> ctx(context);
    const bool hadContext = context != nullptr;
    auto deliver = [ctx, hadContext, callback](const ApiResponse &response) {
        if (hadContext && !ctx) {
            return;
        }
        callback(response);
    };
    if (d->state != State::SignedIn) {
        ApiResponse response;
        response.error = AuthError::make(AuthError::Kind::SessionExpired, u"not signed in"_s);
        QTimer::singleShot(0, this, [deliver, response]() {
            deliver(response);
        });
        return;
    }
    HttpRequest req;
    req.method = method;
    req.url = url;
    req.body = body;
    if (options.addClientParams) {
        QUrlQuery query(url);
        const auto params = d->clientParams().queryItems(QUrl::FullyEncoded);
        for (const auto &item : params) {
            query.addQueryItem(item.first, item.second);
        }
        QUrl withQuery = url;
        withQuery.setQuery(query);
        req.url = withQuery;
    }
    d->addCommonHeaders(req, false);
    if (!options.accept.isEmpty()) {
        req.setHeader("Accept", options.accept);
    }
    if (!body.isEmpty() && !options.contentType.isEmpty()) {
        req.setHeader("Content-Type", options.contentType);
    }
    for (const auto &h : options.extraHeaders) {
        req.setHeader(h.first, h.second);
    }
    const quint64 id = ++d->apiSeq;
    d->pendingApi.insert(id, deliver);
    d->send(
        req,
        [this, id](const HttpResponse &r) {
            const auto deliverIt = d->pendingApi.take(id);
            if (!deliverIt) {
                return;
            }
            ApiResponse response;
            response.status = r.status;
            response.headers = r.headers;
            response.body = r.body;
            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(r.body, &err);
            if (err.error == QJsonParseError::NoError) {
                response.json = doc;
            }
            if (r.networkError) {
                response.error = AuthError::make(AuthError::Kind::Network, r.errorString);
            } else if (!isSuccess(r.status)) {
                response.error = proto::mapSetupError(r);
                if (response.error.kind == AuthError::Kind::SessionExpired) {
                    Q_EMIT sessionExpired();
                }
            }
            deliverIt(response);
        },
        options.sendCookies);
}

void Session::getJson(const QUrl &url, QObject *context, ApiCallback callback)
{
    request("GET", url, {}, context, std::move(callback));
}

void Session::postJson(const QUrl &url, const QJsonValue &body, QObject *context, ApiCallback callback)
{
    QByteArray bytes;
    if (body.isObject()) {
        bytes = QJsonDocument(body.toObject()).toJson(QJsonDocument::Compact);
    } else if (body.isArray()) {
        bytes = QJsonDocument(body.toArray()).toJson(QJsonDocument::Compact);
    } else {
        bytes = "{}";
    }
    request("POST", url, bytes, context, std::move(callback));
}

void Session::setRetryRefusedInit(bool retry)
{
    d->retryRefusedInit = retry;
}

void Session::setPersistDelay(int milliseconds)
{
    d->persistTimer.setInterval(milliseconds);
}

} // namespace icloud
