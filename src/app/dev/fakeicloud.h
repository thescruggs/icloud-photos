// SPDX-License-Identifier: GPL-3.0-or-later
// Developer and test environment: a scripted iCloud (sign-in and the photos
// container) and a fake CDN, built on the fakes of tests/icloud. Nothing here
// opens a network connection. Not part of release builds (NIMBUS_FAKE_ICLOUD).
#pragma once

#include <icloud/sessiondata.h>

#include <QObject>
#include <QString>
#include <QUrl>

#include <memory>

namespace icloud
{
class Transport;
class UploadTransport;
}
namespace sync
{
class Downloader;
}
namespace fake
{
class PhotosServer;
class FakeUploadTransport;
struct PhotoSpec;
}
struct FakeApple;

namespace fakecloud
{

/// What a generated library contains.
struct LibrarySpec {
    int assets = 3000; ///< in PrimarySync
    int sharedLibraryAssets = 0; ///< in a Shared Library zone served by the shared database
    int sharedAlbums = 0; ///< CloudKit shared albums (SharedCollection zones of the shared database)
    int sharedAlbumAssets = 18; ///< items per shared album (photos as copies without an original)
    bool sharedUnavailable = false; ///< the shared database answers 503 (service-unavailable mode)
    quint32 seed = 1;
    QString prefix = QStringLiteral("FA"); ///< asset record names are <prefix>-<number>
    bool albums = true;
};

/**
 * One scripted Apple: accounts (Apple ID + dsid), each with its own photos
 * container. Create transports and downloaders from it; it must outlive them.
 */
class Environment : public QObject
{
    Q_OBJECT
public:
    explicit Environment(QObject *parent = nullptr);
    ~Environment() override;

    /// Become this account (FakeApple identity and photos container). The
    /// first account is "jdoe@example.com" / "8181818181".
    void setAccount(const QString &appleId, const QString &dsid);
    QString appleId() const;
    QString dsid() const;

    /// Fill the current account's container (replacing nothing already there).
    void populate(const LibrarySpec &spec);
    /// The generated photo number \a index of \a spec (deterministic).
    static fake::PhotoSpec photo(int index, const LibrarySpec &spec);

    FakeApple &apple();
    fake::PhotosServer &server();
    /// Password and 2FA code the fake Apple accepts.
    QString password() const;
    QString code() const;

    /// A transport answering from this environment. The caller (a Session) takes ownership.
    icloud::Transport *createTransport();
    /// A CDN downloader serving generated media: JPEG thumbnails and mediums,
    /// HEIC originals, QuickTime movies when ffmpeg is installed (see FakeMedia).
    std::unique_ptr<sync::Downloader> createDownloader();
    /// Byte uploads for sync::Uploader, answered by the current account's container.
    std::unique_ptr<icloud::UploadTransport> createUploadTransport();
    /// The transport behind createUploadTransport() (hold / release, failures).
    fake::FakeUploadTransport &uploadTransport();
    /// Delay between the progress steps of a byte upload (default 0).
    void setUploadStepDelay(int milliseconds);
    /// A saved session of the current account, ready for Session::restore().
    icloud::SessionData savedSession() const;

    /// Every request fails with a network error (sign-in, photos and CDN).
    void setOffline(bool offline);
    bool isOffline() const;
    /// Delay of every sign-in / photos answer.
    void setLatency(int milliseconds);
    int latency() const;
    /// Delay of every CDN answer.
    void setDownloadDelay(int milliseconds);
    int downloadDelay() const;
    /// Throttle CDN answers to this many bytes per second, in steps of 100 ms (0 = all at once).
    void setDownloadRate(qint64 bytesPerSecond);
    qint64 downloadRate() const;
    /// Simulate expiring signed URLs: every URL handed out so far is refused
    /// from now on (HTTP 410, by the downloader and the stream server); new
    /// records (lookups, changes) carry fresh URLs that work.
    void expireUrls();
    bool isUrlValid(const QUrl &url) const;
    /// The same CDN over plain HTTP on 127.0.0.1 (a server started on first
    /// use), for QMediaPlayer: maps a cvws.icloud-content.com URL to it.
    /// Empty for any other host.
    QUrl streamUrl(const QUrl &cdnUrl);
    int streamRequests() const;
    int streamRefusals() const;
    /// CDN requests served so far.
    int downloadCount() const;
    void countDownload();

    /// Protocol mismatches the fakes noticed (empty when the client behaved).
    QStringList failures() const;

private:
    struct Private;
    std::unique_ptr<Private> d;
};

/// The JPEG the fake CDN serves for a thumbnail checksum ("C<what>-<master>").
QByteArray thumbnailJpeg(const QString &checksum, int width = 240, int height = 240);

} // namespace fakecloud
