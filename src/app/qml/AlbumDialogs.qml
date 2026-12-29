// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// The album dialogs, one instance in Main: name a new album (optionally
// adding items to it), rename, confirm a delete, and pick an album to add
// items to. Everything goes through App.writes, which refuses what is not
// allowed; the dialogs only collect input.
Item {
    id: dialogs

    /// New album; its items, if any, are added once it exists.
    function newAlbum(assetIds: list<var>): void {
        nameDialog.albumId = 0;
        nameDialog.assetIds = assetIds;
        nameField.text = "";
        nameDialog.open();
        nameField.forceActiveFocus();
    }

    function renameAlbum(albumId: var, currentName: string): void {
        nameDialog.albumId = albumId;
        nameDialog.assetIds = [];
        nameField.text = currentName;
        nameDialog.open();
        nameField.selectAll();
        nameField.forceActiveFocus();
    }

    function deleteAlbum(albumId: var, name: string): void {
        deleteDialog.albumId = albumId;
        deleteDialog.albumName = name;
        deleteDialog.open();
    }

    /// Pick an album for \a assetIds; \a zone is theirs when known (else the selection's).
    function addToAlbum(assetIds: list<var>, zone: string): void {
        pickDialog.assetIds = assetIds;
        pickDialog.zone = zone;
        pickDialog.open();
    }

    Kirigami.PromptDialog {
        id: nameDialog

        property var albumId: 0
        property list<var> assetIds: []
        readonly property bool creating: albumId === 0
        readonly property bool acceptable: nameField.text.trim() !== ""

        function accept(): void {
            if (!acceptable) {
                return;
            }
            if (creating) {
                App.writes.createAlbum(nameField.text, assetIds);
            } else {
                App.writes.renameAlbum(albumId, nameField.text);
            }
            close();
        }

        objectName: "albumNameDialog"
        parent: QQC2.Overlay.overlay
        title: creating ? KI18n.i18nc("@title:dialog", "New Album") : KI18n.i18nc("@title:dialog", "Rename Album")
        subtitle: creating && assetIds.length > 0 ? KI18n.i18ncp("@info", "The selected item will be added to it.", "The %1 selected items will be added to it.", assetIds.length) : ""
        standardButtons: Kirigami.Dialog.NoButton
        customFooterActions: [
            Kirigami.Action {
                objectName: "acceptAlbumNameAction"
                text: nameDialog.creating ? KI18n.i18nc("@action:button", "Create") : KI18n.i18nc("@action:button", "Rename")
                icon.name: nameDialog.creating ? "list-add" : "edit-rename"
                enabled: nameDialog.acceptable
                onTriggered: nameDialog.accept()
            },
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onTriggered: nameDialog.close()
            }
        ]

        QQC2.TextField {
            id: nameField

            objectName: "albumNameField"
            placeholderText: KI18n.i18nc("@info:placeholder", "Album name")
            maximumLength: 255
            onAccepted: nameDialog.accept()
        }
    }

    Kirigami.PromptDialog {
        id: deleteDialog

        property var albumId: 0
        property string albumName: ""

        objectName: "deleteAlbumDialog"
        parent: QQC2.Overlay.overlay
        title: KI18n.i18nc("@title:dialog", "Delete “%1”?", albumName)
        subtitle: KI18n.i18nc("@info", "The album is deleted from iCloud on all your devices. The photos and videos in it stay in your library.")
        standardButtons: Kirigami.Dialog.NoButton
        customFooterActions: [
            Kirigami.Action {
                objectName: "confirmDeleteAlbumAction"
                text: KI18n.i18nc("@action:button", "Delete Album")
                icon.name: "edit-delete"
                onTriggered: {
                    App.writes.deleteAlbum(deleteDialog.albumId);
                    deleteDialog.close();
                }
            },
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onTriggered: deleteDialog.close()
            }
        ]
    }

    Kirigami.Dialog {
        id: pickDialog

        property list<var> assetIds: []
        property string zone: ""

        objectName: "addToAlbumDialog"
        parent: QQC2.Overlay.overlay
        title: KI18n.i18ncp("@title:dialog", "Add %1 Item to Album", "Add %1 Items to Album", assetIds.length)
        standardButtons: Kirigami.Dialog.Cancel
        preferredWidth: Kirigami.Units.gridUnit * 20
        maximumHeight: Kirigami.Units.gridUnit * 24
        padding: 0

        customFooterActions: [
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "New Album…")
                icon.name: "list-add"
                enabled: App.writes.enabled && App.writes.reasonForZone(WriteController.CreateAlbum, "PrimarySync") === ""
                onTriggered: {
                    pickDialog.close();
                    dialogs.newAlbum(pickDialog.assetIds);
                }
            }
        ]

        ListView {
            id: pickList

            implicitHeight: Math.max(Kirigami.Units.gridUnit * 4, contentHeight)
            clip: true
            // Read again whenever the dialog opens or the albums change.
            model: pickDialog.visible && App.albums.count >= 0 ? App.albums.photoAlbums() : []
            currentIndex: -1

            Kirigami.PlaceholderMessage {
                anchors.centerIn: parent
                width: parent.width - Kirigami.Units.gridUnit * 2
                visible: pickList.count === 0
                text: KI18n.i18nc("@info:placeholder", "No albums yet")
            }

            delegate: QQC2.ItemDelegate {
                id: pick

                required property var modelData
                readonly property string reason: App.writes.reasonForAddingTo(modelData.albumId, pickDialog.zone)

                width: ListView.view.width
                icon.name: "folder-image"
                text: modelData.folder !== "" ? KI18n.i18nc("@item album in a folder, %1 album, %2 folder", "%1 (in %2)", modelData.name, modelData.folder) : modelData.name
                enabled: reason === ""
                QQC2.ToolTip.text: reason
                QQC2.ToolTip.visible: hovered && reason !== ""
                QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                onClicked: {
                    App.writes.addToAlbum(modelData.albumId, pickDialog.assetIds);
                    pickDialog.close();
                }
            }
        }
    }
}
