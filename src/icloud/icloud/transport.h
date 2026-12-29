// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <functional>

class QNetworkAccessManager;

namespace icloud
{

using HttpHeaders = QList<QPair<QByteArray, QByteArray>>;

/// One HTTP request. Cookies are not added by the transport: the Session owns
/// the cookie jar and sets the Cookie header itself.
struct HttpRequest {
    QByteArray method = QByteArrayLiteral("GET");
    QUrl url;
    HttpHeaders headers;
    QByteArray body;

    /// Value of the first header named \a name (case-insensitive), or empty.
    QByteArray header(QByteArrayView name) const;
    bool hasHeader(QByteArrayView name) const;
    void setHeader(const QByteArray &name, const QByteArray &value);
};

/// One HTTP response. Redirects are not followed by the transport.
struct HttpResponse {
    /// HTTP status, or 0 if no response arrived (see networkError).
    int status = 0;
    HttpHeaders headers;
    QByteArray body;
    /// True when the request failed below HTTP (DNS, TLS, timeout, refused...).
    bool networkError = false;
    /// Human-readable transport error (never contains request data).
    QString errorString;

    QByteArray header(QByteArrayView name) const;
    /// All values of headers named \a name (e.g. every Set-Cookie line).
    QList<QByteArray> headerValues(QByteArrayView name) const;
};

/**
 * Asynchronous HTTP transport. Implementations must invoke the callback
 * exactly once, asynchronously (never from within send()), on the thread
 * that called send().
 */
class Transport : public QObject
{
    Q_OBJECT
public:
    using Callback = std::function<void(const HttpResponse &)>;

    explicit Transport(QObject *parent = nullptr);
    ~Transport() override;

    virtual void send(const HttpRequest &request, Callback callback) = 0;
};

/// Transport backed by QNetworkAccessManager. Its cookie jar is disabled and
/// redirects are returned to the caller unfollowed.
class NetworkTransport : public Transport
{
    Q_OBJECT
public:
    explicit NetworkTransport(QObject *parent = nullptr);
    ~NetworkTransport() override;

    void send(const HttpRequest &request, Callback callback) override;

    /// Per-request transfer timeout (default 60 s).
    void setTimeout(int milliseconds);

private:
    QNetworkAccessManager *m_nam;
    int m_timeoutMs = 60000;
};

} // namespace icloud
