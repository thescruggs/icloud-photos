// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import QtQuick.Window
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// The full-screen viewer, pushed as a layer over the library. It walks the
// same list the grid shows (App.photos); App.viewer holds the current item.
// Keys: Left/Right (or swipe) previous/next, Home/End, Escape back (or out
// of full screen), F full screen, I details, Space play/pause (Live Photo:
// play it), M mute, +/-/0 zoom, Ctrl+D download, . (period) favorite.
Kirigami.Page {
    id: page

    objectName: "viewerPage"

    readonly property ViewerController viewer: App.viewer
    readonly property ViewerItem currentItem: list.currentItem as ViewerItem
    readonly property bool isLocal: viewer.localPath !== ""
    readonly property bool isVideo: viewer.mediaKind === 1
    readonly property bool isLive: viewer.mediaKind === 2
    readonly property bool fullScreen: Window.window !== null && Window.window.visibility === Window.FullScreen
    readonly property bool downloading: viewer.downloadState === DownloadManager.Downloading || viewer.downloadState === DownloadManager.Queued
    // Write state of the current item (busyRevision re-evaluates the calls).
    readonly property int writeRevision: App.writes.busyRevision + (App.writes.enabled ? 1 : 0)
    readonly property string favoriteReason: writeRevision >= 0 ? App.writes.reasonForZone(WriteController.Favorite, viewer.zone) : ""
    readonly property bool favoriteBusy: writeRevision >= 0 && App.writes.isAssetBusy(viewer.assetId)
    readonly property var currentAlbumId: App.currentView.startsWith("album:") ? Number(App.currentView.substring(6)) : 0
    readonly property string removeReason: currentAlbumId > 0 && writeRevision >= 0 ? App.writes.reasonForAlbum(WriteController.RemoveFromAlbum, currentAlbumId) : ""
    readonly property string albumReason: writeRevision >= 0 ? App.writes.reasonForZone(WriteController.AddToAlbum, viewer.zone) : ""
    readonly property AlbumDialogs albumDialogs: (Window.window as Main)?.albumDialogs ?? null
    property bool detailsVisible: false
    property bool videoMuted: false
    property bool liveMuted: true
    property bool livePlaying: false
    // The list follows the viewer only once it was put on the viewer's item
    // (while it is built it walks through row 0).
    property bool listReady: false

    function toggleFullScreen(): void {
        const w = page.Window.window;
        if (!w) {
            return;
        }
        if (w.visibility === Window.FullScreen) {
            w.showNormal();
        } else {
            w.showFullScreen();
        }
    }

    function download(): void {
        if (viewer.assetId > 0) {
            App.downloads.downloadAssets([viewer.assetId]);
        }
    }

    function toggleFavorite(): void {
        // A refused call says why (passive message).
        if (viewer.assetId > 0 && !favoriteBusy) {
            App.writes.setFavorite(viewer.assetId, !viewer.favorite);
        }
    }

    function back(): void {
        if (fullScreen) {
            toggleFullScreen();
        }
        viewer.close();
    }

    title: viewer.details.fileName ?? ""
    padding: 0
    globalToolBarStyle: fullScreen ? Kirigami.ApplicationHeaderStyle.None : Kirigami.ApplicationHeaderStyle.ToolBar

    actions: [
        Kirigami.Action {
            objectName: "viewerFavoriteAction"
            text: page.viewer.favorite ? KI18n.i18nc("@action:intoolbar", "Unfavorite") : KI18n.i18nc("@action:intoolbar", "Favorite")
            icon.name: page.favoriteBusy ? "content-loading-symbolic" : (page.viewer.favorite ? "starred-symbolic" : "non-starred-symbolic")
            checkable: true
            checked: page.viewer.favorite
            displayHint: Kirigami.DisplayHint.IconOnly | Kirigami.DisplayHint.KeepVisible
            enabled: page.favoriteReason === "" && !page.favoriteBusy && page.viewer.assetId > 0
            tooltip: {
                if (page.favoriteReason !== "") {
                    return page.favoriteReason;
                }
                if (page.favoriteBusy) {
                    return KI18n.i18nc("@info:tooltip", "Waiting for iCloud…");
                }
                return page.viewer.favorite ? KI18n.i18nc("@info:tooltip", "Remove from Favorites (.)") : KI18n.i18nc("@info:tooltip", "Add to Favorites (.)");
            }
            // The flag follows the server: undo the toggle's own change of checked.
            onTriggered: {
                checked = Qt.binding(() => page.viewer.favorite);
                page.toggleFavorite();
            }
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Play Live Photo")
            icon.name: "media-playback-start"
            visible: page.isLive
            checkable: true
            checked: page.livePlaying
            onTriggered: page.livePlaying = checked
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Download")
            icon.name: "download"
            visible: !page.isLocal
            enabled: !page.downloading && page.viewer.assetId > 0
            shortcut: "Ctrl+D"
            onTriggered: page.download()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Open")
            icon.name: "document-open"
            visible: page.isLocal
            displayHint: Kirigami.DisplayHint.KeepVisible
            onTriggered: App.openFile(page.viewer.localPath)
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Show in Folder")
            icon.name: "folder-open"
            visible: page.isLocal
            onTriggered: App.showInFolder(page.viewer.localPath)
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Zoom Out")
            icon.name: "zoom-out"
            displayHint: Kirigami.DisplayHint.IconOnly
            visible: !page.isVideo
            enabled: page.currentItem !== null && page.currentItem.zoomed
            onTriggered: page.currentItem.zoomOut()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Zoom In")
            icon.name: "zoom-in"
            displayHint: Kirigami.DisplayHint.IconOnly
            visible: !page.isVideo
            enabled: page.currentItem !== null && page.currentItem.zoom < page.currentItem.maxZoom
            onTriggered: page.currentItem.zoomIn()
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Details")
            icon.name: "documentinfo"
            checkable: true
            checked: page.detailsVisible
            displayHint: Kirigami.DisplayHint.IconOnly
            tooltip: KI18n.i18nc("@info:tooltip", "Show details (I)")
            onTriggered: page.detailsVisible = checked
        },
        Kirigami.Action {
            objectName: "viewerAddToAlbumAction"
            text: KI18n.i18nc("@action:intoolbar", "Add to Album…")
            icon.name: "folder-image"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            visible: App.writes.allowed
            enabled: page.albumReason === "" && page.albumDialogs !== null && page.viewer.assetId > 0
            tooltip: page.albumReason
            onTriggered: page.albumDialogs.addToAlbum([page.viewer.assetId], page.viewer.zone)
        },
        Kirigami.Action {
            objectName: "viewerRemoveFromAlbumAction"
            text: KI18n.i18nc("@action:intoolbar", "Remove from Album")
            icon.name: "list-remove"
            displayHint: Kirigami.DisplayHint.AlwaysHide
            visible: App.writes.allowed && page.currentAlbumId > 0
            enabled: page.removeReason === "" && page.viewer.assetId > 0
            tooltip: page.removeReason !== "" ? page.removeReason : KI18n.i18nc("@info:tooltip", "The photo stays in your library")
            onTriggered: App.writes.removeFromAlbum(page.currentAlbumId, [page.viewer.assetId])
        },
        Kirigami.Action {
            text: KI18n.i18nc("@action:intoolbar", "Full Screen")
            icon.name: page.fullScreen ? "view-restore" : "view-fullscreen"
            checkable: true
            checked: page.fullScreen
            displayHint: Kirigami.DisplayHint.IconOnly
            tooltip: KI18n.i18nc("@info:tooltip", "Full screen (F)")
            onTriggered: page.toggleFullScreen()
        }
    ]

    // The layer's own back button removes the page without asking the viewer.
    Component.onDestruction: {
        if (App.viewer.active) {
            App.viewer.close();
        }
    }

    Component.onCompleted: {
        list.currentIndex = viewer.currentIndex;
        list.positionViewAtIndex(Math.max(0, viewer.currentIndex), ListView.Beginning);
        listReady = true;
        focusScope.forceActiveFocus();
    }

    Connections {
        target: page.viewer
        function onCurrentIndexChanged(): void {
            if (list.currentIndex !== page.viewer.currentIndex && page.viewer.currentIndex >= 0) {
                list.currentIndex = page.viewer.currentIndex;
            }
        }
        function onCurrentChanged(): void {
            page.livePlaying = false;
        }
    }

    FocusScope {
        id: focusScope

        anchors.fill: parent
        focus: true

        Keys.onPressed: event => {
            const item = page.currentItem;
            switch (event.key) {
            case Qt.Key_Left:
                if (Application.layoutDirection === Qt.RightToLeft) {
                    page.viewer.next();
                } else {
                    page.viewer.previous();
                }
                break;
            case Qt.Key_Right:
                if (Application.layoutDirection === Qt.RightToLeft) {
                    page.viewer.previous();
                } else {
                    page.viewer.next();
                }
                break;
            case Qt.Key_PageUp:
                page.viewer.previous();
                break;
            case Qt.Key_PageDown:
                page.viewer.next();
                break;
            case Qt.Key_Home:
                page.viewer.currentIndex = 0;
                break;
            case Qt.Key_End:
                page.viewer.currentIndex = page.viewer.count - 1;
                break;
            case Qt.Key_Escape:
            case Qt.Key_Back:
                if (page.fullScreen) {
                    page.toggleFullScreen();
                } else {
                    page.back();
                }
                break;
            case Qt.Key_F:
                if (event.modifiers !== Qt.NoModifier) {
                    event.accepted = false;
                    return;
                }
                page.toggleFullScreen();
                break;
            case Qt.Key_Period:
                if (event.modifiers !== Qt.NoModifier) {
                    event.accepted = false;
                    return;
                }
                page.toggleFavorite();
                break;
            case Qt.Key_I:
                if (event.modifiers !== Qt.NoModifier) {
                    event.accepted = false;
                    return;
                }
                page.detailsVisible = !page.detailsVisible;
                break;
            case Qt.Key_M:
                if (page.isLive) {
                    page.liveMuted = !page.liveMuted;
                } else {
                    page.videoMuted = !page.videoMuted;
                }
                break;
            case Qt.Key_Space:
                if (page.isVideo && item) {
                    item.togglePlay();
                } else if (page.isLive) {
                    page.livePlaying = !page.livePlaying;
                }
                break;
            case Qt.Key_Plus:
            case Qt.Key_Equal:
                if (item) {
                    item.zoomIn();
                }
                break;
            case Qt.Key_Minus:
                if (item) {
                    item.zoomOut();
                }
                break;
            case Qt.Key_0:
                if (item) {
                    item.fit();
                }
                break;
            default:
                event.accepted = false;
                return;
            }
            event.accepted = true;
        }

        RowLayout {
            anchors.fill: parent
            spacing: 0

            Rectangle {
                id: stage

                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
                Kirigami.Theme.inherit: false
                color: Kirigami.Theme.backgroundColor

                ListView {
                    id: list

                    objectName: "viewerList"
                    anchors.fill: parent
                    orientation: ListView.Horizontal
                    model: App.photos
                    snapMode: ListView.SnapOneItem
                    highlightRangeMode: ListView.StrictlyEnforceRange
                    highlightMoveDuration: Kirigami.Units.shortDuration
                    highlightMoveVelocity: -1
                    boundsBehavior: Flickable.StopAtBounds
                    cacheBuffer: width // the neighbours on both sides are built (and their pictures loaded) ahead
                    interactive: !(page.currentItem !== null && page.currentItem.zoomed)
                    keyNavigationEnabled: false
                    activeFocusOnTab: false
                    reuseItems: false

                    onCurrentIndexChanged: {
                        if (page.listReady && currentIndex >= 0 && currentIndex !== page.viewer.currentIndex) {
                            page.viewer.currentIndex = currentIndex;
                        }
                    }

                    delegate: ViewerItem {
                        width: list.width
                        height: list.height
                        isCurrent: ListView.isCurrentItem
                        videoMuted: page.videoMuted
                        liveMuted: page.liveMuted
                        livePlaying: page.livePlaying
                        originalWidth: isCurrent ? page.viewer.originalWidth : 0
                        originalHeight: isCurrent ? page.viewer.originalHeight : 0
                        onLiveFinished: page.livePlaying = false
                        onLiveRequested: page.livePlaying = true
                        onVideoMutedToggled: page.videoMuted = !page.videoMuted
                    }
                }

                // Previous / next.
                QQC2.RoundButton {
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.margins: Kirigami.Units.largeSpacing
                    visible: page.viewer.currentIndex > 0 && !page.isVideo
                    icon.name: Application.layoutDirection === Qt.RightToLeft ? "go-next" : "go-previous"
                    text: KI18n.i18nc("@action:button", "Previous")
                    display: QQC2.AbstractButton.IconOnly
                    opacity: hovered ? 1 : 0.6
                    focusPolicy: Qt.NoFocus
                    onClicked: page.viewer.previous()
                    QQC2.ToolTip.text: text
                    QQC2.ToolTip.visible: hovered
                    QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                }

                QQC2.RoundButton {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.margins: Kirigami.Units.largeSpacing
                    visible: page.viewer.currentIndex < page.viewer.count - 1 && !page.isVideo
                    icon.name: Application.layoutDirection === Qt.RightToLeft ? "go-previous" : "go-next"
                    text: KI18n.i18nc("@action:button", "Next")
                    display: QQC2.AbstractButton.IconOnly
                    opacity: hovered ? 1 : 0.6
                    focusPolicy: Qt.NoFocus
                    onClicked: page.viewer.next()
                    QQC2.ToolTip.text: text
                    QQC2.ToolTip.visible: hovered
                    QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                }

                // Badges: Live, downloaded.
                Row {
                    anchors.left: parent.left
                    anchors.top: parent.top
                    anchors.margins: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.Button {
                        visible: page.isLive
                        icon.name: "media-playback-start"
                        text: KI18n.i18nc("@action:button short label for playing a Live Photo", "LIVE")
                        checkable: true
                        checked: page.livePlaying
                        focusPolicy: Qt.NoFocus
                        onToggled: page.livePlaying = checked
                        QQC2.ToolTip.text: KI18n.i18nc("@info:tooltip", "Play the Live Photo (Space), or press and hold the photo")
                        QQC2.ToolTip.visible: hovered
                        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                    }

                    QQC2.ToolButton {
                        visible: page.isLive
                        icon.name: page.liveMuted ? "audio-volume-muted" : "audio-volume-high"
                        text: page.liveMuted ? KI18n.i18nc("@action:button", "Unmute") : KI18n.i18nc("@action:button", "Mute")
                        display: QQC2.AbstractButton.IconOnly
                        focusPolicy: Qt.NoFocus
                        onClicked: page.liveMuted = !page.liveMuted
                        QQC2.ToolTip.text: text + " (M)"
                        QQC2.ToolTip.visible: hovered
                        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
                    }

                    Rectangle {
                        visible: page.isLocal
                        width: localRow.implicitWidth + Kirigami.Units.largeSpacing * 2
                        height: localRow.implicitHeight + Kirigami.Units.smallSpacing * 2
                        radius: Kirigami.Units.cornerRadius
                        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.75)
                        anchors.verticalCenter: parent.verticalCenter

                        RowLayout {
                            id: localRow

                            anchors.centerIn: parent
                            spacing: Kirigami.Units.smallSpacing

                            Kirigami.Icon {
                                Layout.preferredWidth: Kirigami.Units.iconSizes.small
                                Layout.preferredHeight: Kirigami.Units.iconSizes.small
                                source: "emblem-checked"
                            }
                            QQC2.Label {
                                text: KI18n.i18nc("@info:status the original is downloaded", "On this computer")
                                font: Kirigami.Theme.smallFont
                            }
                        }
                    }
                }

                QQC2.Label {
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Kirigami.Units.largeSpacing
                    visible: page.viewer.count > 0
                    leftPadding: Kirigami.Units.largeSpacing
                    rightPadding: Kirigami.Units.largeSpacing
                    topPadding: Kirigami.Units.smallSpacing
                    bottomPadding: Kirigami.Units.smallSpacing
                    text: KI18n.i18nc("@info position in the list, %1 current, %2 total", "%1 of %2",
                                      (page.viewer.currentIndex + 1).toLocaleString(Qt.locale(), "f", 0),
                                      page.viewer.count.toLocaleString(Qt.locale(), "f", 0))
                    font: Kirigami.Theme.smallFont
                    background: Rectangle {
                        radius: Kirigami.Units.cornerRadius
                        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.75)
                    }
                }

                // Download progress of the current item.
                QQC2.ProgressBar {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    visible: page.downloading
                    indeterminate: page.viewer.downloadState === DownloadManager.Queued
                    value: page.viewer.downloadProgress
                }
            }

            Kirigami.Separator {
                Layout.fillHeight: true
                visible: page.detailsVisible
            }

            DetailsPanel {
                objectName: "detailsPanel"
                Layout.fillHeight: true
                Layout.preferredWidth: Kirigami.Units.gridUnit * 18
                visible: page.detailsVisible
                viewer: page.viewer
                onDownloadRequested: page.download()
            }
        }
    }
}
