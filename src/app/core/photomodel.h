// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QAbstractListModel>
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QSet>
#include <QThreadPool>

#include <memory>

namespace store
{
class Library;
}

/**
 * The assets of one store::View as a flat list model, for a virtualised grid.
 *
 * Only count and month sections are known up front. Rows are read in pages
 * of pageSize() on a private thread pool (never on the GUI thread) and kept
 * in a bounded LRU; a row whose page is not loaded yet is a placeholder
 * (LoadedRole false, AssetIdRole 0) until the page arrives and dataChanged()
 * is emitted. Pages requested while scrolling fast are dropped when they are
 * no longer among the most recent requests.
 *
 * refresh() re-reads count and sections and turns the difference into
 * per-section row insertions/removals (so views keep their position), then
 * invalidates the loaded pages.
 *
 * Selection is kept as asset ids, so it survives refreshes.
 */
class PhotoModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool loading READ isLoading NOTIFY loadingChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)
    /// Changes with every selection change (for bindings that depend on which items are selected).
    Q_PROPERTY(int selectionRevision READ selectionRevision NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList sections READ sectionsVariant NOTIFY sectionsChanged)
public:
    enum Role {
        AssetIdRole = Qt::UserRole + 1,
        MediaKindRole, ///< store::MediaKind as int
        FavoriteRole,
        DurationRole, ///< milliseconds
        DurationTextRole, ///< "1:23", empty for stills
        DateRole, ///< capture date (QDateTime, UTC)
        AspectRatioRole, ///< width / height, 1 when unknown
        ThumbnailRole, ///< image provider URL, empty for placeholders; changes when the shown rendition does
        LoadedRole,
        SelectedRole,
        ScreenshotRole,
        DownloadedRole, ///< the original is downloaded (as the library last knew)
        LocalPathRole, ///< the downloaded original's path, empty if none
        ZoneRole, ///< the asset's zone name (PrimarySync, a Shared Library zone, ...)
    };
    Q_ENUM(Role)

    explicit PhotoModel(QObject *parent = nullptr);
    ~PhotoModel() override;

    void setLibrary(const std::shared_ptr<store::Library> &library);
    std::shared_ptr<store::Library> library() const;

    /// Switch to another view: resets the model, clears the selection, loads count and sections.
    void setView(const store::View &view);
    store::View view() const;

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const;
    bool isLoading() const;
    QList<store::MonthSection> sections() const;
    QVariantList sectionsVariant() const;

    /// Asset id of a row, 0 while its page is not loaded.
    Q_INVOKABLE qint64 assetIdAt(int row) const;
    /// The downloaded original of a row's asset, empty if none (or not loaded).
    Q_INVOKABLE QString localPathAt(int row) const;
    /// Asynchronously find the row of an asset; emits indexFound(assetId, row) (-1 if absent).
    Q_INVOKABLE void locate(qint64 assetId);

    /// Give these assets new thumbnail URLs (so QML, which caches images by
    /// URL, asks again) and notify loaded rows. See ThumbnailBroker::retryFailed().
    void invalidateThumbnails(const QList<qint64> &assetIds);
    /// The original of an asset was downloaded (path) or is gone (empty):
    /// shown at once, before the next page load reads it from the library.
    void setLocalFile(qint64 assetId, const QString &path);
    /// The server confirmed a favorite change: shown at once, before the
    /// next page load reads it from the library.
    void setFavorite(qint64 assetId, bool favorite);
    /// Zone of a row's asset, empty while its page is not loaded.
    Q_INVOKABLE QString zoneAt(int row) const;
    /// Favorite flag of a row's asset (false while not loaded).
    Q_INVOKABLE bool isFavoriteAt(int row) const;

    // Selection -------------------------------------------------------------
    int selectedCount() const;
    int selectionRevision() const
    {
        return m_selectionRevision;
    }
    QList<qint64> selectedIds() const;
    /// Zones of the selected assets whose rows are loaded (cheap: loaded pages only).
    QSet<QString> selectedZones() const;
    /// Whether every selected asset with a loaded row is a favorite (false with none).
    bool selectionAllFavorite() const;
    Q_INVOKABLE bool isSelected(int row) const;
    /// Click semantics: plain = select only this row; Ctrl = toggle; Shift = range from the anchor.
    Q_INVOKABLE void select(int row, int modifiers = 0);
    Q_INVOKABLE void toggleSelected(int row);
    /// Select rows [min(from,to), max(from,to)] (asynchronous for unloaded rows). add = keep the current selection.
    Q_INVOKABLE void selectRange(int from, int to, bool add = false);
    Q_INVOKABLE void selectAll();
    Q_INVOKABLE void clearSelection();

    // Tuning (tests) ----------------------------------------------------------
    void setPageSize(int rows);
    int pageSize() const;
    void setMaxPages(int pages);
    int loadedPageCount() const;
    bool isPageLoaded(int page) const;

