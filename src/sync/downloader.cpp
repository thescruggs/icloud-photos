// SPDX-License-Identifier: GPL-3.0-or-later
#include <sync/downloader.h>

#include <QIODevice>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>

using namespace Qt::StringLiterals;

namespace sync
{

Downloader::~Downloader() = default;

namespace
{

/// Stores no cookies and sends none.
class NoCookies : public QNetworkCookieJar
{
public:
    using QNetworkCookieJar::QNetworkCookieJar;
    QList<QNetworkCookie> cookiesForUrl(const QUrl &) const override
    {
        return {};
    }
    bool setCookiesFromUrl(const QList<QNetworkCookie> &, const QUrl &) override
    {
        return false;
    }
};

class NetworkJob : public DownloadJob
{
public:
    NetworkJob(QNetworkReply *reply, QIODevice *sink)
        : m_reply(reply)
        , m_sink(sink)
    {
        reply->setParent(this);
        connect(reply, &QNetworkReply::readyRead, this, &NetworkJob::drain);
        connect(reply, &QNetworkReply::downloadProgress, this, &DownloadJob::progress);
        connect(reply, &QNetworkReply::finished, this, &NetworkJob::done);
    }

    void abort() override
    {
        m_aborted = true;
        if (m_reply) {
            m_reply->abort();
        }
    }

private:
    void drain()
    {
        if (!m_reply || m_writeError) {
            return;
        }
        const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status != 0 && (status < 200 || status >= 300)) {
            m_reply->readAll(); // an error page, not the file
            return;
        }
        const QByteArray chunk = m_reply->readAll();
        if (!chunk.isEmpty() && m_sink->write(chunk) != chunk.size()) {
            m_writeError = true;
            m_writeErrorText = m_sink->errorString();
            m_reply->abort();
        }
    }

    void done()
    {
        if (m_aborted) {
            return;
        }
        drain();
        const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString error;
        if (m_writeError) {
            error = u"cannot write the file: "_s + m_writeErrorText;
        } else if (status < 200 || status >= 300) {
            error = status == 0 ? m_reply->errorString() : u"HTTP %1"_s.arg(status);
        } else if (m_reply->error() != QNetworkReply::NoError) {
            error = m_reply->errorString();
        }
        Q_EMIT finished(status, error);
    }

    QPointer<QNetworkReply> m_reply;
    QIODevice *m_sink;
    bool m_aborted = false;
    bool m_writeError = false;
    QString m_writeErrorText;
};

} // namespace

NetworkDownloader::NetworkDownloader()
    : m_nam(new QNetworkAccessManager)
{
    m_nam->setCookieJar(new NoCookies(m_nam));
    m_nam->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
}

NetworkDownloader::~NetworkDownloader()
{
    delete m_nam;
}

QNetworkAccessManager *NetworkDownloader::manager() const
{
    return m_nam;
}

DownloadJob *NetworkDownloader::get(const QUrl &url, QIODevice *sink)
{
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, u"Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/605.1.15 (KHTML, like Gecko)"_s);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setTransferTimeout(60000);
    return new NetworkJob(m_nam->get(request), sink);
}

} // namespace sync
