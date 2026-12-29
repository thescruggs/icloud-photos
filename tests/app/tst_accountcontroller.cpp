// SPDX-License-Identifier: GPL-3.0-or-later
// AccountController against the scripted Apple of tests/icloud (no network).
#include "accountcontroller.h"
#include "secretstore.h"

#include "fakeapple.h"

#include <QSignalSpy>
#include <QTest>

using Status = AccountController::Status;
using Kind = icloud::AuthError::Kind;

class TestAccountController : public QObject
{
    Q_OBJECT

    std::unique_ptr<FakeApple> apple;
    std::unique_ptr<InMemorySecretStore> secrets;

    std::unique_ptr<AccountController> makeController()
    {
        auto *transport = new ScriptedTransport;
        transport->handler = [this](const HttpRequest &r) {
            return apple->handle(r);
        };
        auto controller = std::make_unique<AccountController>(secrets.get(), transport);
        controller->session()->setPersistDelay(10);
        return controller;
    }

    QString key() const
    {
        return QString::fromLatin1(AccountController::kWalletKey);
    }

    /// Full password + code sign-in; leaves the session saved in `secrets`.
    void signInWithCode(AccountController &c)
    {
        c.signIn(apple->account, QString::fromLatin1(apple->password));
        QCOMPARE(c.status(), Status::SigningIn);
        QTRY_COMPARE(c.status(), Status::AwaitingCode);
        QCOMPARE(c.codeLength(), 6);
        c.submitCode(apple->code);
        QTRY_COMPARE(c.status(), Status::SignedIn);
        QTRY_VERIFY(secrets->entries.contains(key()));
    }

private Q_SLOTS:
    void init()
    {
        apple = std::make_unique<FakeApple>();
        secrets = std::make_unique<InMemorySecretStore>();
    }

    void cleanup()
    {
        QVERIFY2(apple->failures.isEmpty(), qPrintable(apple->failures.join(u"; "_s)));
    }

    void startWithoutSavedSession()
    {
        auto c = makeController();
        QCOMPARE(c->status(), Status::Restoring); // never flashes the sign-in page
        c->start();
        QCOMPARE(c->status(), Status::Restoring);
        QTRY_COMPARE(c->status(), Status::SignedOut);
        QVERIFY(c->errorText().isEmpty());
        QVERIFY(c->appleId().isEmpty());
    }

    void signInWithTwoFactor()
    {
        auto c = makeController();
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedOut);

        c->signIn(apple->account, QString::fromLatin1(apple->password));
        QTRY_COMPARE(c->status(), Status::AwaitingCode);
        QCOMPARE(c->trustedPhoneNumbers().size(), 2);
        QCOMPARE(c->trustedPhoneNumbers().at(0).toMap().value(u"number"_s).toString(), u"(•••) •••-••80"_s);
        QVERIFY(!c->codeSentBySms());

        // A wrong code keeps the page and says so.
        QSignalSpy rejected(c.get(), &AccountController::codeRejected);
        c->submitCode(u"000000"_s);
        QVERIFY(rejected.wait(2000));
        QCOMPARE(c->status(), Status::AwaitingCode);
        QCOMPARE(c->errorKind(), Kind::TwoFactorCodeWrong);
        QVERIFY(!c->errorText().isEmpty());
        QCOMPARE(c->codeRejectedCount(), 1);

        // Text me a code.
        c->requestSmsCode(1);
        QTRY_VERIFY(!c->infoText().isEmpty());
        QVERIFY(c->infoText().contains(u"80"_s));
        QVERIFY(c->errorText().isEmpty());
        QTRY_VERIFY(c->codeSentBySms());

        c->submitCode(apple->code);
        QTRY_COMPARE(c->status(), Status::SignedIn);
        QVERIFY(c->isSignedIn());
        QVERIFY(c->errorText().isEmpty());
        QTRY_VERIFY(secrets->entries.contains(key()));

