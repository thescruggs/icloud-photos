// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/session.h>

#include "fakeapple.h"

#include <QCryptographicHash>
#include <QLoggingCategory>
#include <QNetworkCookie>
#include <QSignalSpy>
#include <QTest>

using namespace icloud;

namespace
{
QStringList g_logs;

void captureMessages(QtMsgType, const QMessageLogContext &context, const QString &message)
{
    g_logs << (QString::fromLatin1(context.category ? context.category : "") + u": "_s + message);
}

using State = Session::State;
} // namespace

class TestSession : public QObject
{
    Q_OBJECT

private:
    ScriptedTransport *transport = nullptr;
    std::unique_ptr<FakeApple> apple;
    std::unique_ptr<Session> session;
    QtMessageHandler previousHandler = nullptr;

    void newSession()
    {
        session.reset();
        transport = new ScriptedTransport;
        transport->handler = [this](const HttpRequest &r) {
            return apple->handle(r);
        };
        session = std::make_unique<Session>(transport);
        session->setPersistDelay(10);
    }

    /// Everything that must never leave the process except where Apple expects it, nor reach a log.
    QList<QByteArray> secrets() const
    {
        const QByteArray digest = QCryptographicHash::hash(apple->password, QCryptographicHash::Sha256);
        return {apple->password,
                apple->password.toBase64(),
                digest.toHex(),
                digest.toBase64(),
                apple->code.toLatin1(),
                apple->sessionToken.toLatin1(),
                apple->preTwoFactorSessionToken.toLatin1(),
                apple->trustToken.toLatin1(),
                "WEBAUTH-SECRET",
                "AASP-COOKIE-SECRET",
                "HSARMTKN-DEVICE",
                "SCNT-FROM",
                "SESSION-ID-1",
                apple->dsid.toLatin1()};
    }

