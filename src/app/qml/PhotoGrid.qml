// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// The virtualised photo grid: a ListView over GridRowsModel, one delegate per
// row (a month header or a row of square cells).
FocusScope {
    id: grid

    required property GridRowsModel rows
    required property PhotoModel photos
    /// Where album dialogs open (Main's).
    property AlbumDialogs albumDialogs: null
    /// Re-evaluates per-cell write state (busy flags, permission).
    readonly property int writeRevision: App.writes.busyRevision + (App.writes.enabled ? 1 : 0)
    /// The album being shown, 0 for other views (uploads dropped here go into it).
    readonly property var currentAlbumId: App.currentView.startsWith("album:") ? Number(App.currentView.substring(6)) : 0
    /// Uploads go into the album shown when it takes photos (not a shared album).
    readonly property var uploadAlbumId: currentAlbumId > 0 && writeRevision >= 0 && App.writes.reasonForAlbum(WriteController.AddToAlbum, currentAlbumId) === "" ? currentAlbumId : 0

    property bool scrollTest: false
    property bool scrollRunning: false
    property real scrollSpeed: 3000
    /// Source index of the keyboard focus cell.
    property int currentIndex: -1
    property int zoomLevel: 2

    readonly property list<int> zoomSizes: [72, 104, 144, 192, 256, 336]
    readonly property bool canZoomIn: zoomLevel < zoomSizes.length - 1
    readonly property bool canZoomOut: zoomLevel > 0
    readonly property real targetCellSize: zoomSizes[zoomLevel] * Kirigami.Units.gridUnit / 18
    readonly property int columns: Math.max(1, Math.floor(gridList.width / targetCellSize))
    readonly property real cellSize: gridList.width > 0 ? Math.floor(gridList.width / columns) : targetCellSize
    // Decoded thumbnail size, in steps so resizing the window does not reload everything.
    readonly property int decodeSize: Math.ceil(cellSize * Screen.devicePixelRatio / 64) * 64
    readonly property real headerHeight: Kirigami.Units.gridUnit * 2.5

    property int pendingAnchor: -1
    property real wheelAccumulator: 0
    /// Drag-select: the cell the drag started on, and whether it adds to the selection.
    property int dragAnchor: -1
    property bool dragAdds: false
    property real dragSceneY: 0

    /// A cell was opened (double click, Enter or the context menu).
    signal activated(var assetId, int index)
    /// The user wants to turn on changes in the settings.
    signal settingsRequested()

    /// Toggle the favorite of a cell, or of the selection when the cell is part of a multiple selection.
    function toggleFavorite(index: int, cellOnly: bool): void {
        const id = photos.assetIdAt(index);
        if (id <= 0) {
            return;
        }
        if (!cellOnly && photos.isSelected(index) && photos.selectedCount > 1) {
            App.writes.setFavoriteForSelection(!App.writes.selectionAllFavorite());
        } else if (!App.writes.isAssetBusy(id)) {
            App.writes.setFavorite(id, !photos.isFavoriteAt(index));
        }
    }

    function indexAtScene(sceneX: real, sceneY: real): int {
        const p = gridList.mapFromItem(null, sceneX, sceneY);
        const y = Math.max(0, Math.min(gridList.height - 1, p.y));
        const row = gridList.indexAt(1, gridList.contentY + y);
        if (row < 0) {
            return -1;
        }
        let column = Math.floor(Math.max(0, Math.min(gridList.width - 1, p.x)) / cellSize);
        if (Application.layoutDirection === Qt.RightToLeft) {
            column = columns - 1 - column;
        }
        return rows.indexAt(row, Math.min(columns - 1, column));
    }

    function dragTo(fromIndex: int, sceneX: real, sceneY: real, modifiers: int): void {
        if (dragAnchor < 0) {
            dragAnchor = fromIndex;
            dragAdds = (modifiers & Qt.ControlModifier) !== 0;
            currentIndex = fromIndex;
        }
        dragSceneY = sceneY;
        const index = indexAtScene(sceneX, sceneY);
        if (index >= 0) {
            currentIndex = index;
            photos.selectRange(dragAnchor, index, dragAdds);
        }
        const p = gridList.mapFromItem(null, sceneX, sceneY);
        autoScroll.direction = p.y < cellSize / 2 ? -1 : (p.y > gridList.height - cellSize / 2 ? 1 : 0);
    }

    function endDrag(): void {
        dragAnchor = -1;
        autoScroll.direction = 0;
        grid.forceActiveFocus();
    }

    function openContextMenu(index: int): void {
        const id = photos.assetIdAt(index);
        if (id <= 0) {
            return;
        }
        // A right click outside the selection selects the clicked item only.
        if (!photos.isSelected(index)) {
            photos.select(index, 0);
        }
        currentIndex = index;
        contextMenu.index = index;
        contextMenu.assetId = id;
        contextMenu.selected = photos.isSelected(index);
        contextMenu.localPath = photos.localPathAt(index);
        contextMenu.zone = photos.zoneAt(index);
        contextMenu.favorite = photos.isFavoriteAt(index);
        contextMenu.popup();
    }

    function zoomIn(): void {
        if (canZoomIn) {
            zoomLevel += 1;
        }
    }

    function zoomOut(): void {
        if (canZoomOut) {
            zoomLevel -= 1;
        }
    }

    function firstVisibleIndex(): int {
        const row = gridList.indexAt(1, gridList.contentY + headerHeight);
        return row >= 0 ? rows.indexForRow(row) : -1;
    }

    function isIndexVisible(index: int): bool {
        const row = rows.rowForIndex(index);
        const item = gridList.itemAtIndex(row);
        return item !== null && item.y + item.height > gridList.contentY && item.y < gridList.contentY + gridList.height;
    }

    function ensureVisible(index: int): void {
        const row = rows.rowForIndex(index);
        if (row >= 0) {
            gridList.positionViewAtIndex(row, ListView.Contain);
        }
    }

    function restoreAnchor(): void {
        if (pendingAnchor >= 0) {
            let row = rows.rowForIndex(pendingAnchor);
            // Show the month header too when the anchor starts its section.
            if (row > 0 && rows.indexForRow(row - 1) === rows.indexForRow(row)) {
                row -= 1;
            }
            if (row >= 0) {
                gridList.positionViewAtIndex(row, pendingAnchor === currentIndex ? ListView.Contain : ListView.Beginning);
            }
        }
        pendingAnchor = -1;
    }

    function cellClicked(index: int, modifiers: int): void {
        currentIndex = index;
        photos.select(index, modifiers);
        grid.forceActiveFocus();
    }

    function moveTo(index: int, modifiers: int): void {
        const n = photos.count;
        if (n === 0) {
            return;
        }
        index = Math.max(0, Math.min(n - 1, index));
        currentIndex = index;
        if (modifiers & Qt.ShiftModifier) {
            photos.select(index, Qt.ShiftModifier);
        } else if (!(modifiers & Qt.ControlModifier)) {
            photos.select(index, 0);
        }
        ensureVisible(index);
    }

    onColumnsChanged: {
        if (rows.columns !== columns) {
            const atTop = gridList.contentY <= gridList.originY;
            pendingAnchor = (currentIndex >= 0 && isIndexVisible(currentIndex)) ? currentIndex : (atTop ? -1 : firstVisibleIndex());
            rows.columns = columns;
            Qt.callLater(restoreAnchor);
        }
    }

    Component.onCompleted: rows.columns = columns

    // A reset (another album, a column change) while the ListView waits for an
    // asynchronously created buffer row made it cancel that row by its old index
    // against the new, smaller row count: "DelegateModel::cancel: index out
    // range" on stderr. Detaching the model before the reset cancels the
    // request while the index is still valid; the rows are rebuilt either way.
    Connections {
        target: grid.rows
        function onModelAboutToBeReset(): void {
            gridList.model = null;
        }
        function onModelReset(): void {
            gridList.model = grid.rows;
        }
    }

    Connections {
        target: grid.photos
        function onViewChanged(): void {
            grid.currentIndex = -1;
            gridList.positionViewAtBeginning();
        }
    }

    Keys.onPressed: event => {
        const n = grid.photos.count;
        const cur = grid.currentIndex < 0 ? grid.firstVisibleIndex() : grid.currentIndex;
        const ctrl = event.modifiers & Qt.ControlModifier;
        switch (event.key) {
        case Qt.Key_Left:
            grid.moveTo(grid.currentIndex < 0 ? cur : cur - (Application.layoutDirection === Qt.RightToLeft ? -1 : 1), event.modifiers);
            break;
        case Qt.Key_Right:
            grid.moveTo(grid.currentIndex < 0 ? cur : cur + (Application.layoutDirection === Qt.RightToLeft ? -1 : 1), event.modifiers);
            break;
        case Qt.Key_Up:
            grid.moveTo(grid.currentIndex < 0 ? cur : grid.rows.indexAbove(cur), event.modifiers);
            break;
        case Qt.Key_Down:
            grid.moveTo(grid.currentIndex < 0 ? cur : grid.rows.indexBelow(cur), event.modifiers);
            break;
        case Qt.Key_PageUp:
        case Qt.Key_PageDown: {
            let target = cur;
            const steps = Math.max(1, Math.floor(gridList.height / grid.cellSize) - 1);
            for (let i = 0; i < steps; ++i) {
                target = event.key === Qt.Key_PageUp ? grid.rows.indexAbove(target) : grid.rows.indexBelow(target);
            }
            grid.moveTo(target, event.modifiers);
            break;
        }
        case Qt.Key_Home:
            grid.moveTo(0, event.modifiers);
            break;
        case Qt.Key_End:
            grid.moveTo(n - 1, event.modifiers);
            break;
        case Qt.Key_Space:
            if (grid.currentIndex >= 0) {
                grid.photos.toggleSelected(grid.currentIndex);
            }
            break;
        case Qt.Key_Return:
        case Qt.Key_Enter:
            if (grid.currentIndex >= 0 && grid.photos.assetIdAt(grid.currentIndex) > 0) {
                grid.activated(grid.photos.assetIdAt(grid.currentIndex), grid.currentIndex);
            }
            break;
        case Qt.Key_Menu:
            if (grid.currentIndex >= 0) {
                grid.openContextMenu(grid.currentIndex);
            }
            break;
        case Qt.Key_F10:
            if (!(event.modifiers & Qt.ShiftModifier) || grid.currentIndex < 0) {
                event.accepted = false;
                return;
            }
            grid.openContextMenu(grid.currentIndex);
            break;
        case Qt.Key_Period:
            if (event.modifiers !== Qt.NoModifier || grid.currentIndex < 0) {
                event.accepted = false;
                return;
            }
            grid.toggleFavorite(grid.currentIndex, false);
            break;
        case Qt.Key_Escape:
            if (grid.photos.selectedCount === 0) {
                event.accepted = false;
                return;
            }
            grid.photos.clearSelection();
            break;
        case Qt.Key_A:
            if (!ctrl) {
                event.accepted = false;
                return;
            }
            grid.photos.selectAll();
            break;
        case Qt.Key_Plus:
        case Qt.Key_Equal:
            grid.zoomIn();
            break;
        case Qt.Key_Minus:
            grid.zoomOut();
            break;
        default:
            event.accepted = false;
            return;
        }
        event.accepted = true;
    }

    QQC2.ScrollView {
        id: scrollView

        anchors.fill: parent
        QQC2.ScrollBar.horizontal.policy: QQC2.ScrollBar.AlwaysOff

        ListView {
            id: gridList

            model: grid.rows
            reuseItems: true
            cacheBuffer: Math.round(grid.cellSize * 3)
            boundsBehavior: Flickable.StopAtBounds
            keyNavigationEnabled: false
            activeFocusOnTab: false
            Accessible.role: Accessible.List

            delegate: Item {
                id: rowItem

                required property int index
                required property bool isHeader
                required property string title
                required property int cellCount
                required property var cells

                width: gridList.width
                height: isHeader ? grid.headerHeight : grid.cellSize

                Kirigami.Heading {
                    visible: rowItem.isHeader
                    anchors {
                        left: parent.left
                        right: parent.right
                        bottom: parent.bottom
                        leftMargin: Kirigami.Units.largeSpacing
                        rightMargin: Kirigami.Units.largeSpacing
                        bottomMargin: Kirigami.Units.smallSpacing
                    }
                    level: 3
                    elide: Text.ElideRight
                    text: rowItem.title
                    Accessible.role: Accessible.Heading
                }

                Row {
                    visible: !rowItem.isHeader
                    LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft

                    Repeater {
                        model: rowItem.isHeader ? 0 : grid.columns

                        PhotoCell {
                            required property int index

                            width: grid.cellSize
                            height: grid.cellSize
                            visible: index < rowItem.cellCount
                            info: index < rowItem.cellCount ? rowItem.cells[index] : null
                            decodeSize: grid.decodeSize
                            showFocus: grid.activeFocus && grid.currentIndex >= 0 && cellIndex === grid.currentIndex
                            canFavorite: App.writes.allowed
                            favoriteReason: info && grid.writeRevision >= 0 ? App.writes.reasonForZone(WriteController.Favorite, info.zone) : ""
                            busy: info ? grid.writeRevision >= 0 && App.writes.isAssetBusy(info.assetId) : false
                            onFavoriteToggled: cell => grid.toggleFavorite(cell, true)
                            onClicked: (cell, modifiers) => grid.cellClicked(cell, modifiers)
                            onDoubleClicked: cell => {
                                const id = grid.photos.assetIdAt(cell);
                                if (id > 0) {
                                    grid.activated(id, cell);
                                }
                            }
                            onContextMenuRequested: cell => grid.openContextMenu(cell)
                            onDragMoved: (cell, sceneX, sceneY, modifiers) => grid.dragTo(cell, sceneX, sceneY, modifiers)
                            onDragFinished: grid.endDrag()
                        }
                    }
                }
            }

            WheelHandler {
                acceptedModifiers: Qt.ControlModifier
                onWheel: event => {
                    grid.wheelAccumulator += event.angleDelta.y;
                    while (grid.wheelAccumulator >= 120) {
                        grid.wheelAccumulator -= 120;
                        grid.zoomIn();
                    }
                    while (grid.wheelAccumulator <= -120) {
                        grid.wheelAccumulator += 120;
                        grid.zoomOut();
                    }
                    event.accepted = true;
                }
            }
        }
    }

    PhotoContextMenu {
        id: contextMenu

        dialogs: grid.albumDialogs
        onOpenRequested: (assetId, index) => grid.activated(assetId, index)
        onSettingsRequested: grid.settingsRequested()
    }

    // Files dropped from a file manager are uploaded (into the album shown).
    DropArea {
        id: dropArea

        readonly property string reason: App.writes.uploadReason

        anchors.fill: parent
        keys: ["text/uri-list"]
        onEntered: drag => {
            drag.accepted = drag.hasUrls;
        }
        onDropped: drop => {
            if (!drop.hasUrls) {
                return;
            }
            if (reason !== "") {
                App.writes.upload(drop.urls, 0); // refused: says why
                return;
            }
            App.writes.upload(drop.urls, grid.uploadAlbumId);
            drop.acceptProposedAction();
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: dropArea.containsDrag
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.85)
        border.width: 2
        border.color: dropArea.reason === "" ? Kirigami.Theme.highlightColor : Kirigami.Theme.negativeTextColor

        Kirigami.PlaceholderMessage {
            anchors.centerIn: parent
            width: parent.width - Kirigami.Units.gridUnit * 4
            icon.name: dropArea.reason === "" ? "cloud-upload" : "dialog-cancel"
            text: dropArea.reason !== "" ? KI18n.i18nc("@info:placeholder", "These files cannot be uploaded")
                  : (grid.uploadAlbumId > 0 ? KI18n.i18nc("@info:placeholder %1 album", "Drop to upload to iCloud and add to “%1”", App.currentTitle)
                                             : KI18n.i18nc("@info:placeholder", "Drop to upload to your iCloud library"))
            explanation: dropArea.reason
        }
    }

    // Scrolls while a drag-select is held near the top or bottom edge.
    Timer {
        id: autoScroll

        property int direction: 0

        interval: 16
        repeat: true
        running: direction !== 0 && grid.dragAnchor >= 0
        onTriggered: {
            const maxY = gridList.contentHeight - gridList.height + gridList.originY;
            gridList.contentY = Math.max(gridList.originY, Math.min(maxY, gridList.contentY + direction * grid.cellSize / 8));
            const index = grid.indexAtScene(gridList.mapToItem(null, gridList.width / 2, 0).x, grid.dragSceneY);
            if (index >= 0) {
                grid.currentIndex = index;
                grid.photos.selectRange(grid.dragAnchor, index, grid.dragAdds);
            }
        }
    }

    DateScrubber {
        anchors {
            top: parent.top
            bottom: parent.bottom
            right: parent.right
            rightMargin: scrollView.QQC2.ScrollBar.vertical.width
        }
        list: gridList
        rows: grid.rows
        active: gridList.moving || hovered || dragging
    }

    // --demo-scroll-test: a scripted scroll with frame timing (see main.cpp).
    // Phase 1 scrolls from the top, phase 2 from the middle of the library,
    // each for 10 s at scrollSpeed px/s (default 3000, a brisk wheel/touchpad scroll).
    FrameAnimation {
        id: scroller

        property real elapsed: 0
        property int phase: 0

        onTriggered: {
            elapsed += frameTime;
            if (phase === 0) {
                grid.scrollRunning = true;
                gridList.positionViewAtBeginning();
                phase = 1;
                elapsed = 0;
                return;
            }
            if (phase === 1 && elapsed > 10) {
                gridList.positionViewAtIndex(Math.floor(grid.rows.count / 2), ListView.Beginning);
                phase = 2;
                elapsed = 0;
                return;
            }
            if (phase === 2 && elapsed > 10) {
                grid.scrollRunning = false;
                running = false;
                Qt.quit();
                return;
            }
            gridList.contentY = Math.min(gridList.contentY + grid.scrollSpeed * frameTime, gridList.contentHeight - gridList.height + gridList.originY);
        }
    }

    Timer {
        running: grid.scrollTest && grid.photos.count > 0
        interval: 2000
        onTriggered: scroller.start()
    }
}
