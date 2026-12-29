// SPDX-License-Identifier: GPL-3.0-or-later
// A scripted stand-in for idmsa.apple.com and setup.icloud.com. It verifies the
// SRP proof for real (TestSrpServer), so a wrong password fails the way it
// would against Apple. Response shapes follow icloudpd/pyicloud fixtures.
#pragma once

#include <icloud/srp.h>
#include <icloud/transport.h>

#include "testsrpserver.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QUrlQuery>

#include <functional>
#include <memory>

using namespace Qt::StringLiterals;
using icloud::HttpRequest;
using icloud::HttpResponse;

class ScriptedTransport : public icloud::Transport
{
public:
    std::function<HttpResponse(const HttpRequest &)> handler;
    /// Optional: how long to hold each answer (ms), e.g. to make later requests answer first.
    std::function<int(const HttpRequest &)> delayMs;
    QList<HttpRequest> requests;

    void send(const HttpRequest &request, Callback callback) override
    {
        requests.append(request);
        const HttpResponse response = handler ? handler(request) : HttpResponse{};
        QTimer::singleShot(delayMs ? delayMs(request) : 0, this, [callback, response]() {
            callback(response);
        });
    }

    QList<HttpRequest> matching(const QString &pathSuffix) const
    {
        QList<HttpRequest> out;
        for (const auto &r : requests) {
            if (r.url.path().endsWith(pathSuffix)) {
                out.append(r);
            }
        }
        return out;
    }
};

inline HttpResponse jsonResponse(int status, const QJsonObject &body, icloud::HttpHeaders headers = {})
{
    HttpResponse r;
    r.status = status;
    r.headers = std::move(headers);
    r.headers.append(qMakePair(QByteArray("Content-Type"), QByteArray("application/json;charset=UTF-8")));
    r.body = QJsonDocument(body).toJson(QJsonDocument::Compact);
    return r;
}

inline HttpResponse emptyResponse(int status, icloud::HttpHeaders headers = {})
{
    HttpResponse r;
    r.status = status;
    r.headers = std::move(headers);
    return r;
}

struct FakeApple {
    // ---- configuration ----
    QString account = QStringLiteral("jdoe@example.com");
    QByteArray password = "correct-horse-battery-staple";
    QString protocol = QStringLiteral("s2k_fo");
    QByteArray salt = QByteArray::fromHex("00111111111111111111111111111111");
    int iterations = 1000;
    bool require2fa = true;
    bool hasTrustedDevices = true;
    bool securityKey = false;
    QString code = QStringLiteral("123456");
    int initRefusals = 0;
    bool malformedInit = false;
    bool lockedOnComplete = false;
    bool accept409Valid = false;
    bool validateAccepts = true;
    /// Offer the photosupload webservice in the login answer (pyicloud fixtures name it so).
    bool offerPhotosUpload = true;
    /// Offer the legacy "sharedstreams" webservice (pyicloud base.py:1901-1903 reads it as optional).
    bool offerSharedStreams = true;
    bool accountLoginAcceptsSavedToken = true;
    QByteArray accountLoginBodyOverride;

    // ---- issued secrets (tests search logs for these) ----
    QString preTwoFactorSessionToken = QStringLiteral("PRE2FA-SESSION-TOKEN-9f8e");
    QString sessionToken = QStringLiteral("SESSION-TOKEN-7c6b5a");
    QString trustToken = QStringLiteral("HSARMTKN-TRUST-4d3c2b");
    QByteArray webAuthToken = "\"v=2:t=WEBAUTH-SECRET-1a2b\"";
    QString dsid = QStringLiteral("8181818181");

    // ---- state ----
    std::unique_ptr<TestSrpServer> srp;
    bool trusted = false;
    bool smsSent = false;
    QStringList failures;

    void check(bool ok, const QString &what)
    {
        if (!ok) {
            failures << what;
        }
    }

