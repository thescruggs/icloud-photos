// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Dialogs
import org.kde.ki18n

// A folder chooser (the platform's dialog) for local paths.
Item {
    id: picker

    property string currentFolder
    signal accepted(string folder)

    function open(): void {
        dialog.currentFolder = "file://" + currentFolder;
        dialog.open();
    }

    FolderDialog {
        id: dialog

        title: KI18n.i18nc("@title:window", "Choose the Download Folder")
        onAccepted: picker.accepted(decodeURIComponent(selectedFolder.toString().replace(/^file:\/\//, "")))
    }
}
