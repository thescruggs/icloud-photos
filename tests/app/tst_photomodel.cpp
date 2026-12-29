// SPDX-License-Identifier: GPL-3.0-or-later
#include "gridrowsmodel.h"
#include "photomodel.h"

#include <store/library.h>

#include <QAbstractItemModelTester>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

using namespace store;
using namespace Qt::StringLiterals;

namespace
{
/// Assets spread over months: asset i is taken on day (i % 28) + 1 of month (i / perMonth).
Asset makeAsset(int i, int monthsBack, int day, bool favorite = false)
{
    Asset a;
    a.zone = u"PrimarySync"_s;
    a.recordName = u"rec-%1"_s.arg(i);
    a.masterRecordName = u"master-%1"_s.arg(i);
    a.filename = u"IMG_%1.JPG"_s.arg(i);
    a.width = 4000;
    a.height = 3000;
    a.mediaKind = i % 10 == 0 ? MediaKind::Video : MediaKind::Photo;
    a.durationMs = a.mediaKind == MediaKind::Video ? 65000 : 0;
    a.favorite = favorite;
    const QDate base(2026, 6, 1);
    a.assetDate = QDateTime(base.addMonths(-monthsBack).addDays(day), QTime(12, 0), QTimeZone::UTC);
    Resource t;
    t.kind = ResourceKind::Thumbnail;
    t.checksum = u"t%1"_s.arg(i);
    a.resources.append(t);
    return a;
}

QList<Asset> makeAssets(int first, int count, int perMonth)
{
    QList<Asset> list;
    for (int i = first; i < first + count; ++i) {
        list.append(makeAsset(i, i / perMonth, i % 28, i % 3 == 0));
    }
    return list;
}
} // namespace

class TestPhotoModel : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> dir;
    std::shared_ptr<Library> lib;

    void loadAll(PhotoModel &model)
    {
        const int pages = (model.count() + model.pageSize() - 1) / model.pageSize();
        for (int p = 0; p < pages; ++p) {
            model.data(model.index(p * model.pageSize()), PhotoModel::AssetIdRole);
            QTRY_VERIFY_WITH_TIMEOUT(model.isPageLoaded(p), 5000);
        }
    }

    QList<qint64> modelIds(PhotoModel &model)
    {
        QList<qint64> ids;
        for (int r = 0; r < model.count(); ++r) {
            const int p = r / model.pageSize();
            if (!model.isPageLoaded(p)) {
                model.data(model.index(r), PhotoModel::AssetIdRole);
                [&]() {
                    QTRY_VERIFY_WITH_TIMEOUT(model.isPageLoaded(p), 5000);
                }();
            }
            ids.append(model.data(model.index(r), PhotoModel::AssetIdRole).toLongLong());
        }
        return ids;
    }

    /// The invariant of GridRowsModel: header + ceil(count/columns) rows per section, cells cover every index once.
    void verifyRows(const GridRowsModel &rows, const PhotoModel &model)
    {
        int expected = 0;
        for (const auto &s : model.sections()) {
            expected += 1 + (s.count + rows.columns() - 1) / rows.columns();
        }
        QCOMPARE(rows.rowCount(), expected);
        int next = 0;
        for (int r = 0; r < rows.rowCount(); ++r) {
            const QModelIndex i = rows.index(r);
            if (i.data(GridRowsModel::IsHeaderRole).toBool()) {
                QCOMPARE(i.data(GridRowsModel::FirstIndexRole).toInt(), next);
                QVERIFY(!i.data(GridRowsModel::TitleRole).toString().isEmpty());
                continue;
            }
            QCOMPARE(i.data(GridRowsModel::FirstIndexRole).toInt(), next);
            const int cells = i.data(GridRowsModel::CellCountRole).toInt();
            QVERIFY(cells >= 1 && cells <= rows.columns());
            for (int k = 0; k < cells; ++k) {
                QCOMPARE(rows.rowForIndex(next + k), r);
            }
            next += cells;
        }
        QCOMPARE(next, model.count());
    }