    void checkIdmsaHeaders(const HttpRequest &r, bool signInOrigin)
    {
        const QByteArray key = "d39ba9916b7251055b22c7f910e2ea796ee65e98b2ddecea8f5dde8d9d1a815d";
        check(r.header("X-Apple-Widget-Key") == key, u"widget key on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Client-Id") == key, u"oauth client id on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Client-Type") == "firstPartyAuth", u"client type on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Redirect-URI") == "https://www.icloud.com", u"redirect uri on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Response-Type") == "code", u"response type on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Response-Mode") == "web_message", u"response mode on "_s + r.url.path());
        check(r.header("X-Apple-OAuth-Require-Grant-Code") == "true", u"grant code on "_s + r.url.path());
        const QByteArray state = r.header("X-Apple-OAuth-State");
        check(state.startsWith("auth-") && state == r.header("X-Apple-Frame-Id"), u"state/frame id on "_s + r.url.path());
        const QByteArray origin = signInOrigin ? "https://idmsa.apple.com" : "https://www.icloud.com";
        check(r.header("Origin") == origin, u"origin on "_s + r.url.path());
        check(r.header("Referer") == origin + '/', u"referer on "_s + r.url.path());
        check(r.header("User-Agent").startsWith("Mozilla/5.0"), u"user agent on "_s + r.url.path());
    }

    void checkSessionHeaders(const HttpRequest &r)
    {
        check(r.header("scnt") == "SCNT-FROM-INIT" || r.header("scnt") == "SCNT-FROM-COMPLETE", u"scnt on "_s + r.url.path());
        check(r.header("X-Apple-ID-Session-Id") == "SESSION-ID-1", u"session id on "_s + r.url.path());
    }

    QByteArray derivedKey() const
    {
        return icloud::ApplePassword::deriveKey(icloud::ApplePassword::preHash(password, protocol), salt, iterations);
    }

    QJsonObject loginJson(bool trustedBrowser) const
    {
        QJsonObject o{
            {u"dsInfo"_s, QJsonObject{{u"dsid"_s, dsid}, {u"hsaVersion"_s, 2}, {u"fullName"_s, u"J Doe"_s}, {u"appleId"_s, account}}},
            {u"hsaTrustedBrowser"_s, trustedBrowser},
            {u"hsaChallengeRequired"_s, false},
            {u"webservices"_s,
             QJsonObject{
                 {u"ckdatabasews"_s, QJsonObject{{u"url"_s, u"https://p42-ckdatabasews.icloud.com:443"_s}, {u"status"_s, u"active"_s}}},
                 {u"insecure"_s, QJsonObject{{u"url"_s, u"http://example.icloud.com"_s}}},
             }},
        };
        if (offerSharedStreams) {
            QJsonObject ws = o.value("webservices"_L1).toObject();
            ws.insert(u"sharedstreams"_s, QJsonObject{{u"url"_s, u"https://p42-sharedstreams.icloud.com:443"_s}, {u"status"_s, u"active"_s}});
            o.insert(u"webservices"_s, ws);
        }
        if (offerPhotosUpload) {
            QJsonObject ws = o.value("webservices"_L1).toObject();
            ws.insert(u"photosupload"_s, QJsonObject{{u"url"_s, u"https://p42-uploadphotos.icloud.com:443"_s}, {u"status"_s, u"active"_s}});
            o.insert(u"webservices"_s, ws);
        }
        return o;
    }

    icloud::HttpHeaders loginCookies() const
    {
        return {
            {"Set-Cookie", "X-APPLE-WEBAUTH-TOKEN=" + webAuthToken + "; Domain=.icloud.com; Path=/; Secure; HttpOnly"},
            {"Set-Cookie", "X-APPLE-WEBAUTH-USER=\"v=1:s=0:d=" + dsid.toLatin1() + "\"; Domain=.icloud.com; Path=/; Secure; Max-Age=31536000"},
        };
    }

    QByteArray bootArgsHtml() const
    {
        QJsonObject pnv{
            {u"trustedPhoneNumbers"_s,
             QJsonArray{QJsonObject{{u"numberWithDialCode"_s, u"+1 (•••) •••-••80"_s},
                                    {u"pushMode"_s, u"sms"_s},
                                    {u"obfuscatedNumber"_s, u"(•••) •••-••80"_s},
                                    {u"lastTwoDigits"_s, u"80"_s},
                                    {u"id"_s, 1}},
                        QJsonObject{{u"pushMode"_s, u"sms"_s}, {u"obfuscatedNumber"_s, u"(•••) •••-••22"_s}, {u"id"_s, 2}, {u"nonFTEU"_s, true}}}},
            {u"securityCode"_s, QJsonObject{{u"length"_s, 6}, {u"tooManyCodesSent"_s, false}}},
            {u"authenticationType"_s, u"hsa2"_s},
        };
        QJsonObject twoSV{{u"supportedPushModes"_s, QJsonArray{u"voice"_s, u"sms"_s}}, {u"phoneNumberVerification"_s, pnv}};
        if (securityKey) {
            twoSV[u"fsaChallenge"_s] = QJsonObject{{u"challenge"_s, u"abc"_s}, {u"keyHandles"_s, QJsonArray{u"k1"_s}}, {u"rpId"_s, u"apple.com"_s}};
            twoSV[u"keyNames"_s] = QJsonArray{u"YubiKey"_s};
        }
        QJsonObject direct{{u"hasTrustedDevices"_s, hasTrustedDevices}, {u"authType"_s, u"hsa2"_s}, {u"twoSV"_s, twoSV}};
        const QByteArray json = QJsonDocument(QJsonObject{{u"direct"_s, direct}}).toJson(QJsonDocument::Compact);
        return "<!DOCTYPE html><html><head><script type=\"application/json\" class=\"pre\">{\"x\":1}</script>"
               "<script type=\"application/json\" class=\"boot_args\">"
            + json + "</script></head><body></body></html>";
    }

    HttpResponse handle(const HttpRequest &r)
    {
        const QString host = r.url.host();
        const QString path = r.url.path();
        const QJsonObject body = QJsonDocument::fromJson(r.body).object();

        if (host == "idmsa.apple.com"_L1) {
            if (path == "/appleauth/auth/signin/init"_L1 && r.method == "POST") {
                checkIdmsaHeaders(r, true);
                check(r.header("Content-Type") == "application/json", u"init content type"_s);
                check(body.value(u"accountName"_s).toString() == account, u"init accountName"_s);
                check(body.value(u"protocols"_s).toArray() == QJsonArray{u"s2k"_s, u"s2k_fo"_s}, u"init protocols"_s);
                check(body.keys() == QStringList({u"a"_s, u"accountName"_s, u"protocols"_s}), u"init keys"_s);
                if (initRefusals > 0) {
                    --initRefusals;
                    return jsonResponse(400,
                                        QJsonObject{{u"serviceErrors"_s,
                                                     QJsonArray{QJsonObject{{u"code"_s, u"-900007"_s}, {u"message"_s, u"Your request could not be completed."_s}}}}},
                                        {{"scnt", "SCNT-FROM-INIT"}});
                }
                if (malformedInit) {
                    return jsonResponse(200, QJsonObject{{u"salt"_s, 5}, {u"protocol"_s, u"s2k_v2"_s}});
                }
                const QByteArray derived = derivedKey();
                const QByteArray x =
                    icloud::Srp6aClient::digest(icloud::SrpHash::Sha256, salt + icloud::Srp6aClient::digest(icloud::SrpHash::Sha256, ":" + derived));
                srp = std::make_unique<TestSrpServer>(icloud::SrpGroup::rfc5054_2048(), icloud::SrpHash::Sha256, x, salt);
                lastA = QByteArray::fromBase64(body.value(u"a"_s).toString().toLatin1());
                return jsonResponse(200,
                                    QJsonObject{
                                        {u"iteration"_s, iterations},
                                        {u"salt"_s, QString::fromLatin1(salt.toBase64())},
                                        {u"protocol"_s, protocol},
                                        {u"b"_s, QString::fromLatin1(srp->publicB().toBase64())},
                                        {u"c"_s, u"d-123-4567:RNO"_s},
                                    },
                                    {{"scnt", "SCNT-FROM-INIT"},
                                     {"X-Apple-ID-Session-Id", "SESSION-ID-1"},
                                     {"Set-Cookie", "aasp=AASP-COOKIE-SECRET; Domain=idmsa.apple.com; Path=/; Secure; HttpOnly"}});
            }
            if (path == "/appleauth/auth/signin/complete"_L1 && r.method == "POST") {
                checkIdmsaHeaders(r, true);
                checkSessionHeaders(r);
                check(r.url.query() == "isRememberMeEnabled=true"_L1, u"complete query"_s);
                check(r.header("Cookie").contains("aasp=AASP-COOKIE-SECRET"), u"complete cookie"_s);
                check(body.value(u"c"_s).toString() == "d-123-4567:RNO"_L1, u"complete c"_s);
                check(body.value(u"rememberMe"_s).toBool(), u"complete rememberMe"_s);
                check(body.value(u"accountName"_s).toString() == account, u"complete accountName"_s);
                check(body.value(u"trustTokens"_s).isArray(), u"complete trustTokens"_s);
                const QByteArray m1 = QByteArray::fromBase64(body.value(u"m1"_s).toString().toLatin1());
                const QByteArray m2 = QByteArray::fromBase64(body.value(u"m2"_s).toString().toLatin1());
                if (lockedOnComplete) {
                    return jsonResponse(403,
                                        QJsonObject{{u"serviceErrors"_s,
                                                     QJsonArray{QJsonObject{{u"code"_s, u"-20209"_s}, {u"message"_s, u"This Apple Account has been locked."_s}}}}});
                }
                if (!srp || !srp->verify(account.toUtf8(), lastA, m1) || m2 != srp->serverProof()) {
                    return jsonResponse(401,
                                        QJsonObject{{u"serviceErrors"_s,
                                                     QJsonArray{QJsonObject{{u"code"_s, u"-20101"_s},
                                                                            {u"message"_s, u"Check the account information you entered and try again."_s}}}}});
                }
                const bool knownTrust = body.value(u"trustTokens"_s).toArray().contains(trustToken);
                if (require2fa && !knownTrust) {
                    return jsonResponse(409,
                                        QJsonObject{{u"authType"_s, u"hsa2"_s}},
                                        {{"X-Apple-Session-Token", preTwoFactorSessionToken.toLatin1()},
                                         {"scnt", "SCNT-FROM-COMPLETE"},
                                         {"X-Apple-ID-Account-Country", "USA"}});
                }
                trusted = true;
                return jsonResponse(200,
                                    QJsonObject{{u"authType"_s, u"hsa2"_s}},
                                    {{"X-Apple-Session-Token", sessionToken.toLatin1()},
                                     {"X-Apple-TwoSV-Trust-Token", trustToken.toLatin1()},
                                     {"X-Apple-ID-Account-Country", "USA"},
                                     {"scnt", "SCNT-FROM-COMPLETE"}});
            }
            if (path == "/appleauth/auth"_L1 && r.method == "GET") {
                checkIdmsaHeaders(r, false);
                checkSessionHeaders(r);
                if (r.header("Accept") == "text/html") {
                    HttpResponse resp;
                    resp.status = 200;
                    resp.headers = {{"Content-Type", "text/html;charset=UTF-8"}};
                    resp.body = bootArgsHtml();
                    return resp;
                }
                return jsonResponse(200, QJsonObject{{u"authType"_s, u"hsa2"_s}});
            }
            if (path == "/appleauth/auth/verify/trusteddevice/securitycode"_L1) {
                checkIdmsaHeaders(r, false);
                checkSessionHeaders(r);
                if (r.method == "PUT") {
                    check(r.body.isEmpty(), u"push PUT has no body"_s);
                    return emptyResponse(202);
                }
                check(r.header("Accept") == "application/json", u"verify accept"_s);
                check(body.keys() == QStringList{u"securityCode"_s}, u"verify keys"_s);
                if (body.value(u"securityCode"_s).toObject().value(u"code"_s).toString() == code) {
                    if (accept409Valid) {
                        return jsonResponse(409, QJsonObject{{u"securityCode"_s, QJsonObject{{u"valid"_s, true}}}});
                    }
                    return emptyResponse(204);
                }
                return jsonResponse(400,
                                    QJsonObject{{u"service_errors"_s,
                                                 QJsonArray{QJsonObject{{u"code"_s, u"-21669"_s}, {u"title"_s, u"Incorrect verification code."_s}}}},
                                                {u"hasError"_s, true}});
            }
            if (path == "/appleauth/auth/verify/phone"_L1 && r.method == "PUT") {
                checkIdmsaHeaders(r, false);
                checkSessionHeaders(r);
                check(body.value(u"mode"_s).toString() == "sms"_L1, u"sms mode"_s);
                check(body.value(u"phoneNumber"_s).toObject().contains(u"id"_s), u"sms phone id"_s);
                smsSent = true;
                return jsonResponse(200, QJsonObject{{u"trustedPhoneNumber"_s, QJsonObject{{u"id"_s, 1}}}});
            }
            if (path == "/appleauth/auth/verify/phone/securitycode"_L1 && r.method == "POST") {
                checkIdmsaHeaders(r, false);
                checkSessionHeaders(r);
                check(smsSent, u"sms requested before verify"_s);
                check(body.value(u"mode"_s).toString() == "sms"_L1, u"sms verify mode"_s);
                if (body.value(u"securityCode"_s).toObject().value(u"code"_s).toString() == code) {
                    return jsonResponse(200, QJsonObject{{u"securityCode"_s, QJsonObject{{u"valid"_s, true}}}});
                }
                return jsonResponse(400, QJsonObject{{u"securityCode"_s, QJsonObject{{u"valid"_s, false}}}});
            }
            if (path == "/appleauth/auth/2sv/trust"_L1 && r.method == "GET") {
                checkIdmsaHeaders(r, false);
                checkSessionHeaders(r);
                trusted = true;
                return emptyResponse(204,
                                     {{"X-Apple-Session-Token", sessionToken.toLatin1()},
                                      {"X-Apple-TwoSV-Trust-Token", trustToken.toLatin1()},
                                      {"Set-Cookie", "DES1234567=HSARMTKN-DEVICE; Domain=idmsa.apple.com; Path=/; Secure; HttpOnly; Max-Age=2592000"}});
            }
        }
        if (host == "setup.icloud.com"_L1) {
            check(r.header("Origin") == "https://www.icloud.com", u"setup origin"_s);
            check(r.header("Referer") == "https://www.icloud.com/", u"setup referer"_s);
            check(!r.header("Cookie").contains("aasp="), u"idmsa cookie leaked to setup"_s);
            if (path == "/setup/ws/1/accountLogin"_L1 && r.method == "POST") {
                check(body.value(u"extended_login"_s).toBool(), u"accountLogin extended_login"_s);
                check(body.contains(u"trustToken"_s) && body.contains(u"accountCountryCode"_s), u"accountLogin keys"_s);
                if (!accountLoginBodyOverride.isEmpty()) {
                    HttpResponse resp;
                    resp.status = 200;
                    resp.headers = {{"Content-Type", "text/html"}};
                    resp.body = accountLoginBodyOverride;
                    return resp;
                }
                const QString token = body.value(u"dsWebAuthToken"_s).toString();
                if (token != sessionToken || !accountLoginAcceptsSavedToken) {
                    return jsonResponse(421, QJsonObject{{u"success"_s, false}, {u"error"_s, u"Invalid global session"_s}});
                }
                return jsonResponse(200, loginJson(trusted), loginCookies());
            }
            if (path == "/setup/ws/1/validate"_L1 && r.method == "POST") {
                check(r.body == "null", u"validate body"_s);
                if (!validateAccepts || !r.header("Cookie").contains(QByteArray("X-APPLE-WEBAUTH-TOKEN=" + webAuthToken))) {
                    return jsonResponse(421, QJsonObject{{u"error"_s, u"Missing X-APPLE-WEBAUTH-TOKEN cookie"_s}});
                }
                return jsonResponse(200, loginJson(true));
            }
            if (path == "/setup/ws/1/logout"_L1 && r.method == "POST") {
                return jsonResponse(200, QJsonObject{{u"success"_s, true}});
            }
        }
        if (host == "p42-ckdatabasews.icloud.com"_L1) {
            if (path.endsWith("/expired"_L1)) {
                return jsonResponse(421, QJsonObject{{u"error"_s, u"Authentication required"_s}});
            }
            return jsonResponse(200, QJsonObject{{u"records"_s, QJsonArray{}}});
        }
        failures << (u"unexpected request "_s + QString::fromLatin1(r.method) + u' ' + host + path);
        return emptyResponse(404);
    }

    QByteArray lastA;
};
