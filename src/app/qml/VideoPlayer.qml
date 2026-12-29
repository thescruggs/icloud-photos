// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import QtMultimedia
import org.kde.kirigami as Kirigami
import org.kde.ki18n

// Video playback with standard controls. Nothing plays until asked: the
// poster underneath stays visible with a play button; pressing it asks for
// the source (playRequested) and plays once it arrives.
Item {
    id: player

    property url source
    property bool muted: false
    property bool loading: false
    property string errorText: ""
    /// The user asked to play (survives a source refresh after an error).
    property bool wantPlaying: false
    property real resumeAt: -1

    readonly property bool playing: media.playbackState === MediaPlayer.PlayingState
    readonly property bool started: media.playbackState !== MediaPlayer.StoppedState || media.position > 0
    readonly property alias position: media.position
    readonly property alias duration: media.duration
    readonly property alias mediaPlayer: media

    signal playRequested()
    signal failed(string error)
    signal mutedToggled()

    function formatTime(ms: real): string {
        const total = Math.max(0, Math.round(ms / 1000));
        const h = Math.floor(total / 3600);
        const m = Math.floor(total / 60) % 60;
        const s = total % 60;
        const ss = s < 10 ? "0" + s : "" + s;
        if (h > 0) {
            return h + ":" + (m < 10 ? "0" + m : m) + ":" + ss;
        }
        return m + ":" + ss;
    }

    function togglePlay(): void {
        if (playing) {
            wantPlaying = false;
            media.pause();
            return;
        }
        wantPlaying = true;
        if (source.toString() === "") {
            playRequested();
        } else {
            media.play();
        }
    }

    MediaPlayer {
        id: media

        objectName: "videoMedia"
        source: player.source
        videoOutput: output
        audioOutput: AudioOutput {
            muted: player.muted
            volume: volumeSlider.value
        }
        // Here rather than on player: player.source changes before this binding does.
        onSourceChanged: {
            if (source.toString() !== "" && player.wantPlaying) {
                play();
            }
        }
        onErrorOccurred: (error, errorString) => {
            // Remember where we were: a refreshed URL continues from there.
            player.resumeAt = media.position;
            player.failed(errorString);
        }
        onMediaStatusChanged: {
            if (mediaStatus === MediaPlayer.LoadedMedia && player.resumeAt > 0) {
                media.position = player.resumeAt;
                player.resumeAt = -1;
            }
        }
    }

    VideoOutput {
        id: output

        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectFit
        visible: player.started
    }

    TapHandler {
        onTapped: player.togglePlay()
    }

    // Big play button over the poster.
    QQC2.RoundButton {
        anchors.centerIn: parent
        visible: !player.playing && !player.loading && player.errorText === ""
        width: Kirigami.Units.iconSizes.huge
        height: width
        icon.name: "media-playback-start"
        icon.width: Kirigami.Units.iconSizes.large
        icon.height: Kirigami.Units.iconSizes.large
        text: KI18n.i18nc("@action:button", "Play")
        display: QQC2.AbstractButton.IconOnly
        onClicked: player.togglePlay()
        QQC2.ToolTip.text: text
        QQC2.ToolTip.visible: hovered
        QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
    }

    QQC2.BusyIndicator {
        anchors.centerIn: parent
        running: visible
        visible: player.loading || (player.wantPlaying && media.mediaStatus === MediaPlayer.LoadingMedia)
    }

    Kirigami.PlaceholderMessage {
        anchors.centerIn: parent
        width: parent.width - Kirigami.Units.gridUnit * 4
        visible: player.errorText !== ""
        icon.name: "dialog-error"
        text: KI18n.i18nc("@info:placeholder", "This video cannot be played")
        explanation: player.errorText
    }

    // Controls.
    QQC2.Control {
        id: controls

        anchors {
            left: parent.left
            right: parent.right
            bottom: parent.bottom
            margins: Kirigami.Units.largeSpacing
        }
        visible: player.started || player.wantPlaying
        Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
        Kirigami.Theme.inherit: false
        padding: Kirigami.Units.smallSpacing

        background: Rectangle {
            radius: Kirigami.Units.cornerRadius
            color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.8)
        }

        contentItem: RowLayout {
            spacing: Kirigami.Units.smallSpacing

            QQC2.ToolButton {
                icon.name: player.playing ? "media-playback-pause" : "media-playback-start"
                text: player.playing ? KI18n.i18nc("@action:button", "Pause") : KI18n.i18nc("@action:button", "Play")
                display: QQC2.AbstractButton.IconOnly
                onClicked: player.togglePlay()
                QQC2.ToolTip.text: text + " (" + KI18n.i18nc("@info:tooltip keyboard key", "Space") + ")"
                QQC2.ToolTip.visible: hovered
                QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            }

            QQC2.Label {
                text: player.formatTime(media.position)
                font.features: {
                    "tnum": 1
                }
            }

            QQC2.Slider {
                id: seek

                Layout.fillWidth: true
                from: 0
                to: Math.max(1, media.duration)
                value: media.position
                enabled: media.seekable
                onMoved: media.position = value
                Accessible.name: KI18n.i18nc("@label:slider", "Position")
            }

            QQC2.Label {
                text: player.formatTime(media.duration)
                font.features: {
                    "tnum": 1
                }
            }

            QQC2.ToolButton {
                icon.name: player.muted ? "audio-volume-muted" : "audio-volume-high"
                text: player.muted ? KI18n.i18nc("@action:button", "Unmute") : KI18n.i18nc("@action:button", "Mute")
                display: QQC2.AbstractButton.IconOnly
                onClicked: player.mutedToggled()
                QQC2.ToolTip.text: text + " (M)"
                QQC2.ToolTip.visible: hovered
                QQC2.ToolTip.delay: Kirigami.Units.toolTipDelay
            }

            QQC2.Slider {
                id: volumeSlider

                Layout.preferredWidth: Kirigami.Units.gridUnit * 5
                from: 0
                to: 1
                value: 0.8
                enabled: !player.muted
                Accessible.name: KI18n.i18nc("@label:slider", "Volume")
            }
        }
    }
}
