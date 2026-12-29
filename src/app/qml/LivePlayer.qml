// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtMultimedia
import org.thescruggs.nimbusphotos

// A Live Photo's video, played once over the still. Starts as soon as its
// source is known; finished() when it ends or cannot play.
Item {
    id: live

    property url source
    property bool muted: true

    signal finished()

    Component.onCompleted: {
        if (source.toString() === "") {
            App.viewer.loadVideo();
        }
    }

    Connections {
        target: App.viewer
        function onVideoChanged(): void {
            if (App.viewer.videoError !== "") {
                live.finished();
            }
        }
    }

    MediaPlayer {
        id: media

        objectName: "liveMedia"
        source: live.source
        videoOutput: output
        audioOutput: AudioOutput {
            muted: live.muted
        }
        // Plays once the player has the source (live.source changes first).
        onSourceChanged: {
            if (source.toString() !== "") {
                play();
            }
        }
        Component.onCompleted: {
            if (source.toString() !== "") {
                play();
            }
        }
        onMediaStatusChanged: {
            if (mediaStatus === MediaPlayer.EndOfMedia) {
                live.finished();
            }
        }
        onErrorOccurred: (error, errorString) => App.viewer.playbackFailed(errorString)
    }

    VideoOutput {
        id: output

        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectFit
        visible: media.playbackState === MediaPlayer.PlayingState || media.position > 0
    }
}
