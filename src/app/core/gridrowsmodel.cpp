// SPDX-License-Identifier: GPL-3.0-or-later
#include "gridrowsmodel.h"

#include "photomodel.h"

#include <KLocalizedString>

#include <QLocale>

#include <algorithm>

using namespace Qt::StringLiterals;

GridRowsModel::GridRowsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

void GridRowsModel::setSourceModel(PhotoModel *source)
{
    if (m_source == source) {
        return;
    }
    if (m_source) {
        disconnect(m_source, nullptr, this, nullptr);
    }
    m_source = source;
    if (m_source) {
        connect(m_source, &QAbstractItemModel::modelReset, this, &GridRowsModel::resetLayout);
        connect(m_source, &PhotoModel::sectionsChanged, this, &GridRowsModel::applySections);
        connect(m_source, &QAbstractItemModel::dataChanged, this, &GridRowsModel::onSourceDataChanged);
    }
    resetLayout();
}

PhotoModel *GridRowsModel::sourceModel() const
{
    return m_source;
}

int GridRowsModel::columns() const
{
    return m_columns;
}

void GridRowsModel::setColumns(int columns)
{
    columns = std::max(1, columns);
    if (columns == m_columns) {
        return;
    }
    m_columns = columns;
    resetLayout();
    Q_EMIT columnsChanged();
}

QList<GridRowsModel::Sec> GridRowsModel::buildSections() const
{
    QList<Sec> secs;
    if (!m_source) {
        return secs;
    }
    const int total = m_source->count();
    const QList<store::MonthSection> src = m_source->sections();
    int sum = 0;
    for (const auto &s : src) {
        sum += s.count;
    }
    if (!src.isEmpty() && sum == total) {
        secs.reserve(src.size());
        for (const auto &s : src) {
            if (s.count <= 0) {
                continue;
            }
            Sec sec;
            sec.key = s.year * 100 + s.month;
            sec.year = s.year;
            sec.month = s.month;
            sec.first = s.firstIndex;
            sec.count = s.count;
            sec.header = true;
            secs.append(sec);
        }
    } else if (total > 0) {
        Sec sec;
        sec.key = -1;
        sec.first = 0;
        sec.count = total;
        sec.header = false;
        secs.append(sec);
    }
    layoutSections(secs);
    return secs;
}

void GridRowsModel::layoutSections(QList<Sec> &secs) const
{
    int row = 0;
    for (Sec &s : secs) {
        s.firstRow = row;
        s.rows = (s.header ? 1 : 0) + (s.count + m_columns - 1) / m_columns;
        row += s.rows;
    }
}

void GridRowsModel::resetLayout()
{
    beginResetModel();
    m_secs = buildSections();
    m_rowCount = m_secs.isEmpty() ? 0 : m_secs.constLast().firstRow + m_secs.constLast().rows;
    endResetModel();
    Q_EMIT layoutRebuilt();
}

void GridRowsModel::applySections()
{
    QList<Sec> next = buildSections();
    const bool oldPseudo = !m_secs.isEmpty() && m_secs.constFirst().key == -1;
    const bool newPseudo = !next.isEmpty() && next.constFirst().key == -1;
    if (m_secs.isEmpty() || next.isEmpty() || oldPseudo != newPseudo) {
        if (m_secs.isEmpty() && !next.isEmpty()) {
            const int rows = next.constLast().firstRow + next.constLast().rows;
            beginInsertRows({}, 0, rows - 1);
            m_secs = next;
            m_rowCount = rows;
            endInsertRows();
            Q_EMIT layoutRebuilt();
            return;
        }
        resetLayout();
        return;
    }

    // Walk both (descending by key) and apply per-section row deltas to a
    // working copy, so rowCount() is right after each signal.
    QList<Sec> work = m_secs;
    qsizetype i = 0; // index in work
    qsizetype j = 0; // index in next
    auto relayout = [&]() {
        layoutSections(work);
        m_secs = work;
        m_rowCount = work.isEmpty() ? 0 : work.constLast().firstRow + work.constLast().rows;
    };
    while (i < work.size() || j < next.size()) {
        if (j == next.size() || (i < work.size() && work[i].key > next[j].key)) {
            const Sec s = work[i];
            beginRemoveRows({}, s.firstRow, s.firstRow + s.rows - 1);
            work.removeAt(i);
            relayout();
            endRemoveRows();
        } else if (i == work.size() || next[j].key > work[i].key) {
            const int at = i < work.size() ? work[i].firstRow : m_rowCount;
            beginInsertRows({}, at, at + next[j].rows - 1);
            work.insert(i, next[j]);
            relayout();
            endInsertRows();
            ++i;
            ++j;
        } else {
            const int oldRows = work[i].rows;
            const int newRows = next[j].rows;
            const int start = work[i].firstRow;
            if (newRows > oldRows) {
                beginInsertRows({}, start + oldRows, start + newRows - 1);
                work[i] = next[j];
                relayout();
                endInsertRows();
            } else if (oldRows > newRows) {
                beginRemoveRows({}, start + newRows, start + oldRows - 1);
                work[i] = next[j];
                relayout();
                endRemoveRows();
            } else {
                work[i] = next[j];
                relayout();
            }
            ++i;
            ++j;
        }
    }
    m_secs = next;
    m_rowCount = next.constLast().firstRow + next.constLast().rows;
    if (m_rowCount > 0) {
        Q_EMIT dataChanged(index(0), index(m_rowCount - 1));
    }
    Q_EMIT layoutRebuilt();
}

