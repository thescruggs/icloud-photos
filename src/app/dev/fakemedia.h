// SPDX-License-Identifier: GPL-3.0-or-later
// Real, decodable media for the fake CDN (developer mode and tests): medium
// JPEGs (some stored rotated with an EXIF orientation), HEIC originals (one
// of them 48 megapixels), and short H.264 / HEVC QuickTime movies. Images are
// made with Qt; movies with ffmpeg when it is installed. Nothing is
// downloaded. Not part of release builds.
#pragma once

#include <QByteArray>
#include <QString>

namespace fakecloud
{

class FakeMedia
{
public:
    enum class Kind {
        OriginalHeic, ///< 4032x3024 HEIC
        LargeHeic, ///< 8064x6048 HEIC (48 MP)
        EditedJpeg, ///< 4032x3024 JPEG, the "edited" full-size rendition
        VideoOriginal, ///< HEVC .mov with AAC audio, 1280x720, 4 s
        VideoStream, ///< H.264 .mov with AAC audio, 640x360, 4 s (small/medium transcodes)
        LiveVideo, ///< HEVC .mov with AAC audio, 720x960, 3 s (a Live Photo's video)
    };

    /// The bytes of a shared template file, generated on first use into
    /// directory() (atomically, so parallel processes can share it).
    /// Thread-safe; may block for a few seconds the first time. Empty when it
    /// cannot be made (movies without ffmpeg).
    static QByteArray body(Kind kind);
    /// A medium JPEG (1536x2048 portrait, or 2048x1536 landscape) for asset
    /// number \a number with its own colours and its number drawn on it. Every
    /// fourth asset (number % 4 == 1) is stored rotated with EXIF orientation 6,
    /// so it only looks right when the orientation is honoured. A red mark sits
    /// in the upright image's top-left corner.
    static QByteArray mediumJpeg(const QString &master, int number);
    /// Whether ffmpeg with libx264 and libx265 is available.
    static bool canMakeVideo();
    static QString directory();

    /// The asset number at the end of a master record name ("M-FA-000123" -> 123), -1 if none.
    static int assetNumber(const QString &master);
    /// Medium of asset \a number is landscape (else portrait).
    static bool mediumIsLandscape(int number);
    /// Original of asset \a number (a still) is the 48 MP image.
    static bool isLargeOriginal(int number);

    /// Pad \a data to exactly \a size bytes so the fetcher's size check passes:
    /// a top-level "free" box for ISO BMFF files (HEIC, QuickTime), trailing
    /// zeros otherwise (JPEG decoders stop at the end-of-image marker).
    /// Returns \a data unchanged when it is already as large or larger.
    static QByteArray padTo(const QByteArray &data, qint64 size, bool isoBmff);
};

} // namespace fakecloud
