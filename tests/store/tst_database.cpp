// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/database.h>
#include <store/library.h>

#include <QDir>
#include <QFile>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
int s_v2Runs = 0;

Schema schemaV1()
{
    Schema s;
    s.name = u"test"_s;
    s.migrations.append(Migration{1, {u"CREATE TABLE t (a INTEGER)"_s, u"INSERT INTO t VALUES (1)"_s}, {}});
    return s;
}

Schema schemaV2()
{
    Schema s = schemaV1();
    s.migrations.append(Migration{2, {u"ALTER TABLE t ADD COLUMN b TEXT"_s}, [](QSqlDatabase &db) {
                                      ++s_v2Runs;
                                      QSqlQuery q(db);
                                      return q.exec(u"UPDATE t SET b = 'migrated'"_s);
                                  }});
    return s;
}

int userVersion(const Database &db)
{
    QSqlQuery q(db.connection());
    if (!q.exec(u"PRAGMA user_version"_s) || !q.next()) {
        return -1;
    }
    return q.value(0).toInt();
}
} // namespace

class DatabaseTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void migratesFromEmptyAndReopens()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"sub/dir/test.sqlite"_s);
        {
            auto db = Database::open(path, schemaV1());
            QVERIFY(db);
            QCOMPARE(db->openStatus(), Database::OpenStatus::Created);
            QCOMPARE(db->schemaVersion(), 1);
            QCOMPARE(userVersion(*db), 1);
            QSqlQuery q(db->connection());
            QVERIFY(q.exec(u"PRAGMA journal_mode"_s) && q.next());
            QCOMPARE(q.value(0).toString(), u"wal"_s);
            QVERIFY(q.exec(u"PRAGMA foreign_keys"_s) && q.next());
            QCOMPARE(q.value(0).toInt(), 1);
        }
        s_v2Runs = 0;
        {
            auto db = Database::open(path, schemaV2());
            QVERIFY(db);
            QCOMPARE(db->openStatus(), Database::OpenStatus::Opened);
            QCOMPARE(db->schemaVersion(), 2);
            QCOMPARE(s_v2Runs, 1);
            QSqlQuery q(db->connection());
            QVERIFY(q.exec(u"SELECT a, b FROM t"_s) && q.next());
            QCOMPARE(q.value(0).toInt(), 1); // v1 data kept, v1 not re-run
            QCOMPARE(q.value(1).toString(), u"migrated"_s);
            QVERIFY(!q.next());
        }
        {
            auto db = Database::open(path, schemaV2());
            QVERIFY(db);
            QCOMPARE(s_v2Runs, 1); // nothing to do on re-open
            QCOMPARE(db->openStatus(), Database::OpenStatus::Opened);
        }
    }

    void libraryMigratesAndReopens()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"library.sqlite"_s);
        {
            auto lib = Library::open(path);
            QVERIFY(lib);
            QCOMPARE(lib->database()->schemaVersion(), Library::schema().latestVersion());
            QVERIFY(lib->upsertZone({0, u"PrimarySync"_s, ZoneKind::Private, {}, {}, {}, store::ZoneScope::Private}));
        }
        auto lib = Library::open(path);
        QVERIFY(lib);
        QCOMPARE(lib->database()->openStatus(), Database::OpenStatus::Opened);
        QCOMPARE(lib->zones().size(), 1);
    }

    void memoryDatabase()
    {
        auto lib = Library::open(u":memory:"_s);
        QVERIFY(lib);
        QVERIFY(lib->upsertZone({0, u"PrimarySync"_s, ZoneKind::Private, {}, {}, {}, store::ZoneScope::Private}));
        QCOMPARE(lib->zones().size(), 1);
        auto other = Library::open(u":memory:"_s);
        QVERIFY(other);
        QCOMPARE(other->zones().size(), 0); // separate instances
    }

    void recoversFromGarbageFile()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"library.sqlite"_s);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QByteArray junk(16384, '\0');
            for (int i = 0; i < junk.size(); ++i) {
                junk[i] = char((i * 7919) & 0xff);
            }
            f.write(junk);
        }
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"cannot open.*"_s));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u".*unusable.*"_s));
        auto lib = Library::open(path);
        QVERIFY(lib);
        QCOMPARE(lib->database()->openStatus(), Database::OpenStatus::Recovered);
        QVERIFY(lib->upsertZone({0, u"PrimarySync"_s, ZoneKind::Private, {}, {}, {}, store::ZoneScope::Private}));
        const QStringList aside = QDir(dir.path()).entryList({u"library.sqlite.corrupt-*"_s});
        QCOMPARE(aside.size(), 1);
    }

    void recoversFromCorruptPages()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"library.sqlite"_s);
        {
            auto lib = Library::open(path);
            QVERIFY(lib);
            QSqlQuery q(lib->database()->connection());
            QVERIFY(q.exec(u"PRAGMA wal_checkpoint(TRUNCATE)"_s));
        }
        {
            // Keep the 100-byte header valid, smash the rest of page 1 (the schema).
            QFile f(path);
            QVERIFY(f.open(QIODevice::ReadWrite));
            f.seek(100);
            f.write(QByteArray(3000, '\xAB'));
        }
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"cannot open.*"_s));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u".*unusable.*"_s));
        auto lib = Library::open(path);
        QVERIFY(lib);
        QCOMPARE(lib->database()->openStatus(), Database::OpenStatus::Recovered);
        QCOMPARE(lib->zones().size(), 0);
    }

    void recoversWhenMarkedCorrupt()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"library.sqlite"_s);
        {
            auto lib = Library::open(path);
            QVERIFY(lib->upsertZone({0, u"PrimarySync"_s, ZoneKind::Private, {}, {}, {}, store::ZoneScope::Private}));
            lib->database()->markCorrupt();
        }
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u".*marked corrupt.*"_s));
        auto lib = Library::open(path);
        QVERIFY(lib);
        QCOMPARE(lib->database()->openStatus(), Database::OpenStatus::Recovered);
        QCOMPARE(lib->zones().size(), 0);
        QVERIFY(!QFile::exists(path + u".corrupt"_s));
    }

    void newerSchemaIsMovedAside()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(u"test.sqlite"_s);
        QVERIFY(Database::open(path, schemaV2()));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u".*newer.*"_s));
        auto db = Database::open(path, schemaV1());
        QVERIFY(db);
        QCOMPARE(db->openStatus(), Database::OpenStatus::Recovered);
        QCOMPARE(db->schemaVersion(), 1);
    }

    void nestedTransactions()
    {
        auto db = Database::open(u":memory:"_s, schemaV1());
        QVERIFY(db);
        {
            Transaction outer(*db);
            QVERIFY(outer.isActive());
            QSqlQuery(db->connection()).exec(u"INSERT INTO t VALUES (2)"_s);
            {
                Transaction inner(*db);
                QVERIFY(inner.isActive());
                QSqlQuery(db->connection()).exec(u"INSERT INTO t VALUES (3)"_s);
                // rolled back on scope exit
            }
            QVERIFY(outer.commit());
        }
        QSqlQuery q(db->connection());
        QVERIFY(q.exec(u"SELECT group_concat(a) FROM t"_s) && q.next());
        QCOMPARE(q.value(0).toString(), u"1,2"_s);
    }

    void connectionPerThreadClosedOnFinish()
    {
        QTemporaryDir dir;
        auto db = Database::open(dir.filePath(u"t.sqlite"_s), schemaV1());
        QVERIFY(db);
        QCOMPARE(db->connectionCount(), 1); // the opening thread
        QString otherName;
        QThread *t = QThread::create([&] {
            QSqlDatabase c = db->connection();
            otherName = c.connectionName();
            QSqlQuery q(c);
            q.exec(u"SELECT count(*) FROM t"_s);
        });
        t->start();
        QVERIFY(t->wait(5000));
        QVERIFY(!otherName.isEmpty());
        QVERIFY(otherName != db->connection().connectionName());
        QCOMPARE(db->connectionCount(), 1); // dropped when the thread finished
        QVERIFY(!QSqlDatabase::contains(otherName));
        delete t;
    }
};

QTEST_GUILESS_MAIN(DatabaseTest)
#include "tst_database.moc"
