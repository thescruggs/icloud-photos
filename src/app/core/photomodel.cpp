// SPDX-License-Identifier: GPL-3.0-or-later
#include "photomodel.h"

#include <store/library.h>

#include <QLoggingCategory>
#include <QMetaObject>

#include <algorithm>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcPhotoModel, "nimbus.app.model", QtWarningMsg)

namespace
{
int sectionKey(const store::MonthSection &s)
{
    return s.year * 100 + s.month;
}

QString formatDuration(qint64 ms)
{
    const qint64 total = (ms + 500) / 1000;
    const qint64 h = total / 3600;
    const qint64 m = (total / 60) % 60;
    const qint64 s = total % 60;
    if (h > 0) {
        return u"%1:%2:%3"_s.arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    }
    return u"%1:%2"_s.arg(m).arg(s, 2, 10, QLatin1Char('0'));
}
} // namespace

PhotoModel::PhotoModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_pool.setMaxThreadCount(m_maxConcurrent + 1);
    m_pool.setExpiryTimeout(-1); // keep the threads (and their SQLite connections)
    m_pool.setObjectName(u"PhotoModelLoader"_s);
}

PhotoModel::~PhotoModel()
{
    m_pool.clear();
    m_pool.waitForDone();
}

void PhotoModel::setLibrary(const std::shared_ptr<store::Library> &library)
{
    if (library != m_library) {
        m_localOverrides.clear();
        m_favoriteOverrides.clear();
    }
    m_library = library;
    setView(m_view);
}

std::shared_ptr<store::Library> PhotoModel::library() const
{
    return m_library;
}

void PhotoModel::setView(const store::View &view)
{
    beginResetModel();
    m_view = view;
    ++m_viewGeneration;
    ++m_pageGeneration;
    m_pages.clear();
    m_inFlight.clear();
    m_wanted.clear();
    m_count = 0;
    m_sections.clear();
    m_refreshRunning = false;
    m_refreshPending = false;
    const bool hadSelection = !m_selected.isEmpty();
    m_selected.clear();
    m_anchorId = 0;
    endResetModel();
    Q_EMIT countChanged();
    Q_EMIT sectionsChanged();
    Q_EMIT viewChanged();
    if (hadSelection) {
        selectionDidChange();
    }
    if (m_library) {
        loadCount(false);
    } else if (m_loading) {
        m_loading = false;
        Q_EMIT loadingChanged();
    }
}

store::View PhotoModel::view() const
{
    return m_view;
}

void PhotoModel::loadCount(bool refresh)
{
    if (!refresh && !m_loading) {
        m_loading = true;
        Q_EMIT loadingChanged();
    }
    if (refresh) {
        m_refreshRunning = true;
    }
    const quint64 gen = m_viewGeneration;
    const auto lib = m_library;
    const store::View view = m_view;
    const bool wantIds = refresh && !m_selected.isEmpty();
    m_pool.start([this, gen, lib, view, refresh, wantIds]() {
        CountResult r;
        r.count = lib->count(view);
        r.sections = lib->sections(view);
        if (wantIds && r.count > 0) {
            const QList<qint64> ids = lib->pageIds(view, 0, r.count);
            r.ids = QSet<qint64>(ids.cbegin(), ids.cend());
            r.haveIds = true;
        }
        QMetaObject::invokeMethod(
            this,
            [this, gen, r, refresh]() {
                onCountLoaded(gen, r, refresh);
            },
            Qt::QueuedConnection);
    });
}

void PhotoModel::onCountLoaded(quint64 viewGeneration, const CountResult &result, bool refresh)
{
    if (viewGeneration != m_viewGeneration) {
        return;
    }
    if (refresh) {
        m_refreshRunning = false;
        applyRefresh(result);
        if (m_refreshPending) {
            m_refreshPending = false;
            loadCount(true);
        }
        return;
    }
    const int n = std::max(0, result.count);
    if (n > 0) {
        beginInsertRows({}, 0, n - 1);
        m_count = n;
        m_sections = result.sections;
        endInsertRows();
        Q_EMIT countChanged();
    } else {
        m_sections = result.sections;
    }
    Q_EMIT sectionsChanged();
    m_loading = false;
    Q_EMIT loadingChanged();
    if (m_refreshPending) {
        m_refreshPending = false;
        loadCount(true);
    }
}

