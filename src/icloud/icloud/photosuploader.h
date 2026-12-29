// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photosclient.h>
#include <icloud/photoserror.h>
#include <icloud/photostypes.h>

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QUrl>

#include <functional>
#include <memory>

class QNetworkAccessManager;

namespace icloud
{

class Session;

/// One byte transfer to a reserved upload URL. Emits finished() exactly once,
/// unless abort() was called first.
class UploadJob : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    virtual void abort() = 0;

Q_SIGNALS:
    void progress(qint64 sent, qint64 total);
    /// httpStatus 0 = no HTTP answer (error says why).
    void finished(int httpStatus, const QByteArray &body, const QString &error);
};

/// Sends file bytes to the content host. A seam so tests can script transfers.
class UploadTransport
{
public:
    virtual ~UploadTransport();
    /// POST the file at \a path (\a size bytes) to \a url. The caller owns the
    /// job and deletes it (deleteLater) after finished() or abort().
    virtual UploadJob *post(const QUrl &url, const QString &path, qint64 size) = 0;
};

/// UploadTransport over its own QNetworkAccessManager: streams the file from
/// disk, sends no cookies and no client parameters (the reserved URL carries
/// its own token, pyicloud services/photos/upload.py:150-164).
class NetworkUploadTransport : public UploadTransport
{
public:
    NetworkUploadTransport();
    ~NetworkUploadTransport() override;
    UploadJob *post(const QUrl &url, const QString &path, qint64 size) override;

private:
    QNetworkAccessManager *m_nam;
};

/// What putAsset said about one file.
struct PutAssetResult {
    QString uploadJobId; ///< absent for duplicates
    QString masterRecordName; ///< cplMaster
    QString assetRecordName; ///< cplAsset
    int status = 0; ///< response.status (200, 409 duplicate, 503 ...)
    bool retryable = false; ///< response.isRetryable
    QString errorMessage; ///< response.errorMessage (e.g. "duplicate asset")

    /// 409: iCloud already holds this file; the record names are the existing asset's.
    bool isDuplicate() const
    {
        return status == 409;
    }
};

/// The end of one file's upload.
struct UploadResult {
    PhotosError error; ///< Kind None on success and for duplicates
    PutAssetResult registration;
    bool duplicate = false;
    QString fileName;
};

/// Ingest progress of an upload job (photosupload/uploadStatus).
struct UploadJobStatus {
    int progress = -1;
    int errorCode = 0; ///< 404 = unknown job id
};

/**
 * Apple's multi-step Photos upload (pyicloud services/photos/upload.py, which
 * replaced the withdrawn single-POST uploadimagews endpoint):
 *
 * 1. POST {photosupload}/photosupload/createUploadUrl {"zoneName", "assets": {uuid: size}}
 *    -> {"uploadUrls": {uuid: url}}                          (upload.py:127-148)
 * 2. POST the raw bytes to that URL (https only, no cookies)
 *    -> {"singleFile": {...receipt...}}                       (upload.py:150-173)
 * 3. POST {photosupload}/photosupload/putAsset {"zoneName", "files": [{fileName,
 *    lastModDate, timeZoneOffset, singleFileUploadRequest: receipt}],
 *    "localTimeZoneId", "importGroup"} -> [{uploadJobId?, cplMaster, cplAsset,
 *    response: {status, isRetryable?, errorMessage?}}]       (upload.py:175-206, 239-313)
 * 4. POST {photosupload}/photosupload/uploadStatus {"uploadJobIds": [...]}  (upload.py:208-237)
 *
 * A 409 putAsset status is a duplicate: iCloud already holds the file and
 * names the existing records. The asset is not queryable right away; callers
 * poll records/lookup (pyicloud service.py:1081-1126).
 *
 * Steps 1, 3 and 4 go through the Session (cookies, client parameters and
 * remapEnums/getCurrentSyncToken, as pyicloud's base_params), Content-Type
 * application/json (pyicloud posts json=). Step 2 goes through the
 * UploadTransport. Nothing is resent automatically once bytes or a
 * registration may have reached the server.
 *
 * Threading: create and use on the Session's thread.
 */
class PhotosUploader : public QObject
{
    Q_OBJECT
public:
    using Done = std::function<void(const UploadResult &)>;
    using Progress = std::function<void(qint64 sent, qint64 total)>;

    /// transport null = a NetworkUploadTransport.
    explicit PhotosUploader(Session *session, std::unique_ptr<UploadTransport> transport = {}, QObject *parent = nullptr);
    ~PhotosUploader() override;

    /// The photosupload service of the session, or an invalid URL.
    static QUrl serviceUrl(const Session *session);
    /// Whether this session can upload at all (it offers the photosupload service).
    bool isAvailable() const;

    /// Largest file accepted by checkFile() (default 16 GiB; Apple's real limit is unknown).
    void setMaxFileSize(qint64 bytes);
    qint64 maxFileSize() const;
    /// Why the file cannot be uploaded (empty = it can): missing, unreadable,
    /// empty, too large, or not an image or video by its content and name.
    QString checkFile(const QString &path) const;

    void setExchangeHook(PhotosClient::ExchangeHook hook);

    /// Upload one file into \a zone (see PhotosWrite::unsupportedReason(WriteOp::Upload)).
    /// Returns an id for cancel(). \a done runs exactly once unless \a context dies.
    quint64 upload(const QString &path, const ZoneId &zone, QObject *context, Done done, Progress progress = {});
    /// Stop an upload. Before putAsset is sent the upload ends with Cancelled and
    /// nothing is registered; afterwards it is too late (the result still arrives).
    /// Returns false when it was too late or the id is unknown.
    bool cancel(quint64 id);

    void uploadStatus(const QStringList &jobIds, QObject *context, PhotosClient::Callback<QHash<QString, UploadJobStatus>> callback);

    // --- request bodies (for tests and the CLI's --dry-run) ---------------
    static QJsonObject createUploadUrlBody(const QString &zoneName, const QString &clientUuid, qint64 size);
    static QJsonObject putAssetBody(const QString &zoneName,
                                    const QString &fileName,
                                    qint64 lastModifiedMs,
                                    const QJsonObject &receipt,
                                    const QString &importGroup,
                                    const QDateTime &now = QDateTime::currentDateTime());
    /// The web client's timeZoneOffset (JavaScript getTimezoneOffset(): UTC minus
    /// local, in minutes; UTC+2 is -120) and the IANA id (upload.py:81-104).
    static int webTimeZoneOffset(const QDateTime &local);
    static QString localTimeZoneId();
    static PutAssetResult parsePutAssetEntry(const QJsonObject &entry);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace icloud