public Q_SLOTS:
    /// Re-read count and sections (e.g. after a sync batch) and update in place.
    void refresh();

Q_SIGNALS:
    void countChanged();
    void loadingChanged();
    void sectionsChanged();
    void selectionChanged();
    void viewChanged();
    /// A page of rows arrived (for tests and diagnostics).
    void pageLoaded(int page);
    /// A refresh() finished applying.
    void refreshed();
    void indexFound(qint64 assetId, int row);

private:
    struct Row {
        qint64 id = 0;
        qint64 durationMs = 0;
        QDateTime date;
        float aspect = 1.0f;
        quint32 thumbTag = 0; ///< hash of the shown thumbnail's checksum (edits change it)
        quint8 kind = 0;
        bool favorite = false;
        bool screenshot = false;
        QString localPath; ///< downloaded original, empty when not downloaded
        QString zone;
    };
    struct Page {
        QList<Row> rows;
        quint64 lastUse = 0;
        bool stale = false;
    };
    struct CountResult {
        int count = -1;
        QList<store::MonthSection> sections;
        bool haveIds = false;
        QSet<qint64> ids; ///< all ids of the view, only when the selection needed pruning
    };

    void loadCount(bool refresh);
    void onCountLoaded(quint64 viewGeneration, const CountResult &result, bool refresh);
    void applyRefresh(const CountResult &result);
    void requestPage(int page) const;
    void pump() const;
    void onPageLoaded(quint64 pageGeneration, int page, const QList<Row> &rows);
    void evict() const;
    void dropPagesFrom(int row);
    void notifySelectionAll();
    void selectRows(int from, int to, bool add, bool moveAnchor);
    const Row *rowAt(int row) const;
    bool favoriteOf(const Row &r) const;
    void notifyAsset(qint64 assetId, const QList<int> &roles);

    std::shared_ptr<store::Library> m_library;
    store::View m_view;
    int m_count = 0;
    bool m_loading = false;
    QList<store::MonthSection> m_sections;

    int m_pageSize = 200;
    int m_maxPages = 48;
    int m_maxWanted = 8;
    int m_maxConcurrent = 2;

    mutable QHash<int, Page> m_pages;
    mutable QSet<int> m_inFlight;
    mutable QList<int> m_wanted;
    mutable quint64 m_useCounter = 0;
    quint64 m_viewGeneration = 0;
    mutable quint64 m_pageGeneration = 0;
    bool m_refreshRunning = false;
    bool m_refreshPending = false;

    QHash<qint64, quint32> m_thumbRevisions;
    QHash<qint64, QString> m_localOverrides; ///< setLocalFile() until a page load has the news
    QHash<qint64, bool> m_favoriteOverrides; ///< setFavorite() until a page load has the news
    QSet<qint64> m_selected;
    int m_selectionRevision = 0;
    void selectionDidChange();
    qint64 m_anchorId = 0;

    mutable QThreadPool m_pool;
};
