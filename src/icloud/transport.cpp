// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/transport.h>

#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QMetaEnum>

namespace icloud
{

namespace
{

bool sameName(QByteArrayView a, QByteArrayView b)
{
    return a.compare(b, Qt::CaseInsensitive) == 0;
}

/// A cookie jar that stores nothing and sends nothing: Session owns cookies.
class NullCookieJar : public QNetworkCookieJar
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

} // namespace

QByteArray HttpRequest::header(QByteArrayView name) const
{
    for (const auto &h : headers) {
        if (sameName(h.first, name)) {
            return h.second;
        }
    }
    return {};
}

bool HttpRequest::hasHeader(QByteArrayView name) const
{
    for (const auto &h : headers) {
        if (sameName(h.first, name)) {
            return true;
        }
    }
    return false;
}

void HttpRequest::setHeader(const QByteArray &name, const QByteArray &value)
{
    for (auto &h : headers) {
        if (sameName(h.first, name)) {
            h.second = value;
            return;
        }
    }
    headers.append({name, value});
}

QByteArray HttpResponse::header(QByteArrayView name) const
{
    for (const auto &h : headers) {
        if (sameName(h.first, name)) {
            return h.second;
        }
    }
    return {};
}

QList<QByteArray> HttpResponse::headerValues(QByteArrayView name) const
{
    QList<QByteArray> values;
    for (const auto &h : headers) {
        if (sameName(h.first, name)) {
            values.append(h.second);
        }
    }
    return values;
}

Transport::Transport(QObject *parent)
    : QObject(parent)
{
}

Transport::~Transport() = default;

NetworkTransport::NetworkTransport(QObject *parent)
    : Transport(parent)
    , m_nam(new QNetworkAccessManager(this))
{
    m_nam->setCookieJar(new NullCookieJar(m_nam));
    m_nam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
}

NetworkTransport::~NetworkTransport() = default;

void NetworkTransport::setTimeout(int milliseconds)
{
    m_timeoutMs = milliseconds;
}

void NetworkTransport::send(const HttpRequest &request, Callback callback)
{
    QNetworkRequest req(request.url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    req.setTransferTimeout(m_timeoutMs);
    for (const auto &h : request.headers) {
        req.setRawHeader(h.first, h.second);
    }

    QNetworkReply *reply = m_nam->sendCustomRequest(req, request.method, request.body);
    connect(reply, &QNetworkReply::finished, this, [reply, callback = std::move(callback)]() {
        reply->deleteLater();
        HttpResponse response;
        const QVariant status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        response.status = status.isValid() ? status.toInt() : 0;
        const auto pairs = reply->rawHeaderPairs();
        for (const auto &pair : pairs) {
            // Qt joins repeated Set-Cookie headers with '\n'; split them back.
            if (sameName(pair.first, "set-cookie")) {
                const auto lines = pair.second.split('\n');
                for (const auto &line : lines) {
                    if (!line.trimmed().isEmpty()) {
                        response.headers.append({pair.first, line});
                    }
                }
            } else {
                response.headers.append(pair);
            }
        }
        response.body = reply->readAll();
        if (response.status == 0) {
            response.networkError = true;
            // The enum name only: Qt's errorString() can embed the full URL.
            const QMetaEnum me = QMetaEnum::fromType<QNetworkReply::NetworkError>();
            const char *key = me.valueToKey(reply->error());
            response.errorString = key ? QString::fromLatin1(key) : QStringLiteral("NetworkError");
        }
        callback(response);
    });
}

} // namespace icloud
