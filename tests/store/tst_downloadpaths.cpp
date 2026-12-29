// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/downloadpaths.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
Asset photo(const QString &filename, qint64 size = 1000)
{
    Asset a;
    a.zone = u"PrimarySync"_s;
    a.recordName = u"rec-1"_s;
    a.filename = filename;
    a.itemType = u"public.heic"_s;
    a.fileSize = size;
    // Mid-month, so the local month is the same in every time zone.
    a.assetDate = QDateTime(QDate(2024, 3, 15), QTime(12, 0), QTimeZone::UTC);
    a.resources.append(Resource{ResourceKind::Original, u"public.heic"_s, 0, 0, size, u"c"_s, {}, {}});
    return a;
}

void writeFile(const QString &path, qint64 size)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(int(size), 'x'));
}
} // namespace

class DownloadPathsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void basicPath()
    {
        QTemporaryDir dir;
        const auto t = DownloadPaths::target(photo(u"IMG_0001.HEIC"_s), dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0001.HEIC"_s);
        QVERIFY(t.pairedVideoPath.isEmpty());
        QVERIFY(!t.alreadyPresent);
    }

    void localTimeMonth()
    {
        // 2024-03-31 23:30 UTC is April in UTC+2 and March in UTC: the folder follows local time.
        const QDateTime instant(QDate(2024, 3, 31), QTime(23, 30), QTimeZone::UTC);
        const QDate local = instant.toLocalTime().date();
        QCOMPARE(DownloadPaths::folderFor(instant), u"%1/%2"_s.arg(local.year()).arg(local.month(), 2, 10, QChar(u'0')));
        QCOMPARE(DownloadPaths::folderFor(QDateTime()), u"unknown"_s);
        Asset a = photo(u"x.HEIC"_s);
        a.assetDate = QDateTime();
        a.addedDate = QDateTime(QDate(2020, 7, 10), QTime(12, 0), QTimeZone::UTC);
        QVERIFY(DownloadPaths::target(a, u"/base"_s).path.startsWith(u"/base/2020/07/"_s)); // falls back to added date
        a.addedDate = QDateTime();
        QVERIFY(DownloadPaths::target(a, u"/base"_s).path.startsWith(u"/base/unknown/"_s));
    }

    void collisions()
    {
        QTemporaryDir dir;
        const Asset a = photo(u"IMG_0001.HEIC"_s, 1000);
        const QString plain = dir.path() + u"/2024/03/IMG_0001.HEIC"_s;

        // Same name and size already there, not recorded for this asset: it may
        // be another photo with the same name (two cameras), so a new name.
        writeFile(plain, 1000);
        auto t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0001 (1).HEIC"_s);
        QVERIFY(!t.alreadyPresent);
        // Recorded for this asset: it is this file.
        Asset mine = a;
        mine.local.path = plain;
        mine.local.state = DownloadState::Downloaded;
        t = DownloadPaths::target(mine, dir.path());
        QCOMPARE(t.path, plain);
        QVERIFY(t.alreadyPresent);

        // A different file with that name: suffix.
        writeFile(plain, 5);
        t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0001 (1).HEIC"_s);
        QVERIFY(!t.alreadyPresent);
        writeFile(t.path, 7);
        t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0001 (2).HEIC"_s);

        // The recorded local path is recognised even if the size differs.
        Asset recorded = a;
        recorded.local.path = dir.path() + u"/2024/03/IMG_0001 (1).HEIC"_s;
        recorded.local.state = DownloadState::Downloaded;
        t = DownloadPaths::target(recorded, dir.path());
        QCOMPARE(t.path, recorded.local.path); // plain is another file; (1) is ours
        QVERIFY(t.alreadyPresent);
    }

    void sharedAlbumCopyGetsItsOwnExtension()
    {
        // A legacy shared stream offers "IMG_0007.HEIC" whose original is a JPEG copy.
        Asset a = photo(u"IMG_0007.HEIC"_s, 1000);
        a.resources = {Resource{ResourceKind::Original, u"public.jpeg"_s, 0, 0, 1000, u"o"_s, {}, {}}};
        QCOMPARE(QFileInfo(DownloadPaths::target(a, u"/base"_s).path).fileName(), u"IMG_0007.JPG"_s);
        // Same format, other spelling: the name stays.
        a.filename = u"IMG_0007.jpeg"_s;
        QCOMPARE(QFileInfo(DownloadPaths::target(a, u"/base"_s).path).fileName(), u"IMG_0007.jpeg"_s);
        // Raw files keep their extension.
        a.filename = u"DSC_0001.NEF"_s;
        a.resources = {Resource{ResourceKind::Original, u"com.adobe.raw-image"_s, 0, 0, 1000, u"o"_s, {}, {}}};
        QCOMPARE(QFileInfo(DownloadPaths::target(a, u"/base"_s).path).fileName(), u"DSC_0001.NEF"_s);
    }

    void overwritePolicy()
    {
        QTemporaryDir dir;
        const QString plain = dir.path() + u"/2024/03/IMG_0001.HEIC"_s;
        writeFile(plain, 5);
        const auto t = DownloadPaths::target(photo(u"IMG_0001.HEIC"_s), dir.path(), DownloadPaths::CollisionPolicy::Overwrite);
        QCOMPARE(t.path, plain);
        QVERIFY(!t.alreadyPresent);
    }

    void oddFilenames_data()
    {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("expected");
        QTest::newRow("plain") << u"IMG_1.JPG"_s << u"IMG_1.JPG"_s;
        QTest::newRow("slash") << u"a/b\\c.jpg"_s << u"a_b_c.jpg"_s;
        QTest::newRow("traversal") << u"../../etc/passwd"_s << u"_.._etc_passwd"_s;
        QTest::newRow("dotdot") << u".."_s << u"fallback"_s;
        QTest::newRow("hidden") << u".hidden.jpg"_s << u"hidden.jpg"_s;
        QTest::newRow("control") << u"a\nb\tc\x01.jpg"_s << u"a_b_c_.jpg"_s;
        QTest::newRow("reserved chars") << u"what?*:<>|\".png"_s << u"what_______.png"_s;
        QTest::newRow("trailing dots") << u"name. . ."_s << u"name"_s;
        QTest::newRow("spaces") << u"  name.jpg  "_s << u"name.jpg"_s;
        QTest::newRow("empty") << u""_s << u"fallback"_s;
        QTest::newRow("windows reserved") << u"con.jpg"_s << u"_con.jpg"_s;
        QTest::newRow("unicode nfd") << u"Cafe\u0301.jpg"_s << u"Caf\u00e9.jpg"_s;
        QTest::newRow("emoji") << u"🌅 sunset.HEIC"_s << u"🌅 sunset.HEIC"_s;
    }

    void oddFilenames()
    {
        QFETCH(QString, input);
        QFETCH(QString, expected);
        QCOMPARE(DownloadPaths::sanitizeFileName(input, u"fallback"_s), expected);
    }

    void longNames()
    {
        const QString longStem = QString(300, u'é'); // 600 UTF-8 bytes
        const QString s = DownloadPaths::sanitizeFileName(longStem + u".JPEG"_s);
        QVERIFY(s.toUtf8().size() <= 255);
        QVERIFY(s.endsWith(u".JPEG"_s));
        const QString emoji = QString(200, u'x') + QString::fromUtf8("😀😀😀😀😀😀😀😀😀😀😀😀😀😀😀😀");
        const QString e = DownloadPaths::sanitizeFileName(emoji);
        QVERIFY(e.toUtf8().size() <= 255);
        QVERIFY(!e.at(e.size() - 1).isHighSurrogate()); // never cuts a surrogate pair

        QTemporaryDir dir;
        Asset a = photo(longStem + u".HEIC"_s, 10);
        const QString first = DownloadPaths::target(a, dir.path()).path;
        writeFile(first, 3);
        const QString second = DownloadPaths::target(a, dir.path()).path;
        QVERIFY(QFileInfo(second).fileName().toUtf8().size() <= 255);
        QVERIFY(second.endsWith(u" (1).HEIC"_s));
    }

    void missingExtensionAndEdited()
    {
        Asset a = photo(u"IMG_0002"_s);
        QVERIFY(DownloadPaths::target(a, u"/b"_s).path.endsWith(u"/IMG_0002.HEIC"_s));
        a.filename = u"IMG_0002.HEIC"_s;
        a.resources.append(Resource{ResourceKind::Edited, u"public.jpeg"_s, 0, 0, 500, u"e"_s, {}, {}});
        QVERIFY(DownloadPaths::target(a, u"/b"_s, DownloadPaths::CollisionPolicy::Rename, ResourceKind::Edited).path.endsWith(u"/IMG_0002.JPG"_s));
        a.filename.clear();
        QVERIFY(DownloadPaths::target(a, u"/b"_s).path.endsWith(u"/rec-1.HEIC"_s));
    }

    void sharedAlbumFolder()
    {
        QTemporaryDir dir;
        QCOMPARE(DownloadPaths::sharedAlbumFolder(u"Hiking Club"_s), u"Shared Albums/Hiking Club"_s);
        QCOMPARE(DownloadPaths::sharedAlbumFolder(u"a/b"_s).count(u'/'), 1); // a slash in the name is not a folder
        QCOMPARE(DownloadPaths::sharedAlbumFolder(QString()), u"Shared Albums/Shared Album"_s);
        QVERIFY(!DownloadPaths::sharedAlbumFolder(u".."_s).endsWith(u"/.."_s));
        Asset a = photo(u"IMG_0001.HEIC"_s);
        const QString folder = DownloadPaths::sharedAlbumFolder(u"Hiking Club"_s);
        auto t = DownloadPaths::target(a, dir.path(), DownloadPaths::CollisionPolicy::Rename, ResourceKind::Original, folder);
        QCOMPARE(t.path, dir.path() + u"/Shared Albums/Hiking Club/IMG_0001.HEIC"_s);
        // Same name in the same album: renamed, never overwritten.
        writeFile(t.path, 10);
        Asset b = photo(u"IMG_0001.HEIC"_s);
        b.recordName = u"rec-2"_s;
        t = DownloadPaths::target(b, dir.path(), DownloadPaths::CollisionPolicy::Rename, ResourceKind::Original, folder);
        QCOMPARE(t.path, dir.path() + u"/Shared Albums/Hiking Club/IMG_0001 (1).HEIC"_s);
    }

    void livePhotoPair()
    {
        QTemporaryDir dir;
        Asset a = photo(u"IMG_0042.HEIC"_s, 1000);
        a.mediaKind = MediaKind::LivePhoto;
        a.resources.append(Resource{ResourceKind::LiveVideo, u"com.apple.quicktime-movie"_s, 0, 0, 3000, u"v"_s, {}, {}});
        auto t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0042.HEIC"_s);
        QCOMPARE(t.pairedVideoPath, dir.path() + u"/2024/03/IMG_0042.MOV"_s);

        // Only the video name is taken by another file: both move to the same new stem.
        writeFile(dir.path() + u"/2024/03/IMG_0042.MOV"_s, 12);
        t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0042 (1).HEIC"_s);
        QCOMPARE(t.pairedVideoPath, dir.path() + u"/2024/03/IMG_0042 (1).MOV"_s);

        // Both already downloaded under (1) by this asset (its recorded path): recognised.
        writeFile(t.path, 1000);
        writeFile(t.pairedVideoPath, 3000);
        a.local.path = t.path;
        a.local.state = DownloadState::Downloaded;
        t = DownloadPaths::target(a, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0042 (1).HEIC"_s);
        QVERIFY(t.alreadyPresent);
        QVERIFY(t.pairedAlreadyPresent);

        // Another Live Photo of the same name and sizes is not taken for this one.
        Asset other = a;
        other.recordName = u"OTHER"_s;
        other.local = {};
        t = DownloadPaths::target(other, dir.path());
        QCOMPARE(t.path, dir.path() + u"/2024/03/IMG_0042 (2).HEIC"_s);
        QVERIFY(!t.alreadyPresent);
        QVERIFY(!t.pairedAlreadyPresent);
    }
};

QTEST_GUILESS_MAIN(DownloadPathsTest)
#include "tst_downloadpaths.moc"
