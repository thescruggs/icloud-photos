// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTest>

#include <icloud/version.h>
#include <store/version.h>

class SmokeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void icloudLinksOpenSsl()
    {
        QVERIFY(icloud::Version::openSslVersion().startsWith(QLatin1String("OpenSSL")));
    }

    void storeHasSqlite()
    {
        QVERIFY(store::Version::hasSqliteDriver());
    }
};

QTEST_GUILESS_MAIN(SmokeTest)
#include "tst_smoke.moc"
