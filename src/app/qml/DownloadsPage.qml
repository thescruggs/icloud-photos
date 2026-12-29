// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// Transfers: the download queue (every requested original with its
// progress, failure reason and Try Again, Open / Show in Folder once it is
// here) and the upload list (each file with its result: added, already in
// the library, or why not), one tab each.
Kirigami.ScrollablePage {
    id: page

    objectName: "transfersPage"

    /// Start on the Uploads tab.
    property bool showUploads: false

    readonly property DownloadManager downloads: App.downloads
    readonly property UploadQueue uploads: App.writes.uploads

    function sizeText(bytes: real): string {
        return Qt.locale().formattedDataSize(bytes, 1, Locale.DataSizeTraditionalFormat);
    }

    title: KI18n.i18nc("@title:page", "Transfers")

    actions: [
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Cancel All")
            icon.name: "dialog-cancel"
            enabled: page.showUploads ? page.uploads.activeCount > 0 : page.downloads.activeCount > 0
            onTriggered: page.showUploads ? page.uploads.cancelAll() : page.downloads.cancelAll()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Retry Failed")
            icon.name: "view-refresh"
            visible: !page.showUploads && page.downloads.failedCount > 0
            onTriggered: page.downloads.retryFailed()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Clear Finished")
            icon.name: "edit-clear-history"
            enabled: page.showUploads ? page.uploads.count > page.uploads.activeCount : page.downloads.count > page.downloads.activeCount
            onTriggered: page.showUploads ? page.uploads.clearInactive() : page.downloads.clearInactive()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Open Download Folder")
            icon.name: "folder-download"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            onTriggered: App.openDownloadFolder()
        }
    ]

    header: QQC2.ToolBar {
        contentItem: ColumnLayout {
            spacing: Kirigami.Units.smallSpacing

            QQC2.TabBar {
                id: tabs

                Layout.fillWidth: true
                currentIndex: page.showUploads ? 1 : 0
                onCurrentIndexChanged: page.showUploads = currentIndex === 1

                QQC2.TabButton {
                    objectName: "downloadsTab"
                    text: page.downloads.count > 0 ? KI18n.i18nc("@title:tab %1 count", "Downloads (%1)", page.downloads.count) : KI18n.i18nc("@title:tab", "Downloads")
                }
                QQC2.TabButton {
                    objectName: "uploadsTab"
                    text: page.uploads.count > 0 ? KI18n.i18nc("@title:tab %1 count", "Uploads (%1)", page.uploads.count) : KI18n.i18nc("@title:tab", "Uploads")
                }
            }

            // The status line and the bar keep their space when empty: a header
            // that changes height under the list leaves it drawn out of place.
            QQC2.Label {
                Layout.fillWidth: true
                elide: Text.ElideRight
                text: (page.showUploads ? page.uploads.count > 0 : page.downloads.count > 0) ? (page.showUploads ? page.uploadStatus() : page.downloadStatus()) : " "
            }

            QQC2.ProgressBar {
                Layout.fillWidth: true
                opacity: (page.showUploads ? page.uploads.activeCount > 0 : page.downloads.activeCount > 0) ? 1 : 0
                from: 0
                to: 1
                value: page.showUploads ? page.uploads.progress : page.downloads.progress
                indeterminate: !page.showUploads && page.downloads.waiting
            }
        }
    }

    function downloadStatus(): string {
        if (downloads.waiting) {
            return KI18n.i18ncp("@info:status", "%1 item waits until iCloud can be reached", "%1 items wait until iCloud can be reached", downloads.activeCount);
        }
        if (downloads.activeCount > 0) {
            return KI18n.i18ncp("@info:status, %2 and %3 are sizes", "%1 item left, %2 of %3", "%1 items left, %2 of %3",
                                downloads.activeCount, sizeText(downloads.receivedBytes), sizeText(downloads.totalBytes));
        }
        if (downloads.failedCount > 0) {
            return KI18n.i18ncp("@info:status", "Done. %1 download failed.", "Done. %1 downloads failed.", downloads.failedCount);
        }
        return KI18n.i18nc("@info:status", "All downloads finished. Originals are saved in %1", App.settings.downloadFolder);
    }

    function uploadStatus(): string {
        if (uploads.activeCount > 0) {
            return KI18n.i18ncp("@info:status", "%1 file left to upload", "%1 files left to upload", uploads.activeCount);
        }
        const parts = [];
        if (uploads.finishedCount > 0) {
            parts.push(KI18n.i18ncp("@info:status", "%1 added", "%1 added", uploads.finishedCount));
        }
        if (uploads.duplicateCount > 0) {
            parts.push(KI18n.i18ncp("@info:status", "%1 already in your library", "%1 already in your library", uploads.duplicateCount));
        }
        if (uploads.failedCount > 0) {
            parts.push(KI18n.i18ncp("@info:status", "%1 failed", "%1 failed", uploads.failedCount));
        }
        return parts.length > 0 ? KI18n.i18nc("@info:status %1 is a list of results", "Done: %1.", parts.join(KI18n.i18nc("separator of upload results", ", "))) : "";
    }

    ListView {
        id: list

        model: page.showUploads ? page.uploads : page.downloads
        delegate: page.showUploads ? uploadDelegate : downloadDelegate
        clip: true
        reuseItems: true
        // Rows are not selectable: no current item (it would be drawn highlighted).
        currentIndex: -1
        keyNavigationEnabled: false

        Kirigami.PlaceholderMessage {
            anchors.centerIn: parent
            width: parent.width - Kirigami.Units.gridUnit * 4
            visible: list.count === 0
            icon.name: page.showUploads ? "cloud-upload" : "download"
            text: page.showUploads ? KI18n.i18nc("@info:placeholder", "No uploads") : KI18n.i18nc("@info:placeholder", "No downloads")
            explanation: page.showUploads ? KI18n.i18nc("@info:placeholder", "Use Upload… in the library's menu, or drop photos and videos on the library, to add them to iCloud.")
                                          : KI18n.i18nc("@info:placeholder", "Select photos and press Download (Ctrl+D) to save their originals in %1.", App.settings.downloadFolder)
        }
    }

    // Shared look of a transfer row: an icon, the file name, a bar or a
    // status line, and trailing buttons. Rows are lists entries, not
    // buttons: no hover or pressed highlight, no current-item highlight.
    component TransferRow: QQC2.Control {
        id: transferRow

        property string iconName: ""
        property string label: ""
        property bool moving: false
        property real fraction: 0
        property string status: ""
        property bool failed: false
        default property alias buttons: buttonRow.data

        width: ListView.view ? ListView.view.width : implicitWidth
        leftPadding: Kirigami.Units.largeSpacing
        rightPadding: Kirigami.Units.largeSpacing
        topPadding: Kirigami.Units.smallSpacing * 2
        bottomPadding: Kirigami.Units.smallSpacing * 2
        hoverEnabled: false

        contentItem: RowLayout {
            spacing: Kirigami.Units.largeSpacing

            Kirigami.Icon {
                Layout.preferredWidth: Kirigami.Units.iconSizes.medium
                Layout.preferredHeight: Kirigami.Units.iconSizes.medium
                source: transferRow.iconName
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.Label {
                    Layout.fillWidth: true
                    text: transferRow.label
                    elide: Text.ElideMiddle
                    textFormat: Text.PlainText
                }

                QQC2.ProgressBar {
                    Layout.fillWidth: true
                    // Queued rows say so in words below; a bar only for what is moving.
                    visible: transferRow.moving
                    from: 0
                    to: 1
                    value: transferRow.fraction
                }

                QQC2.Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    wrapMode: transferRow.failed ? Text.Wrap : Text.NoWrap
                    font: Kirigami.Theme.smallFont
                    color: transferRow.failed ? Kirigami.Theme.negativeTextColor : Kirigami.Theme.disabledTextColor
                    text: transferRow.status
                    textFormat: Text.PlainText
                }
            }

            RowLayout {
                id: buttonRow

                spacing: 0
            }
        }

        // The control sizes its background to the whole row: the separator
        // lives inside it so it stays one line high (sized as the background
        // itself, it covered the row in the separator colour).
        background: Item {
            Kirigami.Separator {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.leftMargin: Kirigami.Units.largeSpacing
                anchors.rightMargin: Kirigami.Units.largeSpacing
                opacity: 0.5
            }
        }
    }

    component RowButton: QQC2.ToolButton {
        display: QQC2.AbstractButton.IconOnly
        QQC2.ToolTip.text: text
        QQC2.ToolTip.visible: hovered
        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
    }

    Component {
        id: downloadDelegate

        TransferRow {
            id: row

            required property int index
            required property var assetId
            required property string fileName
            required property int downloadState
            required property real received
            required property real total
            required property real progress
            required property string error
            required property string path
            required property string pairedPath

            readonly property bool active: downloadState === DownloadManager.Queued || downloadState === DownloadManager.Downloading

            objectName: "downloadRow" + index
            label: fileName
            moving: downloadState === DownloadManager.Downloading
            fraction: progress
            failed: downloadState === DownloadManager.Failed
            iconName: {
                switch (row.downloadState) {
                case DownloadManager.Finished:
                    return "emblem-success";
                case DownloadManager.Failed:
                    return "emblem-error";
                case DownloadManager.Cancelled:
                    return "dialog-cancel";
                case DownloadManager.Downloading:
                    return "download";
                default:
                    return "content-loading-symbolic";
                }
            }
            status: {
                switch (row.downloadState) {
                case DownloadManager.Queued:
                    return page.downloads.waiting ? KI18n.i18nc("@info:status", "Waiting for iCloud") : KI18n.i18nc("@info:status", "Queued");
                case DownloadManager.Downloading:
                    return row.total > 0 ? KI18n.i18nc("@info:status %1 and %2 are sizes", "%1 of %2", page.sizeText(row.received), page.sizeText(row.total))
                                         : KI18n.i18nc("@info:status", "Downloading…");
                case DownloadManager.Finished:
                    return row.pairedPath !== "" ? KI18n.i18nc("@info:status", "Saved with its Live Photo video, %1", page.sizeText(row.total))
                                                 : KI18n.i18nc("@info:status", "Saved, %1", page.sizeText(row.total));
                case DownloadManager.Failed:
                    return KI18n.i18nc("@info:status", "Failed: %1", row.error);
                default:
                    return KI18n.i18nc("@info:status", "Cancelled");
                }
            }

            RowButton {
                visible: row.active
                icon.name: "dialog-cancel"
                text: KI18n.i18nc("@action:button", "Cancel")
                onClicked: page.downloads.cancel(row.assetId)
            }
            RowButton {
                visible: row.downloadState === DownloadManager.Failed || row.downloadState === DownloadManager.Cancelled
                icon.name: "view-refresh"
                text: KI18n.i18nc("@action:button", "Try Again")
                onClicked: page.downloads.retry(row.assetId)
            }
            RowButton {
                visible: row.downloadState === DownloadManager.Finished
                icon.name: "document-open"
                text: KI18n.i18nc("@action:button", "Open")
                onClicked: App.openFile(row.path)
            }
            RowButton {
                visible: row.downloadState === DownloadManager.Finished
                icon.name: "folder-open"
                text: KI18n.i18nc("@action:button", "Show in Folder")
                onClicked: App.showInFolder(row.path)
            }
        }
    }

    Component {
        id: uploadDelegate

        TransferRow {
            id: urow

            required property int index
            required property string fileName
            required property int uploadState
            required property real progress
            required property real sent
            required property real total
            required property string message
            required property var albumId
            required property bool addedToAlbum

            readonly property bool active: uploadState === UploadQueue.Queued || uploadState === UploadQueue.Uploading

            objectName: "uploadRow" + index
            label: fileName
            moving: uploadState === UploadQueue.Uploading
            fraction: progress
            failed: uploadState === UploadQueue.Failed
            iconName: {
                switch (urow.uploadState) {
                case UploadQueue.Finished:
                    return "emblem-success";
                case UploadQueue.Duplicate:
                    return "emblem-information";
                case UploadQueue.Failed:
                    return "emblem-error";
                case UploadQueue.Cancelled:
                    return "dialog-cancel";
                case UploadQueue.Uploading:
                    return "cloud-upload";
                default:
                    return "content-loading-symbolic";
                }
            }
            status: {
                // The uploader's own notes (English) follow the result.
                const note = urow.message !== "" ? " " + urow.message : "";
                switch (urow.uploadState) {
                case UploadQueue.Queued:
                    return KI18n.i18nc("@info:status", "Queued");
                case UploadQueue.Uploading:
                    return urow.total > 0 ? KI18n.i18nc("@info:status %1 and %2 are sizes", "%1 of %2", page.sizeText(urow.sent), page.sizeText(urow.total))
                                          : KI18n.i18nc("@info:status", "Uploading…");
                case UploadQueue.Finished:
                    return (urow.albumId > 0 && urow.addedToAlbum ? KI18n.i18nc("@info:status", "Added to your library and the album.")
                                                                  : KI18n.i18nc("@info:status", "Added to your library.")) + note;
                case UploadQueue.Duplicate:
                    return KI18n.i18nc("@info:status", "Already in your library; nothing was added.") + (urow.albumId > 0 && urow.addedToAlbum ? " " + KI18n.i18nc("@info:status", "Added to the album.") : note);
                case UploadQueue.Failed:
                    return KI18n.i18nc("@info:status %1 is a reason", "Failed: %1", urow.message);
                default:
                    return KI18n.i18nc("@info:status", "Cancelled");
                }
            }

            RowButton {
                visible: urow.active
                icon.name: "dialog-cancel"
                text: KI18n.i18nc("@action:button", "Cancel")
                onClicked: page.uploads.cancel(urow.index)
            }
            RowButton {
                visible: urow.uploadState === UploadQueue.Failed || urow.uploadState === UploadQueue.Cancelled
                icon.name: "view-refresh"
                text: KI18n.i18nc("@action:button", "Try Again")
                enabled: App.writes.uploadReason === ""
                onClicked: page.uploads.retry(urow.index)
            }
        }
    }
}
