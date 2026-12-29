// SPDX-License-Identifier: GPL-3.0-or-later
#include "syncstatus.h"

#include <KLocalizedString>

#include <algorithm>

DemoSyncStatus::DemoSyncStatus(int total, QObject *parent)
    : SyncStatus(parent)
    , m_total(total)
{
    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &DemoSyncStatus::tick);
    syncNow();
}

SyncStatus::State DemoSyncStatus::state() const
{
    return m_state;
}

int DemoSyncStatus::indexed() const
{
    return m_indexed;
}

int DemoSyncStatus::total() const
{
    return m_total;
}

QString DemoSyncStatus::lastError() const
{
    return m_error;
}

QDateTime DemoSyncStatus::lastSync() const
{
    return m_lastSync;
}

bool DemoSyncStatus::isAvailable() const
{
    return true;
}

void DemoSyncStatus::syncNow()
{
    if (m_state == State::Syncing) {
        return;
    }
    ++m_runs;
    m_indexed = 0;
    m_error.clear();
    m_state = State::Syncing;
    m_timer.start();
    Q_EMIT changed();
}

void DemoSyncStatus::tick()
{
    m_indexed = std::min(m_total, m_indexed + std::max(1, m_total / 150));
    if (m_runs == 1 && m_indexed >= m_total / 2) {
        m_timer.stop();
        m_state = State::Error;
        m_error = i18nc("@info demo text", "Demo: the connection to iCloud was lost.");
    } else if (m_indexed >= m_total) {
        m_timer.stop();
        m_state = State::Idle;
        m_lastSync = QDateTime::currentDateTimeUtc();
    }
    Q_EMIT changed();
}