        // What is saved is the session, never the password.
        const QByteArray saved = secrets->entries.value(key());
        QVERIFY(!saved.contains(apple->password));
        const auto data = icloud::SessionData::fromJson(QJsonDocument::fromJson(saved).object());
        QVERIFY(data);
        QCOMPARE(data->accountName, apple->account);
        QVERIFY(!data->trustToken.isEmpty());
    }

    void restoreSuccess()
    {
        {
            auto first = makeController();
            first->start();
            QTRY_COMPARE(first->status(), Status::SignedOut);
            signInWithCode(*first);
        }
        auto c = makeController();
        QList<Status> seen;
        connect(c.get(), &AccountController::statusChanged, this, [&]() {
            seen << c->status();
        });
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedIn);
        // Restoring -> SignedIn, never through SignedOut (no sign-in page flash).
        QVERIFY(!seen.contains(Status::SignedOut));
        QCOMPARE(c->appleId(), apple->account);
        QVERIFY(c->errorText().isEmpty());
    }

    void restoreExpired()
    {
        {
            auto first = makeController();
            first->start();
            QTRY_COMPARE(first->status(), Status::SignedOut);
            signInWithCode(*first);
        }
        apple->validateAccepts = false;
        apple->accountLoginAcceptsSavedToken = false;
        auto c = makeController();
        QList<Status> seen;
        connect(c.get(), &AccountController::statusChanged, this, [&]() {
            seen << c->status();
        });
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedOut);
        QVERIFY(!seen.contains(Status::SignedIn));
        QCOMPARE(c->appleId(), apple->account); // prefilled
        QCOMPARE(c->errorKind(), Kind::SessionExpired);
        QVERIFY(!c->errorText().isEmpty());
        QVERIFY(!c->canRetry()); // needs the password; no one-click retry

        // Signing in again uses the kept trust token: no code needed.
        apple->validateAccepts = true;
        apple->accountLoginAcceptsSavedToken = true;
        c->signIn(apple->account, QString::fromLatin1(apple->password));
        QTRY_COMPARE(c->status(), Status::SignedIn);
    }

    void restoreNetworkFailureOffersRetry()
    {
        {
            auto first = makeController();
            first->start();
            QTRY_COMPARE(first->status(), Status::SignedOut);
            signInWithCode(*first);
        }
        bool offline = true;
        auto *transport = new ScriptedTransport;
        transport->handler = [this, &offline](const HttpRequest &r) {
            if (offline) {
                HttpResponse resp;
                resp.networkError = true;
                resp.errorString = u"offline"_s;
                return resp;
            }
            return apple->handle(r);
        };
        AccountController c(secrets.get(), transport);
        c.setOfflineRetryDelay(0); // retried by hand below
        QSignalSpy dsid(&c, &AccountController::knownDsidChanged);
        c.start();
        // The saved session says which account it is before it is checked.
        QTRY_COMPARE(c.knownDsid(), apple->dsid);
        QVERIFY(dsid.count() >= 1);
        // Unreachable: Offline (the app shows the local library), not the password page.
        QTRY_COMPARE(c.status(), Status::Offline);
        QVERIFY(c.isOffline());
        QVERIFY(!c.isSignedIn());
        QCOMPARE(c.errorKind(), Kind::Network);
        QVERIFY(c.canRetry());
        QCOMPARE(c.knownDsid(), apple->dsid);
        offline = false;
        c.retry();
        QTRY_COMPARE(c.status(), Status::SignedIn);
        QVERIFY(!c.isOffline());
    }

    void badCredentialsWarnsOnSecondFailure()
    {
        auto c = makeController();
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedOut);
        c->signIn(apple->account, u"wrong password"_s);
        QTRY_COMPARE(c->errorKind(), Kind::BadCredentials);
        QCOMPARE(c->status(), Status::SignedOut);
        QVERIFY(!c->canRetry());
        QVERIFY(c->lockoutWarning().isEmpty());
        c->signIn(apple->account, u"still wrong"_s);
        QTRY_COMPARE(c->status(), Status::SigningIn);
        QTRY_COMPARE(c->status(), Status::SignedOut);
        QCOMPARE(c->errorKind(), Kind::BadCredentials);
        QVERIFY(!c->canRetry());
        QVERIFY(!c->lockoutWarning().isEmpty());
        QVERIFY(!secrets->entries.contains(key()));
    }

    void signOutClearsSecret()
    {
        auto c = makeController();
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedOut);
        signInWithCode(*c);
        QSignalSpy signedOut(c.get(), &AccountController::signedOut);
        c->signOut();
        QCOMPARE(signedOut.size(), 1);
        QCOMPARE(c->status(), Status::SignedOut);
        QTRY_VERIFY(!secrets->entries.contains(key()));
        QVERIFY(secrets->removes > 0);
    }

    void sessionExpiredRevalidatesThenAsksForPassword()
    {
        auto c = makeController();
        c->start();
        QTRY_COMPARE(c->status(), Status::SignedOut);
        signInWithCode(*c);
        QSignalSpy signedOut(c.get(), &AccountController::signedOut);
        const QUrl expired(u"https://p42-ckdatabasews.icloud.com/database/1/expired"_s);

        // First refusal: silently re-validated (no password).
        c->session()->getJson(expired, this, [](const icloud::ApiResponse &) {});
        QTRY_COMPARE(c->status(), Status::Reconnecting);
        QVERIFY(c->isSignedIn()); // the library stays on screen
        QTRY_COMPARE(c->status(), Status::SignedIn);

        // Refused again right away: back to the password page, Apple ID prefilled.
        c->session()->getJson(expired, this, [](const icloud::ApiResponse &) {});
        QTRY_COMPARE(c->status(), Status::SignedOut);
        QCOMPARE(c->appleId(), apple->account);
        QCOMPARE(c->errorKind(), Kind::SessionExpired);
        QCOMPARE(signedOut.size(), 0); // not a user sign-out: local data stays
        QVERIFY(!c->isSignedIn());
        QCOMPARE(c->knownDsid(), apple->dsid); // the account's library stays known

        // The trust token was kept: the password alone signs in again, no code.
        QSignalSpy twoFactor(c->session(), &icloud::Session::twoFactorRequired);
        c->signIn(apple->account, QString::fromLatin1(apple->password));
        QTRY_COMPARE(c->status(), Status::SignedIn);
        QCOMPARE(twoFactor.count(), 0);
        QVERIFY(c->errorText().isEmpty());
    }

    void offlineRetriesBySchedule()
    {
        {
            auto first = makeController();
            first->start();
            QTRY_COMPARE(first->status(), Status::SignedOut);
            signInWithCode(*first);
        }
        int attempts = 0;
        bool offline = true;
        auto *transport = new ScriptedTransport;
        transport->handler = [this, &offline, &attempts](const HttpRequest &r) {
            if (r.url.path().endsWith(u"/validate"_s)) {
                ++attempts;
            }
            if (offline) {
                HttpResponse resp;
                resp.networkError = true;
                return resp;
            }
            return apple->handle(r);
        };
        AccountController c(secrets.get(), transport);
        c.setOfflineRetryDelay(30);
        c.start();
        QTRY_COMPARE(c.status(), Status::Offline);
        QTRY_VERIFY(attempts >= 2); // retried on its own
        offline = false;
        QTRY_COMPARE_WITH_TIMEOUT(c.status(), Status::SignedIn, 5000);
    }
};

QTEST_MAIN(TestAccountController)
#include "tst_accountcontroller.moc"
