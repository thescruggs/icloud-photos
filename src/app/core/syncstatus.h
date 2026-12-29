// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDateTime>
#include <QObject>
#include <QTimer>

/**
 * What the shell shows about library syncing. EngineSyncStatus
 * (syncadapters.h) maps sync::SyncEngine onto these properties, forwards
 * syncNow(), and emits libraryChanged() / albumsChanged() after each
 * committed batch (the app then refreshes the grid and the sidebar,
 * throttled).
 */
class SyncStatus : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY changed)
    Q_PROPERTY(int indexed READ indexed NOTIFY changed)
    /// -1 while unknown.
    Q_PROPERTY(int total READ total NOTIFY changed)
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)
    Q_PROPERTY(QDateTime lastSync READ lastSync NOTIFY changed)
    /// False when there is nothing that could sync (no engine yet).
    Q_PROPERTY(bool available READ isAvailable NOTIFY changed)
    /// iCloud has not finished preparing the library on its side yet (first use of
    /// iCloud Photos on the web); syncing is retried later. Not an error.
    Q_PROPERTY(bool preparing READ isPreparing NOTIFY changed)
public:
    enum class State {
        Idle,
        Syncing,
        Error,
        Offline,
    };
    Q_ENUM(State)

    using QObject::QObject;

    virtual State state() const = 0;
    virtual int indexed() const = 0;
    virtual int total() const = 0;
    virtual QString lastError() const = 0;
    virtual QDateTime lastSync() const = 0;
    virtual bool isAvailable() const = 0;
    virtual bool isPreparing() const
    {
        return false;
    }

    Q_INVOKABLE virtual void syncNow() = 0;

Q_SIGNALS:
    void changed();
    /// Assets were written; views should refresh.
    void libraryChanged();
    /// Albums or memberships were written; the sidebar should refresh.
    void albumsChanged();
};

/// Until the SyncEngine exists: always idle, nothing to do.
class NullSyncStatus : public SyncStatus
{
    Q_OBJECT
public:
    using SyncStatus::SyncStatus;

    State state() const override
    {
        return State::Idle;
    }
    int indexed() const override
    {
        return 0;
    }
    int total() const override
    {
        return -1;
    }
    QString lastError() const override
    {
        return {};
    }
    QDateTime lastSync() const override
    {
        return {};
    }
    bool isAvailable() const override
    {
        return false;
    }
    void syncNow() override
    {
    }
};

/// Developer demo (--demo-sync): pretends to index for a while, then fails once, so the UI states can be seen.
class DemoSyncStatus : public SyncStatus
{
    Q_OBJECT
public:
    explicit DemoSyncStatus(int total, QObject *parent = nullptr);

    State state() const override;
    int indexed() const override;
    int total() const override;
    QString lastError() const override;
    QDateTime lastSync() const override;
    bool isAvailable() const override;
    void syncNow() override;

private:
    void tick();

    QTimer m_timer;
    State m_state = State::Idle;
    int m_indexed = 0;
    int m_total = 0;
    int m_runs = 0;
    QString m_error;
    QDateTime m_lastSync;
};