void PhotoModel::refresh()
{
    if (!m_library) {
        return;
    }
    if (m_loading || m_refreshRunning) {
        m_refreshPending = true;
        return;
    }
    loadCount(true);
}

void PhotoModel::dropPagesFrom(int row)
{
    for (auto it = m_pages.begin(); it != m_pages.end();) {
        if ((it.key() + 1) * m_pageSize > row) {
            it = m_pages.erase(it);
        } else {
            it->stale = true;
            ++it;
        }
    }
    // Results of loads started before this point describe the old layout.
    ++m_pageGeneration;
    m_inFlight.clear();
    m_wanted.clear();
}

void PhotoModel::applyRefresh(const CountResult &result)
{
    if (result.count < 0) {
        return; // read failed; keep what we show
    }
    const int newCount = result.count;
    const QList<store::MonthSection> &oldS = m_sections;
    const QList<store::MonthSection> &newS = result.sections;

    auto sum = [](const QList<store::MonthSection> &list) {
        int n = 0;
        for (const auto &s : list) {
            n += s.count;
        }
        return n;
    };
    const bool diffBySections = !oldS.isEmpty() && !newS.isEmpty() && sum(oldS) == m_count && sum(newS) == newCount;

    struct Change {
        bool insert;
        int first;
        int last;
    };
    QList<Change> changes;
    int firstChange = -1;
    if (diffBySections) {
        // Both lists are ordered by month key, descending. Rows inserted into a
        // section are reported at the section's end; the page invalidation
        // below makes the row contents right wherever they really went.
        int pos = 0;
        qsizetype i = 0;
        qsizetype j = 0;
        while (i < oldS.size() || j < newS.size()) {
            if (j == newS.size() || (i < oldS.size() && sectionKey(oldS[i]) > sectionKey(newS[j]))) {
                const int oc = oldS[i].count;
                if (oc > 0) {
                    changes.append({false, pos, pos + oc - 1});
                    firstChange = firstChange < 0 ? pos : std::min(firstChange, pos);
                }
                ++i;
            } else if (i == oldS.size() || sectionKey(newS[j]) > sectionKey(oldS[i])) {
                const int nc = newS[j].count;
                if (nc > 0) {
                    changes.append({true, pos, pos + nc - 1});
                    firstChange = firstChange < 0 ? pos : std::min(firstChange, pos);
                }
                pos += nc;
                ++j;
            } else {
                const int oc = oldS[i].count;
                const int nc = newS[j].count;
                if (nc > oc) {
                    changes.append({true, pos + oc, pos + nc - 1});
                } else if (oc > nc) {
                    changes.append({false, pos + nc, pos + oc - 1});
                }
                if (nc != oc) {
                    const int at = pos + std::min(oc, nc);
                    firstChange = firstChange < 0 ? at : std::min(firstChange, at);
                }
                pos += nc;
                ++i;
                ++j;
            }
        }
    } else if (newCount != m_count) {
        if (newCount > m_count) {
            changes.append({true, m_count, newCount - 1});
        } else {
            changes.append({false, newCount, m_count - 1});
        }
        firstChange = 0; // unknown where: everything may have moved
    }

    // Invalidate first, so a view asking for data during the structural
    // signals never gets rows of the old layout at shifted positions.
    if (firstChange >= 0) {
        dropPagesFrom(firstChange);
    } else {
        for (auto &p : m_pages) {
            p.stale = true;
        }
        // Rows have not moved, so in-flight loads stay valid (but may be old).
        ++m_pageGeneration;
        m_inFlight.clear();
        m_wanted.clear();
    }

    const int before = m_count;
    for (const Change &c : std::as_const(changes)) {
        if (c.insert) {
            beginInsertRows({}, c.first, c.last);
            m_count += c.last - c.first + 1;
            endInsertRows();
        } else {
            beginRemoveRows({}, c.first, c.last);
            m_count -= c.last - c.first + 1;
            endRemoveRows();
        }
    }
    if (m_count != newCount) {
        // Should not happen; recover with a reset.
        qCWarning(lcPhotoModel) << "refresh diff mismatch" << m_count << newCount;
        beginResetModel();
        m_count = newCount;
        m_pages.clear();
        endResetModel();
    }
    m_sections = newS;

    bool selectionPruned = false;
    if (result.haveIds && !m_selected.isEmpty()) {
        const qsizetype n = m_selected.size();
        m_selected.intersect(result.ids);
        selectionPruned = m_selected.size() != n;
        if (m_anchorId && !result.ids.contains(m_anchorId)) {
            m_anchorId = 0;
        }
    }

    if (before != m_count) {
        Q_EMIT countChanged();
    }
    Q_EMIT sectionsChanged();
    if (m_count > 0) {
        Q_EMIT dataChanged(index(0), index(m_count - 1));
    }
    if (selectionPruned) {
        selectionDidChange();
    }
    Q_EMIT refreshed();
}

int PhotoModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_count;
}

void PhotoModel::requestPage(int page) const
{
    if (!m_library || m_inFlight.contains(page)) {
        return;
    }
    m_wanted.removeOne(page);
    m_wanted.append(page);
    while (m_wanted.size() > m_maxWanted) {
        m_wanted.removeFirst();
    }
    pump();
}

void PhotoModel::pump() const
{
    while (m_inFlight.size() < m_maxConcurrent && !m_wanted.isEmpty()) {
        const int page = m_wanted.takeLast(); // most recent request first
        if (m_pages.contains(page) && !m_pages.value(page).stale) {
            continue;
        }
        m_inFlight.insert(page);
        const quint64 gen = m_pageGeneration;
        const auto lib = m_library;
        const store::View view = m_view;
        const int size = m_pageSize;
        auto *self = const_cast<PhotoModel *>(this);
        m_pool.start([self, gen, lib, view, page, size]() {
            const QList<store::Asset> assets = lib->page(view, page * size, size);
            QList<Row> rows;
            rows.reserve(assets.size());
            for (const store::Asset &a : assets) {
                Row r;
                r.id = a.id;
                r.durationMs = a.durationMs;
                r.date = a.assetDate;
                r.aspect = (a.width > 0 && a.height > 0) ? float(a.width) / float(a.height) : 1.0f;
                r.kind = quint8(a.mediaKind);
                r.favorite = a.favorite;
                r.screenshot = a.flags.testFlag(store::AssetFlag::Screenshot);
                r.zone = a.zone;
                if (a.local.state == store::DownloadState::Downloaded) {
                    r.localPath = a.local.path;
                }
                if (const store::Resource *thumb = a.displayResource(store::ResourceKind::Thumbnail)) {
                    r.thumbTag = quint32(qHash(thumb->checksum)) ^ quint32(thumb->kind);
                }
                rows.append(r);
            }
            QMetaObject::invokeMethod(
                self,
                [self, gen, page, rows]() {
                    self->onPageLoaded(gen, page, rows);
                },
                Qt::QueuedConnection);
        });
    }
}

void PhotoModel::onPageLoaded(quint64 pageGeneration, int page, const QList<Row> &rows)
{
    if (pageGeneration != m_pageGeneration) {
        pump();
        return;
    }
    m_inFlight.remove(page);
    Page &p = m_pages[page];
    p.rows = rows;
    if (!m_localOverrides.isEmpty()) {
        // Rows that already carry the news no longer need the override (a
        // load that started earlier may not, so compare).
        for (const Row &r : rows) {
            const auto o = m_localOverrides.constFind(r.id);
            if (o != m_localOverrides.cend() && *o == r.localPath) {
                m_localOverrides.erase(o);
            }
        }
    }
    if (!m_favoriteOverrides.isEmpty()) {
        for (const Row &r : rows) {
            const auto o = m_favoriteOverrides.constFind(r.id);
            if (o != m_favoriteOverrides.cend() && *o == r.favorite) {
                m_favoriteOverrides.erase(o);
            }
        }
    }
    p.stale = false;
    p.lastUse = ++m_useCounter;
    evict();
    const int first = page * m_pageSize;
    const int last = std::min(m_count, first + m_pageSize) - 1;
    if (first <= last) {
        Q_EMIT dataChanged(index(first), index(last));
    }
    pump();
    Q_EMIT pageLoaded(page);
}

