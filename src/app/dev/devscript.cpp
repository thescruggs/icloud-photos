// SPDX-License-Identifier: GPL-3.0-or-later
#include "devscript.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QGuiApplication>
#include <QKeySequence>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTest>
#include <QTimer>
#include <QWheelEvent>

#include <cstdio>
#include <functional>

using namespace Qt::StringLiterals;

namespace fakecloud
{

DevScript::DevScript(QQuickWindow *window, QQmlEngine *engine, const QStringList &lines, QObject *parent)
    : QObject(parent)
    , m_window(window)
    , m_engine(engine)
    , m_lines(lines)
{
}

QStringList DevScript::load(const QString &path, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error) {
            *error = f.errorString();
        }
        return {};
    }
    QStringList out;
    for (const QString &line : QString::fromUtf8(f.readAll()).split(u'\n')) {
        const QString l = line.trimmed();
        if (!l.isEmpty() && !l.startsWith(u'#')) {
            out << l;
        }
    }
    return out;
}

void DevScript::start()
{
    next(0);
}

void DevScript::next(int delayMs)
{
    QTimer::singleShot(delayMs, this, &DevScript::step);
}

void DevScript::fail(const QString &why)
{
    std::fprintf(stderr, "script: FAILED at line %d (%s): %s\n", m_pc, qPrintable(m_lines.value(m_pc - 1)), qPrintable(why));
    QCoreApplication::exit(3);
}

QObject *DevScript::findObject(const QString &name) const
{
    // Walk the visual tree first (delegates are not QObject children of the
    // window), then every QObject below the window (actions, popups).
    std::function<QObject *(QQuickItem *)> search = [&](QQuickItem *item) -> QObject * {
        if (item->objectName() == name && item->isVisible()) {
            return item;
        }
        if (QObject *o = item->findChild<QObject *>(name, Qt::FindDirectChildrenOnly)) {
            return o;
        }
        for (QQuickItem *child : item->childItems()) {
            if (QObject *o = search(child)) {
                return o;
            }
        }
        return nullptr;
    };
    if (QObject *o = search(m_window->contentItem())) {
        return o;
    }
    return m_window->findChild<QObject *>(name, Qt::FindChildrenRecursively);
}

QVariant DevScript::evaluate(const QString &expression, bool *ok)
{
    QObject *root = m_window;
    QQmlContext *context = qmlContext(root);
    if (!context) {
        context = m_engine->rootContext();
    }
    QQmlExpression expr(context, root, expression);
    bool undefined = false;
    const QVariant v = expr.evaluate(&undefined);
    if (expr.hasError()) {
        *ok = false;
        std::fprintf(stderr, "script: expression error: %s\n", qPrintable(expr.error().toString()));
        return {};
    }
    *ok = true;
    return v;
}

