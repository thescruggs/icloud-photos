// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import org.kde.kirigami as Kirigami
import org.kde.kirigamiaddons.formcard as FormCard
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// Settings, stored with KConfig and applied at once (see AppSettings).
FormCard.FormCardPage {
    id: settingsPage

    objectName: "settingsPage"

    readonly property AppSettings settings: App.settings

    function sizeText(bytes: real): string {
        return Qt.locale().formattedDataSize(bytes, 1, Locale.DataSizeTraditionalFormat);
    }

    title: KI18n.i18nc("@title:settingsPage", "Settings")

    Component.onCompleted: App.refreshCacheUsage()

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "Downloads")
    }

    FormCard.FormCard {
        FormCard.FormTextDelegate {
            id: folderText

            text: KI18n.i18nc("@label", "Download folder")
            description: settingsPage.settings.downloadFolder
            textItem.wrapMode: Text.Wrap
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormButtonDelegate {
            id: chooseFolder

            text: KI18n.i18nc("@action:button", "Choose Folder…")
            icon.name: "document-open-folder"
            onClicked: folderDialog.open()
        }

        FormCard.FormDelegateSeparator {
            visible: resetFolder.visible
        }

        FormCard.FormButtonDelegate {
            id: resetFolder

            visible: settingsPage.settings.downloadFolder !== settingsPage.settings.defaultDownloadFolder
            text: KI18n.i18nc("@action:button", "Use Default Folder")
            description: settingsPage.settings.defaultDownloadFolder
            icon.name: "edit-undo"
            onClicked: settingsPage.settings.downloadFolder = ""
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormButtonDelegate {
            text: KI18n.i18nc("@action:button", "Open Download Folder")
            icon.name: "folder-open"
            onClicked: App.openDownloadFolder()
        }
    }

    FormCard.FormSectionText {
        text: KI18n.i18nc("@info", "Downloads are the unmodified originals, in folders by year and month. A Live Photo's video is saved next to its photo. Items of shared albums are the copies iCloud keeps for the album, saved in “Shared Albums/<album name>”.")
    }

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "Thumbnail Cache")
    }

    FormCard.FormCard {
        FormCard.FormSpinBoxDelegate {
            id: cacheLimit

            label: KI18n.i18nc("@label:spinbox", "Maximum size")
            from: 256
            to: 512 * 1024
            stepSize: 256
            value: settingsPage.settings.cacheLimitMiB
            textFromValue: (value, locale) => settingsPage.sizeText(value * 1024 * 1024)
            valueFromText: (text, locale) => Math.round(Number.fromLocaleString(locale, text.replace(/[^0-9.,]/g, "")) * 1024)
            onValueChanged: settingsPage.settings.cacheLimitMiB = value
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormTextDelegate {
            text: KI18n.i18nc("@label", "In use")
            description: KI18n.i18ncp("@info %2 is a size", "%2 in %1 file", "%2 in %1 files", App.cacheEntries, settingsPage.sizeText(App.cacheUsage))
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormButtonDelegate {
            text: KI18n.i18nc("@action:button", "Clear Cache")
            description: KI18n.i18nc("@info", "Thumbnails are fetched again as you scroll.")
            icon.name: "edit-clear"
            enabled: App.cacheEntries > 0
            onClicked: clearDialog.open()
        }
    }

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "Library")
    }

    FormCard.FormCard {
        FormCard.FormComboBoxDelegate {
            text: KI18n.i18nc("@label:listbox", "Thumbnail size")
            model: [
                KI18n.i18nc("@item:inlistbox thumbnail size", "Tiny"),
                KI18n.i18nc("@item:inlistbox thumbnail size", "Small"),
                KI18n.i18nc("@item:inlistbox thumbnail size", "Medium"),
                KI18n.i18nc("@item:inlistbox thumbnail size", "Large"),
                KI18n.i18nc("@item:inlistbox thumbnail size", "Larger"),
                KI18n.i18nc("@item:inlistbox thumbnail size", "Huge")
            ]
            currentIndex: settingsPage.settings.gridZoom
            onActivated: index => settingsPage.settings.gridZoom = index
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormComboBoxDelegate {
            id: syncBox

            readonly property list<int> minutes: [0, 5, 15, 30, 60, 180]

            text: KI18n.i18nc("@label:listbox", "Check iCloud for changes")
            model: [
                KI18n.i18nc("@item:inlistbox sync interval", "Only when I ask"),
                KI18n.i18nc("@item:inlistbox sync interval", "Every 5 minutes"),
                KI18n.i18nc("@item:inlistbox sync interval", "Every 15 minutes"),
                KI18n.i18nc("@item:inlistbox sync interval", "Every 30 minutes"),
                KI18n.i18nc("@item:inlistbox sync interval", "Every hour"),
                KI18n.i18nc("@item:inlistbox sync interval", "Every 3 hours")
            ]
            currentIndex: Math.max(0, minutes.indexOf(settingsPage.settings.syncIntervalMinutes))
            onActivated: index => settingsPage.settings.syncIntervalMinutes = syncBox.minutes[index]
        }
    }

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "Changes to iCloud")
    }

    FormCard.FormCard {
        FormCard.FormSwitchDelegate {
            id: allowChanges

            objectName: "allowChangesSwitch"
            text: KI18n.i18nc("@option:check", "Allow changes to my iCloud library")
            description: KI18n.i18nc("@info", "Favorites, albums and uploads. Changes reach all your devices.")
            checked: settingsPage.settings.allowLibraryChanges
            onToggled: settingsPage.settings.allowLibraryChanges = checked
        }
    }

    FormCard.FormSectionText {
        text: KI18n.i18nc("@info", "These features use an unofficial interface to iCloud that Apple may change at any time; viewing and downloading work without them.")
    }

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "Videos")
    }

    FormCard.FormCard {
        FormCard.FormRadioDelegate {
            text: KI18n.i18nc("@option:radio", "Stream in better quality")
            description: KI18n.i18nc("@info", "The medium version iCloud keeps for streaming")
            checked: !settingsPage.settings.preferSmallVideo
            onToggled: {
                if (checked) {
                    settingsPage.settings.preferSmallVideo = false;
                }
            }
        }

        FormCard.FormRadioDelegate {
            text: KI18n.i18nc("@option:radio", "Stream with less data")
            description: KI18n.i18nc("@info", "The small version; downloaded videos always play in full quality")
            checked: settingsPage.settings.preferSmallVideo
            onToggled: {
                if (checked) {
                    settingsPage.settings.preferSmallVideo = true;
                }
            }
        }
    }

    FormCard.FormHeader {
        title: KI18n.i18nc("@title:group", "About")
    }

    FormCard.FormCard {
        FormCard.FormButtonDelegate {
            text: KI18n.i18nc("@action:button", "About Nimbus Photos")
            icon.name: "help-about"
            onClicked: (settingsPage.Kirigami.PageStack.pageStack as Kirigami.PageRow).layers.push(aboutComponent)
        }

        FormCard.FormDelegateSeparator {}

        FormCard.FormButtonDelegate {
            text: KI18n.i18nc("@action:button", "About KDE")
            icon.name: "kde"
            onClicked: (settingsPage.Kirigami.PageStack.pageStack as Kirigami.PageRow).layers.push(aboutKdeComponent)
        }
    }

    Component {
        id: aboutComponent

        FormCard.AboutPage {}
    }

    Component {
        id: aboutKdeComponent

        FormCard.AboutKDEPage {}
    }

    Kirigami.PromptDialog {
        id: clearDialog

        title: KI18n.i18nc("@title:dialog", "Clear the Thumbnail Cache?")
        subtitle: KI18n.i18nc("@info", "Thumbnails and previews are fetched from iCloud again when they are needed. Downloaded originals are not affected.")
        standardButtons: Kirigami.Dialog.NoButton
        customFooterActions: [
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Clear Cache")
                icon.name: "edit-clear"
                onTriggered: {
                    App.clearCache();
                    clearDialog.close();
                }
            },
            Kirigami.Action {
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onTriggered: clearDialog.close()
            }
        ]
    }

    FolderPicker {
        id: folderDialog

        currentFolder: settingsPage.settings.downloadFolder
        onAccepted: folder => settingsPage.settings.downloadFolder = folder
    }
}
