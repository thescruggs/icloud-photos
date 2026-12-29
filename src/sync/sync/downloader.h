// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QUrl>

class QIODevice;
class QNetworkAccessManager;

namespace sync
{

/// One running transfer. Emits finished() exactly once (not after abort()).
class DownloadJob : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    /// Stop the transfer; finished() is not emitted afterwards.
    virtual void abort() = 0;

Q_SIGNALS:
    void progress(qint64 received, qint64 total);
    /// httpStatus 0 = no HTTP answer. error is empty on success (2xx, body fully written).
    void finished(int httpStatus, const QString &error);
};

/// Fetches signed CDN URLs. A seam so tests can script transfers.
class Downloader
{
public:
    virtual ~Downloader();
    /// Stream url into sink (open for writing). The caller owns the job and
    /// deletes it (deleteLater) after finished() or abort().
    virtual DownloadJob *get(const QUrl &url, QIODevice *sink) = 0;
};

/**
 * Downloader over its own QNetworkAccessManager. The iCloud CDN URLs are
 * signed, so requests carry no session cookies and no client parameters:
 * the manager's cookie jar refuses all cookies. Redirects are followed when
 * they stay on https.
 */
class NetworkDownloader : public Downloader
{
public:
    NetworkDownloader();
    ~NetworkDownloader() override;
    DownloadJob *get(const QUrl &url, QIODevice *sink) override;
    QNetworkAccessManager *manager() const;

private:
    QNetworkAccessManager *m_nam;
};

} // namespace sync