void DevScript::step()
{
    if (m_pc >= m_lines.size()) {
        std::fprintf(stderr, "script: done\n");
        QCoreApplication::quit();
        return;
    }
    const QString line = m_lines.at(m_pc);
    const QString cmd = line.section(u' ', 0, 0);
    const QString rest = line.section(u' ', 1).trimmed();
    const QStringList args = rest.split(u' ', Qt::SkipEmptyParts);

    if (cmd == "waitfor"_L1) {
        // The expression may contain spaces; a trailing "@MS" is the timeout.
        QString expression = rest;
        int timeout = 15000;
        bool isNumber = false;
        const QString lastArg = args.isEmpty() ? QString() : args.constLast();
        const int last = lastArg.startsWith(u'@') ? lastArg.mid(1).toInt(&isNumber) : 0;
        if (isNumber && args.size() > 1) {
            timeout = last;
            expression = rest.left(rest.lastIndexOf(u' ')).trimmed();
        }
        if (m_waitDeadline == 0) {
            m_waitDeadline = QDateTime::currentMSecsSinceEpoch() + timeout;
            std::fprintf(stderr, "script: waitfor %s\n", qPrintable(expression));
        }
        bool ok = false;
        const QVariant v = evaluate(expression, &ok);
        if (ok && v.toBool()) {
            m_waitDeadline = 0;
            ++m_pc;
            next(0);
            return;
        }
        if (QDateTime::currentMSecsSinceEpoch() > m_waitDeadline) {
            ++m_pc;
            m_waitDeadline = 0;
            fail(u"timed out"_s);
            return;
        }
        next(50);
        return;
    }

    ++m_pc;
    std::fprintf(stderr, "script: %s\n", qPrintable(line));
    if (cmd == "wait"_L1) {
        next(args.value(0).toInt());
        return;
    }
    if (cmd == "log"_L1) {
        next(0);
        return;
    }
    if (cmd == "quit"_L1) {
        std::fprintf(stderr, "script: done\n");
        QCoreApplication::quit();
        return;
    }
    if (cmd == "eval"_L1 || cmd == "expect"_L1) {
        bool ok = false;
        const QVariant v = evaluate(rest, &ok);
        if (!ok) {
            fail(u"cannot evaluate"_s);
            return;
        }
        std::fprintf(stderr, "script:   = %s\n", qPrintable(v.toString()));
        if (cmd == "expect"_L1 && !v.toBool()) {
            fail(u"expectation not met"_s);
            return;
        }
        next(0);
        return;
    }
    if (cmd == "prop"_L1 || cmd == "invoke"_L1) {
        // prop/invoke OBJECTNAME PROPERTY|METHOD: the first item with that objectName.
        QObject *found = findObject(args.value(0));
        if (!found) {
            fail(u"no object named "_s + args.value(0));
            return;
        }
        if (cmd == "invoke"_L1) {
            if (!QMetaObject::invokeMethod(found, args.value(1).toUtf8().constData())) {
                fail(u"cannot invoke "_s + args.value(1));
                return;
            }
            next(300);
            return;
        }
        std::fprintf(stderr, "script:   = %s\n", qPrintable(found->property(args.value(1).toUtf8().constData()).toString()));
        next(0);
        return;
    }
    if (cmd == "focus"_L1) {
        QQuickItem *item = m_window->activeFocusItem();
        QString chain;
        for (QQuickItem *i = item; i; i = i->parentItem()) {
            chain += QString::fromLatin1(i->metaObject()->className()) + (i->objectName().isEmpty() ? QString() : u"("_s + i->objectName() + u")"_s) + u" < "_s;
            if (chain.size() > 600) {
                break;
            }
        }
        QWindow *fw = QGuiApplication::focusWindow();
        QString windows;
        for (QWindow *w : QGuiApplication::topLevelWindows()) {
            if (w->isVisible()) {
                windows += QString::fromLatin1(w->metaObject()->className()) + u" \""_s + w->title() + u"\" "_s;
            }
        }
        std::fprintf(stderr, "script:   focus: %s\nscript:   focus window: %s; visible windows: %s\n", qPrintable(chain),
                     fw ? qPrintable(QString::fromLatin1(fw->metaObject()->className()) + u" "_s + fw->title()) : "none", qPrintable(windows));
        next(0);
        return;
    }
    if (cmd == "key"_L1) {
        const QKeySequence seq = QKeySequence::fromString(rest);
        if (seq.isEmpty()) {
            fail(u"unknown key"_s);
            return;
        }
        const QKeyCombination combo = seq[0];
        QTest::keyClick(m_window, combo.key(), combo.keyboardModifiers());
        next(150);
        return;
    }
    if (cmd == "type"_L1) {
        for (const QChar c : rest) {
            // Printable ASCII is enough for scripts.
            const char ascii = c.toLatin1();
            if (ascii >= 32 && ascii < 127) {
                QTest::keyClick(m_window, ascii);
            }
        }
        next(150);
        return;
    }
    if (cmd == "move"_L1) {
        QTest::mouseMove(m_window, QPoint(args.value(0).toInt(), args.value(1).toInt()));
        next(150);
        return;
    }
    if (cmd == "clickon"_L1 || cmd == "moveto"_L1 || cmd == "trigger"_L1) {
        const QString name = args.value(0);
        QObject *found = findObject(name);
        if (!found) {
            fail(u"no object named "_s + name);
            return;
        }
        if (cmd == "trigger"_L1) {
            if (!QMetaObject::invokeMethod(found, "trigger")) {
                fail(u"cannot trigger "_s + name);
                return;
            }
            next(300);
            return;
        }
        auto *item = qobject_cast<QQuickItem *>(found);
        if (!item || !item->isVisible()) {
            fail(name + u" is not a visible item"_s);
            return;
        }
        const QPoint pos = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
        if (cmd == "moveto"_L1) {
            QTest::mouseMove(m_window, pos);
        } else {
            QTest::mouseClick(m_window, args.value(1) == "right"_L1 ? Qt::RightButton : Qt::LeftButton, {}, pos);
        }
        next(200);
        return;
    }
    if (cmd == "click"_L1) {
        const QPoint pos(args.value(0).toInt(), args.value(1).toInt());
        const QString how = args.value(2);
        if (how == "double"_L1) {
            QTest::mouseDClick(m_window, Qt::LeftButton, {}, pos);
        } else {
            QTest::mouseClick(m_window, how == "right"_L1 ? Qt::RightButton : Qt::LeftButton, {}, pos);
        }
        next(200);
        return;
    }
    if (cmd == "wheel"_L1) {
        const QPointF pos(args.value(0).toDouble(), args.value(1).toDouble());
        const int delta = args.value(2).toInt();
        const Qt::KeyboardModifiers mods = args.value(3) == "ctrl"_L1 ? Qt::ControlModifier : Qt::NoModifier;
        QWheelEvent ev(pos, m_window->mapToGlobal(pos), QPoint(), QPoint(0, delta), Qt::NoButton, mods, Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(m_window, &ev);
        next(120);
        return;
    }
    if (cmd == "drag"_L1) {
        const QPoint a(args.value(0).toInt(), args.value(1).toInt());
        const QPoint b(args.value(2).toInt(), args.value(3).toInt());
        QTest::mousePress(m_window, Qt::LeftButton, {}, a);
        for (int i = 1; i <= 10; ++i) {
            QTest::mouseMove(m_window, a + (b - a) * i / 10, 15);
        }
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, b, 15);
        next(200);
        return;
    }
    if (cmd == "shot"_L1) {
        const QImage image = m_window->grabWindow();
        if (image.isNull() || !image.save(rest)) {
            fail(u"cannot save the screenshot"_s);
            return;
        }
        next(0);
        return;
    }
    fail(u"unknown command"_s);
}

} // namespace fakecloud
