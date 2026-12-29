// SPDX-License-Identifier: GPL-3.0-or-later
// Developer mode --dev-script FILE: drives the real window with synthetic
// input (keys, clicks, wheel) and takes screenshots, one command per line:
//
//   wait MS                      pause
//   waitfor EXPR [@TIMEOUT_MS]   (default 15000) until a QML expression (evaluated in Main.qml's
//                                context, so App.* works) is true; fails the script on timeout
//   eval EXPR                    print the value of a QML expression
//   expect EXPR                  fail the script unless EXPR is true
//   prop NAME PROPERTY           print a property of the first object called NAME
//   invoke NAME METHOD           call a no-argument method (or QML function) of the object called NAME
//   focus                        print the active focus item and its parents
//   key SEQUENCE                 e.g. Right, Ctrl+A, Escape, Space, F
//   click X Y [right|double]     at window coordinates (logical pixels)
//   wheel X Y DELTA [ctrl]       angle delta in eighths of a degree (120 = one notch)
//   drag X1 Y1 X2 Y2             left-button drag
//   type TEXT                    type the text (key clicks)
//   move X Y                     move the mouse (hover)
//   clickon NAME [right]         click the centre of the visible item called NAME
//   moveto NAME                  move the mouse over the item called NAME
//   trigger NAME                 call trigger() of the object called NAME (an Action)
//   shot FILE                    grab the window into FILE
//   log TEXT
//   quit
//
// Every step is logged to stderr as "script: ..."; the app exits with
// status 3 when a step fails. Not part of release builds.
#pragma once

#include <QObject>
#include <QStringList>

class QQmlEngine;
class QQuickWindow;

namespace fakecloud
{

class DevScript : public QObject
{
    Q_OBJECT
public:
    DevScript(QQuickWindow *window, QQmlEngine *engine, const QStringList &lines, QObject *parent = nullptr);
    static QStringList load(const QString &path, QString *error);
    void start();

private:
    void step();
    void next(int delayMs = 0);
    void fail(const QString &why);
    QVariant evaluate(const QString &expression, bool *ok);
    QObject *findObject(const QString &name) const;

    QQuickWindow *m_window;
    QQmlEngine *m_engine;
    QStringList m_lines;
    int m_pc = 0;
    qint64 m_waitDeadline = 0;
};

} // namespace fakecloud