void PhotoModel::invalidateThumbnails(const QList<qint64> &assetIds)
{
    if (assetIds.isEmpty()) {
        return;
    }
    QSet<qint64> ids;
    for (const qint64 id : assetIds) {
        ++m_thumbRevisions[id];
        ids.insert(id);
    }
    for (auto it = m_pages.cbegin(); it != m_pages.cend(); ++it) {
        const int first = it.key() * m_pageSize;
        for (int i = 0; i < it->rows.size(); ++i) {
            if (ids.contains(it->rows.at(i).id) && first + i < m_count) {
                const QModelIndex idx = index(first + i);
                Q_EMIT dataChanged(idx, idx, {ThumbnailRole});
            }
        }
    }
}

void PhotoModel::notifyAsset(qint64 assetId, const QList<int> &roles)
{
    for (auto it = m_pages.cbegin(); it != m_pages.cend(); ++it) {
        const int first = it.key() * m_pageSize;
        for (int i = 0; i < it->rows.size(); ++i) {
            if (it->rows.at(i).id == assetId && first + i < m_count) {
                const QModelIndex idx = index(first + i);
                Q_EMIT dataChanged(idx, idx, roles);
            }
        }
    }
}

void PhotoModel::setLocalFile(qint64 assetId, const QString &path)
{
    m_localOverrides.insert(assetId, path);
    notifyAsset(assetId, {DownloadedRole, LocalPathRole});
}

void PhotoModel::setFavorite(qint64 assetId, bool favorite)
{
    m_favoriteOverrides.insert(assetId, favorite);
    notifyAsset(assetId, {FavoriteRole});
}

bool PhotoModel::favoriteOf(const Row &r) const
{
    const auto o = m_favoriteOverrides.constFind(r.id);
    return o != m_favoriteOverrides.cend() ? *o : r.favorite;
}

QString PhotoModel::zoneAt(int row) const
{
    const Row *r = rowAt(row);
    return r ? r->zone : QString();
}

bool PhotoModel::isFavoriteAt(int row) const
{
    const Row *r = rowAt(row);
    return r ? favoriteOf(*r) : false;
}

QSet<QString> PhotoModel::selectedZones() const
{
    QSet<QString> zones;
    if (m_selected.isEmpty()) {
        return zones;
    }
    for (auto it = m_pages.cbegin(); it != m_pages.cend(); ++it) {
        for (const Row &r : it->rows) {
            if (m_selected.contains(r.id)) {
                zones.insert(r.zone);
            }
        }
    }
    return zones;
}

bool PhotoModel::selectionAllFavorite() const
{
    bool any = false;
    for (auto it = m_pages.cbegin(); it != m_pages.cend(); ++it) {
        for (const Row &r : it->rows) {
            if (m_selected.contains(r.id)) {
                if (!favoriteOf(r)) {
                    return false;
                }
                any = true;
            }
        }
    }
    return any;
}

void PhotoModel::evict() const
{
    while (m_pages.size() > m_maxPages) {
        auto oldest = m_pages.begin();
        for (auto it = m_pages.begin(); it != m_pages.end(); ++it) {
            if (it->lastUse < oldest->lastUse) {
                oldest = it;
            }
        }
        m_pages.erase(oldest);
    }
}

const PhotoModel::Row *PhotoModel::rowAt(int row) const
{
    if (row < 0 || row >= m_count) {
        return nullptr;
    }
    const int page = row / m_pageSize;
    auto it = m_pages.find(page);
    if (it == m_pages.end()) {
        requestPage(page);
        return nullptr;
    }
    it->lastUse = ++m_useCounter;
    if (it->stale) {
        requestPage(page);
    }
    const int offset = row - page * m_pageSize;
    if (offset >= it->rows.size()) {
        return nullptr;
    }
    return &it->rows.at(offset);
}

