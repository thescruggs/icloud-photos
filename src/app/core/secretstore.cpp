// SPDX-License-Identifier: GPL-3.0-or-later
#include "secretstore.h"

#include <QTimer>

#include <qt6keychain/keychain.h>

KeychainSecretStore::KeychainSecretStore(const QString &service, QObject *parent)
    : SecretStore(parent)
    , m_service(service)
{
}

void KeychainSecretStore::read(const QString &key, ReadCallback callback)
{
    auto *job = new QKeychain::ReadPasswordJob(m_service, this);
    job->setAutoDelete(true);
    job->setKey(key);
    connect(job, &QKeychain::Job::finished, this, [callback = std::move(callback)](QKeychain::Job *j) {
        auto *rj = static_cast<QKeychain::ReadPasswordJob *>(j);
        if (rj->error() == QKeychain::NoError) {
            callback(true, rj->binaryData(), {});
        } else if (rj->error() == QKeychain::EntryNotFound) {
            callback(false, {}, {});
        } else {
            callback(false, {}, rj->errorString());
        }
    });
    job->start();
}

void KeychainSecretStore::write(const QString &key, const QByteArray &data, WriteCallback callback)
{
    auto *job = new QKeychain::WritePasswordJob(m_service, this);
    job->setAutoDelete(true);
    job->setKey(key);
    job->setBinaryData(data);
    connect(job, &QKeychain::Job::finished, this, [callback = std::move(callback)](QKeychain::Job *j) {
        if (callback) {
            callback(j->error() == QKeychain::NoError, j->error() == QKeychain::NoError ? QString() : j->errorString());
        }
    });
    job->start();
}

void KeychainSecretStore::remove(const QString &key, WriteCallback callback)
{
    auto *job = new QKeychain::DeletePasswordJob(m_service, this);
    job->setAutoDelete(true);
    job->setKey(key);
    connect(job, &QKeychain::Job::finished, this, [callback = std::move(callback)](QKeychain::Job *j) {
        const bool ok = j->error() == QKeychain::NoError || j->error() == QKeychain::EntryNotFound;
        if (callback) {
            callback(ok, ok ? QString() : j->errorString());
        }
    });
    job->start();
}

void InMemorySecretStore::read(const QString &key, ReadCallback callback)
{
    const bool found = entries.contains(key);
    const QByteArray data = entries.value(key);
    QTimer::singleShot(0, this, [callback = std::move(callback), found, data]() {
        callback(found, data, {});
    });
}

void InMemorySecretStore::write(const QString &key, const QByteArray &data, WriteCallback callback)
{
    entries.insert(key, data);
    ++writes;
    if (callback) {
        QTimer::singleShot(0, this, [callback = std::move(callback)]() {
            callback(true, {});
        });
    }
}

void InMemorySecretStore::remove(const QString &key, WriteCallback callback)
{
    entries.remove(key);
    ++removes;
    if (callback) {
        QTimer::singleShot(0, this, [callback = std::move(callback)]() {
            callback(true, {});
        });
    }
}
