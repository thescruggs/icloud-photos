// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

Kirigami.ScrollablePage {
    id: page

    required property AccountController account

    readonly property bool verifying: account.status === AccountController.VerifyingCode
    readonly property var phones: account.trustedPhoneNumbers

    title: KI18n.i18nc("@title:page", "Verification Code")

    function submit(): void {
        if (codeField.text.length === page.account.codeLength && !page.verifying) {
            page.account.submitCode(codeField.text);
        }
    }

    Component.onCompleted: codeField.forceActiveFocus()

    Connections {
        target: page.account
        function onCodeRejected(): void {
            codeField.text = "";
            codeField.forceActiveFocus();
        }
    }

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Item {
            Layout.preferredHeight: Kirigami.Units.gridUnit * 2
        }

        Kirigami.Icon {
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: Kirigami.Units.iconSizes.huge
            implicitHeight: Kirigami.Units.iconSizes.huge
            source: "security-high"
        }

        Kirigami.Heading {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: KI18n.i18nc("@title", "Enter the verification code")
        }

        QQC2.Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: page.account.codeSentBySms
                  ? KI18n.i18nc("@info", "Enter the code from the text message.")
                  : (page.account.appleId.length > 0
                     ? KI18n.i18nc("@info %1 is an Apple ID", "A code was sent to your Apple devices. Enter it to finish signing in as %1.", page.account.appleId)
                     : KI18n.i18nc("@info", "A code was sent to your Apple devices. Enter it to finish signing in."))
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            type: Kirigami.MessageType.Error
            visible: text.length > 0
            text: page.account.errorText
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 22
            Layout.alignment: Qt.AlignHCenter
            type: Kirigami.MessageType.Positive
            visible: text.length > 0
            text: page.account.infoText
        }

        QQC2.TextField {
            id: codeField

            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Kirigami.Units.gridUnit * 10
            horizontalAlignment: Text.AlignHCenter
            font.pointSize: Kirigami.Theme.defaultFont.pointSize * 1.8
            font.letterSpacing: Kirigami.Units.smallSpacing
            maximumLength: page.account.codeLength
            enabled: !page.verifying
            inputMethodHints: Qt.ImhDigitsOnly | Qt.ImhNoPredictiveText
            validator: RegularExpressionValidator {
                regularExpression: /[0-9]*/
            }
            Accessible.name: KI18n.i18nc("@label:textbox", "Verification code")
            // Submit as soon as the last digit is typed.
            onTextChanged: page.submit()
            onAccepted: page.submit()
        }

        QQC2.BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: page.verifying
            running: visible
        }

        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            spacing: Kirigami.Units.largeSpacing

            QQC2.Button {
                id: smsButton

                visible: page.phones.length > 0
                enabled: !page.verifying
                icon.name: "smartphone"
                text: page.phones.length === 1
                      ? KI18n.i18nc("@action:button %1 is a partly hidden phone number", "Text a Code to %1", page.phones[0].number)
                      : KI18n.i18nc("@action:button", "Text Me a Code…")
                onClicked: {
                    if (page.phones.length === 1) {
                        page.account.requestSmsCode(page.phones[0].id);
                    } else {
                        phoneMenu.popup(smsButton, 0, smsButton.height);
                    }
                }

                QQC2.Menu {
                    id: phoneMenu

                    Instantiator {
                        model: page.phones
                        delegate: QQC2.MenuItem {
                            required property var modelData
                            text: modelData.number
                            onTriggered: page.account.requestSmsCode(modelData.id)
                        }
                        onObjectAdded: (index, object) => phoneMenu.insertItem(index, object as QQC2.MenuItem)
                        onObjectRemoved: (index, object) => phoneMenu.removeItem(object as QQC2.MenuItem)
                    }
                }
            }

            QQC2.Button {
                text: KI18n.i18nc("@action:button", "Cancel")
                icon.name: "dialog-cancel"
                onClicked: page.account.cancel()
            }
        }
    }
}