QVariant PhotoModel::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const Row *r = rowAt(index.row());
    switch (role) {
    case LoadedRole:
        return r != nullptr;
    case AssetIdRole:
        return r ? r->id : qint64(0);
    case MediaKindRole:
        return r ? int(r->kind) : 0;
    case FavoriteRole:
        return r ? favoriteOf(*r) : false;
    case ZoneRole:
        return r ? r->zone : QString();
    case DurationRole:
        return r ? r->durationMs : qint64(0);
    case DurationTextRole:
        return (r && r->kind == quint8(store::MediaKind::Video)) ? formatDuration(r->durationMs) : QString();
    case DateRole:
        return r ? r->date : QDateTime();
    case AspectRatioRole:
        return r ? double(r->aspect) : 1.0;
    case ThumbnailRole:
        return r ? u"image://nimbus/%1/%2/%3-%4"_s.arg(r->id)
                       .arg(int(store::ResourceKind::Thumbnail))
                       .arg(r->thumbTag, 0, 36)
                       .arg(m_thumbRevisions.value(r->id), 0, 36)
                 : QString();
    case SelectedRole:
        return r ? m_selected.contains(r->id) : false;
    case ScreenshotRole:
        return r ? r->screenshot : false;
    case DownloadedRole:
    case LocalPathRole: {
        QString path;
        if (r) {
            const auto o = m_localOverrides.constFind(r->id);
            path = o != m_localOverrides.cend() ? *o : r->localPath;
        }
        return role == DownloadedRole ? QVariant(!path.isEmpty()) : QVariant(path);
    }
    case Qt::DisplayRole:
        return r ? QLocale().toString(r->date.toLocalTime(), QLocale::LongFormat) : QString();
    default:
        return {};
    }
}

QHash<int, QByteArray> PhotoModel::roleNames() const
{
    return {
        {Qt::DisplayRole, "display"},
        {AssetIdRole, "assetId"},
        {MediaKindRole, "mediaKind"},
        {FavoriteRole, "favorite"},
        {DurationRole, "duration"},
        {DurationTextRole, "durationText"},
        {DateRole, "date"},
        {AspectRatioRole, "aspectRatio"},
        {ThumbnailRole, "thumbnail"},
        {LoadedRole, "loaded"},
        {SelectedRole, "selected"},
        {ScreenshotRole, "screenshot"},
        {DownloadedRole, "downloaded"},
        {LocalPathRole, "localPath"},
        {ZoneRole, "zone"},
    };
}

int PhotoModel::count() const
{
    return m_count;
}

bool PhotoModel::isLoading() const
{
    return m_loading;
}

QList<store::MonthSection> PhotoModel::sections() const
{
    return m_sections;
}

QVariantList PhotoModel::sectionsVariant() const
{
    QVariantList list;
    list.reserve(m_sections.size());
    for (const auto &s : m_sections) {
        list.append(QVariantMap{{u"year"_s, s.year}, {u"month"_s, s.month}, {u"count"_s, s.count}, {u"firstIndex"_s, s.firstIndex}});
    }
    return list;
}

qint64 PhotoModel::assetIdAt(int row) const
{
    const Row *r = rowAt(row);
    return r ? r->id : 0;
}

QString PhotoModel::localPathAt(int row) const
{
    if (row < 0 || row >= m_count) {
        return {};
    }
    return data(index(row), LocalPathRole).toString();
}

void PhotoModel::locate(qint64 assetId)
{
    if (!m_library) {
        Q_EMIT indexFound(assetId, -1);
        return;
    }
    const auto lib = m_library;
    const store::View view = m_view;
    const quint64 gen = m_viewGeneration;
    m_pool.start([this, lib, view, gen, assetId]() {
        const int row = lib->indexOf(view, assetId);
        QMetaObject::invokeMethod(
            this,
            [this, gen, assetId, row]() {
                if (gen == m_viewGeneration) {
                    Q_EMIT indexFound(assetId, row);
                }
            },
            Qt::QueuedConnection);
    });
}

// ---- selection ---------------------------------------------------------------

int PhotoModel::selectedCount() const
{
    return int(m_selected.size());
}

QList<qint64> PhotoModel::selectedIds() const
{
    return QList<qint64>(m_selected.cbegin(), m_selected.cend());
}

bool PhotoModel::isSelected(int row) const
{
    const Row *r = rowAt(row);
    return r && m_selected.contains(r->id);
}

void PhotoModel::selectionDidChange()
{
    // Before the signal: QML bindings re-read the revision while it is emitted.
    ++m_selectionRevision;
    Q_EMIT selectionChanged();
}

void PhotoModel::notifySelectionAll()
{
    if (m_count > 0) {
        Q_EMIT dataChanged(index(0), index(m_count - 1), {SelectedRole});
    }
    selectionDidChange();
}

