// SPDX-License-Identifier: GPL-3.0-or-later
#include "thumbnailsource.h"

#include <store/library.h>
#include <store/thumbnailcache.h>

#include <QMetaObject>

using namespace Qt::StringLiterals;

CacheThumbnailSource::CacheThumbnailSource(std::shared_ptr<store::Library> library, std::shared_ptr<store::ThumbnailCache> cache, QObject *parent)
    : ThumbnailSource(parent)
    , m_library(std::move(library))
    , m_cache(std::move(cache))
{
    m_pool.setMaxThreadCount(2);
    m_pool.setExpiryTimeout(-1);
    m_pool.setObjectName(u"CacheThumbnailSource"_s);
}

CacheThumbnailSource::~CacheThumbnailSource()
{
    m_pool.clear();
    m_pool.waitForDone();
}

void CacheThumbnailSource::request(qint64 assetId, store::ResourceKind kind)
{
    {
        QMutexLocker lock(&m_mutex);
        m_cancelled.remove({assetId, int(kind)});
    }
    m_pool.start([this, assetId, kind]() {
        {
            QMutexLocker lock(&m_mutex);
            if (m_cancelled.remove({assetId, int(kind)})) {
                return;
            }
        }
        QString path;
        QString reason;
        if (!m_library || !m_cache) {
            reason = u"no library"_s;
        } else if (const auto ref = m_library->displayResource(assetId, kind)) {
            // The edited rendition when there is one, else the master's.
            path = m_cache->lookup(store::ThumbnailKey::of(*ref));
            if (path.isEmpty()) {
                reason = u"not cached"_s;
            }
        } else {
            reason = u"no such rendition"_s;
        }
        if (path.isEmpty()) {
            Q_EMIT failed(assetId, kind, reason);
        } else {
            Q_EMIT ready(assetId, kind, path);
        }
    });
}

void CacheThumbnailSource::cancel(qint64 assetId, store::ResourceKind kind)
{
    QMutexLocker lock(&m_mutex);
    if (m_cancelled.size() > 20000) {
        m_cancelled.clear(); // stale entries of lookups that ran anyway; dropping them only costs a lookup
    }
    m_cancelled.insert({assetId, int(kind)});
}