private Q_SLOTS:
    void init()
    {
        dir = std::make_unique<QTemporaryDir>();
        lib = Library::open(dir->filePath(u"lib.sqlite"_s));
        QVERIFY(lib);
        // 600 assets, 40 per month -> 15 months.
        QVERIFY(lib->upsertAssets(makeAssets(0, 600, 40)).ok);
    }

    void cleanup()
    {
        lib.reset();
        dir.reset();
    }

    void countsAndSections()
    {
        PhotoModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPageSize(50);
        model.setLibrary(lib);
        QVERIFY(model.isLoading());
        QTRY_VERIFY(!model.isLoading());
        QCOMPARE(model.count(), lib->count(View::timeline()));
        QCOMPARE(model.count(), 600);
        QCOMPARE(model.sections(), lib->sections(View::timeline()));
        QCOMPARE(model.sections().size(), 15);
        QCOMPARE(model.sectionsVariant().size(), 15);
    }

    void placeholderThenData()
    {
        PhotoModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPageSize(50);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());

        const QModelIndex row = model.index(123); // page 2
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy loaded(&model, &PhotoModel::pageLoaded);
        if (!model.isPageLoaded(2)) {
            QCOMPARE(row.data(PhotoModel::LoadedRole).toBool(), false);
            QCOMPARE(row.data(PhotoModel::AssetIdRole).toLongLong(), 0);
            QCOMPARE(row.data(PhotoModel::ThumbnailRole).toString(), QString());
        }
        QTRY_VERIFY(model.isPageLoaded(2));
        QVERIFY(!changed.isEmpty());
        bool covered = false;
        for (const auto &args : std::as_const(changed)) {
            covered = covered || (args[0].toModelIndex().row() <= 123 && args[1].toModelIndex().row() >= 123);
        }
        QVERIFY(covered);

        const qint64 id = lib->pageIds(View::timeline(), 123, 1).value(0);
        QVERIFY(id > 0);
        QCOMPARE(row.data(PhotoModel::LoadedRole).toBool(), true);
        QCOMPARE(row.data(PhotoModel::AssetIdRole).toLongLong(), id);
        QVERIFY(row.data(PhotoModel::ThumbnailRole).toString().startsWith(u"image://nimbus/%1/0/"_s.arg(id)));
        QCOMPARE(float(row.data(PhotoModel::AspectRatioRole).toDouble()), 4000.0f / 3000.0f);
        const auto asset = lib->asset(id);
        QCOMPARE(row.data(PhotoModel::FavoriteRole).toBool(), asset->favorite);
        QCOMPARE(row.data(PhotoModel::DateRole).toDateTime(), asset->assetDate);
        QCOMPARE(row.data(PhotoModel::MediaKindRole).toInt(), int(asset->mediaKind));
        if (asset->mediaKind == MediaKind::Video) {
            QCOMPARE(row.data(PhotoModel::DurationTextRole).toString(), u"1:05"_s);
        }
    }

    void boundedPageCache()
    {
        PhotoModel model;
        model.setPageSize(50);
        model.setMaxPages(3);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        for (int p = 0; p < 8; ++p) {
            model.data(model.index(p * 50), PhotoModel::AssetIdRole);
            QTRY_VERIFY(model.isPageLoaded(p));
            QVERIFY(model.loadedPageCount() <= 3);
        }
        QVERIFY(!model.isPageLoaded(0)); // least recently used went first
        QVERIFY(model.isPageLoaded(7));
    }

    void refreshAfterInsertAndRemove()
    {
        PhotoModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        GridRowsModel rows;
        QAbstractItemModelTester rowsTester(&rows, QAbstractItemModelTester::FailureReportingMode::QtTest);
        rows.setSourceModel(&model);
        rows.setColumns(7);
        model.setPageSize(50);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        loadAll(model);
        verifyRows(rows, model);

        // New photos: a new newest month, plus some in an existing middle month.
        QList<Asset> added;
        for (int i = 0; i < 25; ++i) {
            added.append(makeAsset(1000 + i, -1, i)); // July 2026: a new section at the top
        }
        for (int i = 0; i < 13; ++i) {
            added.append(makeAsset(2000 + i, 5, 3)); // into an existing month
        }
        QVERIFY(lib->upsertAssets(added).ok);

        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
        QSignalSpy refreshed(&model, &PhotoModel::refreshed);
        model.refresh();
        QVERIFY(refreshed.wait(5000));
        QCOMPARE(reset.size(), 0); // diffed, not reset
        QCOMPARE(inserted.size(), 2);
        QCOMPARE(model.count(), 638);
        QCOMPARE(model.sections(), lib->sections(View::timeline()));
        QCOMPARE(modelIds(model), lib->pageIds(View::timeline(), 0, 638));
        verifyRows(rows, model);

        // Remove a whole month and part of another.
        QStringList gone;
        for (int i = 0; i < 40; ++i) {
            gone << u"rec-%1"_s.arg(80 + i); // month 2 entirely
        }
        for (int i = 0; i < 10; ++i) {
            gone << u"rec-%1"_s.arg(400 + i);
        }
        QCOMPARE(lib->deleteAssets(u"PrimarySync"_s, gone), 50);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        model.refresh();
        QVERIFY(refreshed.wait(5000));
        QCOMPARE(reset.size(), 0);
        QCOMPARE(removed.size(), 2);
        QCOMPARE(model.count(), 588);
        QCOMPARE(modelIds(model), lib->pageIds(View::timeline(), 0, 588));
        verifyRows(rows, model);

        // Unchanged count but changed content (a favorite flipped) still updates.
        const qint64 first = lib->pageIds(View::timeline(), 0, 1).value(0);
        const bool fav = model.data(model.index(0), PhotoModel::FavoriteRole).toBool();
        QVERIFY(lib->setFavorite(first, !fav));
        model.refresh();
        QVERIFY(refreshed.wait(5000));
        model.data(model.index(0), PhotoModel::FavoriteRole);
        QTRY_COMPARE(model.data(model.index(0), PhotoModel::FavoriteRole).toBool(), !fav);
    }

    void gridRowsNavigation()
    {
        PhotoModel model;
        GridRowsModel rows;
        rows.setSourceModel(&model);
        rows.setColumns(6);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        verifyRows(rows, model);
        // Each month has 40 items: header + 7 rows (6*6 + 4).
        QCOMPARE(rows.rowCount(), 15 * 8);
        QCOMPARE(rows.rowForIndex(0), 1);
        QCOMPARE(rows.rowForIndex(39), 7);
        QCOMPARE(rows.rowForIndex(40), 9); // next month, after its header
        QCOMPARE(rows.indexBelow(2), 8);
        QCOMPARE(rows.indexAbove(8), 2);
        QCOMPARE(rows.indexBelow(37), 40 + 1); // last row of a month -> first row of the next, same column (clamped)
        QCOMPARE(rows.indexAbove(41), 37);
        QCOMPARE(rows.indexAbove(3), 3); // top row stays
        QCOMPARE(rows.titleForRow(0), GridRowsModel::monthTitle(2026, 6));
        QCOMPARE(rows.indexForRow(8), 40);
        QVERIFY(!rows.yearMarks().isEmpty());

        // Changing the columns relays out everything.
        rows.setColumns(10);
        verifyRows(rows, model);
        QCOMPARE(rows.rowCount(), 15 * 5);
    }

    void viewSwitch()
    {
        PhotoModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPageSize(50);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        loadAll(model);
        model.select(3);
        QCOMPARE(model.selectedCount(), 1);

        QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
        model.setView(View::favorites());
        QCOMPARE(reset.size(), 1);
        QCOMPARE(model.selectedCount(), 0);
        QTRY_VERIFY(!model.isLoading());
        QCOMPARE(model.count(), lib->count(View::favorites()));
        QCOMPARE(model.count(), 200);
        QCOMPARE(modelIds(model), lib->pageIds(View::favorites(), 0, 200));

        model.setView(View::media(MediaKind::Video));
        QTRY_VERIFY(!model.isLoading());
        QCOMPARE(model.count(), 60);
        QCOMPARE(modelIds(model), lib->pageIds(View::media(MediaKind::Video), 0, 60));
    }

    void selectionAcrossRefresh()
    {
        PhotoModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPageSize(50);
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        loadAll(model);

        QSignalSpy selection(&model, &PhotoModel::selectionChanged);
        model.select(5);
        model.select(7, Qt::ControlModifier);
        QCOMPARE(model.selectedCount(), 2);
        model.select(7, Qt::ControlModifier); // toggles off
        QCOMPARE(model.selectedCount(), 1);
        model.select(7, Qt::ControlModifier);

        // Shift-click: range from the anchor (row 7) to row 12, added to row 5 with Ctrl.
        model.select(12, Qt::ShiftModifier | Qt::ControlModifier);
        QTRY_COMPARE(model.selectedCount(), 1 + 6);
        const qint64 id5 = model.assetIdAt(5);
        const qint64 id12 = model.assetIdAt(12);
        QVERIFY(model.isSelected(5));
        QVERIFY(!model.isSelected(6));
        QVERIFY(model.isSelected(12));

        // Ten newer photos push everything down by ten rows.
        QList<Asset> added;
        for (int i = 0; i < 10; ++i) {
            added.append(makeAsset(3000 + i, -1, i));
        }
        QVERIFY(lib->upsertAssets(added).ok);
        QSignalSpy refreshed(&model, &PhotoModel::refreshed);
        model.refresh();
        QVERIFY(refreshed.wait(5000));
        loadAll(model);
        QCOMPARE(model.selectedCount(), 7);
        QCOMPARE(model.assetIdAt(15), id5);
        QVERIFY(model.isSelected(15));
        QVERIFY(model.data(model.index(15), PhotoModel::SelectedRole).toBool());
        QVERIFY(!model.isSelected(5));
        QCOMPARE(model.assetIdAt(22), id12);
        QVERIFY(model.isSelected(22));

        // A selected asset disappears: it leaves the selection.
        QCOMPARE(lib->deleteAssets(u"PrimarySync"_s, {lib->asset(id12)->recordName}), 1);
        model.refresh();
        QVERIFY(refreshed.wait(5000));
        QCOMPARE(model.selectedCount(), 6);
        QVERIFY(!model.selectedIds().contains(id12));

        // Plain click replaces; select all; clear.
        loadAll(model);
        model.select(0);
        QCOMPARE(model.selectedCount(), 1);
        model.selectAll();
        QTRY_COMPARE(model.selectedCount(), model.count());
        model.clearSelection();
        QCOMPARE(model.selectedCount(), 0);
        QVERIFY(!selection.isEmpty());
    }

    void locate()
    {
        PhotoModel model;
        model.setLibrary(lib);
        QTRY_VERIFY(!model.isLoading());
        const qint64 id = lib->pageIds(View::timeline(), 321, 1).value(0);
        QSignalSpy found(&model, &PhotoModel::indexFound);
        model.locate(id);
        QVERIFY(found.wait(5000));
        QCOMPARE(found.at(0).at(1).toInt(), 321);
    }
};

QTEST_MAIN(TestPhotoModel)
#include "tst_photomodel.moc"
