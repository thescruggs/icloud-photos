// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>

#include <functional>

/**
 * Asynchronous storage for small secrets (the saved iCloud session).
 * Callbacks run on the thread that made the call, never synchronously
 * from inside the call, and only while the store is alive.
 */
class SecretStore : public QObject
{
    Q_OBJECT
public:
    /// found = false with an empty error means "no such entry".
    using ReadCallback = std::function<void(bool found, const QByteArray &data, const QString &error)>;
    using WriteCallback = std::function<void(bool ok, const QString &error)>;

    using QObject::QObject;

    virtual void read(const QString &key, ReadCallback callback) = 0;
    virtual void write(const QString &key, const QByteArray &data, WriteCallback callback = {}) = 0;
    virtual void remove(const QString &key, WriteCallback callback = {}) = 0;
};

/// The system wallet (KWallet / Secret Service) through QtKeychain.
class KeychainSecretStore : public SecretStore
{
    Q_OBJECT
public:
    explicit KeychainSecretStore(const QString &service, QObject *parent = nullptr);

    void read(const QString &key, ReadCallback callback) override;
    void write(const QString &key, const QByteArray &data, WriteCallback callback = {}) override;
    void remove(const QString &key, WriteCallback callback = {}) override;

private:
    QString m_service;
};

/// For tests and the developer demo: lives only in memory.
class InMemorySecretStore : public SecretStore
{
    Q_OBJECT
public:
    using SecretStore::SecretStore;

    void read(const QString &key, ReadCallback callback) override;
    void write(const QString &key, const QByteArray &data, WriteCallback callback = {}) override;
    void remove(const QString &key, WriteCallback callback = {}) override;

    QHash<QString, QByteArray> entries;
    int writes = 0;
    int removes = 0;
};