int GridRowsModel::sectionOfRow(int row) const
{
    if (row < 0 || row >= m_rowCount || m_secs.isEmpty()) {
        return -1;
    }
    auto it = std::upper_bound(m_secs.cbegin(), m_secs.cend(), row, [](int r, const Sec &s) {
        return r < s.firstRow;
    });
    return int(std::distance(m_secs.cbegin(), it)) - 1;
}

int GridRowsModel::sectionOfIndex(int index) const
{
    if (index < 0 || m_secs.isEmpty()) {
        return -1;
    }
    auto it = std::upper_bound(m_secs.cbegin(), m_secs.cend(), index, [](int i, const Sec &s) {
        return i < s.first;
    });
    const int sec = int(std::distance(m_secs.cbegin(), it)) - 1;
    if (sec < 0 || index >= m_secs[sec].first + m_secs[sec].count) {
        return -1;
    }
    return sec;
}

GridRowsModel::RowInfo GridRowsModel::rowInfo(int row) const
{
    RowInfo info;
    const int sec = sectionOfRow(row);
    if (sec < 0) {
        return info;
    }
    const Sec &s = m_secs[sec];
    info.section = sec;
    int local = row - s.firstRow;
    if (s.header) {
        if (local == 0) {
            info.header = true;
            info.first = s.first;
            return info;
        }
        --local;
    }
    info.first = s.first + local * m_columns;
    info.cells = std::min(m_columns, s.first + s.count - info.first);
    return info;
}

int GridRowsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_rowCount;
}

QVariant GridRowsModel::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const RowInfo info = rowInfo(index.row());
    switch (role) {
    case IsHeaderRole:
        return info.header;
    case TitleRole:
        if (info.section >= 0) {
            const Sec &s = m_secs[info.section];
            return s.header ? monthTitle(s.year, s.month) : QString();
        }
        return QString();
    case FirstIndexRole:
        return info.first;
    case CellCountRole:
        return info.cells;
    case SectionRole:
        return info.section;
    case CellsRole: {
        QVariantList cells;
        if (!m_source || info.header) {
            return cells;
        }
        cells.reserve(info.cells);
        for (int k = 0; k < info.cells; ++k) {
            const QModelIndex src = m_source->index(info.first + k);
            cells.append(QVariantMap{
                {u"index"_s, info.first + k},
                {u"loaded"_s, src.data(PhotoModel::LoadedRole)},
                {u"assetId"_s, src.data(PhotoModel::AssetIdRole)},
                {u"thumbnail"_s, src.data(PhotoModel::ThumbnailRole)},
                {u"mediaKind"_s, src.data(PhotoModel::MediaKindRole)},
                {u"favorite"_s, src.data(PhotoModel::FavoriteRole)},
                {u"durationText"_s, src.data(PhotoModel::DurationTextRole)},
                {u"selected"_s, src.data(PhotoModel::SelectedRole)},
                {u"screenshot"_s, src.data(PhotoModel::ScreenshotRole)},
                {u"date"_s, src.data(PhotoModel::DateRole)},
                {u"downloaded"_s, src.data(PhotoModel::DownloadedRole)},
                {u"localPath"_s, src.data(PhotoModel::LocalPathRole)},
                {u"zone"_s, src.data(PhotoModel::ZoneRole)},
            });
        }
        return cells;
    }
    default:
        return {};
    }
}

