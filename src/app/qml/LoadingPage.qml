// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n

// Shown while the saved session is read and validated. Stays blank for a
// moment so a quick restore goes straight to the library without a flash.
Kirigami.Page {
    id: page

    title: KI18n.i18nc("@title:page", "Nimbus Photos")
    globalToolBarStyle: Kirigami.ApplicationHeaderStyle.None

    Timer {
        id: delay
        interval: 600
        running: true
    }

    Kirigami.PlaceholderMessage {
        anchors.centerIn: parent
        width: parent.width - Kirigami.Units.gridUnit * 4
        visible: !delay.running
        text: KI18n.i18nc("@info:placeholder", "Connecting to iCloud…")

        QQC2.BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            running: parent.visible
        }
    }
}
