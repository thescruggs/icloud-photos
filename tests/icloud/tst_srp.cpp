// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/srp.h>

#include "testsrpserver.h"

#include <QTest>

using namespace icloud;

namespace
{
QByteArray hex(const char *spaced)
{
    return QByteArray::fromHex(QByteArray(spaced).replace(' ', ""));
}

QByteArray stripLeadingZeros(QByteArray b)
{
    while (b.size() > 1 && b.at(0) == '\0') {
        b.remove(0, 1);
    }
    return b;
}

// RFC 5054 Appendix B (SHA-1, 1024-bit group, username in x).
const char kSalt[] = "BEB25379 D1A8581E B5A72767 3A2441EE";
const char kK[] = "7556AA04 5AEF2CDD 07ABAF0F 665C3E81 8913186F";
const char kX[] = "94B7555A ABE9127C C58CCF49 93DB6CF8 4D16C124";
const char kV[] =
    "7E273DE8 696FFC4F 4E337D05 B4B375BE B0DDE156 9E8FA00A 9886D812 9BADA1F1 822223CA 1A605B53 0E379BA4 729FDC59 F105B478 7E5186F5 "
    "C671085A 1447B52A 48CF1970 B4FB6F84 00BBF4CE BFBB1681 52E08AB5 EA53D15C 1AFF87B2 B9DA6E04 E058AD51 CC72BFC9 033B564E 26480D78 "
    "E955A5E2 9E7AB245 DB2BE315 E2099AFB";
const char kA_priv[] = "60975527 035CF2AD 1989806F 0407210B C81EDC04 E2762A56 AFD529DD DA2D4393";
const char kB_priv[] = "E487CB59 D31AC550 471E81F0 0F6928E0 1DDA08E9 74A004F4 9E61F5D1 05284D20";
const char kA[] =
    "61D5E490 F6F1B795 47B0704C 436F523D D0E560F0 C64115BB 72557EC4 4352E890 3211C046 92272D8B 2D1A5358 A2CF1B6E 0BFCF99F 921530EC "
    "8E393561 79EAE45E 42BA92AE ACED8251 71E1E8B9 AF6D9C03 E1327F44 BE087EF0 6530E69F 66615261 EEF54073 CA11CF58 58F0EDFD FE15EFEA "
    "B349EF5D 76988A36 72FAC47B 0769447B";
const char kB[] =
    "BD0C6151 2C692C0C B6D041FA 01BB152D 4916A1E7 7AF46AE1 05393011 BAF38964 DC46A067 0DD125B9 5A981652 236F99D9 B681CBF8 7837EC99 "
    "6C6DA044 53728610 D0C6DDB5 8B318885 D7D82C7F 8DEB75CE 7BD4FBAA 37089E6F 9C6059F3 88838E7A 00030B33 1EB76840 910440B1 B27AAEAE "
    "EB4012B7 D7665238 A8E3FB00 4B117B58";
const char kU[] = "CE38B959 3487DA98 554ED47D 70A7AE5F 462EF019";
const char kS[] =
    "B0DC82BA BCF30674 AE450C02 87745E79 90A3381F 63B387AA F271A10D 233861E3 59B48220 F7C4693C 9AE12B0A 6F67809F 0876E2D0 13800D6C "
    "41BB59B6 D5979B5C 00A172B4 A2A5903A 0BDCAF8A 709585EB 2AFAFA8F 3499B200 210DCC1F 10EB3394 3CD67FC8 8A2F39A4 BE5BEC4E C0A3212D "
    "C346D7E4 74B29EDE 8A469FFE CA686E5A";

// Computed independently with Python's hashlib (formula of icloudpd's
// tests/test_srp_leading_zero_salt.py): Apple parameters, s2k_fo.
const char kAppleA[] =
    "25e41d1d49cecd196deb1f09e470f8d51354d670e7d7ccd2bf7b42f4d738404c5aadfe873c002daa226377dcc266a10806973c010c14f89af3c685e6ba71bceed5d8"
    "8174b2642ebd90906426324631a8e997e06bd747f7e1c89a459832b623622dc694c175fa7235a4cc1c2edc079e72f038bac6a3902df102f5d59f740c432f525a1f2f"
    "aa5d9af20b02647d60f5f2292ab4d0c23bd536f945e539834b2ea67efe4fe12b0ad31e9adb3a51d2618f3c76a4734d2fc7927b692f4e3db8716120bee814250cd7e8"
    "39648501631bdf9cda981a3164d3e426c876f415d3ff3ee83bae84f14741e1b8f13f551a1eca89c7e6a27d8497347188d20fb9e25a6053a8ca95";
const char kAppleB[] =
    "7930b9d9adf15724388b369dcdcf6ba35ad05e7ca5a1d2e5cd5e6c5f04ae6635624191a4ff2c2ae0abc6f934405c416484f51e1e453e22cc565d801c8ec5d22198ec"
    "2f6c69fa409ff6c43d894fead1e79a046b84c29f7f08e8b78be95a263e3ab7e16f1d737358a692b650544f1757b0d9795f465e78348594cfe9b7fa3eae23c2b74325"
    "4c53c97491c2ce484327ea05544725c2587e7e3a99b6664a792748e3217167d24ca44ab3a24f9d2a43d9ceb91e2a983bb9d3af9771e9718eb382f5308d6fe52e0de7"
    "b5aff9d5602fde3643044ffad0aabb9c6b021cb1a5766be36c727b2992288228f8caf16161a77cb2df98a0ce4786c760ce66a21ccf423ed673ad";
const char kAppleM1[] = "a9571f5a6d4a3f14504874a6200020ce8c6771a4beb8f90759ad459367d11679";
const char kAppleM2[] = "aa8638865cb8719798c645483700696471ae2b0af4b0c6b8cefbdf60d723f1fa";
const char kAppleK[] = "b8c797b12bcfb746df64d4a7899b2fe0f38dea8fdd7fc0526758a550ddfb4a57";
} // namespace

