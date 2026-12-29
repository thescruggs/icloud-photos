// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QMetaObject>
#include <QObject>
#include <QThread>

#include <functional>

namespace sync::detail
{

/// A QThread for store work. run() executes work there, then done(result)
/// queued on receiver's thread. Pending done calls die with the receiver.
/// The destructor finishes queued work and joins the thread.
class StoreWorker
{
public:
    explicit StoreWorker(const QString &name)
    {
        m_thread.setObjectName(name);
        m_object.moveToThread(&m_thread);
        m_thread.start();
    }
    ~StoreWorker()
    {
        m_thread.quit();
        m_thread.wait();
    }
    StoreWorker(const StoreWorker &) = delete;
    StoreWorker &operator=(const StoreWorker &) = delete;

    template<typename R>
    void run(QObject *receiver, std::function<R()> work, std::function<void(R)> done)
    {
        QMetaObject::invokeMethod(
            &m_object,
            [receiver, work = std::move(work), done = std::move(done)]() {
                R result = work();
                QMetaObject::invokeMethod(
                    receiver,
                    [done, result = std::move(result)]() {
                        done(result);
                    },
                    Qt::QueuedConnection);
            },
            Qt::QueuedConnection);
    }

    QThread *thread()
    {
        return &m_thread;
    }

private:
    QThread m_thread;
    QObject m_object;
};

} // namespace sync::detail