void PhotoModel::select(int row, int modifiers)
{
    const auto mods = Qt::KeyboardModifiers::fromInt(modifiers);
    const Row *r = rowAt(row);
    if (!r) {
        return;
    }
    const qint64 id = r->id;
    if (mods.testFlag(Qt::ShiftModifier) && m_anchorId != 0) {
        // Find the anchor's current row (it may have moved), then select the range.
        const auto lib = m_library;
        const store::View view = m_view;
        const quint64 gen = m_viewGeneration;
        const qint64 anchor = m_anchorId;
        const bool add = mods.testFlag(Qt::ControlModifier);
        m_pool.start([this, lib, view, gen, anchor, row, add]() {
            const int from = lib->indexOf(view, anchor);
            QMetaObject::invokeMethod(
                this,
                [this, gen, from, row, add]() {
                    if (gen == m_viewGeneration && from >= 0) {
                        selectRows(from, row, add, false);
                    }
                },
                Qt::QueuedConnection);
        });
        return;
    }
    if (mods.testFlag(Qt::ControlModifier)) {
        toggleSelected(row);
        return;
    }
    const bool wasOnlyThis = m_selected.size() == 1 && m_selected.contains(id);
    m_anchorId = id;
    if (wasOnlyThis) {
        return;
    }
    const bool many = m_selected.size() > 1;
    const QSet<qint64> previous = m_selected;
    m_selected.clear();
    m_selected.insert(id);
    if (many) {
        notifySelectionAll();
    } else {
        // At most one other row changed: find it among the loaded pages.
        for (auto it = m_pages.cbegin(); it != m_pages.cend(); ++it) {
            for (qsizetype i = 0; i < it->rows.size(); ++i) {
                if (previous.contains(it->rows.at(i).id)) {
                    const int other = it.key() * m_pageSize + int(i);
                    if (other < m_count) {
                        Q_EMIT dataChanged(index(other), index(other), {SelectedRole});
                    }
                }
            }
        }
        Q_EMIT dataChanged(index(row), index(row), {SelectedRole});
        selectionDidChange();
    }
}

void PhotoModel::toggleSelected(int row)
{
    const Row *r = rowAt(row);
    if (!r) {
        return;
    }
    const qint64 id = r->id;
    if (!m_selected.remove(id)) {
        m_selected.insert(id);
    }
    m_anchorId = id;
    Q_EMIT dataChanged(index(row), index(row), {SelectedRole});
    selectionDidChange();
}

void PhotoModel::selectRange(int from, int to, bool add)
{
    selectRows(from, to, add, true);
}

void PhotoModel::selectRows(int from, int to, bool add, bool moveAnchor)
{
    if (!m_library || m_count == 0) {
        return;
    }
    const int a = std::clamp(std::min(from, to), 0, m_count - 1);
    const int b = std::clamp(std::max(from, to), 0, m_count - 1);
    const auto lib = m_library;
    const store::View view = m_view;
    const quint64 gen = m_viewGeneration;
    m_pool.start([this, lib, view, gen, a, b, add, moveAnchor]() {
        const QList<qint64> ids = lib->pageIds(view, a, b - a + 1);
        QMetaObject::invokeMethod(
            this,
            [this, gen, ids, add, moveAnchor]() {
                if (gen != m_viewGeneration) {
                    return;
                }
                if (!add) {
                    m_selected.clear();
                }
                for (qint64 id : ids) {
                    m_selected.insert(id);
                }
                if (!ids.isEmpty() && moveAnchor) {
                    m_anchorId = ids.constFirst();
                }
                notifySelectionAll();
            },
            Qt::QueuedConnection);
    });
}

void PhotoModel::selectAll()
{
    selectRange(0, m_count - 1, false);
}

void PhotoModel::clearSelection()
{
    if (m_selected.isEmpty()) {
        return;
    }
    m_selected.clear();
    notifySelectionAll();
}

// ---- tuning ----------------------------------------------------------------

void PhotoModel::setPageSize(int rows)
{
    m_pageSize = std::max(1, rows);
    setView(m_view);
}

int PhotoModel::pageSize() const
{
    return m_pageSize;
}

void PhotoModel::setMaxPages(int pages)
{
    m_maxPages = std::max(1, pages);
    evict();
}

int PhotoModel::loadedPageCount() const
{
    return int(m_pages.size());
}

bool PhotoModel::isPageLoaded(int page) const
{
    return m_pages.contains(page) && !m_pages.value(page).stale;
}
