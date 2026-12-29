// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractListModel>
#include <QPointer>

class PhotoModel;

/**
 * Lays a PhotoModel out as the rows of a grid with month headers: one header
 * row per month section, then ceil(count / columns) rows of cells. Built from
 * the sections only (O(months)), so 200,000 assets cost nothing up front.
 * A QML ListView over this model is the virtualised grid; each row delegate
 * reads its cells from CellsRole.
 *
 * Section changes in the source become row insertions/removals per section,
 * so a view keeps its scroll position across a refresh.
 */
class GridRowsModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int columns READ columns WRITE setColumns NOTIFY columnsChanged)
    Q_PROPERTY(int count READ count NOTIFY layoutRebuilt)
    Q_PROPERTY(QVariantList yearMarks READ yearMarks NOTIFY layoutRebuilt)
public:
    enum Role {
        IsHeaderRole = Qt::UserRole + 1,
        TitleRole, ///< month title (header rows)
        FirstIndexRole, ///< source index of the first cell
        CellCountRole,
        CellsRole, ///< QVariantList of QVariantMap, one per cell
        SectionRole, ///< index into the source sections
    };
    Q_ENUM(Role)

    explicit GridRowsModel(QObject *parent = nullptr);

    void setSourceModel(PhotoModel *source);
    PhotoModel *sourceModel() const;

    int columns() const;
    void setColumns(int columns);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const;
    QVariantList yearMarks() const;

    /// Grid row holding source index \a index, -1 if out of range.
    Q_INVOKABLE int rowForIndex(int index) const;
    /// Source index one row up / down in the same column (clamped to the row's cells); \a index if none.
    Q_INVOKABLE int indexAbove(int index) const;
    Q_INVOKABLE int indexBelow(int index) const;
    /// First source index of a grid row (header rows give their section's first index).
    Q_INVOKABLE int indexForRow(int row) const;
    /// Source index of the cell at (row, column); -1 for header rows and empty cells.
    Q_INVOKABLE int indexAt(int row, int column) const;
    /// Month title of the section a row belongs to.
    Q_INVOKABLE QString titleForRow(int row) const;
    /// Grid row at a fraction (0..1) of all rows.
    Q_INVOKABLE int rowAtFraction(double fraction) const;
    /// Localised "March 2024" (or "No Date" for year 0).
    static QString monthTitle(int year, int month);

Q_SIGNALS:
    void columnsChanged();
    /// The row layout changed (columns, sections or count).
    void layoutRebuilt();

private:
    struct Sec {
        int key = 0; ///< year * 100 + month, -1 for the headerless pseudo section
        int year = 0;
        int month = 0;
        int first = 0; ///< source index
        int count = 0;
        int firstRow = 0;
        int rows = 0; ///< including the header row
        bool header = false;
    };
    struct RowInfo {
        int section = -1;
        bool header = false;
        int first = 0;
        int cells = 0;
    };

    QList<Sec> buildSections() const;
    void layoutSections(QList<Sec> &secs) const;
    RowInfo rowInfo(int row) const;
    int sectionOfRow(int row) const;
    int sectionOfIndex(int index) const;
    void resetLayout();
    void applySections();
    void onSourceDataChanged(const QModelIndex &from, const QModelIndex &to, const QList<int> &roles);

    QPointer<PhotoModel> m_source;
    int m_columns = 4;
    QList<Sec> m_secs;
    int m_rowCount = 0;
};
