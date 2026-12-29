// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// The viewer's details side panel: what the library knows about the current item.
QQC2.ScrollView {
    id: panel

    required property ViewerController viewer
    readonly property var details: viewer.details
    readonly property int downloadState: details.downloadState ?? 0
    readonly property int queueState: viewer.downloadState

    signal downloadRequested()

    QQC2.ScrollBar.horizontal.policy: QQC2.ScrollBar.AlwaysOff
    contentWidth: availableWidth

    ColumnLayout {
        width: panel.availableWidth
        spacing: Kirigami.Units.largeSpacing

        Kirigami.Heading {
            Layout.fillWidth: true
            Layout.margins: Kirigami.Units.largeSpacing
            level: 3
            text: KI18n.i18nc("@title:group", "Details")
        }

        Kirigami.FormLayout {
            Layout.fillWidth: true
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            visible: panel.viewer.detailsLoaded
            wideMode: false

            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "File name:")
                Layout.fillWidth: true
                text: panel.details.fileName ?? ""
                wrapMode: Text.WrapAnywhere
                textFormat: Text.PlainText
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Date:")
                Layout.fillWidth: true
                text: panel.details.dateText ? KI18n.i18nc("@info date and time", "%1, %2", panel.details.dateText, panel.details.timeText) : KI18n.i18nc("@info", "Unknown")
                wrapMode: Text.Wrap
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Kind:")
                Layout.fillWidth: true
                text: (panel.details.kindText ?? "") + (panel.details.typeText ? " (" + panel.details.typeText + ")" : "")
                wrapMode: Text.Wrap
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Dimensions:")
                visible: text !== ""
                text: panel.details.dimensionsText ?? ""
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Duration:")
                visible: text !== ""
                text: panel.details.durationText ?? ""
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Size:")
                visible: text !== ""
                text: panel.details.sizeText ?? ""
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Location:")
                visible: text !== ""
                text: panel.details.locationText ?? ""
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Caption:")
                Layout.fillWidth: true
                visible: text !== ""
                text: panel.details.caption ?? ""
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Albums:")
                Layout.fillWidth: true
                visible: text !== ""
                text: (panel.details.albums ?? []).join(", ")
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Library:")
                Layout.fillWidth: true
                visible: panel.details.shared ?? false
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: (panel.details.sharedAlbum ?? false) ? KI18n.i18nc("@info %1 is an album name", "Shared album “%1” (read-only)", panel.details.sharedAlbumName ?? "")
                                                           : KI18n.i18nc("@info", "Shared Library")
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Download:")
                Layout.fillWidth: true
                visible: panel.details.sharedAlbum ?? false
                wrapMode: Text.Wrap
                font: Kirigami.Theme.smallFont
                text: (panel.details.copyKind ?? "") === "reduced" ? KI18n.i18nc("@info", "Shared album copy: a smaller version iCloud keeps for the album, not the original file")
                                                                   : KI18n.i18nc("@info", "Shared album copy: the file iCloud keeps for the album, which may not be the owner's original")
            }
            QQC2.Label {
                objectName: "downloadStateLabel"
                Kirigami.FormData.label: (panel.details.sharedAlbum ?? false) ? KI18n.i18nc("@label", "Shared album copy:") : KI18n.i18nc("@label", "Original:")
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: {
                    if (panel.queueState === DownloadManager.Downloading) {
                        return KI18n.i18nc("@info download state", "Downloading… %1%", Math.round(panel.viewer.downloadProgress * 100));
                    }
                    if (panel.queueState === DownloadManager.Queued) {
                        return KI18n.i18nc("@info download state", "Waiting to download");
                    }
                    if (panel.queueState === DownloadManager.Failed) {
                        return KI18n.i18nc("@info download state", "Download failed");
                    }
                    switch (panel.downloadState) {
                    case 1:
                        return (panel.details.localStale ?? false) ? KI18n.i18nc("@info download state", "On this computer (changed in iCloud since)")
                                                                   : KI18n.i18nc("@info download state", "On this computer");
                    case 2:
                        return KI18n.i18nc("@info download state", "Downloaded, but the file is gone");
                    default:
                        return KI18n.i18nc("@info download state", "Only in iCloud");
                    }
                }
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Saved as:")
                Layout.fillWidth: true
                visible: panel.viewer.localPath !== ""
                text: panel.viewer.localPath
                wrapMode: Text.WrapAnywhere
                textFormat: Text.PlainText
                font: Kirigami.Theme.smallFont
            }
            QQC2.Label {
                Kirigami.FormData.label: KI18n.i18nc("@label", "Error:")
                Layout.fillWidth: true
                visible: panel.queueState === DownloadManager.Failed
                text: App.downloads.errorOf(panel.viewer.assetId)
                wrapMode: Text.Wrap
                color: Kirigami.Theme.negativeTextColor
            }
        }

        RowLayout {
            Layout.margins: Kirigami.Units.largeSpacing
            spacing: Kirigami.Units.smallSpacing
            visible: panel.viewer.detailsLoaded

            QQC2.Button {
                visible: panel.viewer.localPath === "" && panel.queueState !== DownloadManager.Downloading && panel.queueState !== DownloadManager.Queued
                icon.name: "download"
                text: panel.queueState === DownloadManager.Failed ? KI18n.i18nc("@action:button", "Try Again") : KI18n.i18nc("@action:button", "Download")
                onClicked: panel.downloadRequested()
            }
            QQC2.Button {
                visible: panel.viewer.localPath !== ""
                icon.name: "document-open"
                text: KI18n.i18nc("@action:button", "Open")
                onClicked: App.openFile(panel.viewer.localPath)
            }
            QQC2.Button {
                visible: panel.viewer.localPath !== ""
                icon.name: "folder-open"
                text: KI18n.i18nc("@action:button", "Show in Folder")
                onClicked: App.showInFolder(panel.viewer.localPath)
            }
        }

        QQC2.BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: !panel.viewer.detailsLoaded
            running: visible
        }
    }
}
