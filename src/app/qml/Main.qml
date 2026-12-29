// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

Kirigami.ApplicationWindow {
    id: root

    // Developer hooks (--demo-scroll-test); see main.cpp.
    property bool scrollTest: false
    property bool scrollRunning: false
    property real scrollSpeed: 3000

    readonly property AccountController account: App.account
    /// Album dialogs for every page (see AlbumDialogs).
    readonly property AlbumDialogs albumDialogs: albumDialogsItem
    // Which top-level page the state calls for. The restoring state shows an
    // empty page (unless the account's library is known), so a saved session
    // never flashes the sign-in form.
    // The library also shows while the saved session is checked or iCloud is
    // unreachable (App.libraryAvailable), so starting offline shows your photos.
    readonly property string wantedPage: {
        if (!account || App.libraryAvailable) {
            return "library";
        }
        switch (account.status) {
        case AccountController.Restoring:
            return "loading";
        case AccountController.AwaitingCode:
        case AccountController.VerifyingCode:
            return "twofactor";
        default:
            return "signin";
        }
    }

    title: App.demo ? KI18n.i18nc("@title:window", "Nimbus Photos (Demo)") : KI18n.i18nc("@title:window", "Nimbus Photos")

    minimumWidth: Kirigami.Units.gridUnit * 25
    minimumHeight: Kirigami.Units.gridUnit * 20
    width: Kirigami.Units.gridUnit * 60
    height: Kirigami.Units.gridUnit * 40

    onWantedPageChanged: showWantedPage()
    Component.onCompleted: Qt.callLater(showWantedPage)

    property string shownPage: ""
    property Kirigami.Page topPage: null

    function showWantedPage(): void {
        if (shownPage === wantedPage) {
            return;
        }
        shownPage = wantedPage;
        let component = libraryComponent;
        if (wantedPage === "loading") {
            component = loadingComponent;
        } else if (wantedPage === "signin") {
            component = signInComponent;
        } else if (wantedPage === "twofactor") {
            component = twoFactorComponent;
        }
        // Create the page with a visual parent ourselves (PageRow would use a
        // non-visual one and warn), and destroy the previous one explicitly.
        const page = component.createObject(root.pageStack) as Kirigami.Page;
        const previous = topPage;
        pageStack.clear();
        pageStack.push(page);
        topPage = page;
        if (previous) {
            previous.destroy();
        }
    }

    globalDrawer: Sidebar {
        // The viewer takes the whole window.
        shown: root.wantedPage === "library" && !App.viewer.active
        wide: root.wideScreen
        account: root.account
        dialogs: albumDialogsItem
    }

    AlbumDialogs {
        id: albumDialogsItem
    }

    // Outcomes of write actions (failures, partial failures, a created album).
    Connections {
        target: App.writes
        function onMessage(text: string, error: bool): void {
            root.showPassiveNotification(text, error ? "long" : "short");
        }
    }

    Component {
        id: loadingComponent
        LoadingPage {}
    }

    Component {
        id: signInComponent
        SignInPage {
            account: root.account
        }
    }

    Component {
        id: twoFactorComponent
        TwoFactorPage {
            account: root.account
        }
    }

    Component {
        id: libraryComponent
        LibraryPage {
            scrollTest: root.scrollTest
            scrollSpeed: root.scrollSpeed
            onScrollRunningChanged: root.scrollRunning = scrollRunning
        }
    }
}
