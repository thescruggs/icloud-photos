// SPDX-License-Identifier: GPL-3.0-or-later
#include "streamresolver.h"

#include <store/library.h>
#include <sync/mediafetcher.h>

using namespace Qt::StringLiterals;

StreamResolver::StreamResolver(QObject *parent)
    : QObject(parent)
{
    m_pool.setMaxThreadCount(1);
    m_pool.setObjectName(u"StreamResolver"_s);
}

StreamResolver::~StreamResolver()
{
    m_pool.clear();
    m_pool.waitForDone();
}

void StreamResolver::setLibrary(const std::shared_ptr<store::Library> &library)
{
    m_library = library;
}

void StreamResolver::setFetcher(sync::MediaFetcher *fetcher)
{
    m_fetcher = fetcher;
}

void StreamResolver::setUrlMapper(std::function<QUrl(const QUrl &)> mapper)
{
    m_mapper = std::move(mapper);
}

QUrl StreamResolver::map(const QUrl &url) const
{
    return m_mapper ? m_mapper(url) : url;
}

void StreamResolver::resolve(qint64 assetId, const QList<store::ResourceKind> &kinds, bool forceRefresh, QObject *context, Callback done)
{
    QPointer<StreamResolver> self(this);
    QPointer<QObject> ctx(context);
    auto answer = [self, ctx, done](const QUrl &url, store::ResourceKind kind, const QString &error) {
        if (self && ctx) {
            done(url.isEmpty() ? url : self->map(url), kind, error);
        }
    };
    if (m_fetcher) {
        m_fetcher->resolveUrl(assetId, kinds, forceRefresh, this, answer);
        return;
    }
    const auto lib = m_library;
    if (!lib) {
        QMetaObject::invokeMethod(
            this,
            [answer]() {
                answer({}, store::ResourceKind::Original, u"no library"_s);
            },
            Qt::QueuedConnection);
        return;
    }
    // Offline: a stored URL that has not expired may still play.
    StreamResolver *that = this; // the pool is ours and waited for in the destructor
    m_pool.start([that, lib, assetId, kinds, answer]() {
        QUrl url;
        store::ResourceKind kind = store::ResourceKind::Original;
        QString error = u"iCloud cannot be reached"_s;
        if (const auto asset = lib->asset(assetId)) {
            for (const store::ResourceKind k : kinds) {
                if (const store::Resource *res = asset->resource(k)) {
                    kind = k;
                    if (res->url.isValid() && !sync::MediaFetcher::urlLooksExpired(res->url)) {
                        url = res->url;
                        error.clear();
                    }
                    break;
                }
            }
        } else {
            error = u"the item is not in the library"_s;
        }
        QMetaObject::invokeMethod(
            that,
            [answer, url, kind, error]() {
                answer(url, kind, error);
            },
            Qt::QueuedConnection);
    });
}
