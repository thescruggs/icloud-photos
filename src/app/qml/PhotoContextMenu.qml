// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// Context menu of a grid cell. Acts on the selection when the cell is part
// of a multiple selection, else on the cell alone.
QQC2.Menu {
    id: contextMenu

    objectName: "photoContextMenu"
    property int index: -1
    property var assetId: 0
    property string localPath: ""
    property string zone: ""
    property bool favorite: false
    property bool selected: false
    property AlbumDialogs dialogs: null
    readonly property bool onSelection: selected && App.photos.selectedCount > 1
    // Re-evaluates the reasons when the write state or a busy flag changes.
    readonly property int revision: App.writes.busyRevision + (App.writes.enabled ? 1 : 0) + App.photos.selectionRevision * 2
    readonly property string currentAlbum: App.currentView.startsWith("album:") ? App.currentView.substring(6) : ""

    signal openRequested(var assetId, int index)
    /// The user wants to turn on changes in the settings.
    signal settingsRequested()

    function ids(): list<var> {
        return onSelection ? App.selectedAssetIds() : [assetId];
    }
    function reason(op: int, rev: int): string {
        return rev >= 0 && onSelection ? App.writes.reasonForSelection(op) : App.writes.reasonForZone(op, zone);
    }
    function addReason(albumId: var, rev: int): string {
        return rev >= 0 ? App.writes.reasonForAddingTo(albumId, onSelection ? "" : zone) : "";
    }

    readonly property bool makeFavorite: onSelection ? !App.writes.selectionAllFavorite() : !favorite
    readonly property string favoriteReason: reason(WriteController.Favorite, revision)
    readonly property bool favoriteBusy: !onSelection && revision >= 0 && App.writes.isAssetBusy(assetId)

    QQC2.MenuItem {
        text: KI18n.i18nc("@action:inmenu", "Open")
        icon.name: "document-preview"
        visible: !contextMenu.onSelection
        height: visible ? implicitHeight : 0
        onTriggered: contextMenu.openRequested(contextMenu.assetId, contextMenu.index)
    }

    QQC2.MenuItem {
        text: contextMenu.onSelection ? KI18n.i18ncp("@action:inmenu", "Download %1 Item", "Download %1 Items", App.photos.selectedCount)
                               : (contextMenu.localPath !== "" ? KI18n.i18nc("@action:inmenu", "Download Again") : KI18n.i18nc("@action:inmenu", "Download"))
        icon.name: "download"
        onTriggered: {
            if (contextMenu.onSelection) {
                App.downloadSelection();
            } else {
                App.downloads.downloadAssets([contextMenu.assetId]);
            }
        }
    }

    QQC2.MenuSeparator {
        visible: contextMenu.localPath !== "" && !contextMenu.onSelection
        height: visible ? implicitHeight : 0
    }

    QQC2.MenuItem {
        text: KI18n.i18nc("@action:inmenu", "Open With Default Application")
        icon.name: "document-open"
        visible: contextMenu.localPath !== "" && !contextMenu.onSelection
        height: visible ? implicitHeight : 0
        onTriggered: App.openFile(contextMenu.localPath)
    }

    QQC2.MenuItem {
        text: KI18n.i18nc("@action:inmenu", "Show in Folder")
        icon.name: "folder-open"
        visible: contextMenu.localPath !== "" && !contextMenu.onSelection
        height: visible ? implicitHeight : 0
        onTriggered: App.showInFolder(contextMenu.localPath)
    }

    // --- Changes to the iCloud library -----------------------------------

    QQC2.MenuSeparator {}

    QQC2.MenuItem {
        objectName: "favoriteMenuItem"
        text: contextMenu.makeFavorite ? KI18n.i18nc("@action:inmenu", "Add to Favorites") : KI18n.i18nc("@action:inmenu", "Remove from Favorites")
        icon.name: contextMenu.makeFavorite ? "starred-symbolic" : "non-starred-symbolic"
        enabled: contextMenu.favoriteReason === "" && !contextMenu.favoriteBusy
        QQC2.ToolTip.text: contextMenu.favoriteReason
        QQC2.ToolTip.visible: hovered && contextMenu.favoriteReason !== ""
        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
        onTriggered: {
            if (contextMenu.onSelection) {
                App.writes.setFavoriteForSelection(contextMenu.makeFavorite);
            } else {
                App.writes.setFavorite(contextMenu.assetId, contextMenu.makeFavorite);
            }
        }
    }

    QQC2.Menu {
        id: albumMenu

        readonly property string reason: contextMenu.reason(WriteController.AddToAlbum, contextMenu.revision)

        title: KI18n.i18nc("@action:inmenu", "Add to Album")
        icon.name: "folder-image"
        enabled: reason === ""

        QQC2.MenuItem {
            text: KI18n.i18nc("@action:inmenu", "New Album…")
            icon.name: "list-add"
            enabled: albumMenu.reason === ""
            onTriggered: {
                if (contextMenu.dialogs) {
                    contextMenu.dialogs.newAlbum(contextMenu.ids());
                }
            }
        }

        QQC2.MenuSeparator {
            visible: albumInstantiator.count > 0
        }

        Instantiator {
            id: albumInstantiator

            model: contextMenu.visible ? App.albums.photoAlbums() : []
            delegate: QQC2.MenuItem {
                required property var modelData
                readonly property string reason: contextMenu.addReason(modelData.albumId, contextMenu.revision)

                text: modelData.name
                icon.name: "folder-image"
                enabled: reason === ""
                QQC2.ToolTip.text: reason
                QQC2.ToolTip.visible: hovered && reason !== ""
                QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                onTriggered: App.writes.addToAlbum(modelData.albumId, contextMenu.ids())
            }
            onObjectAdded: (index, object) => albumMenu.insertItem(index + 2, object as QQC2.MenuItem)
            onObjectRemoved: (index, object) => albumMenu.removeItem(object as QQC2.MenuItem)
        }
    }

    QQC2.MenuItem {
        id: removeItem

        readonly property string reason: contextMenu.currentAlbum !== "" && contextMenu.revision >= 0
                                         ? App.writes.reasonForAlbum(WriteController.RemoveFromAlbum, Number(contextMenu.currentAlbum)) : ""

        objectName: "removeFromAlbumMenuItem"
        visible: contextMenu.currentAlbum !== ""
        height: visible ? implicitHeight : 0
        text: contextMenu.onSelection ? KI18n.i18ncp("@action:inmenu", "Remove %1 Item from Album", "Remove %1 Items from Album", App.photos.selectedCount)
                                      : KI18n.i18nc("@action:inmenu", "Remove from Album")
        icon.name: "list-remove"
        enabled: reason === ""
        QQC2.ToolTip.text: reason + (reason !== "" ? "" : KI18n.i18nc("@info:tooltip", "The photos stay in your library."))
        QQC2.ToolTip.visible: hovered
        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
        onTriggered: App.writes.removeFromAlbum(Number(contextMenu.currentAlbum), contextMenu.ids())
    }

    QQC2.MenuItem {
        // Not for shared album items: they stay read-only whatever the setting.
        visible: !App.writes.allowed && !App.writes.isSharedAlbumZone(contextMenu.zone)
        height: visible ? implicitHeight : 0
        text: KI18n.i18nc("@action:inmenu", "Allow Changes in Settings…")
        icon.name: "configure"
        onTriggered: contextMenu.settingsRequested()
    }

    QQC2.MenuSeparator {}

    QQC2.MenuItem {
        text: contextMenu.selected ? KI18n.i18nc("@action:inmenu", "Deselect") : KI18n.i18nc("@action:inmenu", "Select")
        icon.name: contextMenu.selected ? "edit-select-none" : "edit-select"
        onTriggered: App.photos.toggleSelected(contextMenu.index)
    }

    QQC2.MenuItem {
        text: KI18n.i18nc("@action:inmenu", "Select All")
        icon.name: "edit-select-all"
        onTriggered: App.photos.selectAll()
    }
}
