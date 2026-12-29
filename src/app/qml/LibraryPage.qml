// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Dialogs
import QtQuick.Window
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

Kirigami.Page {
    id: page

    objectName: "libraryPage"
    property bool scrollTest: false
    property real scrollSpeed: 3000
    readonly property bool scrollRunning: grid.scrollRunning
    readonly property int selectedCount: App.photos.selectedCount
    readonly property bool syncing: App.sync.state === SyncStatus.Syncing
    readonly property bool offline: App.sync.state === SyncStatus.Offline
    // Nothing indexed yet and something is under way (or waiting on iCloud):
    // the first run, not an empty library.
    readonly property bool firstIndex: App.currentView === "library" && (syncing || App.sync.preparing)
    // While the viewer (a layer above) is open, this page's shortcuts stay out of its way.
    readonly property bool covered: App.viewer.active
    readonly property AlbumDialogs albumDialogs: (Window.window as Main)?.albumDialogs ?? null
    // Re-evaluates the selection's write reasons.
    readonly property int writeRevision: App.writes.busyRevision + (App.writes.enabled ? 1 : 0) + App.photos.selectionRevision * 2
    readonly property string favoriteReason: writeRevision >= 0 ? App.writes.reasonForSelection(WriteController.Favorite) : ""
    readonly property string albumReason: writeRevision >= 0 ? App.writes.reasonForSelection(WriteController.AddToAlbum) : ""
    readonly property bool makeFavorite: writeRevision >= 0 && !App.writes.selectionAllFavorite()
    readonly property string removeReason: grid.currentAlbumId > 0 && writeRevision >= 0 ? App.writes.reasonForAlbum(WriteController.RemoveFromAlbum, grid.currentAlbumId) : ""

    function pushLayer(component: Component): void {
        (page.Kirigami.PageStack.pageStack as Kirigami.PageRow).layers.push(component);
    }
    function openDownloads(): void {
        pushLayer(downloadsComponent);
    }
    function openUploads(): void {
        pushLayer(uploadsComponent);
    }
    function openSettings(): void {
        pushLayer(settingsComponent);
    }

    title: selectedCount > 0 ? KI18n.i18ncp("@title:page", "%1 Selected", "%1 Selected", selectedCount) : App.currentTitle

    padding: 0
    Kirigami.Theme.colorSet: Kirigami.Theme.View
    Kirigami.Theme.inherit: false

    actions: [
        Kirigami.Action {
            text: KI18n.i18ncp("@action:intoolbar", "Download %1 Item", "Download %1 Items", page.selectedCount)
            icon.name: "download"
            visible: page.selectedCount > 0
            enabled: !page.covered
            shortcut: "Ctrl+D"
            tooltip: KI18n.i18nc("@info:tooltip", "Save the originals of the selected items (Ctrl+D)")
            onTriggered: App.downloadSelection()
        },
        Kirigami.Action {
            objectName: "favoriteSelectionAction"
            text: page.makeFavorite ? KI18n.i18nc("@action:intoolbar", "Favorite") : KI18n.i18nc("@action:intoolbar", "Unfavorite")
            icon.name: page.makeFavorite ? "starred-symbolic" : "non-starred-symbolic"
            visible: page.selectedCount > 0 && App.writes.allowed
            enabled: page.favoriteReason === "" && !page.covered
            tooltip: page.favoriteReason !== "" ? page.favoriteReason
                     : (page.makeFavorite ? KI18n.i18nc("@info:tooltip", "Add the selected items to Favorites (.)") : KI18n.i18nc("@info:tooltip", "Remove the selected items from Favorites (.)"))
            onTriggered: App.writes.setFavoriteForSelection(page.makeFavorite)
        },
        Kirigami.Action {
            objectName: "addToAlbumAction"
            text: KI18n.i18nc("@action:intoolbar", "Add to Album…")
            icon.name: "folder-image"
            visible: page.selectedCount > 0 && App.writes.allowed
            enabled: page.albumReason === "" && !page.covered && page.albumDialogs !== null
            tooltip: page.albumReason
            onTriggered: page.albumDialogs.addToAlbum(App.selectedAssetIds(), "")
        },
        Kirigami.Action {
            objectName: "removeFromAlbumAction"
            text: KI18n.i18nc("@action:intoolbar", "Remove from Album")
            icon.name: "list-remove"
            visible: page.selectedCount > 0 && grid.currentAlbumId > 0 && App.writes.allowed
            enabled: page.removeReason === "" && !page.covered
            tooltip: page.removeReason !== "" ? page.removeReason : KI18n.i18nc("@info:tooltip", "Take the selected items out of this album; they stay in your library")
            onTriggered: App.writes.removeFromAlbum(grid.currentAlbumId, App.selectedAssetIds())
        },
        Kirigami.Action {
            // Constant text: changing it with the progress rebuilds the toolbar
            // many times a second (and closes popups it owns).
            text: KI18n.i18nc("@action:intoolbar", "Downloads")
            tooltip: App.downloads.activeCount > 0 ? KI18n.i18nc("@info:tooltip %1 is a percentage", "Downloading, %1% done", Math.round(App.downloads.progress * 100))
                                                   : KI18n.i18nc("@info:tooltip", "Show the download queue")
            icon.name: App.downloads.failedCount > 0 ? "emblem-error" : (App.downloads.activeCount > 0 ? "folder-download-symbolic" : "folder-download")
            visible: App.downloads.count > 0
            enabled: !page.covered
            onTriggered: page.openDownloads()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Uploads")
            // Constant: a tooltip that follows the progress rebuilds the toolbar as it moves.
            tooltip: KI18n.i18nc("@info:tooltip", "Show the upload list")
            icon.name: App.writes.uploads.failedCount > 0 ? "emblem-error" : "cloud-upload"
            visible: App.writes.uploads.count > 0
            enabled: !page.covered
            onTriggered: page.openUploads()
        },
        Kirigami.Action {
            objectName: "uploadAction"
            text: KI18n.i18nc("@action:intoolbar", "Upload…")
            icon.name: "cloud-upload"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            visible: App.writes.allowed
            enabled: App.writes.uploadReason === "" && !page.covered
            tooltip: App.writes.uploadReason !== "" ? App.writes.uploadReason
                     : (grid.uploadAlbumId > 0 ? KI18n.i18nc("@info:tooltip", "Add photos and videos from this computer to your iCloud library and this album")
                                               : KI18n.i18nc("@info:tooltip", "Add photos and videos from this computer to your iCloud library"))
            onTriggered: uploadDialog.open()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Zoom Out")
            icon.name: "zoom-out"
            displayHint: Kirigami.DisplayHint.IconOnly
            enabled: grid.canZoomOut && !page.covered
            shortcut: StandardKey.ZoomOut
            onTriggered: grid.zoomOut()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Zoom In")
            icon.name: "zoom-in"
            displayHint: Kirigami.DisplayHint.IconOnly
            enabled: grid.canZoomIn && !page.covered
            shortcut: StandardKey.ZoomIn
            onTriggered: grid.zoomIn()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Select All")
            icon.name: "edit-select-all"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            enabled: App.photos.count > 0
            onTriggered: App.photos.selectAll()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Deselect")
            icon.name: "edit-select-none"
            visible: page.selectedCount > 0
            onTriggered: App.photos.clearSelection()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Sync Now")
            icon.name: "view-refresh"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            visible: App.sync.available
            enabled: !page.syncing
            onTriggered: App.sync.syncNow()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Open Download Folder")
            icon.name: "folder-open"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            onTriggered: App.openDownloadFolder()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Settings…")
            icon.name: "configure"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            enabled: !page.covered
            shortcut: StandardKey.Preferences
            onTriggered: page.openSettings()
        }
    ]

    Component {
        id: viewerComponent

        ViewerPage {}
    }

    Component {
        id: downloadsComponent

        DownloadsPage {}
    }

    Component {
        id: settingsComponent

        SettingsPage {}
    }

    Component {
        id: uploadsComponent

        DownloadsPage {
            showUploads: true
        }
    }

    FileDialog {
        id: uploadDialog

        title: KI18n.i18nc("@title:window", "Upload to iCloud")
        fileMode: FileDialog.OpenFiles
        nameFilters: [
            KI18n.i18nc("@item:inlistbox file filter", "Photos and videos (*.jpg *.jpeg *.heic *.heif *.png *.gif *.tif *.tiff *.webp *.dng *.mov *.mp4 *.m4v)"),
            KI18n.i18nc("@item:inlistbox file filter", "All files (*)")
        ]
        onAccepted: App.writes.upload(selectedFiles, grid.uploadAlbumId)
    }

    Connections {
        target: App.viewer
        function onActiveChanged(): void {
            const layers = (page.Kirigami.PageStack.pageStack as Kirigami.PageRow).layers;
            if (App.viewer.active) {
                if (!(layers.currentItem instanceof ViewerPage)) {
                    layers.push(viewerComponent);
                }
            } else if (layers.currentItem instanceof ViewerPage) {
                layers.pop();
            }
        }
        function onClosed(index: int): void {
            // Back at the item the viewer ended on.
            if (index >= 0) {
                grid.currentIndex = index;
                grid.ensureVisible(index);
            }
            grid.forceActiveFocus();
        }
    }

    Connections {
        target: App.settings
        function onGridZoomChanged(): void {
            grid.zoomLevel = App.settings.gridZoom;
        }
    }

    footer: SyncStatusBar {
        status: App.sync
    }

    header: Kirigami.InlineMessage {
        position: Kirigami.InlineMessage.Position.Header
        visible: App.demo
        type: Kirigami.MessageType.Information
        showCloseButton: true
        text: KI18n.i18nc("@info", "Demo library: generated items in a temporary folder, not your iCloud account.")
    }

    PhotoGrid {
        id: grid

        objectName: "photoGrid"

        anchors.fill: parent
        rows: App.rows
        photos: App.photos
        scrollTest: page.scrollTest
        scrollSpeed: page.scrollSpeed
        focus: true
        zoomLevel: App.settings.gridZoom
        onZoomLevelChanged: App.settings.gridZoom = zoomLevel
        onActivated: (assetId, index) => App.activate(assetId, index)
        albumDialogs: page.albumDialogs
        onSettingsRequested: page.openSettings()

        Kirigami.PlaceholderMessage {
            anchors.centerIn: parent
            width: parent.width - Kirigami.Units.gridUnit * 4
            visible: !App.photos.loading && App.photos.count === 0
            icon.name: {
                switch (App.currentView) {
                case "favorites":
                    return "favorite";
                case "deleted":
                    return "user-trash";
                case "videos":
                    return "folder-videos";
                default:
                    if (page.offline) {
                        return "network-offline";
                    }
                    return page.firstIndex ? "folder-sync" : "folder-image";
                }
            }
            text: {
                if (App.sync.preparing && App.currentView === "library") {
                    return KI18n.i18nc("@info:placeholder", "iCloud is preparing your library");
                }
                if (page.firstIndex) {
                    return KI18n.i18nc("@info:placeholder", "Indexing your library…");
                }
                if (page.offline && App.currentView === "library") {
                    return KI18n.i18nc("@info:placeholder", "You are offline");
                }
                switch (App.currentView) {
                case "favorites":
                    return KI18n.i18nc("@info:placeholder", "No favorites yet");
                case "deleted":
                    return KI18n.i18nc("@info:placeholder", "Recently Deleted is empty");
                case "videos":
                    return KI18n.i18nc("@info:placeholder", "No videos");
                case "live":
                    return KI18n.i18nc("@info:placeholder", "No Live Photos");
                case "screenshots":
                    return KI18n.i18nc("@info:placeholder", "No screenshots");
                case "library":
                    return KI18n.i18nc("@info:placeholder", "No photos yet");
                default:
                    return KI18n.i18nc("@info:placeholder", "This album is empty");
                }
            }
            explanation: {
                if (App.sync.preparing && App.currentView === "library") {
                    return KI18n.i18nc("@info:placeholder", "This can take a while the first time iCloud Photos is used on the web. Nimbus Photos will check again later.");
                }
                if (page.offline && App.currentView === "library") {
                    return KI18n.i18nc("@info:placeholder", "Your library will appear when iCloud can be reached.");
                }
                if (page.firstIndex) {
                    return App.sync.total > 0
                           ? KI18n.i18nc("@info:placeholder", "%1 of %2 items indexed. Photos appear here as they arrive.",
                                         App.sync.indexed.toLocaleString(Qt.locale(), "f", 0), App.sync.total.toLocaleString(Qt.locale(), "f", 0))
                           : KI18n.i18nc("@info:placeholder", "Photos appear here as they arrive.");
                }
                if (App.currentView === "deleted") {
                    return KI18n.i18nc("@info:placeholder", "Items you delete stay here for 30 days.");
                }
                return "";
            }
        }
    }
}