class TestSrp : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rfc5054Vectors()
    {
        Srp6aClient client(SrpGroup::rfc5054_1024(), SrpHash::Sha1, true);
        QCOMPARE(client.multiplier(), hex(kK));

        const QByteArray x = Srp6aClient::computeX(SrpHash::Sha1, hex(kSalt), "alice", "password123", true);
        QCOMPARE(x, hex(kX));
        QCOMPARE(Srp6aClient::computeVerifier(SrpGroup::rfc5054_1024(), x), hex(kV));

        client.setPrivateValueForTesting(hex(kA_priv));
        QCOMPARE(client.publicValue(), hex(kA));
        QVERIFY(client.processChallenge("alice", "password123", hex(kSalt), hex(kB)));
        QCOMPARE(client.scramble(), hex(kU));
        QCOMPARE(client.privateKeyX(), hex(kX));
        QCOMPARE(client.premasterSecret(), hex(kS));
    }

    void rfc5054ServerAgrees()
    {
        const QByteArray x = Srp6aClient::computeX(SrpHash::Sha1, hex(kSalt), "alice", "password123", true);
        TestSrpServer server(SrpGroup::rfc5054_1024(), SrpHash::Sha1, x, hex(kSalt), hex(kB_priv));
        QCOMPARE(server.publicB(), hex(kB));
        QCOMPARE(server.verifierPadded(), hex(kV));

        Srp6aClient client(SrpGroup::rfc5054_1024(), SrpHash::Sha1, true);
        client.setPrivateValueForTesting(hex(kA_priv));
        QVERIFY(client.processChallenge("alice", "password123", hex(kSalt), server.publicB()));
        QVERIFY(server.verify("alice", client.publicValue(), client.clientProof()));
        QCOMPARE(server.premasterSecret(), hex(kS));
        QCOMPARE(server.sessionKey(), client.sessionKey());
        QVERIFY(client.verifyServerProof(server.serverProof()));
    }

    void usernameNotInX()
    {
        // With usernameInX false the username is dropped but the ':' stays (Python srp's no_username_in_x()).
        const QByteArray salt = "salt";
        const QByteArray expected = Srp6aClient::digest(SrpHash::Sha256, salt + Srp6aClient::digest(SrpHash::Sha256, ":secret"));
        QCOMPARE(Srp6aClient::computeX(SrpHash::Sha256, salt, "someone", "secret", false), expected);
    }

    void appleVector()
    {
        const QByteArray salt = QByteArray::fromHex("00111111111111111111111111111111");
        const QByteArray derived = ApplePassword::deriveKey(ApplePassword::preHash("correct-horse-battery-staple", QStringLiteral("s2k_fo")), salt, 1000);
        Srp6aClient client(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
        client.setPrivateValueForTesting(QByteArray::fromHex("1f2e3d4c5b6a79880706050403020100f0e0d0c0b0a090807060504030201000"));
        QCOMPARE(client.publicValue().toHex(), QByteArray(kAppleA));
        QVERIFY(client.processChallenge("jdoe@example.com", derived, salt, QByteArray::fromHex(kAppleB)));
        QCOMPARE(client.clientProof().toHex(), QByteArray(kAppleM1));
        QCOMPARE(client.expectedServerProof().toHex(), QByteArray(kAppleM2));
        QCOMPARE(client.sessionKey().toHex(), QByteArray(kAppleK));
    }

    void appleSelfConsistency_data()
    {
        QTest::addColumn<QString>("protocol");
        QTest::addColumn<QByteArray>("salt");
        QTest::newRow("s2k") << QStringLiteral("s2k") << QByteArray::fromHex("07111111111111111111111111111111");
        QTest::newRow("s2k leading zero salt") << QStringLiteral("s2k") << QByteArray::fromHex("00111111111111111111111111111111");
        QTest::newRow("s2k two leading zeros") << QStringLiteral("s2k") << QByteArray::fromHex("00002222222222222222222222222222");
        QTest::newRow("s2k_fo leading zero salt") << QStringLiteral("s2k_fo") << QByteArray::fromHex("00333333333333333333333333333333");
    }

    void appleSelfConsistency()
    {
        QFETCH(QString, protocol);
        QFETCH(QByteArray, salt);
        for (int round = 0; round < 5; ++round) {
            const QByteArray user = "jdoe@example.com";
            const QByteArray derived = ApplePassword::deriveKey(ApplePassword::preHash("hunter2 ünïcødé", protocol), salt, 1000);
            // Server-side x computed independently of Srp6aClient::computeX.
            const QByteArray x = Srp6aClient::digest(SrpHash::Sha256, salt + Srp6aClient::digest(SrpHash::Sha256, ":" + derived));
            TestSrpServer server(SrpGroup::rfc5054_2048(), SrpHash::Sha256, x, salt);

            Srp6aClient client(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
            const QByteArray A = client.publicValue();
            QVERIFY(!A.isEmpty());
            QCOMPARE(A, stripLeadingZeros(A)); // minimal encoding, as Python's long_to_bytes
            QVERIFY(client.processChallenge(user, derived, salt, server.publicB()));
            QVERIFY(server.verify(user, A, client.clientProof()));
            QVERIFY(client.verifyServerProof(server.serverProof()));
            QCOMPARE(client.expectedServerProof(), server.serverProof());

            // A wrong password produces a proof the server rejects.
            Srp6aClient wrong(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
            const QByteArray wrongKey = ApplePassword::deriveKey(ApplePassword::preHash("hunter3", protocol), salt, 1000);
            QVERIFY(wrong.processChallenge(user, wrongKey, salt, server.publicB()));
            QVERIFY(!server.verify(user, wrong.publicValue(), wrong.clientProof()));
        }
    }

    void rejectsInvalidServerValue()
    {
        Srp6aClient client(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
        QVERIFY(!client.processChallenge("u", "p", "s", QByteArray(1, '\0')));
        QVERIFY(!client.processChallenge("u", "p", "s", SrpGroup::rfc5054_2048().N));
        QVERIFY(!client.processChallenge("u", "p", "s", QByteArray()));
        QVERIFY(!client.errorString().isEmpty());
    }

    void serverProofComparison()
    {
        Srp6aClient client(SrpGroup::rfc5054_2048(), SrpHash::Sha256, false);
        QVERIFY(!client.verifyServerProof(QByteArray(32, 'x'))); // nothing computed yet
        const QByteArray x = Srp6aClient::digest(SrpHash::Sha256, QByteArray("s") + Srp6aClient::digest(SrpHash::Sha256, ":p"));
        TestSrpServer server(SrpGroup::rfc5054_2048(), SrpHash::Sha256, x, "s");
        QVERIFY(client.processChallenge("u", "p", "s", server.publicB()));
        QByteArray m2 = client.expectedServerProof();
        QVERIFY(client.verifyServerProof(m2));
        m2[31] = char(m2[31] ^ 1);
        QVERIFY(!client.verifyServerProof(m2));
        QVERIFY(!client.verifyServerProof(m2.left(31)));
    }

    void passwordPreHash_data()
    {
        QTest::addColumn<QByteArray>("password");
        QTest::addColumn<QString>("protocol");
        QTest::addColumn<QByteArray>("salt");
        QTest::addColumn<int>("iterations");
        QTest::addColumn<QByteArray>("expected");
        // Expected values from Python: hashlib.pbkdf2_hmac('sha256', sha256(pw).digest() or .hexdigest().encode(), salt, it, 32)
        const QByteArray salt1 = QByteArray::fromHex("00111111111111111111111111111111");
        const QByteArray salt2 = QByteArray::fromHex("9f3a0c7b21e4d58866aa0102030405ff");
        const QByteArray pw2 = QStringLiteral(u"pässwörd ✓ 密码").toUtf8();
        QTest::newRow("s2k ascii") << QByteArray("correct-horse-battery-staple") << QStringLiteral("s2k") << salt1 << 1000
                                   << QByteArray("38274401eda29d7bfaf43312ad3fe681d2c61f1c76825f658a62e572859d7058");
        QTest::newRow("s2k_fo ascii") << QByteArray("correct-horse-battery-staple") << QStringLiteral("s2k_fo") << salt1 << 1000
                                      << QByteArray("79845fd8c92c8fb5f520631c230e42d48c170681f6371c13e464b8dfc2f3d578");
        QTest::newRow("s2k unicode") << pw2 << QStringLiteral("s2k") << salt2 << 20000
                                     << QByteArray("b873cad34b77b9923fddddfe7510caba45d3393a693ce47ba8de9e51a386a2b2");
        QTest::newRow("s2k_fo unicode") << pw2 << QStringLiteral("s2k_fo") << salt2 << 20000
                                        << QByteArray("31807c7634d61c97ffcd452ad3faecffd04eb13ead7173f4fc181d43542c9f67");
    }

    void passwordPreHash()
    {
        QFETCH(QByteArray, password);
        QFETCH(QString, protocol);
        QFETCH(QByteArray, salt);
        QFETCH(int, iterations);
        QFETCH(QByteArray, expected);
        const QByteArray pre = ApplePassword::preHash(password, protocol);
        QCOMPARE(pre.size(), protocol == QLatin1String("s2k") ? 32 : 64);
        QCOMPARE(ApplePassword::deriveKey(pre, salt, iterations).toHex(), expected);
    }

    void unknownProtocol()
    {
        QVERIFY(ApplePassword::preHash("pw", QStringLiteral("s2k_xx")).isEmpty());
        QVERIFY(ApplePassword::deriveKey("x", "salt", 0).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestSrp)
#include "tst_srp.moc"
