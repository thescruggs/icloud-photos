// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

Kirigami.ScrollablePage {
    id: page

    required property AccountController account

    readonly property bool busy: account.status === AccountController.SigningIn

    title: KI18n.i18nc("@title:page", "Sign In")

    function submit(): void {
        if (!signInButton.enabled) {
            return;
        }
        // Hand the password over and forget it here at once.
        const password = passwordField.text;
        passwordField.text = "";
        page.account.signIn(appleIdField.text, password);
    }

    Component.onCompleted: {
        appleIdField.text = account.appleId;
        if (appleIdField.text.length > 0) {
            passwordField.forceActiveFocus();
        } else {
            appleIdField.forceActiveFocus();
        }
    }

    ColumnLayout {
        id: column

        spacing: Kirigami.Units.largeSpacing

        Item {
            Layout.preferredHeight: Kirigami.Units.gridUnit * 2
        }

        Kirigami.Icon {
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: Kirigami.Units.iconSizes.huge
            implicitHeight: Kirigami.Units.iconSizes.huge
            source: "folder-cloud"
        }

        Kirigami.Heading {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: KI18n.i18nc("@title", "Sign in to iCloud")
        }

        QQC2.Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: KI18n.i18nc("@info", "Use your Apple Account to browse and download your iCloud Photos.")
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            type: Kirigami.MessageType.Error
            visible: text.length > 0
            text: page.account.errorText
            actions: [
                Kirigami.Action {
                    // Only offered for failures that need no password (restoring a saved session).
                    visible: page.account.canRetry
                    text: KI18n.i18nc("@action:button", "Try Again")
                    icon.name: "view-refresh"
                    onTriggered: page.account.retry()
                }
            ]
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            type: Kirigami.MessageType.Warning
            visible: text.length > 0
            text: page.account.lockoutWarning
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            type: Kirigami.MessageType.Warning
            visible: text.length > 0
            text: page.account.walletError
        }

        Kirigami.FormLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter

            QQC2.TextField {
                id: appleIdField

                Kirigami.FormData.label: KI18n.i18nc("@label:textbox", "Apple ID:")
                Layout.fillWidth: true
                enabled: !page.busy
                placeholderText: KI18n.i18nc("@info:placeholder", "Email or phone number")
                inputMethodHints: Qt.ImhEmailCharactersOnly | Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: passwordField.forceActiveFocus()
            }

            Kirigami.PasswordField {
                id: passwordField

                Kirigami.FormData.label: KI18n.i18nc("@label:textbox", "Password:")
                Layout.fillWidth: true
                enabled: !page.busy
                onAccepted: page.submit()
            }
        }

        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            spacing: Kirigami.Units.largeSpacing

            QQC2.Button {
                id: signInButton

                text: KI18n.i18nc("@action:button", "Sign In")
                icon.name: "go-next"
                highlighted: true
                enabled: !page.busy && appleIdField.text.trim().length > 0 && passwordField.text.length > 0
                onClicked: page.submit()
            }

            QQC2.Button {
                visible: page.busy
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onClicked: page.account.cancel()
            }

            QQC2.BusyIndicator {
                visible: page.busy
                running: visible
                Layout.preferredHeight: signInButton.implicitHeight
                Layout.preferredWidth: signInButton.implicitHeight
            }
        }

        QQC2.Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Kirigami.Units.largeSpacing
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            font: Kirigami.Theme.smallFont
            color: Kirigami.Theme.disabledTextColor
            text: KI18n.i18nc("@info",
                              "Your password is sent only to Apple and is never stored. Nimbus Photos is an unofficial app and is not made by or affiliated with Apple.")
        }
    }
}
