// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls as QQC2
import org.kde.ki18n
import org.thescruggs.nimbusphotos

// One page of the viewer (a delegate of the viewer's horizontal list over
// App.photos): the photo with zoom and pan, a video player, or a Live Photo.
// Pictures load progressively: the cached thumbnail at once, then the medium
// rendition (fetched into the cache on demand), then, if the original is
// downloaded, the local file decoded at the size the zoom needs.
Item {
    id: viewerItem

    required property int index
    required property var assetId
    required property string thumbnail
    required property int mediaKind
    required property real aspectRatio
    required property string localPath
    required property bool loaded

    property bool isCurrent: false
    property bool videoMuted: false
    property bool liveMuted: true
    property bool livePlaying: false
    property int originalWidth: 0
    property int originalHeight: 0

    readonly property bool isVideo: mediaKind === 1
    readonly property bool isLive: mediaKind === 2
    readonly property bool zoomed: flick.zoom > 1.001
    readonly property real zoom: flick.zoom
    /// Zoom (relative to fit) at which one original pixel is one device pixel.
    readonly property real actualSizeZoom: {
        const longSide = Math.max(originalWidth, originalHeight);
        const fitLong = Math.max(flick.fitWidth, flick.fitHeight);
        if (longSide <= 0 || fitLong <= 0) {
            return 1;
        }
        return Math.max(1, longSide / Screen.devicePixelRatio / fitLong);
    }
    readonly property real maxZoom: Math.max(4, actualSizeZoom * 2)
    /// Which picture is on screen: "local", "medium", "thumbnail" or "".
    readonly property string shownLayer: localImage.visible ? "local" : (mediumImage.visible ? "medium" : (thumbImage.status === Image.Ready ? "thumbnail" : ""))
    readonly property VideoPlayer videoPlayer: videoLoader.item as VideoPlayer

    signal liveFinished()
    signal videoMutedToggled()
    /// Press and hold on a Live Photo.
    signal liveRequested()

    function zoomAt(newZoom: real, x: real, y: real): void {
        newZoom = Math.max(1, Math.min(maxZoom, newZoom));
        if (Math.abs(newZoom - flick.zoom) < 0.0001) {
            return;
        }
        // Keep the content point under (x, y) where it is.
        const cx = (flick.contentX + x) / flick.contentWidth;
        const cy = (flick.contentY + y) / flick.contentHeight;
        flick.zoom = newZoom;
        flick.returnToBounds();
        flick.contentX = Math.max(0, Math.min(flick.contentWidth - flick.width, cx * flick.contentWidth - x));
        flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, cy * flick.contentHeight - y));
    }

    function zoomIn(): void {
        zoomAt(flick.zoom * 1.25, flick.width / 2, flick.height / 2);
    }

    function zoomOut(): void {
        zoomAt(flick.zoom / 1.25, flick.width / 2, flick.height / 2);
    }

    function fit(): void {
        flick.zoom = 1;
        flick.contentX = 0;
        flick.contentY = 0;
    }

    function toggleActualSize(x: real, y: real): void {
        if (zoomed) {
            fit();
        } else {
            zoomAt(actualSizeZoom > 1.001 ? actualSizeZoom : 2, x, y);
        }
    }

    function togglePlay(): void {
        if (videoPlayer) {
            videoPlayer.togglePlay();
        }
    }

    onIsCurrentChanged: {
        if (!isCurrent) {
            fit();
        }
    }

    Accessible.role: Accessible.Graphic
    Accessible.name: isVideo ? KI18n.i18nc("@info accessible", "Video") : (isLive ? KI18n.i18nc("@info accessible", "Live Photo") : KI18n.i18nc("@info accessible", "Photo"))

    Flickable {
        id: flick

        property real zoom: 1
        // Aspect of what is shown: the decoded picture once there is one, else the grid's guess.
        readonly property real sourceAspect: {
            const img = localImage.status === Image.Ready ? localImage : (mediumImage.status === Image.Ready && mediumImage.implicitWidth > 1 ? mediumImage : thumbImage);
            if (img.status === Image.Ready && img.implicitWidth > 1 && img.implicitHeight > 1) {
                return img.implicitWidth / img.implicitHeight;
            }
            return viewerItem.aspectRatio > 0 ? viewerItem.aspectRatio : 1;
        }
        readonly property real fitWidth: width <= 0 || height <= 0 ? 0 : (sourceAspect > width / height ? width : height * sourceAspect)
        readonly property real fitHeight: width <= 0 || height <= 0 ? 0 : (sourceAspect > width / height ? width / sourceAspect : height)

        anchors.fill: parent
        clip: true
        // The poster goes once the video shows frames.
        visible: viewerItem.videoPlayer === null || !viewerItem.videoPlayer.started
        interactive: viewerItem.zoomed
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: Math.max(width, fitWidth * zoom)
        contentHeight: Math.max(height, fitHeight * zoom)

        Item {
            width: flick.contentWidth
            height: flick.contentHeight

            Item {
                id: picture

                anchors.centerIn: parent
                width: flick.fitWidth * flick.zoom
                height: flick.fitHeight * flick.zoom

                Image {
                    id: thumbImage

                    anchors.fill: parent
                    asynchronous: true
                    fillMode: Image.PreserveAspectFit
                    source: viewerItem.thumbnail
                    sourceSize.width: 512
                    sourceSize.height: 512
                    smooth: true
                    visible: !mediumImage.visible && !localImage.visible
                }

                Image {
                    id: mediumImage

                    readonly property bool unavailable: status === Image.Error || (status === Image.Ready && implicitWidth <= 1)

                    anchors.fill: parent
                    asynchronous: true
                    fillMode: Image.PreserveAspectFit
                    // The medium (or edited medium) rendition, through the thumbnail pipeline.
                    source: viewerItem.loaded && viewerItem.assetId > 0 ? "image://nimbus/" + viewerItem.assetId + "/1" : ""
                    smooth: true
                    mipmap: true
                    visible: status === Image.Ready && !unavailable && !localImage.visible
                }

                Image {
                    id: localImage

                    // Decode size grows with the zoom (never shrinks, so zooming out does not reload).
                    property size decodeSize: Qt.size(0, 0)

                    function wantedSize(): size {
                        const dpr = Screen.devicePixelRatio;
                        let w = Math.ceil(picture.width * dpr / 256) * 256;
                        let h = Math.ceil(picture.height * dpr / 256) * 256;
                        if (viewerItem.originalWidth > 0 && viewerItem.originalHeight > 0) {
                            const longSide = Math.max(viewerItem.originalWidth, viewerItem.originalHeight);
                            w = Math.min(w, longSide);
                            h = Math.min(h, longSide);
                        }
                        // Stay within what any GPU takes as one texture.
                        return Qt.size(Math.min(w, 8192), Math.min(h, 8192));
                    }

                    function updateDecodeSize(): void {
                        const s = wantedSize();
                        if (s.width > decodeSize.width || s.height > decodeSize.height) {
                            decodeSize = Qt.size(Math.max(s.width, decodeSize.width), Math.max(s.height, decodeSize.height));
                        }
                    }

                    anchors.fill: parent
                    asynchronous: true
                    autoTransform: true
                    cache: false
                    retainWhileLoading: true
                    fillMode: Image.PreserveAspectFit
                    smooth: true
                    mipmap: true
                    source: viewerItem.localPath !== "" && decodeSize.width > 0 && !viewerItem.isVideo
                            ? "file://" + viewerItem.localPath.split("/").map(encodeURIComponent).join("/") : ""
                    sourceSize: decodeSize
                    visible: status === Image.Ready && implicitWidth > 1

                    Component.onCompleted: Qt.callLater(updateDecodeSize)
                }

                Timer {
                    id: decodeTimer

                    interval: 250
                    onTriggered: localImage.updateDecodeSize()
                }

                onWidthChanged: decodeTimer.restart()

                // A Live Photo's video, over the still while it plays.
                Loader {
                    id: liveLoader

                    anchors.fill: parent
                    active: viewerItem.isLive && viewerItem.isCurrent && viewerItem.livePlaying
                    sourceComponent: LivePlayer {
                        source: App.viewer.videoSource
                        muted: viewerItem.liveMuted
                        onFinished: viewerItem.liveFinished()
                    }
                }
            }
        }

        WheelHandler {
            id: wheelZoom

            enabled: !viewerItem.isVideo
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: event => {
                const steps = event.angleDelta.y / 120;
                if (steps === 0) {
                    return;
                }
                viewerItem.zoomAt(flick.zoom * Math.pow(1.2, steps), wheelZoom.point.position.x - flick.contentX, wheelZoom.point.position.y - flick.contentY);
                event.accepted = true;
            }
        }

        PinchHandler {
            id: pinch

            property real startZoom: 1

            enabled: !viewerItem.isVideo
            target: null
            onActiveChanged: {
                if (active) {
                    startZoom = flick.zoom;
                }
            }
            onActiveScaleChanged: viewerItem.zoomAt(pinch.startZoom * pinch.activeScale, pinch.centroid.position.x - flick.contentX, pinch.centroid.position.y - flick.contentY)
        }

        TapHandler {
            enabled: !viewerItem.isVideo
            acceptedButtons: Qt.LeftButton
            onDoubleTapped: (eventPoint, button) => viewerItem.toggleActualSize(eventPoint.position.x - flick.contentX, eventPoint.position.y - flick.contentY)
            onLongPressed: {
                if (viewerItem.isLive) {
                    viewerItem.liveRequested();
                }
            }
        }
    }

    // Video: the player, with the poster (the pictures above) until it plays.
    Loader {
        id: videoLoader

        anchors.fill: parent
        active: viewerItem.isVideo && viewerItem.isCurrent
        sourceComponent: VideoPlayer {
            source: App.viewer.videoSource
            muted: viewerItem.videoMuted
            loading: App.viewer.videoLoading
            errorText: App.viewer.videoError
            onPlayRequested: App.viewer.loadVideo()
            onFailed: error => App.viewer.playbackFailed(error)
            onMutedToggled: viewerItem.videoMutedToggled()
        }
    }

    QQC2.BusyIndicator {
        anchors.centerIn: parent
        running: visible
        visible: viewerItem.isCurrent && !viewerItem.isVideo && viewerItem.shownLayer !== "local" && viewerItem.shownLayer !== "medium" && !mediumImage.unavailable
    }
}
