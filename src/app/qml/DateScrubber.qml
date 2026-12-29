// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// A year strip along the right edge of the grid. Hover to reveal, click or
// drag to jump; a bubble shows the month under the pointer, or the month at
// the top of the view while scrolling.
Item {
    id: scrubber

    required property ListView list
    required property GridRowsModel rows
    property bool active: false

    readonly property bool hovered: hover.hovered
    readonly property bool dragging: dragArea.pressed
    readonly property bool shown: (active || dragging) && rows.count > 0 && rows.yearMarks.length > 0
    property int pointerRow: -1

    width: Kirigami.Units.gridUnit * 4

    HoverHandler {
        id: hover
    }

    Rectangle {
        id: strip

        anchors {
            top: parent.top
            bottom: parent.bottom
            right: parent.right
        }
        width: Kirigami.Units.gridUnit * 3
        opacity: scrubber.shown ? 1 : 0
        color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.85)
        Behavior on opacity {
            NumberAnimation {
                duration: Kirigami.Units.shortDuration
            }
        }

        Repeater {
            model: scrubber.rows.yearMarks

            QQC2.Label {
                id: mark

                required property var modelData
                required property int index

                readonly property real wantedY: modelData.fraction * (strip.height - height)
                // Hide a label that would overlap the previous one.
                // (The marks can change under a delegate that is about to go: guard the lookup.)
                readonly property var previous: index > 0 ? scrubber.rows.yearMarks[index - 1] : undefined
                readonly property real previousY: previous ? previous.fraction * (strip.height - height) : -1e9

                x: (strip.width - width) / 2
                y: wantedY
                visible: wantedY - previousY >= height
                font: Kirigami.Theme.smallFont
                text: modelData.label
            }
        }
    }

    MouseArea {
        id: dragArea

        anchors.fill: strip
        enabled: scrubber.shown
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onPositionChanged: event => {
            scrubber.pointerRow = scrubber.rows.rowAtFraction(event.y / height);
            if (pressed) {
                scrubber.list.positionViewAtIndex(scrubber.pointerRow, ListView.Beginning);
            }
        }
        onPressed: event => {
            scrubber.pointerRow = scrubber.rows.rowAtFraction(event.y / height);
            scrubber.list.positionViewAtIndex(scrubber.pointerRow, ListView.Beginning);
        }
        onExited: scrubber.pointerRow = -1
    }

    // Month bubble.
    Rectangle {
        readonly property int row: dragArea.containsMouse && scrubber.pointerRow >= 0 ? scrubber.pointerRow : scrubber.list.indexAt(1, scrubber.list.contentY + 1)

        visible: scrubber.shown && bubbleLabel.text.length > 0 && (scrubber.list.moving || dragArea.containsMouse)
        anchors.right: strip.left
        anchors.rightMargin: Kirigami.Units.smallSpacing
        y: dragArea.containsMouse ? Math.max(0, Math.min(scrubber.height - height, dragArea.mouseY - height / 2)) : Kirigami.Units.largeSpacing
        width: bubbleLabel.implicitWidth + Kirigami.Units.largeSpacing * 2
        height: bubbleLabel.implicitHeight + Kirigami.Units.smallSpacing * 2
        radius: Kirigami.Units.cornerRadius
        color: Kirigami.Theme.highlightColor

        QQC2.Label {
            id: bubbleLabel

            anchors.centerIn: parent
            color: Kirigami.Theme.highlightedTextColor
            text: parent.row >= 0 ? scrubber.rows.titleForRow(parent.row) : ""
        }
    }

    Accessible.role: Accessible.ScrollBar
    Accessible.name: KI18n.i18nc("@info accessible", "Jump to date")
}