QHash<int, QByteArray> GridRowsModel::roleNames() const
{
    return {
        {IsHeaderRole, "isHeader"},
        {TitleRole, "title"},
        {FirstIndexRole, "firstIndex"},
        {CellCountRole, "cellCount"},
        {CellsRole, "cells"},
        {SectionRole, "section"},
    };
}

int GridRowsModel::count() const
{
    return m_rowCount;
}

QVariantList GridRowsModel::yearMarks() const
{
    QVariantList marks;
    int lastYear = -1;
    for (const Sec &s : m_secs) {
        if (!s.header || s.year == lastYear) {
            continue;
        }
        lastYear = s.year;
        marks.append(QVariantMap{
            {u"year"_s, s.year},
            {u"label"_s, s.year > 0 ? QString::number(s.year) : i18nc("@label:slider assets without a date", "No Date")},
            {u"row"_s, s.firstRow},
            {u"fraction"_s, m_rowCount > 0 ? double(s.firstRow) / double(m_rowCount) : 0.0},
        });
    }
    return marks;
}

int GridRowsModel::rowForIndex(int index) const
{
    const int sec = sectionOfIndex(index);
    if (sec < 0) {
        return -1;
    }
    const Sec &s = m_secs[sec];
    return s.firstRow + (s.header ? 1 : 0) + (index - s.first) / m_columns;
}

int GridRowsModel::indexAbove(int index) const
{
    const int row = rowForIndex(index);
    if (row < 0) {
        return index;
    }
    const RowInfo here = rowInfo(row);
    const int column = index - here.first;
    for (int r = row - 1; r >= 0; --r) {
        const RowInfo up = rowInfo(r);
        if (!up.header && up.cells > 0) {
            return up.first + std::min(column, up.cells - 1);
        }
    }
    return index;
}

int GridRowsModel::indexBelow(int index) const
{
    const int row = rowForIndex(index);
    if (row < 0) {
        return index;
    }
    const RowInfo here = rowInfo(row);
    const int column = index - here.first;
    for (int r = row + 1; r < m_rowCount; ++r) {
        const RowInfo down = rowInfo(r);
        if (!down.header && down.cells > 0) {
            return down.first + std::min(column, down.cells - 1);
        }
    }
    return index;
}

int GridRowsModel::indexForRow(int row) const
{
    const RowInfo info = rowInfo(row);
    return info.section < 0 ? -1 : info.first;
}

int GridRowsModel::indexAt(int row, int column) const
{
    if (row < 0 || row >= m_rowCount || column < 0) {
        return -1;
    }
    const RowInfo info = rowInfo(row);
    if (info.section < 0 || info.header || column >= info.cells) {
        return -1;
    }
    return info.first + column;
}

QString GridRowsModel::titleForRow(int row) const
{
    const int sec = sectionOfRow(std::clamp(row, 0, std::max(0, m_rowCount - 1)));
    if (sec < 0 || !m_secs[sec].header) {
        return {};
    }
    return monthTitle(m_secs[sec].year, m_secs[sec].month);
}

int GridRowsModel::rowAtFraction(double fraction) const
{
    if (m_rowCount == 0) {
        return -1;
    }
    return std::clamp(int(fraction * m_rowCount), 0, m_rowCount - 1);
}

QString GridRowsModel::monthTitle(int year, int month)
{
    if (year <= 0 || month < 1 || month > 12) {
        return i18nc("@title:group assets without a date", "No Date");
    }
    return i18nc("@title:group %1 is a month name, %2 a year", "%1 %2", QLocale().standaloneMonthName(month, QLocale::LongFormat), QString::number(year));
}

void GridRowsModel::onSourceDataChanged(const QModelIndex &from, const QModelIndex &to, const QList<int> &roles)
{
    Q_UNUSED(roles)
    if (m_rowCount == 0) {
        return;
    }
    int a = rowForIndex(from.row());
    int b = rowForIndex(to.row());
    if (a < 0 || b < 0) {
        a = 0;
        b = m_rowCount - 1;
    }
    Q_EMIT dataChanged(index(std::min(a, b)), index(std::max(a, b)), {CellsRole});
}
