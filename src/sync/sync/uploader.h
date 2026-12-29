// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photoserror.h>

#include <QList>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>

#include <memory>

namespace icloud
{
class PhotosClient;
class UploadTransport;
}
namespace store
{
class Library;
}

namespace sync
{

class Mutator;

/**
 * Uploads photo and video files into the personal iCloud library
 * (icloud::PhotosUploader: createUploadUrl, bytes, putAsset), then puts the
 * new asset in the store and, when asked, in an album.
 *
 * The upload protocol is the least documented part of this client: shapes
 * come from pyicloud's photos_upload fixtures (said to be checked against a
 * live account by its authors), never from a run of ours. Check capability()
 * before offering uploads.
 *
 * After iCloud registers a file, its records are not queryable at once: the
 * uploader polls records/lookup for the asset and master (every 2 s, backing
 * off to 8 s, for up to 60 s; pyicloud services/photos/constants.py:120-122)
 * and stores them, emitting assetsChanged. If they do not show up in time the
 * file still counts as uploaded and the engine's next incremental pass brings
 * it in. A file iCloud already holds (putAsset status 409) is reported as a
 * duplicate and the existing asset is stored the same way.
 *
 * Album: the reference has no way to upload into an album; the asset is
 * added afterwards with a records/modify relation create (pyicloud
 * PhotoAlbum.upload does the same, service.py:2551-2566). Uploading into a
 * Shared Library is not offered (unconfirmed).
 *
 * Files of a batch go one after the other. Threading: GUI thread, as Mutator.
 */
class Uploader : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)

public:
    struct Capability {
        bool available = false;
        QString reason; ///< why not, when !available
        qint64 maxFileSize = 0;
        bool intoAlbum = true; ///< by a separate add after the upload
        bool intoSharedLibrary = false; ///< never (unconfirmed)
    };

    struct FileResult {
        QString path;
        bool ok = false; ///< iCloud holds the file (uploaded now or before)
        bool duplicate = false; ///< iCloud already had it (nothing new was added)
        icloud::PhotosError error;
        QString message; ///< short English text for the user when !ok or when something is pending
        QString assetRecordName;
        qint64 assetId = 0; ///< local id once stored, 0 if not (yet)
        bool addedToAlbum = false;
    };

    /// mutator: used for "add to album" (null = an internal one). transport null = network.
    Uploader(icloud::PhotosClient *client,
             std::shared_ptr<store::Library> library,
             Mutator *mutator = nullptr,
             std::unique_ptr<icloud::UploadTransport> transport = {},
             QObject *parent = nullptr);
    ~Uploader() override;

    Capability capability() const;
    /// Why a file cannot be uploaded (empty = it can): see icloud::PhotosUploader::checkFile.
    QString checkFile(const QString &path) const;
    void setMaxFileSize(qint64 bytes);
    /// How long to wait for an uploaded asset to become queryable (default 60000 ms).
    void setIndexTimeout(int ms);
    /// First poll delay (default 2000 ms; doubles up to 4x).
    void setPollInterval(int ms);

    bool isBusy() const;

    /// Upload files; returns a batch id. \a albumId > 0: also add them to that album.
    Q_INVOKABLE quint64 upload(const QStringList &paths, qint64 albumId = 0);
    /// Stop a batch: the current file is stopped if its registration was not
    /// sent yet, later files are skipped. finished() still follows (it may be
    /// emitted before cancel() returns).
    Q_INVOKABLE void cancel(quint64 batchId);

Q_SIGNALS:
    void busyChanged(bool busy);
    /// Bytes of the current file, and overall bytes of the batch.
    void progress(quint64 batchId, int fileIndex, int fileCount, qint64 fileSent, qint64 fileTotal, qint64 batchSent, qint64 batchTotal);
    void fileFinished(quint64 batchId, const sync::Uploader::FileResult &result);
    void finished(quint64 batchId, const QList<sync::Uploader::FileResult> &results);
    void assetsChanged(const QString &zone);
    void albumsChanged(const QString &zone);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace sync

Q_DECLARE_METATYPE(sync::Uploader::FileResult)
