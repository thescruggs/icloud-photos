// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// Inline sync status in the page footer. Hidden while idle without errors.
QQC2.ToolBar {
    id: bar

    required property SyncStatus status

    readonly property bool syncing: status.state === SyncStatus.Syncing
    readonly property bool offline: status.state === SyncStatus.Offline
    readonly property bool failed: status.state === SyncStatus.Error || offline
    readonly property bool preparing: status.preparing

    visible: syncing || failed || preparing
    position: QQC2.ToolBar.Footer

    contentItem: RowLayout {
        spacing: Kirigami.Units.largeSpacing

        Kirigami.Icon {
            Layout.preferredWidth: Kirigami.Units.iconSizes.small
            Layout.preferredHeight: Kirigami.Units.iconSizes.small
            source: bar.offline ? "network-offline" : (bar.failed ? "dialog-warning" : (bar.preparing ? "content-loading-symbolic" : "folder-sync"))
        }

        QQC2.Label {
            Layout.fillWidth: !bar.syncing
            elide: Text.ElideRight
            text: {
                if (bar.offline) {
                    return KI18n.i18nc("@info:status", "Offline. Showing your library from the last sync.");
                }
                if (bar.preparing && !bar.syncing) {
                    return KI18n.i18nc("@info:status", "iCloud is still preparing your library. Nimbus Photos will check again later.");
                }
                if (bar.failed) {
                    return bar.status.lastError.length > 0 ? KI18n.i18nc("@info:status %1 is an error message", "Sync failed: %1", bar.status.lastError)
                                                           : KI18n.i18nc("@info:status", "Sync failed");
                }
                if (!bar.status.available) {
                    return KI18n.i18nc("@info:status", "Connecting to iCloud…");
                }
                if (bar.status.total > 0) {
                    return KI18n.i18nc("@info:status", "Syncing… %1 of %2", bar.status.indexed.toLocaleString(Qt.locale(), "f", 0),
                                       bar.status.total.toLocaleString(Qt.locale(), "f", 0));
                }
                return KI18n.i18nc("@info:status", "Syncing…");
            }
        }

        QQC2.ProgressBar {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 16
            visible: bar.syncing
            from: 0
            to: Math.max(1, bar.status.total)
            value: bar.status.indexed
            indeterminate: bar.status.total <= 0
        }

        Item {
            Layout.fillWidth: bar.syncing
        }

        QQC2.ToolButton {
            visible: bar.failed && bar.status.available
            text: KI18n.i18nc("@action:button", "Try Again")
            icon.name: "view-refresh"
            onClicked: bar.status.syncNow()
        }
    }
}
