// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.ki18n

// One square cell of the grid. `info` is a map from GridRowsModel.cells:
// index, loaded, assetId, thumbnail, mediaKind, favorite, durationText,
// selected, screenshot, date, downloaded, localPath.
Item {
    id: cell

    property var info: null
    property int decodeSize: 256
    property bool showFocus: false
    /// The favorite toggle is offered (changes are allowed); it shows on hover and focus.
    property bool canFavorite: false
    /// Why the toggle is disabled for this item (empty = it works).
    property string favoriteReason: ""
    /// A favorite change of this item waits for iCloud.
    property bool busy: false

    readonly property int cellIndex: info ? info.index : -1
    readonly property bool loaded: info ? info.loaded : false
    readonly property bool selected: info ? info.selected : false
    // store::MediaKind: 0 photo, 1 video, 2 Live Photo.
    readonly property int mediaKind: info ? info.mediaKind : 0
    readonly property bool downloaded: info ? info.downloaded : false
    readonly property bool favorite: info ? info.favorite : false
    readonly property bool showToggle: loaded && canFavorite && (hover.hovered || showFocus || busy)

    signal clicked(int index, int modifiers)
    signal doubleClicked(int index)
    signal contextMenuRequested(int index)
    /// A left-button drag that started on this cell moved to (sceneX, sceneY).
    signal dragMoved(int index, real sceneX, real sceneY, int modifiers)
    signal dragFinished()
    signal favoriteToggled(int index)

    HoverHandler {
        id: hover
    }

    Accessible.role: Accessible.ListItem
    Accessible.name: {
        if (!loaded) {
            return KI18n.i18nc("@info accessible name of a cell still loading", "Loading");
        }
        const date = info.date ? info.date.toLocaleDateString(Qt.locale(), Locale.LongFormat) : "";
        if (mediaKind === 1) {
            return KI18n.i18nc("@info accessible name, %1 date, %2 duration", "Video, %1, %2", date, info.durationText);
        }
        if (mediaKind === 2) {
            return KI18n.i18nc("@info accessible name, %1 date", "Live Photo, %1", date);
        }
        return KI18n.i18nc("@info accessible name, %1 date", "Photo, %1", date);
    }
    Accessible.selected: selected

    Rectangle {
        id: frame

        anchors.fill: parent
        anchors.margins: 1
        color: Kirigami.Theme.alternateBackgroundColor

        Image {
            id: image

            anchors.fill: parent
            anchors.margins: cell.selected ? Kirigami.Units.smallSpacing * 2 : 0
            asynchronous: true
            cache: true
            fillMode: Image.PreserveAspectCrop
            sourceSize.width: cell.decodeSize
            sourceSize.height: cell.decodeSize
            source: cell.info && cell.info.thumbnail ? cell.info.thumbnail : ""
            // A 1x1 image means "no thumbnail available" (see ThumbnailBroker).
            readonly property bool unavailable: status === Image.Error || (status === Image.Ready && implicitWidth <= 1)

            visible: status === Image.Ready && !unavailable
        }

        Kirigami.Icon {
            anchors.centerIn: parent
            width: Kirigami.Units.iconSizes.medium
            height: width
            visible: cell.loaded && image.unavailable
            source: cell.mediaKind === 1 ? "emblem-videos-symbolic" : "emblem-photos-symbolic"
            color: Kirigami.Theme.disabledTextColor
            isMask: true
        }
    }

    // Badges sit on a translucent complementary background for contrast on any image.
    Rectangle {
        visible: cell.loaded && (cell.mediaKind === 1 || cell.mediaKind === 2)
        anchors {
            left: frame.left
            bottom: frame.bottom
            margins: Kirigami.Units.smallSpacing + (cell.selected ? Kirigami.Units.smallSpacing * 2 : 0)
        }
        width: badgeRow.implicitWidth + Kirigami.Units.smallSpacing * 2
        height: badgeRow.implicitHeight + Kirigami.Units.smallSpacing
        radius: Kirigami.Units.cornerRadius
        Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
        Kirigami.Theme.inherit: false
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.65)

        Row {
            id: badgeRow

            anchors.centerIn: parent
            spacing: Kirigami.Units.smallSpacing

            Kirigami.Icon {
                anchors.verticalCenter: parent.verticalCenter
                width: Kirigami.Units.iconSizes.small
                height: width
                source: "media-playback-start"
                visible: cell.mediaKind === 1
                color: Kirigami.Theme.textColor
                isMask: true
            }

            QQC2.Label {
                anchors.verticalCenter: parent.verticalCenter
                font: Kirigami.Theme.smallFont
                color: Kirigami.Theme.textColor
                text: cell.mediaKind === 1 ? (cell.info ? cell.info.durationText : "") : KI18n.i18nc("@info:badge short label for a Live Photo", "LIVE")
            }
        }
    }

    Rectangle {
        visible: cell.loaded && cell.favorite && !cell.showToggle
        anchors {
            right: frame.right
            bottom: frame.bottom
            margins: Kirigami.Units.smallSpacing + (cell.selected ? Kirigami.Units.smallSpacing * 2 : 0)
        }
        width: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 2
        height: width
        radius: width / 2
        Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
        Kirigami.Theme.inherit: false
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.65)

        Kirigami.Icon {
            anchors.centerIn: parent
            width: Kirigami.Units.iconSizes.small
            height: width
            source: "starred-symbolic"
            color: Kirigami.Theme.textColor
            isMask: true
            Accessible.name: KI18n.i18nc("@info accessible", "Favorite")
        }
    }

    // The original is on this computer.
    Rectangle {
        visible: cell.loaded && cell.downloaded
        anchors {
            left: frame.left
            top: frame.top
            margins: Kirigami.Units.smallSpacing + (cell.selected ? Kirigami.Units.smallSpacing * 2 : 0)
        }
        width: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 2
        height: width
        radius: width / 2
        Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
        Kirigami.Theme.inherit: false
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.65)

        Kirigami.Icon {
            anchors.centerIn: parent
            width: Kirigami.Units.iconSizes.small
            height: width
            source: "computer-symbolic"
            color: Kirigami.Theme.textColor
            isMask: true
            Accessible.name: KI18n.i18nc("@info accessible", "Downloaded")
        }
    }

    // Selection: a highlight frame and a check mark.
    Rectangle {
        anchors.fill: frame
        visible: cell.selected
        color: "transparent"
        border.width: Kirigami.Units.smallSpacing
        border.color: Kirigami.Theme.highlightColor
    }

    Rectangle {
        visible: cell.selected
        anchors {
            top: frame.top
            right: frame.right
            margins: Kirigami.Units.smallSpacing * 3
        }
        width: Kirigami.Units.iconSizes.smallMedium
        height: width
        radius: width / 2
        color: Kirigami.Theme.highlightColor

        Kirigami.Icon {
            anchors.centerIn: parent
            width: Kirigami.Units.iconSizes.small
            height: width
            source: "checkmark"
            color: Kirigami.Theme.highlightedTextColor
            isMask: true
        }
    }

    // Hover and keyboard focus.
    Rectangle {
        anchors.fill: frame
        visible: mouse.containsMouse && !cell.selected
        color: Qt.alpha(Kirigami.Theme.highlightColor, 0.2)
    }

    Rectangle {
        anchors.fill: frame
        visible: cell.showFocus
        color: "transparent"
        border.width: 2
        border.color: Kirigami.Theme.focusColor
    }

    MouseArea {
        id: mouse

        property point pressPoint
        property bool dragging: false
        property bool wasDrag: false

        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        preventStealing: dragging
        onPressed: event => {
            pressPoint = Qt.point(event.x, event.y);
            dragging = false;
            wasDrag = false;
        }
        onPositionChanged: event => {
            if (!(event.buttons & Qt.LeftButton)) {
                return;
            }
            if (!dragging && Math.hypot(event.x - pressPoint.x, event.y - pressPoint.y) > Application.styleHints.startDragDistance) {
                dragging = true;
            }
            if (dragging) {
                const p = mapToItem(null, event.x, event.y);
                cell.dragMoved(cell.cellIndex, p.x, p.y, event.modifiers);
            }
        }
        onReleased: {
            if (dragging) {
                dragging = false;
                wasDrag = true;
                cell.dragFinished();
            }
        }
        onCanceled: {
            if (dragging) {
                dragging = false;
                cell.dragFinished();
            }
        }
        onClicked: event => {
            if (event.button === Qt.RightButton) {
                cell.contextMenuRequested(cell.cellIndex);
            } else if (!wasDrag) {
                cell.clicked(cell.cellIndex, event.modifiers);
            }
        }
        onPressAndHold: event => {
            if (event.source === Qt.MouseEventSynthesizedByQt) {
                cell.contextMenuRequested(cell.cellIndex); // touch
            }
        }
        onDoubleClicked: event => {
            if (event.button === Qt.LeftButton) {
                cell.doubleClicked(cell.cellIndex);
            }
        }
    }

    // Favorite toggle (hover or keyboard focus); above the mouse area.
    QQC2.AbstractButton {
        id: favoriteButton

        objectName: "cellFavoriteButton"
        visible: cell.showToggle
        anchors {
            right: frame.right
            bottom: frame.bottom
            margins: Kirigami.Units.smallSpacing + (cell.selected ? Kirigami.Units.smallSpacing * 2 : 0)
        }
        width: Kirigami.Units.iconSizes.smallMedium + Kirigami.Units.smallSpacing * 2
        height: width
        focusPolicy: Qt.NoFocus
        hoverEnabled: true
        enabled: cell.favoriteReason === "" && !cell.busy
        text: cell.favorite ? KI18n.i18nc("@action:button", "Remove from Favorites") : KI18n.i18nc("@action:button", "Add to Favorites")
        Accessible.name: text
        Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
        Kirigami.Theme.inherit: false
        // The shared tooltip keeps its text while shown: hide it after a click
        // until the pointer leaves, rather than show the old action.
        property bool tipDone: false
        onHoveredChanged: if (!hovered) tipDone = false
        onClicked: {
            tipDone = true;
            cell.favoriteToggled(cell.cellIndex);
        }
        QQC2.ToolTip.text: cell.favoriteReason !== "" ? cell.favoriteReason : text + " (.)"
        QQC2.ToolTip.visible: hovered && !tipDone
        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay

        background: Rectangle {
            radius: width / 2
            color: Qt.alpha(Kirigami.Theme.backgroundColor, favoriteButton.hovered && favoriteButton.enabled ? 0.9 : 0.65)
            border.width: favoriteButton.visualFocus ? 1 : 0
            border.color: Kirigami.Theme.focusColor
        }

        contentItem: Item {
            Kirigami.Icon {
                anchors.centerIn: parent
                width: Kirigami.Units.iconSizes.small
                height: width
                visible: !cell.busy
                source: cell.favorite ? "starred-symbolic" : "non-starred-symbolic"
                color: Kirigami.Theme.textColor
                isMask: true
                opacity: favoriteButton.enabled ? 1 : 0.5
            }

            QQC2.BusyIndicator {
                anchors.fill: parent
                visible: cell.busy
                running: visible
                padding: 0
            }
        }
    }
}
