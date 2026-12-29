// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/sessiondata.h>

#include <QJsonDocument>
#include <QTest>

using namespace icloud;

class TestSessionData : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void roundTrip()
    {
        SessionData d;
        d.accountName = QStringLiteral("jdoe@example.com");
        d.clientId = QStringLiteral("auth-0b8e7f7c-1111-2222-3333-444455556666");
        d.sessionToken = QStringLiteral("SESSION+/=token");
        d.trustToken = QStringLiteral("HSARMTKNSRVXWFla");
        d.accountCountry = QStringLiteral("USA");
        d.sessionId = QStringLiteral("SID");
        d.scnt = QStringLiteral("SCNT");
        d.authAttributes = QStringLiteral("ATTR");
        QNetworkCookie persistent("X-APPLE-WEBAUTH-TOKEN", "\"v=2:t=AAAA==\"");
        persistent.setDomain(QStringLiteral(".icloud.com"));
        persistent.setPath(QStringLiteral("/"));
        persistent.setSecure(true);
        persistent.setHttpOnly(true);
        persistent.setExpirationDate(QDateTime(QDate(2030, 1, 2), QTime(3, 4, 5), QTimeZone::UTC));
        QNetworkCookie sessionCookie("aasp", QByteArray("bin\x01\xff;=", 7));
        sessionCookie.setDomain(QStringLiteral("idmsa.apple.com"));
        sessionCookie.setPath(QStringLiteral("/appleauth"));
        d.cookies = {persistent, sessionCookie};

        const QByteArray text = QJsonDocument(d.toJson()).toJson();
        const auto back = SessionData::fromJson(QJsonDocument::fromJson(text).object());
        QVERIFY(back.has_value());
        QVERIFY(*back == d);
        QCOMPARE(back->cookies.at(1).value(), QByteArray("bin\x01\xff;=", 7));
        QVERIFY(!back->cookies.at(1).expirationDate().isValid());
        QCOMPARE(back->cookies.at(0).expirationDate(), persistent.expirationDate());
        QVERIFY(!back->isEmpty());
        QVERIFY(SessionData().isEmpty());
    }

    void rejectsBadInput()
    {
        QVERIFY(!SessionData::fromJson({}).has_value());
        QVERIFY(!SessionData::fromJson(QJsonObject{{QStringLiteral("version"), 99}}).has_value());
        QVERIFY(!SessionData::fromJson(QJsonObject{{QStringLiteral("version"), 1}, {QStringLiteral("cookies"), 3}}).has_value());
        QVERIFY(SessionData::fromJson(QJsonObject{{QStringLiteral("version"), 1}}).has_value());
    }
};

QTEST_GUILESS_MAIN(TestSessionData)
#include "tst_sessiondata.moc"