    void signInWithCode()
    {
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"  JDoe@Example.com "_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));
        QCOMPARE(session->state(), State::AwaitingTwoFactor);
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->submitTwoFactorCode(apple->code);
        QVERIFY(signedIn.wait(2000));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QLoggingCategory::setFilterRules(u"nimbus.icloud.*=true"_s);
        previousHandler = qInstallMessageHandler(captureMessages);
    }

    void cleanupTestCase()
    {
        qInstallMessageHandler(previousHandler);
    }

    void init()
    {
        g_logs.clear();
        apple = std::make_unique<FakeApple>();
        apple->code = u"481216"_s;
        newSession();
    }

    void cleanup()
    {
        QVERIFY2(apple->failures.isEmpty(), qPrintable(apple->failures.join(u"\n"_s)));
        // The password (or anything derived from it alone) never goes on the wire.
        const QByteArray digest = QCryptographicHash::hash(apple->password, QCryptographicHash::Sha256);
        for (const HttpRequest &r : std::as_const(transport->requests)) {
            QByteArray all = r.url.toEncoded() + r.body;
            for (const auto &h : r.headers) {
                all += h.first + h.second;
            }
            for (const QByteArray &needle : {apple->password, apple->password.toBase64(), digest.toHex(), digest.toBase64()}) {
                QVERIFY2(!all.contains(needle), qPrintable(u"password material in request to "_s + r.url.path()));
            }
        }
        // No secret ever reaches the log.
        const QString logs = g_logs.join(u'\n');
        for (const QByteArray &s : secrets()) {
            QVERIFY2(!logs.contains(QString::fromLatin1(s)), qPrintable(u"secret in log: "_s + QString::fromLatin1(s.left(6)) + u"..."_s));
        }
        session.reset();
    }

    void signInWithoutTwoFactor()
    {
        apple->require2fa = false;
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        QSignalSpy failed(session.get(), &Session::signInFailed);
        QSignalSpy dataChanged(session.get(), &Session::sessionDataChanged);
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QCOMPARE(session->state(), State::SigningIn);
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(failed.count(), 0);
        QCOMPARE(twoFactor.count(), 0);
        QVERIFY(dataChanged.count() >= 1);
        QCOMPARE(session->state(), State::SignedIn);
        QCOMPARE(session->dsid(), apple->dsid);
        QCOMPARE(session->webserviceUrl(u"ckdatabasews"_s), QUrl(u"https://p42-ckdatabasews.icloud.com:443"_s));
        QVERIFY(!session->webserviceUrl(u"insecure"_s).isValid());
        QVERIFY(!session->webserviceUrl(u"missing"_s).isValid());
        QCOMPARE(session->accountInfo().value(u"fullName"_s).toString(), u"J Doe"_s);

        // Request sequence: init, complete, accountLogin.
        QCOMPARE(transport->requests.size(), 3);
        QCOMPARE(transport->requests[0].url.path(), u"/appleauth/auth/signin/init"_s);
        QCOMPARE(transport->requests[1].url.path(), u"/appleauth/auth/signin/complete"_s);
        QCOMPARE(transport->requests[2].url.toString(), u"https://setup.icloud.com/setup/ws/1/accountLogin"_s);
        const QJsonObject login = QJsonDocument::fromJson(transport->requests[2].body).object();
        QCOMPARE(login.value(u"dsWebAuthToken"_s).toString(), apple->sessionToken);
        QCOMPARE(login.value(u"accountCountryCode"_s).toString(), u"USA"_s);
        QCOMPARE(login.value(u"trustToken"_s).toString(), apple->trustToken);

        const SessionData data = session->sessionData();
        QCOMPARE(data.accountName, u"jdoe@example.com"_s);
        QCOMPARE(data.sessionToken, apple->sessionToken);
        QCOMPARE(data.trustToken, apple->trustToken);
        QVERIFY(data.clientId.startsWith(u"auth-"_s));
        bool webauth = false;
        for (const auto &c : data.cookies) {
            webauth |= c.name() == "X-APPLE-WEBAUTH-TOKEN";
        }
        QVERIFY(webauth);
    }

    void signInWithTwoFactor()
    {
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        QSignalSpy states(session.get(), &Session::stateChanged);
        session->signIn(u"  JDoe@Example.com "_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));
        QCOMPARE(session->state(), State::AwaitingTwoFactor);
        QCOMPARE(session->accountName(), u"jdoe@example.com"_s);
        QCOMPARE(session->codeDelivery(), Session::CodeDelivery::TrustedDevice);
        QCOMPARE(session->codeLength(), 6);
        const auto phones = session->trustedPhoneNumbers();
        QCOMPARE(phones.size(), 2);
        QCOMPARE(phones[0].id, 1);
        QCOMPARE(phones[0].obfuscatedNumber, u"(•••) •••-••80"_s);
        QCOMPARE(phones[1].nonFteu, 1);
        QCOMPARE(session->trustedPhoneNumbersVariant().size(), 2);

        // The trusted-device prompt was requested.
        QCOMPARE(transport->matching(u"/verify/trusteddevice/securitycode"_s).size(), 1);
        QCOMPARE(transport->matching(u"/verify/trusteddevice/securitycode"_s).first().method, QByteArray("PUT"));
        QCOMPARE(transport->matching(u"/accountLogin"_s).size(), 0);

        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->submitTwoFactorCode(u" "_s + apple->code + u" "_s);
        QCOMPARE(session->state(), State::VerifyingCode);
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(session->state(), State::SignedIn);

        const auto verify = transport->matching(u"/verify/trusteddevice/securitycode"_s);
        QCOMPARE(verify.size(), 2);
        QCOMPARE(verify[1].method, QByteArray("POST"));
        QCOMPARE(QJsonDocument::fromJson(verify[1].body).object().value(u"securityCode"_s).toObject().value(u"code"_s).toString(), apple->code);
        QCOMPARE(transport->matching(u"/2sv/trust"_s).size(), 1);
        const auto login = transport->matching(u"/accountLogin"_s);
        QCOMPARE(login.size(), 1);
        QCOMPARE(QJsonDocument::fromJson(login[0].body).object().value(u"dsWebAuthToken"_s).toString(), apple->sessionToken);
        QCOMPARE(session->sessionData().trustToken, apple->trustToken);

        QList<State> seen;
        for (const auto &args : std::as_const(states)) {
            seen << args.at(0).value<State>();
        }
        QCOMPARE(seen, (QList<State>{State::SigningIn, State::AwaitingTwoFactor, State::VerifyingCode, State::SignedIn}));
        // Logging is captured (so the secret checks in cleanup() mean something) and names endpoints only.
        const QString logs = g_logs.join(u'\n');
        QVERIFY(logs.contains(u"POST idmsa.apple.com/appleauth/auth/signin/init -> 200"_s));
        QVERIFY(logs.contains(u"GET idmsa.apple.com/appleauth/auth/2sv/trust -> 204"_s));
    }

    void wrongPassword()
    {
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, u"not-the-password"_s);
        QVERIFY(failed.wait(2000));
        const auto error = failed.first().first().value<AuthError>();
        QCOMPARE(error.kind, AuthError::Kind::BadCredentials);
        QCOMPARE(error.httpStatus, 401);
        QCOMPARE(error.appleCode, u"-20101"_s);
        QCOMPARE(session->state(), State::SignedOut);
        // Exactly one attempt.
        QCOMPARE(transport->matching(u"/signin/init"_s).size(), 1);
        QCOMPARE(transport->matching(u"/signin/complete"_s).size(), 1);
        QCOMPARE(transport->requests.size(), 2);
        const QByteArray body = transport->requests[1].body + transport->requests[0].body;
        QVERIFY(!body.contains("not-the-password"));
        QVERIFY(!g_logs.join(u'\n').contains(u"not-the-password"_s));
    }

    void wrongTwoFactorCode()
    {
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));

        QSignalSpy rejected(session.get(), &Session::twoFactorCodeRejected);
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->submitTwoFactorCode(u"000000"_s);
        QVERIFY(rejected.wait(2000));
        QCOMPARE(rejected.first().first().value<AuthError>().kind, AuthError::Kind::TwoFactorCodeWrong);
        QCOMPARE(rejected.first().first().value<AuthError>().appleCode, u"-21669"_s);
        QCOMPARE(session->state(), State::AwaitingTwoFactor);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(transport->matching(u"/2sv/trust"_s).size(), 0);

        // Malformed codes are refused locally, without a request.
        const auto before = transport->requests.size();
        session->submitTwoFactorCode(u"12345"_s);
        QVERIFY(rejected.wait(2000));
        session->submitTwoFactorCode(u"12345a"_s);
        QVERIFY(rejected.wait(2000));
        QCOMPARE(transport->requests.size(), before);

        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->submitTwoFactorCode(apple->code);
        QVERIFY(signedIn.wait(2000));
    }

    void accepted409Code()
    {
        apple->accept409Valid = true;
        signInWithCode();
        QCOMPARE(session->state(), State::SignedIn);
    }

    void smsCode()
    {
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));
        QSignalSpy sent(session.get(), &Session::smsCodeSent);
        session->requestSmsCode(2);
        QVERIFY(sent.wait(2000));
        QCOMPARE(session->codeDelivery(), Session::CodeDelivery::Sms);
        QCOMPARE(session->smsPhoneNumberId(), 2);
        const auto put = transport->matching(u"/verify/phone"_s);
        QCOMPARE(put.size(), 1);
        QCOMPARE(put[0].method, QByteArray("PUT"));
        const QJsonObject body = QJsonDocument::fromJson(put[0].body).object();
        QCOMPARE(body.value(u"phoneNumber"_s).toObject(), (QJsonObject{{u"id"_s, 2}, {u"nonFTEU"_s, true}}));

        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->submitTwoFactorCode(apple->code);
        QVERIFY(signedIn.wait(2000));
        const auto verify = transport->matching(u"/verify/phone/securitycode"_s);
        QCOMPARE(verify.size(), 1);
        const QJsonObject vb = QJsonDocument::fromJson(verify[0].body).object();
        QCOMPARE(vb.value(u"phoneNumber"_s).toObject().value(u"id"_s).toInt(), 2);
        QCOMPARE(vb.value(u"mode"_s).toString(), u"sms"_s);
        QCOMPARE(vb.value(u"securityCode"_s).toObject().value(u"code"_s).toString(), apple->code);
    }

    void automaticSmsWithoutTrustedDevices()
    {
        apple->hasTrustedDevices = false;
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));
        QCOMPARE(session->codeDelivery(), Session::CodeDelivery::Sms);
        QCOMPARE(session->smsPhoneNumberId(), 1);
        QCOMPARE(transport->matching(u"/verify/trusteddevice/securitycode"_s).size(), 0);
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->submitTwoFactorCode(apple->code);
        QVERIFY(signedIn.wait(2000));
    }

    void securityKeyAccountUnsupported()
    {
        apple->securityKey = true;
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::Unsupported);
    }

    void accountLocked()
    {
        apple->lockedOnComplete = true;
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        const auto error = failed.first().first().value<AuthError>();
        QCOMPARE(error.kind, AuthError::Kind::AccountLocked);
        QCOMPARE(error.appleCode, u"-20209"_s);
    }

    void initRefusedOnceIsRetriedOnce()
    {
        apple->require2fa = false;
        apple->initRefusals = 1;
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(signedIn.wait(2000));
        const auto inits = transport->matching(u"/signin/init"_s);
        QCOMPARE(inits.size(), 2);
        // A fresh key for the second init.
        QVERIFY(QJsonDocument::fromJson(inits[0].body).object().value(u"a"_s) != QJsonDocument::fromJson(inits[1].body).object().value(u"a"_s));
        QCOMPARE(transport->matching(u"/signin/complete"_s).size(), 1);
    }

    void initRefusedTwiceFails()
    {
        apple->initRefusals = 5;
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::RateLimited);
        QCOMPARE(transport->matching(u"/signin/init"_s).size(), 2);
        QCOMPARE(transport->matching(u"/signin/complete"_s).size(), 0);
    }

    void initRefusalNotRetriedWhenDisabled()
    {
        apple->initRefusals = 1;
        session->setRetryRefusedInit(false);
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(transport->matching(u"/signin/init"_s).size(), 1);
    }

    void malformedInitIsProtocolChange()
    {
        apple->malformedInit = true;
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::ProtocolChanged);
        QCOMPARE(transport->matching(u"/signin/complete"_s).size(), 0);
    }

    void unexpectedAccountLoginIsProtocolChange()
    {
        apple->require2fa = false;
        apple->accountLoginBodyOverride = "<html>maintenance</html>";
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::ProtocolChanged);
    }

    void networkFailure()
    {
        transport->handler = [](const HttpRequest &) {
            HttpResponse r;
            r.networkError = true;
            r.errorString = u"HostNotFoundError"_s;
            return r;
        };
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::Network);
        QCOMPARE(transport->requests.size(), 1);
    }

    void cancelDuringTwoFactor()
    {
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(twoFactor.wait(2000));
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->cancel();
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::Cancelled);
        QCOMPARE(session->state(), State::SignedOut);
    }

    void restoreValidSession()
    {
        signInWithCode();
        const SessionData saved = *SessionData::fromJson(session->sessionData().toJson());
        const auto requestsBefore = transport->requests.size();
        Q_UNUSED(requestsBefore);

        newSession();
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->restore(saved);
        QCOMPARE(session->state(), State::Restoring);
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(session->state(), State::SignedIn);
        QCOMPARE(session->dsid(), apple->dsid);
        QCOMPARE(session->accountName(), u"jdoe@example.com"_s);
        QCOMPARE(transport->requests.size(), 1);
        QCOMPARE(transport->requests[0].url.toString(), u"https://setup.icloud.com/setup/ws/1/validate"_s);
        QVERIFY(transport->requests[0].header("Cookie").contains("X-APPLE-WEBAUTH-TOKEN="));
        QVERIFY(session->webserviceUrl(u"ckdatabasews"_s).isValid());
    }

    void restoreFallsBackToSessionToken()
    {
        signInWithCode();
        const SessionData saved = session->sessionData();
        apple->validateAccepts = false;
        newSession();
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->restore(saved);
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(transport->requests.size(), 2);
        QCOMPARE(transport->requests[1].url.path(), u"/setup/ws/1/accountLogin"_s);
    }

    void restoreExpiredSession()
    {
        signInWithCode();
        const SessionData saved = session->sessionData();
        apple->validateAccepts = false;
        apple->accountLoginAcceptsSavedToken = false;
        newSession();
        QSignalSpy failed(session.get(), &Session::restoreFailed);
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->restore(saved);
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::SessionExpired);
        QCOMPARE(signedIn.count(), 0);
        QCOMPARE(session->state(), State::SignedOut);
        // No password attempt was made, and the trust token survives for the next sign-in.
        QCOMPARE(transport->matching(u"/signin/init"_s).size(), 0);
        QCOMPARE(session->sessionData().trustToken, apple->trustToken);
        QCOMPARE(session->accountName(), u"jdoe@example.com"_s);

        // A password sign-in now sends the trust token and skips 2FA.
        apple->accountLoginAcceptsSavedToken = true;
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(twoFactor.count(), 0);
        const auto complete = transport->matching(u"/signin/complete"_s);
        QCOMPARE(QJsonDocument::fromJson(complete[0].body).object().value(u"trustTokens"_s).toArray(), QJsonArray{apple->trustToken});
    }

    void restoreNetworkFailureKeepsData()
    {
        signInWithCode();
        const SessionData saved = session->sessionData();
        newSession();
        transport->handler = [](const HttpRequest &) {
            HttpResponse r;
            r.networkError = true;
            r.errorString = u"TimeoutError"_s;
            return r;
        };
        QSignalSpy failed(session.get(), &Session::restoreFailed);
        session->restore(saved);
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::Network);
        QVERIFY(session->sessionData() == saved);
    }

    void authenticatedRequests()
    {
        signInWithCode();
        const QUrl base = session->webserviceUrl(u"ckdatabasews"_s);
        QUrl url = base;
        url.setPath(u"/database/1/com.apple.photos.cloud/production/private/records/query"_s);
        url.setQuery(u"remapEnums=true"_s);

        QObject context;
        bool called = false;
        ApiResponse result;
        session->postJson(url, QJsonObject{{u"query"_s, QJsonObject{{u"recordType"_s, u"CPLAssetAndMasterByAddedDate"_s}}}}, &context, [&](const ApiResponse &r) {
            called = true;
            result = r;
        });
        QTRY_VERIFY(called);
        QVERIFY(result.ok());
        QCOMPARE(result.status, 200);
        QVERIFY(result.json.object().contains(u"records"_s));

        const HttpRequest sent = transport->requests.last();
        QCOMPARE(sent.method, QByteArray("POST"));
        const QUrlQuery query(sent.url);
        QCOMPARE(query.queryItemValue(u"remapEnums"_s), u"true"_s);
        QCOMPARE(query.queryItemValue(u"dsid"_s), apple->dsid);
        QCOMPARE(query.queryItemValue(u"clientId"_s), session->sessionData().clientId);
        QVERIFY(!query.queryItemValue(u"clientBuildNumber"_s).isEmpty());
        QVERIFY(!query.queryItemValue(u"clientMasteringNumber"_s).isEmpty());
        QCOMPARE(sent.header("Origin"), QByteArray("https://www.icloud.com"));
        QCOMPARE(sent.header("Referer"), QByteArray("https://www.icloud.com/"));
        QCOMPARE(sent.header("Content-Type"), QByteArray("text/plain"));
        QVERIFY(sent.header("Cookie").contains("X-APPLE-WEBAUTH-TOKEN="));
        QVERIFY(!sent.header("Cookie").contains("aasp="));
        QCOMPARE(QJsonDocument::fromJson(sent.body).object().value(u"query"_s).toObject().value(u"recordType"_s).toString(),
                 u"CPLAssetAndMasterByAddedDate"_s);

        // 421 -> SessionExpired + sessionExpired().
        QSignalSpy expired(session.get(), &Session::sessionExpired);
        QUrl expiredUrl = base;
        expiredUrl.setPath(u"/expired"_s);
        called = false;
        session->getJson(expiredUrl, &context, [&](const ApiResponse &r) {
            called = true;
            result = r;
        });
        QTRY_VERIFY(called);
        QCOMPARE(result.error.kind, AuthError::Kind::SessionExpired);
        QCOMPARE(expired.count(), 1);

        // Account-specific path segments (the shared streams service puts the
        // dsid or an opaque per-account id there) never reach the debug log.
        g_logs.clear();
        QUrl streams = base;
        streams.setPath(u"/"_s + apple->dsid + u"/sharedstreams/webgetalbumslist"_s);
        called = false;
        session->postJson(streams, QJsonObject{}, &context, [&](const ApiResponse &) {
            called = true;
        });
        QTRY_VERIFY(called);
        streams.setPath(u"/B8xJNHZopaqueLocationId/sharedstreams/webgetassets"_s);
        called = false;
        session->postJson(streams, QJsonObject{}, &context, [&](const ApiResponse &) {
            called = true;
        });
        QTRY_VERIFY(called);
        const QString logs = g_logs.join(u'\n');
        QVERIFY2(logs.contains(u"/<id>/sharedstreams/webgetalbumslist"_s), qPrintable(logs));
        QVERIFY2(logs.contains(u"/<id>/sharedstreams/webgetassets"_s), qPrintable(logs));
        QVERIFY(!logs.contains(apple->dsid));
        QVERIFY(!logs.contains(u"B8xJNHZopaqueLocationId"_s));

        // A destroyed context means no callback.
        bool lateCall = false;
        {
            QObject shortLived;
            session->getJson(url, &shortLived, [&](const ApiResponse &) {
                lateCall = true;
            });
        }
        QTest::qWait(50);
        QVERIFY(!lateCall);
    }

    void requestsRequireSignIn()
    {
        bool called = false;
        session->getJson(QUrl(u"https://p42-ckdatabasews.icloud.com/x"_s), nullptr, [&](const ApiResponse &r) {
            called = true;
            QCOMPARE(r.error.kind, AuthError::Kind::SessionExpired);
        });
        QTRY_VERIFY(called);
        QCOMPARE(transport->requests.size(), 0);
    }

    void expireSessionKeepsTrustToken()
    {
        signInWithCode();
        QCOMPARE(session->sessionData().dsid, apple->dsid);
        const int requestsBefore = int(transport->requests.size());
        QSignalSpy signedOut(session.get(), &Session::signedOut);
        QSignalSpy dataChanged(session.get(), &Session::sessionDataChanged);
        session->expireSession();
        QCOMPARE(session->state(), State::SignedOut);
        QCOMPARE(signedOut.count(), 0);
        QCOMPARE(dataChanged.count(), 1);
        QCOMPARE(int(transport->requests.size()), requestsBefore); // no logout
        QVERIFY(session->dsid().isEmpty());
        const SessionData kept = session->sessionData();
        QCOMPARE(kept.accountName, u"jdoe@example.com"_s);
        QCOMPARE(kept.trustToken, apple->trustToken);
        QCOMPARE(kept.dsid, apple->dsid);
        QVERIFY(kept.sessionToken.isEmpty());
        for (const QNetworkCookie &c : kept.cookies) {
            QVERIFY2(!c.domain().endsWith(u"icloud.com"_s), c.name().constData());
        }
        // Requests are refused until the next sign-in.
        QSignalSpy expired(session.get(), &Session::sessionExpired);
        bool answered = false;
        session->getJson(QUrl(u"https://p42-ckdatabasews.icloud.com/x"_s), this, [&answered](const icloud::ApiResponse &r) {
            answered = r.error.kind == AuthError::Kind::SessionExpired;
        });
        QTRY_VERIFY(answered);

        // The password sign-in sends the trust token, and Apple skips 2FA.
        QSignalSpy twoFactor(session.get(), &Session::twoFactorRequired);
        QSignalSpy signedIn(session.get(), &Session::signedIn);
        session->signIn(u"jdoe@example.com"_s, QString::fromLatin1(apple->password));
        QVERIFY(signedIn.wait(2000));
        QCOMPARE(twoFactor.count(), 0);
        const auto complete = transport->matching(u"/signin/complete"_s);
        QCOMPARE(QJsonDocument::fromJson(complete.constLast().body).object().value(u"trustTokens"_s).toArray(), QJsonArray{apple->trustToken});
        QCOMPARE(session->dsid(), apple->dsid);
    }

    void signOutClearsEverything()
    {
        signInWithCode();
        QSignalSpy signedOut(session.get(), &Session::signedOut);
        QSignalSpy dataChanged(session.get(), &Session::sessionDataChanged);
        session->signOut();
        QCOMPARE(signedOut.count(), 1);
        QCOMPARE(dataChanged.count(), 1);
        QCOMPARE(session->state(), State::SignedOut);
        QVERIFY(session->dsid().isEmpty());
        const SessionData data = session->sessionData();
        QVERIFY(data.isEmpty());
        QVERIFY(data.accountName.isEmpty());
        QTRY_COMPARE(transport->matching(u"/setup/ws/1/logout"_s).size(), 1);
        const HttpRequest logout = transport->matching(u"/setup/ws/1/logout"_s).first();
        QCOMPARE(QUrlQuery(logout.url).queryItemValue(u"dsid"_s), apple->dsid);
        QVERIFY(logout.header("Cookie").contains("X-APPLE-WEBAUTH-TOKEN="));
    }

    void emptyCredentialsDoNotTouchTheNetwork()
    {
        QSignalSpy failed(session.get(), &Session::signInFailed);
        session->signIn(u"jdoe@example.com"_s, QString());
        QVERIFY(failed.wait(2000));
        QCOMPARE(failed.first().first().value<AuthError>().kind, AuthError::Kind::BadCredentials);
        QCOMPARE(transport->requests.size(), 0);
    }

    void cookieUpdatesArePersistedWhileSignedIn()
    {
        signInWithCode();
        QSignalSpy dataChanged(session.get(), &Session::sessionDataChanged);
        transport->handler = [](const HttpRequest &) {
            return jsonResponse(200, QJsonObject{}, {{"Set-Cookie", "X-APPLE-WEBAUTH-TOKEN=\"v=2:t=ROTATED\"; Domain=.icloud.com; Path=/; Secure"}});
        };
        bool called = false;
        session->getJson(session->webserviceUrl(u"ckdatabasews"_s), nullptr, [&](const ApiResponse &) {
            called = true;
        });
        QTRY_VERIFY(called);
        QTRY_COMPARE(dataChanged.count(), 1);
        bool rotated = false;
        for (const auto &c : session->sessionData().cookies) {
            rotated |= c.name() == "X-APPLE-WEBAUTH-TOKEN" && c.value() == "\"v=2:t=ROTATED\"";
        }
        QVERIFY(rotated);
    }
};

QTEST_GUILESS_MAIN(TestSession)
#include "tst_session.moc"
