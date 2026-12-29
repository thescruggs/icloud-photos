// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.kirigamiaddons.delegates as Delegates
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// The navigation sidebar: library views, albums (folder tree), Recently
// Deleted, shared items and the account.
Kirigami.OverlayDrawer {
    id: drawer

    /// Whether the sidebar belongs on screen at all (signed in or demo).
    property bool shown: false
    property bool wide: true
    property AccountController account: null

    edge: Application.layoutDirection === Qt.RightToLeft ? Qt.RightEdge : Qt.LeftEdge
    modal: !shown || !wide
    handleVisible: shown && modal
    // Set imperatively: the drawer closes itself while modal (for example
    // during a brief sign-in state at start-up), which would break a binding
    // and leave the sidebar hidden once the library shows again.
    function syncOpen(): void {
        drawerOpen = shown && !modal;
    }
    onShownChanged: syncOpen()
    onModalChanged: syncOpen()
    Component.onCompleted: syncOpen()
    width: Kirigami.Units.gridUnit * 14
    leftPadding: 0
    rightPadding: 0
    topPadding: 0
    bottomPadding: 0

    Kirigami.Theme.colorSet: Kirigami.Theme.View
    Kirigami.Theme.inherit: false

    /// Where album dialogs open (Main's).
    property AlbumDialogs dialogs: null
    readonly property int writeRevision: App.writes.busyRevision + (App.writes.enabled ? 1 : 0)
    readonly property string createReason: writeRevision >= 0 ? App.writes.reasonForZone(WriteController.CreateAlbum, "") : ""

    function openAlbumMenu(albumId: var, name: string, isFolder: bool): void {
        albumMenu.albumId = albumId;
        albumMenu.albumName = name;
        albumMenu.isFolder = isFolder;
        albumMenu.popup();
    }

    function go(key: string): void {
        App.showView(key);
        if (modal) {
            close();
        }
    }

    component Entry: Delegates.RoundedItemDelegate {
        required property string key
        Layout.fillWidth: true
        highlighted: App.currentView === key
        onClicked: drawer.go(key)
    }

    contentItem: ColumnLayout {
        spacing: 0

        QQC2.ScrollView {
            id: scroll

            Layout.fillWidth: true
            Layout.fillHeight: true
            QQC2.ScrollBar.horizontal.policy: QQC2.ScrollBar.AlwaysOff
            contentWidth: availableWidth

            ColumnLayout {
                width: scroll.availableWidth
                spacing: 0

                Item {
                    Layout.preferredHeight: Kirigami.Units.smallSpacing
                }

                Entry {
                    key: "library"
                    text: KI18n.i18nc("@action:inmenu", "Library")
                    icon.name: "photo"
                }
                Entry {
                    key: "favorites"
                    text: KI18n.i18nc("@action:inmenu", "Favorites")
                    icon.name: "favorite"
                }
                Entry {
                    key: "videos"
                    text: KI18n.i18nc("@action:inmenu", "Videos")
                    icon.name: "folder-videos"
                }
                Entry {
                    key: "live"
                    text: KI18n.i18nc("@action:inmenu", "Live Photos")
                    icon.name: "camera-photo"
                }
                Entry {
                    key: "screenshots"
                    text: KI18n.i18nc("@action:inmenu", "Screenshots")
                    icon.name: "accessories-screenshot-tool"
                }

                Kirigami.ListSectionHeader {
                    Layout.fillWidth: true
                    visible: App.hasAlbums || App.writes.allowed
                    text: KI18n.i18nc("@title:group", "Albums")
                }

                Repeater {
                    model: App.albums

                    Delegates.RoundedItemDelegate {
                        id: albumDelegate

                        required property int index
                        required property var albumId
                        required property string name
                        required property bool isFolder
                        required property int depth
                        required property bool expanded
                        required property int itemCount

                        Layout.fillWidth: true
                        leftPadding: horizontalPadding + depth * Kirigami.Units.gridUnit
                        text: name
                        icon.name: isFolder ? (expanded ? "folder-open" : "folder") : "folder-image"
                        highlighted: !isFolder && App.currentView === "album:" + albumId
                        readonly property bool busy: drawer.writeRevision >= 0 && App.writes.isAlbumBusy(albumId)
                        objectName: "albumEntry-" + name
                        Keys.onMenuPressed: drawer.openAlbumMenu(albumId, name, isFolder)
                        TapHandler {
                            acceptedButtons: Qt.RightButton
                            onTapped: drawer.openAlbumMenu(albumDelegate.albumId, albumDelegate.name, albumDelegate.isFolder)
                        }
                        onPressAndHold: drawer.openAlbumMenu(albumId, name, isFolder)
                        Accessible.description: isFolder ? (expanded ? KI18n.i18nc("@info accessible", "Expanded folder") : KI18n.i18nc("@info accessible", "Collapsed folder"))
                                                         : KI18n.i18ncp("@info accessible", "%1 item", "%1 items", itemCount)
                        onClicked: {
                            if (isFolder) {
                                App.albums.toggleExpanded(index);
                            } else {
                                drawer.go("album:" + albumId);
                            }
                        }

                        contentItem: RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            Delegates.DefaultContentItem {
                                Layout.fillWidth: true
                                itemDelegate: albumDelegate
                            }

                            QQC2.BusyIndicator {
                                visible: albumDelegate.busy
                                running: visible
                                implicitWidth: Kirigami.Units.iconSizes.small
                                implicitHeight: Kirigami.Units.iconSizes.small
                                padding: 0
                            }

                            QQC2.Label {
                                visible: !albumDelegate.isFolder && !albumDelegate.busy
                                text: albumDelegate.itemCount.toLocaleString(Qt.locale(), "f", 0)
                                color: Kirigami.Theme.disabledTextColor
                                font: Kirigami.Theme.smallFont
                            }

                            Kirigami.Icon {
                                visible: albumDelegate.isFolder
                                implicitWidth: Kirigami.Units.iconSizes.small
                                implicitHeight: Kirigami.Units.iconSizes.small
                                source: albumDelegate.expanded ? "arrow-down" : (Application.layoutDirection === Qt.RightToLeft ? "arrow-left" : "arrow-right")
                            }
                        }
                    }
                }

                Delegates.RoundedItemDelegate {
                    objectName: "newAlbumEntry"
                    Layout.fillWidth: true
                    visible: App.writes.allowed
                    text: KI18n.i18nc("@action:button", "New Album…")
                    icon.name: "list-add"
                    enabled: drawer.createReason === "" && drawer.dialogs !== null
                    QQC2.ToolTip.text: drawer.createReason
                    QQC2.ToolTip.visible: hovered && drawer.createReason !== ""
                    QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                    onClicked: drawer.dialogs.newAlbum([])
                }

                Kirigami.Separator {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.smallSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                }

                Entry {
                    key: "deleted"
                    text: KI18n.i18nc("@action:inmenu", "Recently Deleted")
                    icon.name: "user-trash"
                }

                Kirigami.ListSectionHeader {
                    Layout.fillWidth: true
                    visible: App.hasShared
                    text: KI18n.i18nc("@title:group", "Shared")
                }

                Repeater {
                    model: App.sharedLibraries

                    Entry {
                        required property var modelData
                        key: modelData.key
                        text: modelData.title
                        icon.name: "folder-publicshare"
                    }
                }

                Repeater {
                    model: App.sharedAlbums

                    Entry {
                        id: sharedAlbumDelegate

                        required property int index
                        required property var albumId
                        required property string name
                        required property int itemCount
                        objectName: "sharedAlbumEntry" + index
                        key: "album:" + albumId
                        text: name
                        icon.name: "emblem-shared-symbolic"
                        Accessible.description: KI18n.i18ncp("@info accessible", "Shared album, read-only, %1 item", "Shared album, read-only, %1 items", itemCount)

                        contentItem: RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            Delegates.DefaultContentItem {
                                Layout.fillWidth: true
                                itemDelegate: sharedAlbumDelegate
                            }

                            QQC2.Label {
                                text: sharedAlbumDelegate.itemCount.toLocaleString(Qt.locale(), "f", 0)
                                color: Kirigami.Theme.disabledTextColor
                                font: Kirigami.Theme.smallFont
                            }
                        }
                    }
                }

                Item {
                    Layout.fillHeight: true
                }
            }
        }

        Kirigami.Separator {
            Layout.fillWidth: true
        }

        Delegates.RoundedItemDelegate {
            Layout.fillWidth: true
            Layout.topMargin: Kirigami.Units.smallSpacing
            visible: App.demo && !drawer.account
            enabled: false
            icon.name: "applications-development"
            text: KI18n.i18nc("@info", "Demo library")
        }

        Delegates.RoundedItemDelegate {
            Layout.fillWidth: true
            Layout.topMargin: Kirigami.Units.smallSpacing
            visible: drawer.account !== null
            icon.name: "im-user"
            text: drawer.account ? drawer.account.accountName : ""
            down: false
            hoverEnabled: false
            Accessible.description: KI18n.i18nc("@info accessible", "Signed-in Apple Account")
        }

        Delegates.RoundedItemDelegate {
            Layout.fillWidth: true
            Layout.bottomMargin: Kirigami.Units.smallSpacing
            visible: drawer.account !== null
            icon.name: "system-log-out"
            text: KI18n.i18nc("@action:button", "Sign Out…")
            onClicked: signOutDialog.open()
        }
    }

    // Context menu of an album or folder in the list.
    QQC2.Menu {
        id: albumMenu

        property var albumId: 0
        property string albumName: ""
        property bool isFolder: false
        readonly property string renameReason: visible && drawer.writeRevision >= 0 ? App.writes.reasonForAlbum(WriteController.RenameAlbum, albumId) : ""
        readonly property string deleteReason: visible && drawer.writeRevision >= 0 ? App.writes.reasonForAlbum(WriteController.DeleteAlbum, albumId) : ""

        objectName: "albumMenu"
        parent: QQC2.Overlay.overlay

        QQC2.MenuItem {
            visible: !albumMenu.isFolder
            height: visible ? implicitHeight : 0
            text: KI18n.i18nc("@action:inmenu", "Open")
            icon.name: "folder-open"
            onTriggered: drawer.go("album:" + albumMenu.albumId)
        }

        QQC2.MenuItem {
            objectName: "renameAlbumItem"
            text: albumMenu.isFolder ? KI18n.i18nc("@action:inmenu", "Rename Folder…") : KI18n.i18nc("@action:inmenu", "Rename Album…")
            icon.name: "edit-rename"
            enabled: albumMenu.renameReason === "" && drawer.dialogs !== null
            QQC2.ToolTip.text: albumMenu.renameReason
            QQC2.ToolTip.visible: hovered && albumMenu.renameReason !== ""
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            onTriggered: drawer.dialogs.renameAlbum(albumMenu.albumId, albumMenu.albumName)
        }

        QQC2.MenuItem {
            objectName: "deleteAlbumItem"
            text: albumMenu.isFolder ? KI18n.i18nc("@action:inmenu", "Delete Folder…") : KI18n.i18nc("@action:inmenu", "Delete Album…")
            icon.name: "edit-delete"
            enabled: albumMenu.deleteReason === "" && drawer.dialogs !== null
            QQC2.ToolTip.text: albumMenu.deleteReason
            QQC2.ToolTip.visible: hovered && albumMenu.deleteReason !== ""
            QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            onTriggered: drawer.dialogs.deleteAlbum(albumMenu.albumId, albumMenu.albumName)
        }

        QQC2.MenuSeparator {}

        QQC2.MenuItem {
            text: KI18n.i18nc("@action:inmenu", "New Album…")
            icon.name: "list-add"
            enabled: drawer.createReason === "" && drawer.dialogs !== null
            onTriggered: drawer.dialogs.newAlbum([])
        }

        QQC2.MenuItem {
            visible: !App.writes.allowed
            height: visible ? implicitHeight : 0
            enabled: false
            text: KI18n.i18nc("@info", "Changes are turned off in Settings")
            icon.name: "configure"
        }
    }

    Kirigami.PromptDialog {
        id: signOutDialog

        parent: QQC2.Overlay.overlay
        title: KI18n.i18nc("@title:dialog", "Sign Out?")
        subtitle: KI18n.i18nc("@info",
                              "Nimbus Photos will forget your iCloud session and remove its local index and thumbnails. Photos you downloaded to your Pictures folder are kept.")
        standardButtons: Kirigami.Dialog.NoButton
        customFooterActions: [
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Sign Out")
                icon.name: "system-log-out"
                onTriggered: {
                    signOutDialog.close();
                    if (drawer.account) {
                        drawer.account.signOut();
                    }
                }
            },
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onTriggered: signOutDialog.close()
            }
        ]
    }
}
